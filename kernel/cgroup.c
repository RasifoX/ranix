/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * cgroups v2 — pids controller (fork-bomb protection).
 *
 * A cgroup hierarchy mounted at /sys/fs/cgroup. Each cgroup has a pids.max
 * limit applied to its subtree (self + descendants); pids.current tracks the
 * subtree process count. A fork is rejected (EAGAIN) if it would push any
 * ancestor over its limit. Processes join a cgroup by writing their pid to
 * cgroup.procs; mkdir creates a child cgroup.
 *
 * This is additive: the only hooks into the core are cgroup_can_fork /
 * cgroup_charge_fork / cgroup_exit, called from the process lifecycle.
 *
 * A cgroup made through cgroupfs lives for good. One made for a session goes when
 * its last holder does: the session, a task, an address space or a file charged
 * to it. Its struct is then parked for the next session rather than freed, since
 * an open cgroupfs file may still point at it; gen tells that file it is stale.
 *
 * Memory is charged when a page is allocated and uncharged when it is freed, not
 * when a space maps or unmaps it. So a fork adds nothing but its page tables, and
 * a page shared copy-on-write stays charged once, however many spaces come and go.
 */
#include <kernel/vfs.h>
#include <kernel/proc.h>
#include <kernel/cgroup.h>
#include <kernel/capabilities.h>
#include <kernel/fscred.h>
#include <kernel/pid_namespace.h>
#include <kernel/hal.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/mmu.h>
#include <kernel/mm/vm.h>
#include <kernel/mm/swap.h>
#include <kernel/psi.h>
#include <kernel/sync.h>
#include <kernel/lib/string.h>
#include <kernel/nsproxy.h>
#include <kernel/errno.h>
#include <kernel/config.h>
#include <kernel/board.h>
#include <kernel/fs/textsnap.h>
#include <kernel/poll.h>


typedef struct cgroup {
	char            name[256];   /* any file's: systemd names one after an escaped device path */
	struct cgroup  *parent;
	struct cgroup  *children;   /* first child */
	struct cgroup  *sibling;    /* next sibling */
	long            pids_max;   /* -1 = unlimited */
	long            nr_procs;   /* processes in this subtree */
	long            mem_max;    /* memory.max bytes, -1 = unlimited */
	long            mem_cur;    /* memory.current bytes in this subtree */
	long            vm_cur;     /* of mem_cur, what address spaces were charged for */
	long            pt_cur;     /* of vm_cur, their page tables */
	long            swap_cur;   /* memory.swap.current: its pages out on swap */
	long            cache_cur;  /* of mem_cur, the page cache of disk files (memory.stat's active_file) */
	long            swap_max;   /* memory.swap.max bytes, -1 = unlimited */
	long            mem_high;   /* memory.high bytes, -1 = none: reclaimed down to it */
	long            mem_min;    /* memory.min bytes, -1 = max: kept from global reclaim */
	long            mem_low;    /* memory.low bytes, -1 = max: kept while others have pages to give */
	long            zswap_max;  /* memory.zswap.max: kept (Ranix has no zswap), -1 = max */
	uint8_t         zswap_wb;   /* memory.zswap.writeback: kept, default 1 */
	uint8_t         oom_group;  /* memory.oom.group: an OOM kill takes the whole cgroup */
	long            nr_stopped; /* of nr_procs, the tasks that stand still: p->cg_stopped */
	uint8_t         freeze;     /* cgroup.freeze as written */
	uint8_t         freezing;   /* freeze here or in an ancestor: its tasks stop before user mode */
	uint8_t         frozen;     /* cgroup.events' frozen as last noted (cg_all_stopped) */
	int             cpu_weight; /* cpu.weight: 1..10000, default 100 */
	uint8_t         subtree;    /* cgroup.subtree_control: CG_C_* its children get */
	uint8_t         removed;    /* rmdir took it: gone from the tree, still held by what charges it */
	uint8_t         populated;  /* cgroup.events' populated as last noted (nr_procs > 0) */
	uint8_t         ev_pending; /* on cg_ev_list, its change not yet announced */
	uint8_t         ev_files;   /* which of its files changed: CG_EVF_* */
	uint32_t        ev_seq[2];  /* changes to cgroup.events, memory.events: what a poller compares */
	uint64_t        mem_ev[CG_MEV_N];   /* memory.events: low, high, max, oom, oom_kill, oom_group_kill */
	struct cgroup  *ev_next;
	/* chown/chmod of its files (index CG_*) and its directory (CG_OWN_DIR), kept
	 * here since their inodes are made afresh at each lookup: delegation */
	uint32_t        own_set;
	uid_t           own_uid[32];
	gid_t           own_gid[32];
	uint16_t        own_mode[32];
	uint32_t        refs;       /* holders; a child, a task, a space, a file count one each */
	uint32_t        gen;        /* bumped when the struct is parked */
	uint64_t        id;         /* the cgroup ID, never reused: its directory's inode number and
	                             * its file handle, as Linux's kernfs node id (root 1) */
} cgroup_t;

static cgroup_t cgroup_root = { .name = "", .pids_max = -1, .nr_procs = 0, .mem_max = -1,
                                .swap_max = -1, .mem_high = -1, .zswap_max = -1, .zswap_wb = 1,
                                .cpu_weight = 100, .refs = 1, .id = 1 };
static uint64_t cg_next_id = 2;   /* under cg_lock */
static cgroup_t *cg_parked;   /* released structs, linked through ->sibling */
static spinlock_t cg_lock = SPINLOCK_INIT;

static void cg_mem_add(cgroup_t *cg, long n)
{
	for (cgroup_t *c = cg; c; c = c->parent) {
		c->mem_cur += n;
		if (c->mem_cur < 0) c->mem_cur = 0;
	}
}

/* n of an address space's, pt of it page tables: counted here, for memory.stat, as
 * it is charged. Summed up over the spaces at a read, one that was slow met every
 * task born meanwhile and counted them all, those long gone as well. */
static void cg_space_add(cgroup_t *cg, long n, long pt)
{
	cg_mem_add(cg, n);
	for (cgroup_t *c = cg; c; c = c->parent) {
		c->vm_cur += n;
		if (c->vm_cur < 0) c->vm_cur = 0;
		c->pt_cur += pt;
		if (c->pt_cur < 0) c->pt_cur = 0;
	}
}

static void cg_swap_add(cgroup_t *cg, long n)
{
	for (cgroup_t *c = cg; c; c = c->parent) {
		c->swap_cur += n;
		if (c->swap_cur < 0) c->swap_cur = 0;
	}
}

static void cg_put_locked(cgroup_t *cg)
{
	while (cg && --cg->refs == 0) {
		cgroup_t **pp = &cg->parent->children;
		while (*pp != cg) pp = &(*pp)->sibling;
		*pp = cg->sibling;
		cgroup_t *up = cg->parent;
		/* pages of a file mapped elsewhere when it went: their cgroup is gone */
		cg_space_add(up, -cg->vm_cur, -cg->pt_cur);
		cg_mem_add(up, cg->vm_cur - cg->mem_cur);
		cg->gen++;
		cg->sibling = cg_parked;
		cg_parked = cg;
		cg = up;
	}
}

void cgroup_put(void *cgp)
{
	uint64_t f = spin_lock_irq(&cg_lock);
	cg_put_locked(cgp);
	spin_unlock_irq(&cg_lock, f);
}

static cgroup_t *cg_alloc(cgroup_t *parent, const char *name, long mem_max, long pids_max)
{
	uint64_t f = spin_lock_irq(&cg_lock);
	cgroup_t *cg = cg_parked;
	if (cg) cg_parked = cg->sibling;
	spin_unlock_irq(&cg_lock, f);
	uint32_t gen = cg ? cg->gen : 0;
	if (!cg) cg = kmalloc(sizeof(*cg));
	if (!cg) return NULL;
	memset(cg, 0, sizeof(*cg));
	size_t l = strlen(name);
	if (l >= sizeof cg->name) l = sizeof cg->name - 1;
	memcpy(cg->name, name, l);   /* NUL ended: zeroed above */
	cg->pids_max   = pids_max;
	cg->mem_max    = mem_max;
	cg->swap_max   = -1;
	cg->mem_high   = -1;
	cg->zswap_max  = -1;
	cg->zswap_wb   = 1;
	cg->cpu_weight = 100;
	cg->parent     = parent;
	cg->refs       = 1;
	cg->gen        = gen;
	f = spin_lock_irq(&cg_lock);
	cg->id = cg_next_id++;
	cg->freezing = cg->frozen = parent->freezing;   /* made in a frozen subtree, and empty: frozen */
	parent->refs++;
	cg->sibling = parent->children;
	parent->children = cg;
	spin_unlock_irq(&cg_lock, f);
	return cg;
}

/* /cgroup/asess/<name>. The parent's limit is what all sessions together may
 * hold, whatever each was promised, and it is set once, by the first session. */
/* All sessions together may use what is free now, on top of what they hold, less
 * what the host keeps: what the host itself has in use is not there to promise. */
void *cgroup_session_create(const char *name, long mem_max, long pids_max, long avail, long reserve)
{
	static cgroup_t *all;
	uint64_t f = spin_lock_irq(&cg_lock);
	cgroup_t *parent = all;
	spin_unlock_irq(&cg_lock, f);
	if (!parent) {
		parent = cg_alloc(&cgroup_root, "asess", 0, -1);
		if (!parent) return NULL;
		f = spin_lock_irq(&cg_lock);
		cgroup_t *lost = all ? parent : NULL;
		if (!all) all = parent;
		parent = all;
		if (lost) cg_put_locked(lost);
		spin_unlock_irq(&cg_lock, f);
	}
	f = spin_lock_irq(&cg_lock);
	long cap = avail + parent->mem_cur - reserve;
	parent->mem_max = cap > 0 ? cap : 0;
	spin_unlock_irq(&cg_lock, f);
	return cg_alloc(parent, name, mem_max, pids_max);
}

void cgroup_mem_usage(void *cgp, long *cur, long *max)
{
	uint64_t f = spin_lock_irq(&cg_lock);
	*cur = ((cgroup_t *)cgp)->mem_cur;
	*max = ((cgroup_t *)cgp)->mem_max;
	spin_unlock_irq(&cg_lock, f);
}

static int cg_over(const cgroup_t *cg, long n)
{
	for (const cgroup_t *c = cg; c; c = c->parent)
		if (c->mem_max >= 0 && c->mem_cur + n > c->mem_max) return 1;
	return 0;
}

static void cg_vm_add(vm_space_t *vm, cgroup_t *cg, long n, long pt)
{
	cg_space_add(cg, n, pt);
	if (!vm->mem_cg) cg->refs++;
	vm->mem_cg = cg;
	vm->mem_charged += n;
	vm->pt_charged += pt;
	vm->rss += n;
}

/* memory controller: charge n bytes to the space's cgroup and its ancestors; fail
 * if over memory.max */
#define CG_CACHE_TRIES 4   /* a charge over memory.max retries after the cache gave some back */
static int cg_room_from_cache(cgroup_t *cg, long n, int file);
static void cg_note_high(cgroup_t *cg, long n);
static void cg_mem_event_locked(cgroup_t *cg, int ev);

/* pt of n are page tables, those of a forked space */
int cgroup_charge_fork(vm_space_t *vm, void *cgp, long n, long pt)
{
	for (int tries = 0; ; tries++) {
		uint64_t f = spin_lock_irq(&cg_lock);
		cgroup_t *cg = vm->mem_cg ? vm->mem_cg : cgp ? (cgroup_t *)cgp : &cgroup_root;
		if (!cg_over(cg, n)) {
			cg_vm_add(vm, cg, n, pt);
			if (vm->rss - vm->pt_charged > vm->rss_hiwater)
				vm->rss_hiwater = vm->rss - vm->pt_charged;
			cg_note_high(cg, n);
			spin_unlock_irq(&cg_lock, f);
			return 0;
		}
		spin_unlock_irq(&cg_lock, f);
		if (tries >= CG_CACHE_TRIES || !cg_room_from_cache(cg, n, 0)) return -1;
	}
}

int cgroup_charge_mem(vm_space_t *vm, void *cgp, long n) { return cgroup_charge_fork(vm, cgp, n, 0); }

/* For a page table, which vm_map cannot refuse in time. It may overshoot the limit
 * by a few pages; the next user page then fails. */
void cgroup_charge_table(vm_space_t *vm)
{
	if (vm == kernel_vm_space) return;
	process_t *p = task_current();
	uint64_t f = spin_lock_irq(&cg_lock);
	cgroup_t *cg = vm->mem_cg ? vm->mem_cg : p && p->cgroup ? (cgroup_t *)p->cgroup : &cgroup_root;
	cg_vm_add(vm, cg, PAGE_SIZE, PAGE_SIZE);
	cg_note_high(cg, PAGE_SIZE);
	spin_unlock_irq(&cg_lock, f);
}

/* Files leave the top of the budget to the tasks: a write can fail with ENOSPC and
 * be handled, but a task out of pages dies on its next copy-on-write. */
#define FILE_HEADROOM (1L << 20)

static int cg_over_file(cgroup_t *cg, long n)
{
	for (cgroup_t *c = cg; c; c = c->parent) {
		if (c->mem_max < 0) continue;
		long room = c->mem_max / 16 < FILE_HEADROOM ? c->mem_max / 16 : FILE_HEADROOM;
		if (n > 0 && c->mem_cur + n + room > c->mem_max) return 1;
	}
	return 0;
}

/* ── the page cache ──────────────────────────────────────────────
 * A disk file's cached page is charged to the cgroup of the task that brought
 * it in, as Linux charges the page cache: memory.current counts it, and the
 * cgroup gives it back before anything is refused. Clean cache is the one
 * thing a cgroup can always give back, swap or not. */
static void cg_cache_add(cgroup_t *cg, long n)
{
	for (cgroup_t *c = cg; c; c = c->parent) {
		c->cache_cur += n;
		if (c->cache_cur < 0) c->cache_cur = 0;
	}
}

/* cg_lock held: a charge of n that leaves cg or one above it over memory.high,
 * or over memory.max where it could not be refused (a page table, a page read
 * into the cache), is the charging task's to pay back before user mode
 * (cgroup_handle_high) */
static void cg_note_high(cgroup_t *cg, long n)
{
	process_t *p = task_current();
	if (!p || n <= 0) return;
	for (cgroup_t *c = cg; c && c->parent; c = c->parent) {
		if (c->mem_max >= 0 && c->mem_cur > c->mem_max) p->mem_high_due = 1;
		if (c->mem_high >= 0 && c->mem_cur > c->mem_high) {
			uint32_t pages = (uint32_t)((n + PAGE_SIZE - 1) / PAGE_SIZE);
			p->mem_high_due = 1;
			p->mem_high_pages = p->mem_high_pages + pages < p->mem_high_pages ? ~0u : p->mem_high_pages + pages;
			return;
		}
	}
}

/* cg_lock held: the nearest cgroup from cg up that a charge of n takes over
 * memory.max (file: or into the headroom files leave), and by how many pages */
static cgroup_t *cg_over_by(cgroup_t *cg, long n, int file, long *pages)
{
	for (cgroup_t *c = cg; c; c = c->parent) {
		if (c->mem_max < 0) continue;
		long room = !file ? 0 : c->mem_max / 16 < FILE_HEADROOM ? c->mem_max / 16 : FILE_HEADROOM;
		long over = c->mem_cur + n + room - c->mem_max;
		if (over > 0) { *pages = (over + PAGE_SIZE - 1) / PAGE_SIZE; return c; }
	}
	return NULL;
}

/* A charge of n would pass memory.max: the cgroup over it hears of it
 * (memory.events' max) and gives back clean cache, as Linux reclaims a memcg
 * before it fails a charge. Takes no lock that is busy, since the charge may
 * come under one. 1: some came back, try again. */
static int cg_room_from_cache(cgroup_t *cg, long n, int file)
{
	long pages = 0;
	uint64_t f = spin_lock_irq(&cg_lock);
	cgroup_t *over = cg_over_by(cg, n, file, &pages);
	if (over) {
		cg_mem_event_locked(over, CG_MEV_MAX);
		over->refs++;
	}
	spin_unlock_irq(&cg_lock, f);
	if (!over) return 1;   /* someone else's uncharge made the room */
	uint64_t got = 0;
#if IS_ENABLED(CONFIG_FS_EXT2)
	if (over->cache_cur > 0) got = ext2_shrink_cg(over, (uint64_t)pages, 1);
#endif
	cgroup_put(over);
	return got > 0;
}

void *cgroup_cache_charge(long n)
{
	process_t *p = task_current();
	cgroup_t *cg = p && p->cgroup ? (cgroup_t *)p->cgroup : NULL;
	if (!cg || !cg->parent) return NULL;   /* the root's pages are the machine's */
	uint64_t f = spin_lock_irq(&cg_lock);
	cg_mem_add(cg, n);
	cg_cache_add(cg, n);
	cg->refs++;
	cg_note_high(cg, n);
	spin_unlock_irq(&cg_lock, f);
	return cg;
}

void cgroup_cache_uncharge(void *cgp, long n)
{
	if (!cgp) return;
	uint64_t f = spin_lock_irq(&cg_lock);
	cg_mem_add(cgp, -n);
	cg_cache_add(cgp, -n);
	cg_put_locked(cgp);
	spin_unlock_irq(&cg_lock, f);
}

/* After a cache charge to cg: the cgroup whose memory.max it passed, or whose
 * memory.high it passed by more than a batch (MEMCG_CHARGE_BATCH, 64 pages,
 * where Linux stops waiting for the return to user mode), and the pages to
 * give back to it now. NULL: nothing to do here. Lockless, as the checks below. */
void *cgroup_cache_over(void *cgp, long *pages)
{
	process_t *p = task_current();
	int batch = p && p->mem_high_pages > 64;
	for (cgroup_t *c = cgp; c && c->parent; c = c->parent) {
		long cur = c->mem_cur, lim;
		if (c->mem_max >= 0 && cur > c->mem_max) {
			lim = c->mem_max;
			cgroup_mem_event(c, CG_MEV_MAX);
		} else if (batch && c->mem_high >= 0 && cur > c->mem_high) {
			lim = c->mem_high;
		} else {
			continue;
		}
		*pages = (cur - lim + PAGE_SIZE - 1) / PAGE_SIZE;
		return c;
	}
	return NULL;
}

/* Reclaim cg's subtree down to target bytes: clean cache first, then pages
 * out to swap when there is swap, a few passes, while the task has no signal
 * to act on. */
static void cg_reclaim_to(cgroup_t *cg, long target)
{
	for (int pass = 0; pass < 8 && !task_has_actionable_signal(); pass++) {
		long over = cg->mem_cur - target;
		if (over <= 0) break;
		long want = (over + PAGE_SIZE - 1) / PAGE_SIZE, got = 0;
#if IS_ENABLED(CONFIG_FS_EXT2)
		if (cg->cache_cur > 0) got = (long)ext2_shrink_cg(cg, (uint64_t)want, 0);
#endif
		if (got < want && swap_active()) got += swap_reclaim_cg(cg, want - got);
		if (got <= 0) break;
	}
}

/* A fault over cg's memory.max, without swap: its clean cache goes; with
 * only dirty cache left, a tenth of a second for the flusher to clean some.
 * 0: the cgroup holds no cache, nothing to wait for. */
int cgroup_cache_room(void *cgp)
{
	cgroup_t *cg = cgp;
	long over = cg->mem_max >= 0 ? cg->mem_cur + PAGE_SIZE - cg->mem_max : PAGE_SIZE;
	long want = (over > 0 ? over : PAGE_SIZE) / PAGE_SIZE + 32;
	if (cg->cache_cur <= 0) return 0;
	cgroup_mem_event(cg, CG_MEV_MAX);
	uint64_t got = 0;
#if IS_ENABLED(CONFIG_FS_EXT2)
	got = ext2_shrink_cg(cg, (uint64_t)want, 0);
#endif
	if (!got) task_sleep_until(kernel_ticks + (TIMER_HZ / 10 ? TIMER_HZ / 10 : 1));
	return 1;
}

/* The pause for pages charged over memory.high, as Linux's
 * mem_cgroup_handle_over_high scales it: with the excess as a fraction f of
 * memory.high, f squared seconds for each page, at most 2 seconds a time and
 * nothing under 10 ms. A task that keeps allocating past memory.high slows
 * down more the further it is past, and is never refused. q is f in 1/1024. */
#define HIGH_DELAY_MAX (2 * TIMER_HZ)
static uint64_t cg_high_delay(uint64_t q, uint64_t pages)
{
	if (q > 4096) q = 4096;          /* f 4: already past the cap below */
	if (pages > 65536) pages = 65536;
	uint64_t ticks = (uint64_t)TIMER_HZ * pages * q * q >> 20;
	return ticks > HIGH_DELAY_MAX ? HIGH_DELAY_MAX : ticks;
}

/* Before user mode, for a task that charged past memory.high: each cgroup from
 * its own up that is over gives back down to memory.high (memory.events'
 * high counts it), then the task waits as long as the worst excess left
 * says. No lock held; may sleep; a fatal signal ends the wait. */
void cgroup_handle_high(void)
{
	process_t *p = task_current();
	if (!p) return;
	uint64_t pages = p->mem_high_pages;
	p->mem_high_due = 0;
	uint64_t f = spin_lock_irq(&cg_lock);
	cgroup_t *cg = p->cgroup;
	if (cg) cg->refs++;
	spin_unlock_irq(&cg_lock, f);
	if (!cg) return;
	unsigned psi = psi_enter(PSI_MEM);
	uint64_t worst = 0;
	for (cgroup_t *c = cg; c && c->parent; c = c->parent) {
		long high = c->mem_high, max = c->mem_max;
		if (max >= 0 && c->mem_cur > max) cg_reclaim_to(c, max);
		if (high < 0 || c->mem_cur <= high) continue;
		cgroup_mem_event(c, CG_MEV_HIGH);
		cg_reclaim_to(c, high);
		long cur = c->mem_cur, base = high > PAGE_SIZE ? high : PAGE_SIZE;
		uint64_t q = cur > high ? (uint64_t)(cur - high) * 1024 / (uint64_t)base : 0;
		if (q > worst) worst = q;
	}
	/* a pause too short to take stays owed: the pages count on into the next
	 * one, as Linux's charge batch of 64 pages makes one pause of many */
	uint64_t ticks = cg_high_delay(worst, pages);
	if (!worst || ticks > TIMER_HZ / 100) p->mem_high_pages = 0;
	if (ticks > TIMER_HZ / 100) {
		uint64_t end = kernel_ticks + ticks;
		while (kernel_ticks < end && !fatal_signal_pending(p)) {
			uint64_t step = kernel_ticks + TIMER_HZ / 10;
			task_sleep_until(step < end ? step : end);
		}
	}
	psi_leave(psi);
	cgroup_put(cg);
}

/* File data on tmpfs and ramfs, memfd and SysV shm is paid for by whoever last
 * grew it, whole, for as long as it lasts and wherever it lives. So a session
 * cannot grow a host file for free, and a file it leaves behind stops holding its
 * cgroup once the host grows it. *owner starts NULL and have is what it holds. */
int cgroup_charge_file(void **owner, long have, long n)
{
	process_t *p = task_current();
	uint64_t f = spin_lock_irq(&cg_lock);
	cgroup_t *cg = p && p->cgroup ? (cgroup_t *)p->cgroup : &cgroup_root;
	cgroup_t *old = *owner;
	long want = old == cg ? n : have + n;
	for (int tries = 0; cg_over(cg, want) || cg_over_file(cg, want); tries++) {
		spin_unlock_irq(&cg_lock, f);
		if (tries >= CG_CACHE_TRIES || !cg_room_from_cache(cg, want, 1)) return -1;
		f = spin_lock_irq(&cg_lock);
		cg = p && p->cgroup ? (cgroup_t *)p->cgroup : &cgroup_root;
		old = *owner;
		want = old == cg ? n : have + n;
	}
	cg_mem_add(cg, want);
	cg_note_high(cg, want);
	if (old != cg) {
		cg->refs++;
		*owner = cg;
		if (old) {
			cg_mem_add(old, -have);
			cg_put_locked(old);
		}
	}
	spin_unlock_irq(&cg_lock, f);
	return 0;
}

void *cgroup_current(void)
{
	process_t *p = task_current();
	return p && p->cgroup ? p->cgroup : &cgroup_root;
}

/* As cgroup_charge_file for a charge with a known payer, from any context.
 * cgroup_file_release ends it. With force it may overshoot: the caller bounds it. */
int cgroup_charge_to(void *owner, long n, int force)
{
	cgroup_t *cg = owner;
	if (!cg) return 0;
	uint64_t f = spin_lock_irq(&cg_lock);
	if (!force && (cg_over(cg, n) || cg_over_file(cg, n))) {
		spin_unlock_irq(&cg_lock, f);
		return -1;
	}
	cg_mem_add(cg, n);
	cg->refs++;
	spin_unlock_irq(&cg_lock, f);
	return 0;
}

void cgroup_file_uncharge(void *owner, long n)
{
	if (!owner) return;
	uint64_t f = spin_lock_irq(&cg_lock);
	cg_mem_add(owner, -n);
	spin_unlock_irq(&cg_lock, f);
}

void cgroup_file_release(void *owner, long n)
{
	if (!owner) return;
	uint64_t f = spin_lock_irq(&cg_lock);
	cg_mem_add(owner, -n);
	cg_put_locked(owner);
	spin_unlock_irq(&cg_lock, f);
}

/* 1 if cgp is the same cgroup as ancestorp or a descendant of it. Lockless
 * parent walk — used by the OOM killer to scope its victim search to a subtree. */
int cgroup_is_in_subtree(void *cgp, void *ancestorp)
{
	cgroup_t *anc = ancestorp ? (cgroup_t *)ancestorp : &cgroup_root;
	for (cgroup_t *c = cgp ? (cgroup_t *)cgp : &cgroup_root; c; c = c->parent)
		if (c == anc) return 1;
	return 0;
}

void cgroup_uncharge_mem(vm_space_t *vm, long n)
{
	uint64_t f = spin_lock_irq(&cg_lock);
	if (vm->mem_cg) cg_space_add(vm->mem_cg, -n, 0);
	vm->mem_charged = vm->mem_charged > n ? vm->mem_charged - n : 0;
	vm->rss = vm->rss > n ? vm->rss - n : 0;
	spin_unlock_irq(&cg_lock, f);
}

void cgroup_uncharge_tables(vm_space_t *vm, long n)
{
	n *= PAGE_SIZE;
	uint64_t f = spin_lock_irq(&cg_lock);
	if (vm->mem_cg) cg_space_add(vm->mem_cg, -n, -n);
	vm->mem_charged -= n;
	vm->pt_charged -= n;
	vm->rss -= n;
	spin_unlock_irq(&cg_lock, f);
}

/* Resident size follows the mappings, the charge follows the pages. A page
 * shared at fork stays charged to the space that paid for it and is freed by
 * whichever unmaps it last; taking that free off the freer's resident size and
 * never off the payer's grew a forking shell's VmRSS by a page per copy-on-write
 * (Casper's update service: VmRSS 34 MB, VmSize 2.5 MB). So: */

/* a page (or swap slot) unmapped from vm while another space still has it */
void cgroup_unmap_mem(vm_space_t *vm, long n)
{
	uint64_t f = spin_lock_irq(&cg_lock);
	vm->rss = vm->rss > n ? vm->rss - n : 0;
	spin_unlock_irq(&cg_lock, f);
}

/* the last reference to a page vm had already unmapped (a pin, the swap cache) */
void cgroup_uncharge_unmapped(vm_space_t *vm, long n)
{
	uint64_t f = spin_lock_irq(&cg_lock);
	if (vm->mem_cg) cg_space_add(vm->mem_cg, -n, 0);
	vm->mem_charged = vm->mem_charged > n ? vm->mem_charged - n : 0;
	spin_unlock_irq(&cg_lock, f);
}

/* pages a fork child maps from its parent, paid by the parent */
void cgroup_note_mapped(vm_space_t *vm, long n)
{
	uint64_t f = spin_lock_irq(&cg_lock);
	vm->rss += n;
	if (vm->rss - vm->pt_charged > vm->rss_hiwater)
		vm->rss_hiwater = vm->rss - vm->pt_charged;
	spin_unlock_irq(&cg_lock, f);
}

/* Swap, as cgroup v2 counts it: memory.current is what is in RAM, and a page
 * that goes out moves its charge to memory.swap.current until it comes back or
 * its slot is freed. Without that, swapping freed no room under memory.max and
 * a cgroup at its limit was killed with swap free (LTP swapon01: SIGSEGV).
 * Only a page that was this space's alone moves (the caller checks): the charge
 * of a page shared after fork stays where it is, as cgroup_unmap_mem's does. */
void cgroup_swap_out(vm_space_t *vm, long n)
{
	uint64_t f = spin_lock_irq(&cg_lock);
	if (vm->mem_cg && vm->mem_charged - vm->pt_charged >= n) {
		vm->mem_charged -= n;
		cg_space_add(vm->mem_cg, -n, 0);
		vm->swap_charged += n;
		cg_swap_add(vm->mem_cg, n);
	}
	spin_unlock_irq(&cg_lock, f);
}

/* A page coming back is a charge like any other: over memory.max the fault
 * makes room first (Linux mem_cgroup_swapin_charge). Let in unasked, 32 MB read
 * back under an 8 MB limit left the cgroup 24 MB over it, and the next write
 * found more to reclaim than its tries could and was killed with swap free. */
int cgroup_swap_in_over(vm_space_t *vm, long n)
{
	uint64_t f = spin_lock_irq(&cg_lock);
	int over = vm->mem_cg && vm->swap_charged >= n && cg_over(vm->mem_cg, n);
	spin_unlock_irq(&cg_lock, f);
	return over;
}

/* Back in RAM. Two faults at once, or one that had to come in, may take the
 * cgroup over memory.max, as a page table does; the next fault there makes room. */
void cgroup_swap_in(vm_space_t *vm, long n)
{
	uint64_t f = spin_lock_irq(&cg_lock);
	if (vm->mem_cg && vm->swap_charged >= n) {
		vm->swap_charged -= n;
		cg_swap_add(vm->mem_cg, -n);
		vm->mem_charged += n;
		cg_space_add(vm->mem_cg, n, 0);
	}
	spin_unlock_irq(&cg_lock, f);
}

int cgroup_uncharge_swap(vm_space_t *vm, long n)
{
	int took = 0;
	uint64_t f = spin_lock_irq(&cg_lock);
	if (vm->mem_cg && vm->swap_charged >= n) {
		vm->swap_charged -= n;
		cg_swap_add(vm->mem_cg, -n);
		took = 1;
	}
	spin_unlock_irq(&cg_lock, f);
	return took;
}

/* The nearest cgroup, from vm's own up, that a charge of n would take over its
 * memory.max: the one whose subtree must make room, and by how many pages. */
void *cgroup_mem_over(vm_space_t *vm, void *cgp, long n, long *pages)
{
	long by = 0;
	uint64_t f = spin_lock_irq(&cg_lock);
	cgroup_t *over = cg_over_by(vm->mem_cg ? vm->mem_cg : cgp ? (cgroup_t *)cgp : &cgroup_root, n, 0, &by);
	spin_unlock_irq(&cg_lock, f);
	if (pages) *pages = by;
	return over;
}

int cgroup_vm_within(vm_space_t *vm, void *cgp)
{
	int in = 0;
	uint64_t f = spin_lock_irq(&cg_lock);
	for (cgroup_t *c = vm->mem_cg; c && !in; c = c->parent) in = c == cgp;
	spin_unlock_irq(&cg_lock, f);
	return in;
}

static int cg_within(const void *task_cg, const void *cg);

/* The checks below walk from a space's cgroup up without cg_lock: the space
 * holds its cgroup and every cgroup holds its parent, so the walk stays on live
 * structs, and a number read a moment stale moves the decision by a page. */

/* memory.swap.max: may n more bytes of vm's pages go out to swap? Linux keeps
 * a page in memory when its cgroup, or one above it, is at memory.swap.max. */
int cgroup_swap_room(vm_space_t *vm, long n)
{
	for (cgroup_t *c = vm->mem_cg; c; c = c->parent)
		if (c->swap_max >= 0 && c->swap_cur + n > c->swap_max) return 0;
	return 1;
}

/* memory.min and memory.low, for reclaim that is not a cgroup's own: vm's
 * pages are protected when its cgroup and each ancestor below the root use no
 * more than they ask to keep (min; with low set, the larger of min and low).
 * Linux shares a parent's protection out among its children (effective
 * protection); this is the conservative form of it, which protects only where
 * every level grants it. Reclaim passes over low-protected spaces first and
 * takes from them only when nothing else is left; min-protected ones it never
 * takes from. */
int cgroup_vm_protected(vm_space_t *vm, int low)
{
	cgroup_t *c = vm->mem_cg;
	if (!c || !c->parent) return 0;
	for (; c && c->parent; c = c->parent) {
		long min = c->mem_min, lw = c->mem_low;   /* -1: "max", all of it */
		if (min < 0 || (low && lw < 0)) continue;
		long keep = low && lw > min ? lw : min;
		if (keep <= 0 || c->mem_cur > keep) return 0;
	}
	return 1;
}

/* memory.oom.group: when a charge over over_cg's memory.max ends in an OOM kill
 * of a task in task_cg, the highest cgroup from task_cg up to over_cg with
 * memory.oom.group set is killed whole, as Linux mem_cgroup_get_oom_group:
 * every task in it but those with oom_score_adj -1000. 1 if there was one. */
int cgroup_oom_group_kill(void *task_cgp, void *over_cgp)
{
	cgroup_t *grp = NULL;
	uint64_t f = spin_lock_irq(&cg_lock);
	for (cgroup_t *c = task_cgp ? (cgroup_t *)task_cgp : &cgroup_root; c; c = c->parent) {
		if (c->oom_group) grp = c;
		if (c == over_cgp) break;
	}
	if (grp) grp->refs++;
	spin_unlock_irq(&cg_lock, f);
	if (!grp) return 0;
	cgroup_mem_event(grp, CG_MEV_OOM_GROUP_KILL);
	task_kill_cgroup(grp, cg_within, 1);
	cgroup_put(grp);
	return 1;
}

void cgroup_vm_low_event(vm_space_t *vm)
{
	if (vm->mem_cg) cgroup_mem_event(vm->mem_cg, CG_MEV_LOW);
}

/* The space is gone, its pages uncharged as they went: what is left is its tables. */
void cgroup_vm_release(vm_space_t *vm)
{
	if (vm->swap_charged) cgroup_uncharge_swap(vm, vm->swap_charged);   /* a slot a fork relative still holds */
	uint64_t f = spin_lock_irq(&cg_lock);
	if (vm->mem_cg) cg_space_add(vm->mem_cg, 0, -vm->pt_charged);
	spin_unlock_irq(&cg_lock, f);
	cgroup_uncharge_mem(vm, vm->pt_charged);
	if (vm->mem_cg) cgroup_put(vm->mem_cg);
	vm->mem_cg = NULL;
}

/* cpu.weight of a process's own cgroup (1..10000; default 100 = baseline) */
int cgroup_cpu_weight(void *cgp)
{
	cgroup_t *cg = cgp ? (cgroup_t *)cgp : &cgroup_root;
	return cg->cpu_weight ? cg->cpu_weight : 100;
}

int cgroup_freezing(const void *cgp)
{
	return cgp && __atomic_load_n(&((const cgroup_t *)cgp)->freezing, __ATOMIC_ACQUIRE);
}

/* ── cgroup namespace ──────────────────────────────────────── */

struct cgroup_namespace {
	int           refcount;
	unsigned long inum;
	cgroup_t     *root;     /* the cgroup that appears as "/" in this ns */
};

struct cgroup_namespace init_cgroup_ns = { .refcount = 1, .inum = 0xEFFFFFFBUL /* PROC_CGROUP_INIT_INO */, .root = &cgroup_root };
static spinlock_t cgns_lock = SPINLOCK_INIT;

struct cgroup_namespace *current_cgroup_ns(void)
{
	process_t *p = task_current();
	return (p && p->cgroup_ns) ? p->cgroup_ns : &init_cgroup_ns;
}

struct cgroup_namespace *cgroup_ns_get(struct cgroup_namespace *ns)
{
	if (!ns) ns = &init_cgroup_ns;
	if (ns != &init_cgroup_ns) {
		uint64_t f = spin_lock_irq(&cgns_lock);
		ns->refcount++;
		spin_unlock_irq(&cgns_lock, f);
	}
	return ns;
}

void cgroup_ns_put(struct cgroup_namespace *ns)
{
	if (!ns || ns == &init_cgroup_ns) return;
	uint64_t f = spin_lock_irq(&cgns_lock);
	int last = (--ns->refcount == 0);
	spin_unlock_irq(&cgns_lock, f);
	if (last) kfree(ns);
}

struct cgroup_namespace *cgroup_ns_create(void)
{
	process_t *p = task_current();
	struct cgroup_namespace *ns = kmalloc(sizeof(*ns));
	if (!ns) return NULL;
	ns->refcount = 1;
	ns->inum     = ns_inum_alloc();
	ns->root     = p && p->cgroup ? (cgroup_t *)p->cgroup : &cgroup_root;
	return ns;
}

unsigned long cgroup_ns_inum(struct cgroup_namespace *ns)
{
	return (ns ? ns : &init_cgroup_ns)->inum;
}

/* /proc/<pid>/cgroup path of p's cgroup, relative to the caller's cgroup ns
 * root. Format component is just the path; caller adds the "0::" prefix. */
/* The path of c below top ("/a/b", "" for top itself) at any depth: its
 * length is returned, and it is written to buf, NUL ended, only when it fits
 * in sz bytes. Built from the end, so no chain of a fixed depth is kept. */
static int cg_path_below(const cgroup_t *c, const cgroup_t *top, char *buf, int sz)
{
	int len = 0;
	for (const cgroup_t *x = c; x && x != top; x = x->parent) len += 1 + (int)strlen(x->name);
	if (len >= sz) return len;
	buf[len] = '\0';
	int pos = len;
	for (const cgroup_t *x = c; x && x != top; x = x->parent) {
		int l = (int)strlen(x->name);
		pos -= l;
		memcpy(buf + pos, x->name, (size_t)l);
		buf[--pos] = '/';
	}
	return len;
}

/* the length; written only when it fits (see cg_path_below) */
int cgroup_proc_path(process_t *p, char *buf, int sz)
{
	cgroup_t *cg     = p && p->cgroup ? (cgroup_t *)p->cgroup : &cgroup_root;
	cgroup_t *nsroot = current_cgroup_ns()->root;
	int len = cg_path_below(cg, nsroot, buf, sz);
	if (len) return len;
	if (sz > 1) { buf[0] = '/'; buf[1] = '\0'; }   /* at the ns root */
	return 1;
}

/* ── cgroup.events ───────────────────────────────────────────────
 * systemd learns that a unit's cgroup emptied from cgroup.events' populated
 * line, by inotify (IN_MODIFY): cgroup v2 has nothing else. Without the file a
 * scope whose processes were gone stayed "abandoned", and every ssh login left
 * a logind session closing for good. A count crossing zero is noted under
 * cg_lock (the cgroup held), announced after it. */
static cgroup_t *cg_ev_list;   /* under cg_lock */

/* the files whose change goes out: cgroup.events, memory.events */
enum { CG_EVF_EVENTS = 1, CG_EVF_MEMORY = 2 };

/* cg_lock held: c's file changed, to be announced by the thread below */
static void cg_ev_queue(cgroup_t *c, uint8_t file)
{
	c->ev_files |= file;
	__atomic_add_fetch(&c->ev_seq[file == CG_EVF_MEMORY], 1, __ATOMIC_RELEASE);
	if (c->ev_pending) return;
	c->ev_pending = 1;
	c->refs++;
	c->ev_next = cg_ev_list;
	cg_ev_list = c;
}

/* cgroup.events' frozen: asked to freeze, and every task of the subtree has
 * stopped. An empty one is there at once. */
static int cg_all_stopped(const cgroup_t *c)
{
	return c->freezing && c->nr_stopped == c->nr_procs;
}

/* cg_lock held, and often sched_lock too (fork, exit, migrate): only noted here */
static void cg_flip_note(cgroup_t *start)
{
	for (cgroup_t *c = start; c && c->parent; c = c->parent) {   /* the root has no cgroup.events */
		uint8_t pop = c->nr_procs > 0, frz = (uint8_t)cg_all_stopped(c);
		if (pop == c->populated && frz == c->frozen) continue;
		c->populated = pop;
		c->frozen = frz;
		cg_ev_queue(c, CG_EVF_EVENTS);
	}
}

/* ── freezer ───────────────────────────────────────────────────
 * A freezing cgroup's task stops on its way to user mode (freeze_wait in
 * kernel/signal.c), never inside the kernel, where it may hold a lock others
 * wait for: one asleep in a call leaves it as for a signal and enters it again
 * after the thaw. A task stopped by a signal or its tracer, or waiting for its
 * vfork child, stands still already and counts as stopped too. */

/* sched_lock held: it keeps p in its cgroup */
static void cg_stopped_set(process_t *p, int stopped)
{
	cgroup_t *cg = p->cgroup;
	if (!cg || p->cg_stopped == stopped) return;
	spin_lock(&cg_lock);
	p->cg_stopped = (uint8_t)stopped;
	for (cgroup_t *c = cg; c; c = c->parent) c->nr_stopped += stopped ? 1 : -1;
	cg_flip_note(cg);
	spin_unlock(&cg_lock);
}

void cgroup_stop_begin(process_t *p)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	cg_stopped_set(p, 1);
	spin_unlock_irq(&sched_lock, f);
}

/* p goes on. runs = 0: only as far as freeze_wait, so in a freezing cgroup it
 * stays counted, and cgroup.events does not say 0 and 1 again in between. */
void cgroup_stop_end(process_t *p, int runs)
{
	uint64_t f = spin_lock_irq(&sched_lock);
	if (runs || !cgroup_freezing(p->cgroup)) cg_stopped_set(p, 0);
	spin_unlock_irq(&sched_lock, f);
}

static void cg_set_freeze(cgroup_t *top, uint8_t on)
{
	uint64_t f = spin_lock_irq(&cg_lock);
	top->freeze = on;
	for (cgroup_t *c = top;;) {
		uint8_t v = c->freeze || (c->parent && c->parent->freezing);
		__atomic_store_n(&c->freezing, v, __ATOMIC_RELEASE);
		cg_flip_note(c);
		if (c->children) { c = c->children; continue; }
		while (c != top && !c->sibling) c = c->parent;
		if (c == top) break;
		c = c->sibling;
	}
	spin_unlock_irq(&cg_lock, f);
	task_kick_cgroup(top);
}

/* memory.events, as Linux's memcg_memory_event: the count goes up in the
 * cgroup and in each ancestor below the root (the file shows the subtree's
 * events), and each one's watchers hear IN_MODIFY, as systemd waits for an
 * oom_kill there. cg_lock held. */
static void cg_mem_event_locked(cgroup_t *cg, int ev)
{
	for (cgroup_t *c = cg; c && c->parent; c = c->parent) {
		c->mem_ev[ev]++;
		cg_ev_queue(c, CG_EVF_MEMORY);
	}
}

void cgroup_mem_event(void *cg, int ev)
{
	if (!cg || ev < 0 || ev >= CG_MEV_N) return;
	uint64_t f = spin_lock_irq(&cg_lock);
	cg_mem_event_locked(cg, ev);
	spin_unlock_irq(&cg_lock, f);
}

/* IN_MODIFY of the file name in the cgroup at path[0..l) + rel, to the
 * directory's watchers and the file's */
static void cg_ev_announce(char *path, int l, const char *rel, int pos, const char *name)
{
	memcpy(path + l, rel, (size_t)pos + 1);
	vfs_inotify_hook(path, 0x2 /* IN_MODIFY */, name);
	path[l + pos] = '/';
	memcpy(path + l + pos + 1, name, strlen(name) + 1);
	vfs_inotify_hook(path, 0x2, NULL);
}

/* Announces the noted changes with no lock held, a tenth of a second at most
 * after them: inotify takes its own locks and allocates. */
static struct poll_src cg_ev_src = WAIT_QUEUE_INIT;   /* who polls cgroup.events or memory.events, of any cgroup */
static void cg_events_thread(void)
{
	enum { PATH_SZ = 4096 };   /* PATH_MAX: what a watch can name */
	char *mnts = kmalloc(4096), *path = kmalloc(PATH_SZ), *rel = kmalloc(PATH_SZ);
	for (;;) {
		task_sleep_until(kernel_ticks + (TIMER_HZ / 10 ? TIMER_HZ / 10 : 1));
		if (!mnts || !path || !rel || !cg_ev_list) continue;
		poll_src_wake(&cg_ev_src, POLLPRI | POLLERR);   /* the counts went up when the changes were noted */
		int nm = vfs_mount_paths_of("cgroup2", mnts, 4096);
		for (;;) {
			int pos, removed;
			uint64_t f = spin_lock_irq(&cg_lock);
			cgroup_t *c = cg_ev_list;
			if (!c) { spin_unlock_irq(&cg_lock, f); break; }
			cg_ev_list = c->ev_next;
			c->ev_pending = 0;
			uint8_t files = c->ev_files;
			c->ev_files = 0;
			pos = cg_path_below(c, &cgroup_root, rel, PATH_SZ);
			removed = c->removed || pos >= PATH_SZ;   /* longer than any path a watch has */
			cg_put_locked(c);
			spin_unlock_irq(&cg_lock, f);
			if (removed || !vfs_inotify_hook) continue;
			/* through every place cgroup2 is mounted: watches are kept by path */
			for (int i = 0, o = 0; i < nm; i++, o += (int)strlen(mnts + o) + 1) {
				int l = (int)strlen(mnts + o);
				if (l + pos + 16 > PATH_SZ) continue;
				memcpy(path, mnts + o, (size_t)l);
				if (l == 1) l = 0;   /* mounted at "/" */
				if (files & CG_EVF_EVENTS) cg_ev_announce(path, l, rel, pos, "cgroup.events");
				if (files & CG_EVF_MEMORY) cg_ev_announce(path, l, rel, pos, "memory.events");
			}
		}
	}
}

/* ── charge / uncharge (subtree counts, limit check) ─────────── */

/* Reserve one pid in cg's subtree; fails if any ancestor is at its limit. */
static int cg_charge(cgroup_t *cg)
{
	uint64_t f = spin_lock_irq(&cg_lock);
	for (cgroup_t *c = cg; c; c = c->parent)
		if (c->pids_max >= 0 && c->nr_procs + 1 > c->pids_max) {
			spin_unlock_irq(&cg_lock, f);
			return -1;
		}
	for (cgroup_t *c = cg; c; c = c->parent) c->nr_procs++;
	cg->refs++;
	cg_flip_note(cg);
	spin_unlock_irq(&cg_lock, f);
	return 0;
}

static void cg_uncharge(cgroup_t *cg)
{
	uint64_t f = spin_lock_irq(&cg_lock);
	for (cgroup_t *c = cg; c; c = c->parent)
		if (c->nr_procs > 0) c->nr_procs--;
	cg_flip_note(cg);
	cg_put_locked(cg);
	spin_unlock_irq(&cg_lock, f);
}

/* ── process lifecycle hooks (called from kernel/proc.c) ─────── */

void *cgroup_root_get(void) { return &cgroup_root; }

int cgroup_can_fork(void *cgp)
{
	return cg_charge(cgp ? (cgroup_t *)cgp : &cgroup_root);
}

void cgroup_fork_attach(struct process *child, void *cgp)
{
	child->cgroup = cgp ? cgp : &cgroup_root;
	/* the pid was already charged in cgroup_can_fork() */
}

void cgroup_cancel_fork(void *cgp)
{
	cg_uncharge(cgp ? (cgroup_t *)cgp : &cgroup_root);
}

void cgroup_exit(struct process *p)
{
	if (!p->cgroup) return;
	cg_stopped_set(p, 0);
	cg_uncharge((cgroup_t *)p->cgroup);
	p->cgroup = NULL;
}

static void cg_add_procs(cgroup_t *cg, long n)
{
	for (cgroup_t *c = cg; c; c = c->parent) c->nr_procs += n;
}

/* Move n tasks, stopped of them standing still, and the charges of their address
 * space. Their count leaves first, so an ancestor of both cgroups is not counted
 * twice against its limit. */
int cgroup_migrate(void *fromp, void *top, long n, long stopped, vm_space_t *vm)
{
	cgroup_t *from = fromp, *to = top;
	uint64_t f = spin_lock_irq(&cg_lock);
	cg_add_procs(from, -n);
	for (cgroup_t *c = to; c; c = c->parent)
		if (c->pids_max >= 0 && c->nr_procs + n > c->pids_max) {
			cg_add_procs(from, n);
			spin_unlock_irq(&cg_lock, f);
			return -1;
		}
	cg_add_procs(to, n);
	for (cgroup_t *c = from; c; c = c->parent) c->nr_stopped -= stopped;
	for (cgroup_t *c = to; c; c = c->parent) c->nr_stopped += stopped;
	to->refs += (uint32_t)n;
	for (long i = 0; i < n; i++) cg_put_locked(from);
	if (vm) {
		if (vm->mem_charged) {
			cg_space_add(vm->mem_cg, -vm->mem_charged, -vm->pt_charged);
			cg_space_add(to, vm->mem_charged, vm->pt_charged);
		}
		if (vm->swap_charged) {
			if (vm->mem_cg) cg_swap_add(vm->mem_cg, -vm->swap_charged);
			cg_swap_add(to, vm->swap_charged);
		}
		to->refs++;
		if (vm->mem_cg) cg_put_locked(vm->mem_cg);
		vm->mem_cg = to;
	}
	cg_flip_note(from);
	cg_flip_note(to);
	spin_unlock_irq(&cg_lock, f);
	return 0;
}

/* ── cgroupfs ────────────────────────────────────────────────── */

enum { CG_PROCS = 0, CG_PIDS_MAX, CG_PIDS_CURRENT, CG_CONTROLLERS, CG_MEM_MAX, CG_MEM_CUR,
       CG_FREEZE, CG_CPU_WEIGHT, CG_SUBTREE, CG_KILL, CG_MEM_STAT, CG_SWAP_CUR,
       CG_MEM_MIN, CG_MEM_LOW, CG_MEM_HIGH, CG_SWAP_MAX, CG_ZSWAP_MAX, CG_ZSWAP_WB, CG_OOM_GROUP,
       CG_CPU_PRESSURE, CG_MEM_PRESSURE, CG_IO_PRESSURE, CG_EVENTS, CG_MEM_EVENTS, CG_NFILES };
static const char *cg_files[] = { "cgroup.procs", "pids.max", "pids.current", "cgroup.controllers",
                                  "memory.max", "memory.current", "cgroup.freeze", "cpu.weight",
                                  "cgroup.subtree_control", "cgroup.kill", "memory.stat",
                                  "memory.swap.current",
                                  "memory.min", "memory.low", "memory.high", "memory.swap.max",
                                  "memory.zswap.max", "memory.zswap.writeback", "memory.oom.group",
                                  "cpu.pressure", "memory.pressure", "io.pressure", "cgroup.events",
                                  "memory.events" };
_Static_assert(sizeof cg_files / sizeof *cg_files == CG_NFILES, "a name per cgroupfs file");

/* cgroup.kill, cgroup.freeze and the memory limits and protections are not in
 * the root, as Linux's (CFTYPE_NOT_ON_ROOT): the root's memory is the machine's,
 * and nobody would be left to thaw it. The pressure files are, as Linux's. */
static int cg_file_shown(const cgroup_t *cg, int file)
{
	return cg->parent || (file != CG_KILL && file != CG_FREEZE && file != CG_EVENTS && file != CG_MEM_EVENTS &&
	                      (file < CG_MEM_MIN || file > CG_OOM_GROUP));
}

/* task_cg is cg or below it (cgroup.kill's walk, under sched_lock: the
 * parents of a cgroup a task holds stay) */
static int cg_within(const void *task_cg, const void *cg)
{
	for (const cgroup_t *c = task_cg; c; c = c->parent) if (c == cg) return 1;
	return 0;
}

int cgroup_within(const void *task_cg, const void *cg) { return cg_within(task_cg, cg); }

/* The controllers, as cgroup v2 names them. A cgroup offers its children those
 * its cgroup.subtree_control enables, and has itself those its parent enables
 * (cgroup.controllers; the root has all). Ranix keeps every controller file in
 * every cgroup, enforced as before: what it lacked was the enabling itself,
 * which cgroup v2 tools write first (LTP's tst_cgroup: thousands of TBROKs). */
enum { CG_C_CPU = 1, CG_C_MEMORY = 2, CG_C_PIDS = 4, CG_C_ALL = 7 };
static const char *const cg_ctrl_names[] = { "cpu", "memory", "pids" };

static int cg_controllers(const cgroup_t *cg) { return cg->parent ? cg->parent->subtree : CG_C_ALL; }

static int cg_put_ctrls(char *b, int mask)
{
	int n = 0;
	for (int i = 0; i < 3; i++) {
		if (!(mask & (1 << i))) continue;
		if (n) b[n++] = ' ';
		for (const char *s = cg_ctrl_names[i]; *s; s++) b[n++] = *s;
	}
	b[n++] = '\n';
	return n;
}

/* /proc/cgroups, as Linux lays it out: each controller, its v1 hierarchy (0:
 * Ranix has only the unified one), the cgroups there are, and enabled. Void's
 * runit boot reads it to set up cgroups and stopped with it missing. */
static int cg_putlong(char *b, long v);
static int cg_count(const cgroup_t *cg)
{
	int n = 1;
	for (const cgroup_t *c = cg->children; c; c = c->sibling) n += cg_count(c);
	return n;
}

int cgroup_proc_cgroups(char *buf, size_t sz)
{
	uint64_t f = spin_lock_irq(&cg_lock);
	int total = cg_count(&cgroup_root);
	spin_unlock_irq(&cg_lock, f);
	size_t n = 0;
	const char *head = "#subsys_name\thierarchy\tnum_cgroups\tenabled\n";
	for (const char *s = head; *s && n + 1 < sz; s++) buf[n++] = *s;
	for (int i = 0; i < 3; i++) {
		char line[64];
		int k = 0;
		for (const char *s = cg_ctrl_names[i]; *s; s++) line[k++] = *s;
		line[k++] = '\t'; line[k++] = '0'; line[k++] = '\t';
		k += cg_putlong(line + k, total);
		line[k++] = '\t'; line[k++] = '1'; line[k++] = '\n';
		for (int j = 0; j < k && n + 1 < sz; j++) buf[n++] = line[j];
	}
	return (int)n;
}

/* a task of its own, not of a child (cg_lock not needed: a racing move only
 * makes the answer as stale as the caller's view) */
static int cg_has_own_tasks(const cgroup_t *cg)
{
	int i = 0;
	for (process_t *p = NULL; (p = task_each(p, &i)); ) {
		if ((cgroup_t *)p->cgroup == cg) { proc_put(p); return 1; }
	}
	return 0;
}

/* "+memory -pids ...", as Linux cgroup_subtree_control_write: a controller the
 * cgroup does not have is ENOENT; disabling one a child still enables is
 * EBUSY; enabling in a cgroup, not the root, that holds tasks of its own is
 * EBUSY (no internal process: tasks live in leaves). */
static ssize_t cg_subtree_write(cgroup_t *cg, const char *kb, size_t len)
{
	int en = 0, dis = 0;
	for (size_t i = 0; kb[i];) {
		while (kb[i] == ' ' || kb[i] == '\n' || kb[i] == '\t') i++;
		if (!kb[i]) break;
		char sign = kb[i++];
		size_t s = i;
		while (kb[i] && kb[i] != ' ' && kb[i] != '\n' && kb[i] != '\t') i++;
		int bit = 0;
		for (int c = 0; c < 3; c++)
			if (strlen(cg_ctrl_names[c]) == i - s && !strncmp(kb + s, cg_ctrl_names[c], i - s)) bit = 1 << c;
		if ((sign != '+' && sign != '-') || !bit) return -EINVAL;
		if (sign == '+') { en |= bit; dis &= ~bit; } else { dis |= bit; en &= ~bit; }
	}
	uint64_t f = spin_lock_irq(&cg_lock);
	ssize_t r = (ssize_t)len;
	if ((en | dis) & ~cg_controllers(cg)) r = -ENOENT;
	for (cgroup_t *c = cg->children; r > 0 && c; c = c->sibling)
		if (!c->removed && (c->subtree & dis)) r = -EBUSY;
	spin_unlock_irq(&cg_lock, f);
	if (r > 0 && (en & ~cg->subtree) && cg->parent && cg_has_own_tasks(cg)) r = -EBUSY;
	if (r > 0) {
		f = spin_lock_irq(&cg_lock);
		cg->subtree = (uint8_t)((cg->subtree | en) & ~dis);
		spin_unlock_irq(&cg_lock, f);
	}
	return r;
}

typedef struct { cgroup_t *cg; uint32_t gen; int file; } cg_priv_t;   /* file=-1 → directory */
#define CG_OWN_DIR 31   /* own_* index of the directory itself */
_Static_assert(CG_NFILES <= CG_OWN_DIR, "own_* has a slot per cgroupfs file and one for the directory");

/* the ownership chown/chmod gave a file (or the directory), else root's */
static void cg_own_apply(const cgroup_t *cg, int idx, vfs_inode_t *in)
{
	if (!(cg->own_set & (1u << idx))) return;
	in->uid = cg->own_uid[idx];
	in->gid = cg->own_gid[idx];
	in->mode = (in->mode & 0xF000) | cg->own_mode[idx];
}

/* chown, chmod (the VFS checked who may): applied, and kept with the cgroup */
static int cg_setattr(vfs_inode_t *in, const vfs_iattr_t *a)
{
	cg_priv_t *pr = in->priv;
	int r = vfs_iattr_apply(in, a);
	if (r || !(a->valid & (ATTR_MODE | ATTR_UID | ATTR_GID))) return r;
	if (pr->gen != pr->cg->gen) return -ENOENT;
	int idx = pr->file < 0 ? CG_OWN_DIR : pr->file;
	uint64_t f = spin_lock_irq(&cg_lock);
	pr->cg->own_uid[idx]  = in->uid;
	pr->cg->own_gid[idx]  = in->gid;
	pr->cg->own_mode[idx] = (uint16_t)(in->mode & 07777);
	pr->cg->own_set |= 1u << idx;
	spin_unlock_irq(&cg_lock, f);
	return 0;
}

/* What an open cgroupfs file keeps (f->priv): the text read so far
 * (textsnap), and for cgroup.procs who opened it: a migration is checked with
 * the opener's credentials, not the writer's (Linux 1756d7994ad8,
 * CVE-2021-4197: an fd an unprivileged task opened and a privileged one wrote
 * moved tasks past delegation). opener: 1 | opener is root (2) | euid << 2.
 * seen: the change count (ev_seq) of the text last read, plus 1. */
typedef struct { uintptr_t opener; textsnap_t text; uint64_t seen; } cg_open_t;

static int cg_file_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	(void)flags;
	cg_priv_t *pr = in->priv;
	cg_open_t *o = kmalloc(sizeof *o);
	if (!o) return -ENOMEM;
	memset(o, 0, sizeof *o);
	textsnap_init(&o->text);
	f->priv = o;
	if (pr && pr->file == 0 /* CG_PROCS */) {
		process_t *me = task_current();
		int root = capable_task(me, CAP_DAC_OVERRIDE);   /* the capability, not uid 0 */
		o->opener = 1u | (root ? 2u : 0u) | ((uintptr_t)me->euid << 2);
	}
	return 0;
}

static int cg_file_close(vfs_file_t *f)
{
	cg_open_t *o = f->priv;
	if (o) { textsnap_drop(&o->text); kfree(o); }
	f->priv = NULL;
	return 0;
}

/* Linux cgroup_procs_write_permission: moving a task from its cgroup to dst
 * takes write access to cgroup.procs of their common ancestor, for the opener */
static int cg_migrate_permitted(const vfs_file_t *f, const cgroup_t *src, const cgroup_t *dst)
{
	uintptr_t o = f->priv ? ((const cg_open_t *)f->priv)->opener : 0;
	if (!(o & 1) || (o & 2)) return 1;
	uid_t euid = (uid_t)(o >> 2);
	const cgroup_t *com = dst;
	for (; com; com = com->parent) {
		const cgroup_t *c = src;
		while (c && c != com) c = c->parent;
		if (c) break;
	}
	if (!com || !(com->own_set & 1u)) return 0;   /* root's, 0644 */
	if (com->own_uid[0] == euid) return (com->own_mode[0] & 0200) != 0;
	return (com->own_mode[0] & 0002) != 0;
}

static vfs_inode_t *cg_dir_inode(cgroup_t *cg);

/* append a decimal long to buf at *pos */
static int cg_putlong(char *b, long v)
{
	int i = 0;
	if (v < 0) { b[i++] = '-'; v = -v; }
	char rev[24]; int r = 0;
	if (v == 0) rev[r++] = '0';
	while (v) { rev[r++] = '0' + (int)(v % 10); v /= 10; }
	while (r) b[i++] = rev[--r];
	return i;
}

/* What memory.current holds, split as memory.stat says it (Linux cgroup v2):
 * the spaces charged to the subtree paid for their pages (anon) and page
 * tables (pagetables, the kernel's part); the rest is file data, which Ranix
 * charges only for in-memory files (tmpfs, ramfs, memfd, SysV shm: Linux's
 * shmem, inside file). */
static void cg_mem_split(cgroup_t *cg, long *anon, long *pt, long *file)
{
	uint64_t f = spin_lock_irq(&cg_lock);
	*pt = cg->pt_cur;
	*anon = cg->vm_cur > *pt ? cg->vm_cur - *pt : 0;
	*file = cg->mem_cur - *anon - *pt;
	if (*file < 0) *file = 0;
	spin_unlock_irq(&cg_lock, f);
}

static int cg_stat_line(char *b, const char *key, long v)
{
	int n = 0;
	while (*key) b[n++] = *key++;
	b[n++] = ' ';
	n += cg_putlong(b + n, v);
	b[n++] = '\n';
	return n;
}

/* memory.stat in Linux's keys and order (the ones Ranix can say; the rest 0) */
static int cg_mem_stat(cgroup_t *cg, char *b)
{
	long anon, pt, file;
	cg_mem_split(cg, &anon, &pt, &file);
	long cache = cg->cache_cur < file ? cg->cache_cur : file, shmem = file - cache;
	static const char *const zero[] = { "sec_pagetables", "percpu", "sock", "vmalloc" };
	int n = 0;
	n += cg_stat_line(b + n, "anon", anon);
	n += cg_stat_line(b + n, "file", file);
	n += cg_stat_line(b + n, "kernel", pt);
	n += cg_stat_line(b + n, "kernel_stack", 0);
	n += cg_stat_line(b + n, "pagetables", pt);
	for (unsigned i = 0; i < sizeof zero / sizeof *zero; i++) n += cg_stat_line(b + n, zero[i], 0);
	n += cg_stat_line(b + n, "shmem", shmem);
	n += cg_stat_line(b + n, "file_mapped", 0);
	n += cg_stat_line(b + n, "file_dirty", 0);
	n += cg_stat_line(b + n, "file_writeback", 0);
	n += cg_stat_line(b + n, "anon_thp", 0);
	n += cg_stat_line(b + n, "inactive_anon", 0);
	n += cg_stat_line(b + n, "active_anon", anon + shmem);   /* shmem lives on the anon lists, as Linux's */
	n += cg_stat_line(b + n, "inactive_file", 0);
	n += cg_stat_line(b + n, "active_file", cache);
	n += cg_stat_line(b + n, "unevictable", 0);
	n += cg_stat_line(b + n, "slab_reclaimable", 0);
	n += cg_stat_line(b + n, "slab_unreclaimable", 0);
	n += cg_stat_line(b + n, "slab", 0);
	return n;
}

/* cpu.pressure, memory.pressure, io.pressure in /proc/pressure's format. Ranix
 * counts stalls for the whole machine only (kernel/psi.c), so the root shows
 * those numbers, as Linux's root shows the machine's, and a cgroup below it
 * shows zeros: no stall is attributed to it. */
static int cg_pressure_fill(cgroup_t *cg, int res, char *tmp, size_t sz)
{
	if (!cg->parent) return psi_show(res, tmp, sz);
	static const char zero[] = "some avg10=0.00 avg60=0.00 avg300=0.00 total=0\n"
	                           "full avg10=0.00 avg60=0.00 avg300=0.00 total=0\n";
	memcpy(tmp, zero, sizeof zero - 1);
	return (int)sizeof zero - 1;
}

/* memory.events in Linux's format: a name and a count a line */
static int cg_mem_events_fill(cgroup_t *cg, char *tmp)
{
	static const char *const name[CG_MEV_N] = { "low", "high", "max", "oom", "oom_kill", "oom_group_kill" };
	int n = 0;
	for (int i = 0; i < CG_MEV_N; i++) n += cg_stat_line(tmp + n, name[i], (long)cg->mem_ev[i]);
	return n;
}

/* "max" for -1, else the number */
static int cg_put_max(char *b, long v)
{
	int n = 0;
	if (v < 0) { b[n++] = 'm'; b[n++] = 'a'; b[n++] = 'x'; }
	else n = cg_putlong(b, v);
	b[n++] = '\n';
	return n;
}

/* Render one cgroupfs file whole into tmp (sz bytes, a page at least: every
 * file but cgroup.procs fits one); sz when it did not fit, and textsnap gives
 * it twice the room. */
static int cg_file_fill(void *arg, char *tmp, size_t sz)
{
	cg_priv_t *pr = arg;
	int n = 0, at = 0;
	if (pr->file == CG_MEM_STAT) return cg_mem_stat(pr->cg, tmp);
	if (pr->file == CG_MEM_EVENTS) return cg_mem_events_fill(pr->cg, tmp);
	if (pr->file >= CG_CPU_PRESSURE && pr->file <= CG_IO_PRESSURE) {
		static const int res[] = { PSI_RES_CPU, PSI_RES_MEM, PSI_RES_IO };
		return cg_pressure_fill(pr->cg, res[pr->file - CG_CPU_PRESSURE], tmp, sz);
	}
	switch (pr->file) {
	case CG_PIDS_MAX:
		if (pr->cg->pids_max < 0) { tmp[n++]='m';tmp[n++]='a';tmp[n++]='x'; }
		else n += cg_putlong(tmp, pr->cg->pids_max);
		tmp[n++] = '\n';
		break;
	case CG_PIDS_CURRENT:
		n = cg_putlong(tmp, pr->cg->nr_procs); tmp[n++] = '\n';
		break;
	case CG_MEM_MAX:    n = cg_put_max(tmp, pr->cg->mem_max); break;
	case CG_MEM_HIGH:   n = cg_put_max(tmp, pr->cg->mem_high); break;
	case CG_SWAP_MAX:   n = cg_put_max(tmp, pr->cg->swap_max); break;
	case CG_ZSWAP_MAX:  n = cg_put_max(tmp, pr->cg->zswap_max); break;
	case CG_MEM_MIN:    n = cg_put_max(tmp, pr->cg->mem_min); break;
	case CG_MEM_LOW:    n = cg_put_max(tmp, pr->cg->mem_low); break;
	case CG_ZSWAP_WB:   n = cg_put_max(tmp, pr->cg->zswap_wb); break;
	case CG_OOM_GROUP:  n = cg_put_max(tmp, pr->cg->oom_group); break;
	case CG_MEM_CUR:
		n = cg_putlong(tmp, pr->cg->mem_cur); tmp[n++] = '\n';
		break;
	case CG_SWAP_CUR:
		n = cg_putlong(tmp, pr->cg->swap_cur); tmp[n++] = '\n';
		break;
	case CG_FREEZE:
		tmp[n++] = pr->cg->freeze ? '1' : '0'; tmp[n++] = '\n';
		break;
	case CG_EVENTS:   /* Linux's: whether a task is in the subtree, whether it is frozen */
		memcpy(tmp, "populated ", 10); n = 10;
		tmp[n++] = pr->cg->nr_procs > 0 ? '1' : '0';
		memcpy(tmp + n, "\nfrozen ", 8); n += 8;
		tmp[n++] = pr->cg->frozen ? '1' : '0'; tmp[n++] = '\n';
		break;
	case CG_CPU_WEIGHT:
		n = cg_putlong(tmp, pr->cg->cpu_weight ? pr->cg->cpu_weight : 100); tmp[n++] = '\n';
		break;
	case CG_CONTROLLERS:
		n = cg_put_ctrls(tmp, cg_controllers(pr->cg));
		break;
	case CG_SUBTREE:
		n = cg_put_ctrls(tmp, pr->cg->subtree);
		break;
	default: /* cgroup.procs: pids whose cgroup is exactly this one */
		for (process_t *p = NULL; (p = task_each(p, &at)); ) {
			if ((pid_t)p->pid == (pid_t)p->tgid && (cgroup_t *)p->cgroup == pr->cg) {
				int nr = task_pid_nr_ns(p, current_pid_ns());
				if (nr) { n += cg_putlong(tmp + n, nr); tmp[n++]='\n'; }
			}
			if (n > (int)sz - 24) { proc_put(p); return (int)sz; }   /* a pid and its newline fit no more */
		}
		break;
	}
	return n;
}

#define CG_TEXT_MAX_ORDER 8   /* 4 KB << 8 = 1 MB: over 100000 pids in one cgroup.procs */

/* The change count of a file whose changes are announced, else NULL */
static const uint32_t *cg_file_seq(const cg_priv_t *pr)
{
	return pr->file == CG_EVENTS ? &pr->cg->ev_seq[0] : pr->file == CG_MEM_EVENTS ? &pr->cg->ev_seq[1] : NULL;
}

/* As Linux's kernfs: always readable and writable, and POLLPRI | POLLERR while
 * there is a change this open has not read */
static int cg_file_poll(vfs_file_t *f)
{
	int bits = POLLIN_SET | POLLOUT_SET;
	cg_priv_t *pr = f->inode->priv;
	const uint32_t *seq = cg_file_seq(pr);
	const cg_open_t *o = f->priv;
	if (pr->gen != pr->cg->gen || (seq && (!o || o->seen != (uint64_t)__atomic_load_n(seq, __ATOMIC_ACQUIRE) + 1)))
		bits |= POLLPRI | POLLERR;
	return bits;
}

static struct poll_src *cg_file_poll_src(vfs_file_t *f)
{
	return cg_file_seq(f->inode->priv) ? &cg_ev_src : NULL;
}

static ssize_t cg_file_read(vfs_file_t *f, void *buf, size_t len)
{
	cg_priv_t *pr = f->inode->priv;
	if (pr->gen != pr->cg->gen) return -ENODEV;
	cg_open_t *o = f->priv;
	const uint32_t *seq = cg_file_seq(pr);
	if (seq && f->pos == 0) o->seen = (uint64_t)__atomic_load_n(seq, __ATOMIC_ACQUIRE) + 1;
	return textsnap_read(&o->text, f, buf, len, cg_file_fill, pr, CG_TEXT_MAX_ORDER);
}

/* A memory size as Linux's page_counter_memparse takes it: "max", or a number
 * (decimal, 0x hex or 0 octal, as memparse) with an optional K, M, G, T, P or E
 * suffix; space around it is ignored and anything else is EINVAL. The value
 * goes down to whole pages, as Linux counts them; -1 is max. */
static long cg_strip(char *kb)
{
	long n = (long)strlen(kb);
	while (n > 0 && (kb[n - 1] == ' ' || kb[n - 1] == '\n' || kb[n - 1] == '\t')) kb[--n] = '\0';
	long i = 0;
	while (kb[i] == ' ' || kb[i] == '\t' || kb[i] == '\n') i++;
	return i;
}

static int cg_parse_ull(const char **sp, unsigned long long *out)
{
	const char *s = *sp;
	unsigned base = 10;
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s += 2; }
	else if (s[0] == '0') base = 8;
	const char *start = s;
	unsigned long long v = 0;
	for (;; s++) {
		unsigned d;
		if (*s >= '0' && *s <= '9') d = (unsigned)(*s - '0');
		else if (*s >= 'a' && *s <= 'f') d = (unsigned)(*s - 'a' + 10);
		else if (*s >= 'A' && *s <= 'F') d = (unsigned)(*s - 'A' + 10);
		else break;
		if (d >= base) break;
		v = v * base + d;
	}
	if (s == start && base != 8) return -EINVAL;   /* "0x" alone, or no digit */
	*sp = s;
	*out = v;
	return 0;
}

static int cg_parse_mem(char *kb, long *out)
{
	const char *s = kb + cg_strip(kb);
	if (!strcmp(s, "max")) { *out = -1; return 0; }
	unsigned long long v = 0;
	if (*s && cg_parse_ull(&s, &v)) return -EINVAL;
	int shift = 0;
	switch (*s) {
	case 'E': case 'e': shift += 10; /* fall through */
	case 'P': case 'p': shift += 10; /* fall through */
	case 'T': case 't': shift += 10; /* fall through */
	case 'G': case 'g': shift += 10; /* fall through */
	case 'M': case 'm': shift += 10; /* fall through */
	case 'K': case 'k': shift += 10; s++; break;
	default: break;
	}
	if (*s) return -EINVAL;
	if (shift && v > (~0ULL >> shift)) v = ~0ULL;
	else v <<= shift;
	/* past what any machine has: the same as max, as Linux's PAGE_COUNTER_MAX */
	*out = v >= (1ULL << 62) ? -1 : (long)(v & ~(unsigned long long)(PAGE_SIZE - 1));
	return 0;
}

/* memory.oom.group and memory.zswap.writeback: 0 or 1, else EINVAL */
static int cg_parse_bool(char *kb, uint8_t *out)
{
	const char *s = kb + cg_strip(kb);
	unsigned long long v;
	if (*s == '+') s++;
	if (cg_parse_ull(&s, &v) || *s || v > 1) return -EINVAL;
	*out = (uint8_t)v;
	return 0;
}

/* Setting memory.high under what the cgroup uses reclaims down to it at once,
 * as Linux's memory_high_write, a few passes and only while the writer has no
 * signal: clean cache, then swap when there is some. */
static void cg_reclaim_high(cgroup_t *cg)
{
	long high = cg->mem_high;
	if (high >= 0) cg_reclaim_to(cg, high);
}

static ssize_t cg_file_write(vfs_file_t *f, const void *buf, size_t len)
{
	cg_priv_t *pr = f->inode->priv;
	char kb[64];
	size_t n = len < sizeof(kb) - 1 ? len : sizeof(kb) - 1;
	if (pr->gen != pr->cg->gen) return -ENODEV;
	if (fop_copy_from(kb, buf, n) != 0) return -EFAULT;
	kb[n] = '\0';

	if (pr->file == CG_SUBTREE) return cg_subtree_write(pr->cg, kb, len);
	if (pr->file == CG_KILL) {   /* "1": SIGKILL to every task in the subtree (Linux 5.14) */
		if (strcmp(kb, "1") && strcmp(kb, "1\n")) return -EINVAL;
		task_kill_cgroup(pr->cg, cg_within, 0);
		return (ssize_t)len;
	}
	if (pr->file == CG_PIDS_MAX) {
		if (kb[0] == 'm') { pr->cg->pids_max = -1; }           /* "max" */
		else { long v = 0; for (int i = 0; kb[i] >= '0' && kb[i] <= '9'; i++) v = v*10 + (kb[i]-'0'); pr->cg->pids_max = v; }
		return (ssize_t)len;
	}
	if (pr->file == CG_MEM_MAX || pr->file == CG_MEM_HIGH || pr->file == CG_MEM_MIN || pr->file == CG_MEM_LOW
	    || pr->file == CG_SWAP_MAX || pr->file == CG_ZSWAP_MAX) {
		long v;
		if (cg_parse_mem(kb, &v)) return -EINVAL;
		uint64_t fl = spin_lock_irq(&cg_lock);
		switch (pr->file) {
		case CG_MEM_MAX:   pr->cg->mem_max = v; break;
		case CG_MEM_HIGH:  pr->cg->mem_high = v; break;
		case CG_MEM_MIN:   pr->cg->mem_min = v; break;
		case CG_MEM_LOW:   pr->cg->mem_low = v; break;
		case CG_SWAP_MAX:  pr->cg->swap_max = v; break;
		default:           pr->cg->zswap_max = v; break;   /* kept: Ranix has no zswap */
		}
		spin_unlock_irq(&cg_lock, fl);
		if (pr->file == CG_MEM_HIGH) cg_reclaim_high(pr->cg);
		return (ssize_t)len;
	}
	if (pr->file == CG_OOM_GROUP || pr->file == CG_ZSWAP_WB) {
		uint8_t v;
		if (cg_parse_bool(kb, &v)) return -EINVAL;
		if (pr->file == CG_OOM_GROUP) pr->cg->oom_group = v;
		else pr->cg->zswap_wb = v;   /* kept: Ranix has no zswap */
		return (ssize_t)len;
	}
	/* pressure triggers (a "some 150000 1000000" written to poll on) are not kept */
	if (pr->file >= CG_CPU_PRESSURE && pr->file <= CG_IO_PRESSURE) return -EOPNOTSUPP;
	if (pr->file == CG_FREEZE) {
		const char *s = kb + cg_strip(kb);
		unsigned long long v;
		if (cg_parse_ull(&s, &v) || *s) return -EINVAL;
		if (v > 1) return -ERANGE;
		cg_set_freeze(pr->cg, (uint8_t)v);
		return (ssize_t)len;
	}
	if (pr->file == CG_CPU_WEIGHT) {
		long v = 0; for (int i = 0; kb[i] >= '0' && kb[i] <= '9'; i++) v = v*10 + (kb[i]-'0');
		if (v < 1) v = 1; if (v > 10000) v = 10000;
		pr->cg->cpu_weight = (int)v;
		return (ssize_t)len;
	}
	if (pr->file == CG_PROCS) {
		long pid = 0; for (int i = 0; kb[i] >= '0' && kb[i] <= '9'; i++) pid = pid*10 + (kb[i]-'0');
		process_t *t = pid ? proc_get_user((pid_t)pid) : task_current();
		if (!t) return -ESRCH;
		if (!pid) proc_hold(t);
		ssize_t ret = (ssize_t)len;
		uint64_t fl = spin_lock_irq(&cg_lock);
		int allowed = cg_migrate_permitted(f, t->cgroup ? (cgroup_t *)t->cgroup : &cgroup_root, pr->cg);
		spin_unlock_irq(&cg_lock, fl);
		if (!allowed || !task_may_control(t, CAP_SYS_ADMIN))
			ret = -13; /* EACCES */
		else {
			int r = proc_move_cgroup(t, pr->cg);
			if (r == -1) ret = -11; /* EAGAIN: target subtree full */
			else if (r)  ret = r;
		}
		proc_put(t);
		return ret;
	}
	return -EINVAL;   /* read-only file */
}

static vfs_iops_t cg_file_iops = { .setattr = cg_setattr };
static vfs_fops_t cg_file_fops = { .open = cg_file_open, .read = cg_file_read, .write = cg_file_write,
                                   .close = cg_file_close, .poll = cg_file_poll, .poll_src = cg_file_poll_src };

static uint16_t cg_file_mode(int file)
{
	return file == CG_PIDS_CURRENT || file == CG_CONTROLLERS || file == CG_MEM_STAT || file == CG_SWAP_CUR ||
	       file == CG_EVENTS || file == CG_MEM_EVENTS ? 0444
	     : file == CG_KILL ? 0200 : 0644;
}

static vfs_inode_t *cg_file_inode(cgroup_t *cg, int file)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	in->mode     = S_IFREG | cg_file_mode(file);
	in->nlink    = 1;
	in->refcount = 1;
	in->fops     = &cg_file_fops;
	cg_priv_t *pr = kmalloc(sizeof(*pr));
	if (!pr) { kfree(in); return NULL; }
	pr->cg = cg; pr->gen = cg->gen; pr->file = file;
	in->priv = pr;
	in->iops = &cg_file_iops;
	cg_own_apply(cg, file, in);
	return in;
}

static vfs_inode_t *cg_lookup(vfs_inode_t *dir, const char *name)
{
	cg_priv_t *dp = dir->priv;
	cgroup_t *cg = dp->cg;
	if (dp->gen != cg->gen) return NULL;
	for (int i = 0; i < CG_NFILES; i++)
		if (cg_file_shown(cg, i) && strcmp(name, cg_files[i]) == 0) return cg_file_inode(cg, i);
	uint64_t f = spin_lock_irq(&cg_lock);
	for (cgroup_t *c = cg->children; c; c = c->sibling)
		if (!c->removed && strcmp(c->name, name) == 0) { spin_unlock_irq(&cg_lock, f); return cg_dir_inode(c); }
	spin_unlock_irq(&cg_lock, f);
	return NULL;
}

static int cg_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	cg_priv_t *dp = dir->priv;
	if (dp->gen != dp->cg->gen) return -1;
	uint32_t k = 0;
	for (int i = 0; i < CG_NFILES; i++) {
		if (!cg_file_shown(dp->cg, i) || k++ != idx) continue;
		const char *nm = cg_files[i];
		int l = 0; while (nm[l]) l++;
		out->ino = 0; out->mode = S_IFREG | cg_file_mode(i); out->next_off = idx + 1;
		memcpy(out->name, nm, l); out->name[l] = '\0';
		return 0;
	}
	uint64_t f = spin_lock_irq(&cg_lock);
	for (cgroup_t *c = dp->cg->children; c; c = c->sibling) {
		if (c->removed) continue;
		if (k++ == idx) {
			int l = 0; while (c->name[l]) l++;
			out->ino = c->id; out->mode = S_IFDIR | 0755; out->next_off = idx + 1;
			memcpy(out->name, c->name, l); out->name[l] = '\0';
			spin_unlock_irq(&cg_lock, f);
			return 0;
		}
	}
	spin_unlock_irq(&cg_lock, f);
	return -1;
}

/* A cgroup made by someone other than root is theirs, its directory and every
 * file in it, as Linux's cgroup_kn_set_ugid: systemd --user makes app-*.scope
 * and session cgroups under the user@UID.service it was delegated, and moves
 * its processes into them. Root-owned, they took EACCES, and KDE's apps came up
 * outside their scopes (Casper, 12-15). The directory takes mkdir's mode. */
static void cg_own_creator(cgroup_t *c, mode_t mode)
{
	process_t *me = task_current();
	uid_t u = task_fsuid(me);
	gid_t g = task_fsgid(me);
	if (u == 0 && g == 0) return;
	uint64_t f = spin_lock_irq(&cg_lock);
	for (int i = 0; i < CG_NFILES; i++) { c->own_uid[i] = u; c->own_gid[i] = g; c->own_mode[i] = cg_file_mode(i); c->own_set |= 1u << i; }
	c->own_uid[CG_OWN_DIR] = u; c->own_gid[CG_OWN_DIR] = g;
	c->own_mode[CG_OWN_DIR] = (uint16_t)(mode & 07777);
	c->own_set |= 1u << CG_OWN_DIR;
	spin_unlock_irq(&cg_lock, f);
}

static int cg_mkdir(vfs_inode_t *dir, const char *name, mode_t mode)
{
	cg_priv_t *dp = dir->priv;
	if (dp->gen != dp->cg->gen) return -ENOENT;
	for (int i = 0; i < CG_NFILES; i++) if (!strcmp(name, cg_files[i])) return -EEXIST;
	uint64_t f = spin_lock_irq(&cg_lock);
	for (cgroup_t *c = dp->cg->children; c; c = c->sibling)
		if (!c->removed && !strcmp(c->name, name)) { spin_unlock_irq(&cg_lock, f); return -EEXIST; }
	spin_unlock_irq(&cg_lock, f);
	cgroup_t *c = cg_alloc(dp->cg, name, -1, -1);
	if (!c) return -12;
	cg_own_creator(c, mode);
	return 0;
}

/* rmdir of a cgroup, as Linux cgroup_rmdir: EBUSY while it has tasks in its
 * subtree or child cgroups; its control files never count (rmdir_own). It
 * leaves the tree at once (its open files read ENODEV: gen) and its struct
 * goes with the last hold, which charged pages may keep a while. Ranix had no
 * rmdir: a cgroup could not be removed (LTP's cleanup, ENOTEMPTY). */
static int cg_rmdir(vfs_inode_t *dir, const char *name)
{
	cg_priv_t *dp = dir->priv;
	if (dp->gen != dp->cg->gen) return -ENOENT;
	uint64_t f = spin_lock_irq(&cg_lock);
	cgroup_t *c = dp->cg->children;
	while (c && (c->removed || strcmp(c->name, name))) c = c->sibling;
	int r = 0;
	if (!c) r = -ENOENT;
	else if (c->nr_procs) r = -EBUSY;
	else for (cgroup_t *k = c->children; k && !r; k = k->sibling) if (!k->removed) r = -EBUSY;
	if (!r) {
		c->removed = 1;
		c->gen++;
		cg_put_locked(c);   /* the hold mkdir gave it */
	}
	spin_unlock_irq(&cg_lock, f);
	return r;
}

static vfs_iops_t cg_dir_iops;

/* As Linux cgroup_css_set_fork: the fd must be a cgroup v2 directory (EBADF),
 * its cgroup.procs writable by the caller (EACCES: root's own, 0644), and a
 * cgroup that enables controllers for its children holds no tasks of its own
 * unless it is the root (EBUSY). The pids limit is the fork's (cgroup_can_fork). */
void *cgroup_fork_target(vfs_file_t *f, int *err)
{
	*err = -EBADF;
	if (!f || !f->inode || f->inode->iops != &cg_dir_iops) return NULL;
	cg_priv_t *pr = f->inode->priv;
	process_t *me = task_current();
	if (!capable_task(me, CAP_DAC_OVERRIDE)) { *err = -EACCES; return NULL; }
	uint64_t fl = spin_lock_irq(&cg_lock);
	cgroup_t *cg = pr->cg;
	if (pr->gen != cg->gen || cg->removed) { spin_unlock_irq(&cg_lock, fl); *err = -ENOENT; return NULL; }
	if (cg->parent && cg->subtree) { spin_unlock_irq(&cg_lock, fl); *err = -EBUSY; return NULL; }
	cg->refs++;
	spin_unlock_irq(&cg_lock, fl);
	*err = 0;
	return cg;
}

static vfs_iops_t cg_dir_iops = { .lookup = cg_lookup, .readdir = cg_readdir, .mkdir = cg_mkdir, .unlink = cg_rmdir,
                                   .setattr = cg_setattr };
static vfs_fops_t cg_dir_fops = { 0 };

static vfs_inode_t *cg_dir_inode(cgroup_t *cg)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	in->mode     = S_IFDIR | 0755;
	in->nlink    = 2;
	in->refcount = 1;
	in->rmdir_own = 1;
	in->iops     = &cg_dir_iops;
	in->fops     = &cg_dir_fops;
	in->no_cache = 1;
	cg_priv_t *pr = kmalloc(sizeof(*pr));
	if (!pr) { kfree(in); return NULL; }
	pr->cg = cg; pr->gen = cg->gen; pr->file = -1;
	in->priv = pr;
	in->ino = cg->id;   /* stat's st_ino is the cgroup ID, as Linux's: name_to_handle_at's handle */
	cg_own_apply(cg, CG_OWN_DIR, in);
	return in;
}

int cgroup_mount(vfs_mount_t *mnt, void *data)
{
	(void)data;
	vfs_inode_t *root = cg_dir_inode(&cgroup_root);
	if (!root) return -1;
	vfs_dentry_t *rd = vfs_dentry_create(NULL, "/", root);
	if (!rd) { kfree(root); return -1; }
	mnt->root = rd;
	return 0;
}

/* the thread that announces cgroup.events changes (once threads can start) */
void cgroup_events_init(void)
{
	proc_create("cgroup_events", cg_events_thread);
}

void cgroup_register(void)
{
	vfs_register_fs("cgroup2", cgroup_mount);
}
