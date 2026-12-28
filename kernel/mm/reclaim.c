/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Reclaim: which anonymous pages go to swap, and when.
 *
 * There is no reverse map, so reclaim walks page tables, one address space at a
 * time, like the hand of a clock: each space keeps where the hand stopped
 * (vs->swap_scan). A page whose accessed bit is set gets a second chance (the
 * bit is cleared and the hand moves on); one found still unused on the next
 * turn goes to swap. Locked, shared and huge-page regions are never touched.
 *
 * When: kswapd wakes when free memory falls under the low mark and works until
 * the high mark; a fault that finds memory under the min mark reclaims itself
 * first, and a fault whose allocation fails swaps before the OOM killer runs.
 * vm.swappiness 0 keeps kswapd and the min-mark check off anonymous pages:
 * they then go only to save a failing allocation. MADV_PAGEOUT sends a range
 * out at once. */
#include "swap_area.h"
#include <kernel/psi.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/proc.h>
#include <kernel/cgroup.h>
#include <kernel/board.h>
#include <kernel/config.h>
#include <kernel/kprintf.h>
#include <kernel/cmdline.h>
#include <kernel/errno.h>
#include <kernel/lib/string.h>
#include <kernel/vfs.h>
#include <asm/mmu.h>

int vm_swappiness = 60;
int vm_swap_drain = 30;   /* seconds without a page going out before drain starts; 0 off */
int vm_leak_scan = 60;    /* seconds between leak scans; 0 off */

#define USER_END ARCH_USER_VA_END   /* the end of user space (asm/mmu.h) */

#define BATCH       32    /* pages written per fault_lock hold */
#define SCAN_BUDGET 2048  /* page-table entries looked at per fault_lock hold */

static mutex_t      reclaim_lock = MUTEX_INIT;   /* one reclaimer walks at a time */
static spinlock_t   kswapd_lock = SPINLOCK_INIT;
static wait_queue_t kswapd_wq = WAIT_QUEUE_INIT;
static int          kswapd_running;

int swap_active(void)
{
	for (int i = 0; i < SWAP_AREAS; i++)
		if (swap_areas[i].on && !swap_areas[i].draining) return 1;
	return 0;
}

/* Watermarks in pages, as Linux's: min from vm.min_free_kbytes, whose default
 * is sqrt(16 x RAM in KB) (init_per_zone_wmark_min: 1 MB at 64 MB, 4 MB at
 * 1 GB, 11 MB at 8 GB, 128 KB to 256 MB); low and high a step above it, the
 * step min/4 or 0.1% of RAM, whichever is more (watermark_scale_factor 10).
 * kswapd wakes under low and swaps out until high; MemAvailable leaves high
 * aside, as Linux's totalreserve_pages (there are no zones, so no lowmem
 * reserve on top). It was RAM/256 with low 2x and high 3x: 32/64/96 MB on
 * 8 GB, three times Linux's reserve, and MemAvailable left 64 MB of free
 * memory out. */
uint64_t vm_wmark_high(void);
/* vm.min_free_kbytes as root set it (min_free_set), else the default below */
static int      min_free_set;
static uint64_t min_free_kb;

static uint64_t isqrt(uint64_t v)
{
	uint64_t r = 0;
	for (uint64_t bit = 1ULL << 62; bit; bit >>= 2) {
		if (v >= r + bit) { v -= r + bit; r = (r >> 1) + bit; }
		else r >>= 1;
	}
	return r;
}

static uint64_t default_min_free_kb(void)
{
	uint64_t kb = isqrt(buddy_total_pages() * (PAGE_SIZE / 1024) * 16);
	return kb < 128 ? 128 : kb > 262144 ? 262144 : kb;
}

static uint64_t wmark_min(void)
{
	uint64_t kb = min_free_set ? min_free_kb : default_min_free_kb();
	uint64_t pages = kb / (PAGE_SIZE / 1024);
	return pages ? pages : 1;   /* reclaim keeps at least a page */
}

static uint64_t wmark_step(void)
{
	uint64_t min = wmark_min(), scale = buddy_total_pages() * 10 / 10000;
	return min / 4 > scale ? min / 4 : scale;
}

/* /proc/sys/vm/min_free_kbytes, as Linux's: the free memory reclaim keeps, in
 * KB; root sets any value from 0 (Linux's minimum) and reads it back as set;
 * more than a quarter of memory is refused here, where Linux would let it
 * starve every allocation */
uint64_t vm_min_free_kbytes(void) { return min_free_set ? min_free_kb : default_min_free_kb(); }
int vm_set_min_free_kbytes(uint64_t kb)
{
	if (kb / (PAGE_SIZE / 1024) > buddy_total_pages() / 4) return -EINVAL;
	min_free_kb = kb;
	min_free_set = 1;
	return 0;
}

/* /proc/sys/vm/drop_caches: 1 (and 3) drops the clean ext2 cache, as Linux's
 * drop_pagecache_sb; dirty blocks stay (sync first). 2 (and 3) drops the dentries
 * nothing holds with their inodes, as drop_slab. Returns the pages freed. */
uint64_t vm_drop_caches(int what)
{
	uint64_t total = 0;
	if (what & 2) {
		uint64_t before = buddy_free_pages();
		while (vfs_dcache_shrink(1024) > 0 && !task_has_actionable_signal()) cond_resched();
		uint64_t after = buddy_free_pages();
		if (after > before) total += after - before;
	}
#if IS_ENABLED(CONFIG_FS_EXT2)
	/* in batches, the CPU given back between them: one sweep of everything
	 * would hold ext2's locks with interrupts off for all of it */
	if (what & 1) {
		uint64_t n;
		while ((n = ext2_shrink(1024)) > 0 && !task_has_actionable_signal()) {
			total += n;
			cond_resched();
		}
	}
#else
	(void)what;
#endif
	return total;
}

typedef struct {
	uint64_t out[BATCH];  /* pages turned into swap entries, still held: for swap_out_done */
	int      nout;
	int      full;        /* no free slot left */
	int      all;         /* MADV_PAGEOUT: ignore the accessed bit */
} scan_t;

static int vma_swappable(const vma_t *v)
{
	return !v || !(v->flags & (VMA_SHARED | VMA_LOCKED | VMA_HUGE | VMA_HUGE_1G));
}

static vma_t *vma_at(vm_space_t *vs, uint64_t va)
{
	for (vma_t *v = vs->vmas; v; v = v->next)
		if (va >= v->vaddr && va < v->vaddr + v->size) return v;
	return NULL;
}

/* Under vs->fault_lock: walk [*va, end) turning unused anonymous pages into
 * swap entries, until the batch fills or the budget is spent. Moves *va. */
static void scan_range(vm_space_t *vs, uint64_t *va, uint64_t end, scan_t *s)
{
	vma_t *v = NULL;
	const uint64_t *at;
	int budget = SCAN_BUDGET;
	while (s->nout < BATCH && budget > 0 && (at = arch_pte_next(vs, va, end))) {
		uint64_t a = *va;
		*va += PAGE_SIZE;
		budget--;                       /* every entry: a space of swap entries is walked too */
		if (!arch_pte_page(*at)) continue;
		if (!v || a < v->vaddr || a >= v->vaddr + v->size) v = vma_at(vs, a);
		if (!vma_swappable(v)) { *va = v->vaddr + v->size; continue; }
		uint64_t *pte;   /* a table fork shared: with no memory for a copy it stays as it is */
		if (arch_pte_own(vs, a, &pte)) { *va = (a | (HUGE_PAGE_SIZE - 1)) + 1; continue; }
		if (arch_pte_young(pte) && !s->all) continue;   /* used since the last turn */
		uint64_t pa = arch_pte_page(*pte);
		int r = swap_out_pte(vs, a, pte);
		if (r < 0) { s->full = 1; return; }
		if (r > 0) s->out[s->nout++] = pa;
	}
}

/* After the lock: no CPU may keep using a page that is about to be written. */
static long scan_finish(vm_space_t *vs, scan_t *s)
{
	if (s->nout) vm_tlb_drop(vs);
	vm_tables_settle(vs);
	return swap_out_done(vs, s->out, s->nout);
}

/* The hand over one space: up to want pages freed, at most two turns. Pages
 * others share only free when every sharer let go, so the entries turned per
 * call are bounded too: one space is not emptied for another's pages. */
static long reclaim_space(vm_space_t *vs, long want, int *full)
{
	long freed = 0, out = 0;
	if (vs->locked_all) return 0;     /* mlockall: heap and stack have no VMA to carry the lock */
	if (!cgroup_swap_room(vs, PAGE_SIZE)) return 0;   /* its cgroup is at memory.swap.max */
	for (int turns = 0; freed < want && out < 4 * want + BATCH && turns < 2; ) {
		scan_t s = { .nout = 0 };
		uint64_t lf = spin_lock_irq(&vs->fault_lock);
		uint64_t va = vs->swap_scan;
		scan_range(vs, &va, USER_END, &s);
		if (va >= USER_END) { va = 0; turns++; }
		vs->swap_scan = va;
		spin_unlock_irq(&vs->fault_lock, lf);
		freed += scan_finish(vs, &s);
		out += s.nout;
		if (s.full) { *full = 1; break; }
	}
	return freed;
}

/* Two rounds, as Linux's memory.low: the first passes over spaces whose
 * cgroups keep their pages with memory.min or memory.low, the second takes
 * from low-protected ones too when the first came up short. Min-protected
 * spaces give nothing (cgroup_vm_protected). */
static long reclaim_anon(long want)
{
	long got = 0;
	mutex_lock(&reclaim_lock);
	got += swap_writeback_pending();   /* cache pages whose last mapper let go */
	int full = 0;
	for (int low = 1; low >= 0 && got < want && !full; low--) {
		for (int n = vm_space_count(); n > 0 && got < want; n--) {
			vm_space_t *vs = vm_space_turn(VM_HAND_RECLAIM);
			if (!vs) break;
			if (!cgroup_vm_protected(vs, low)) {
				long g = reclaim_space(vs, want - got, &full);
				/* memory.events' low: taken in spite of memory.low */
				if (g > 0 && !low && cgroup_vm_protected(vs, 1)) cgroup_vm_low_event(vs);
				got += g;
			}
			vm_space_put(vs);                /* the pin */
			if (full) break;
		}
	}
	mutex_unlock(&reclaim_lock);
	return got;
}

/* A cgroup at memory.max: send its own spaces' pages out, not anyone else's,
 * and count what left its memory.current (a page moves its charge as its entry
 * goes out, before the write). Linux's try_to_free_mem_cgroup_pages. */
long swap_reclaim_cg(void *cg, long want)
{
	long got = 0;
	if (!swap_active()) return 0;
	mutex_lock(&reclaim_lock);
	swap_writeback_pending();
	for (vm_space_t *vs = vm_space_next(NULL); vs; vs = vm_space_next(vs)) {
		int full = 0;
		if (cgroup_vm_within(vs, cg)) {
			long before = vs->swap_charged;
			reclaim_space(vs, want - got, &full);
			got += (vs->swap_charged - before) / PAGE_SIZE;
		}
		if (full || got >= want) { vm_space_put(vs); break; }   /* the walk's reference */
	}
	mutex_unlock(&reclaim_lock);
	return got;
}

long swap_reclaim(long want, int flags)
{
	long got = 0;
	int anon = (flags & RECLAIM_ANON) && swap_active();
#if IS_ENABLED(CONFIG_FS_EXT2)
	/* clean disk cache first, in the share swappiness leaves it; counted by
	 * the pages that came free, as cache blocks are smaller than pages */
	long cache_want = anon ? want * (200 - vm_swappiness) / 200 : want;
	uint64_t before = buddy_free_pages();
	if (cache_want > 0) ext2_shrink((uint64_t)cache_want * (PAGE_SIZE / 1024));
	uint64_t after = buddy_free_pages();
	if (after > before) got += (long)(after - before);
#endif
	/* cached dentries and their inodes, as Linux's shrinkers run beside page
	 * reclaim: a few per page wanted (an ext2 one is several KB) */
	if (got < want) {
		uint64_t b2 = buddy_free_pages();
		vfs_dcache_shrink((int)((want - got) * 4 < 65536 ? (want - got) * 4 : 65536));
		uint64_t a2 = buddy_free_pages();
		if (a2 > b2) got += (long)(a2 - b2);
	}
	if (anon && got < want) got += reclaim_anon(want - got);
	return got;
}

long swap_pageout(vm_space_t *vs, uint64_t start, uint64_t end)
{
	long out = 0;
	uint64_t va = start;
	while (swap_active() && va < end) {
		scan_t s = { .all = 1 };
		uint64_t lf = spin_lock_irq(&vs->fault_lock);
		scan_range(vs, &va, end, &s);
		spin_unlock_irq(&vs->fault_lock, lf);
		scan_finish(vs, &s);
		out += s.nout;
		if (s.full) break;
	}
	return out;
}

static void kswapd_wake(void)
{
	uint64_t f = spin_lock_irq(&kswapd_lock);
	wake_up(&kswapd_wq);
	spin_unlock_irq(&kswapd_lock, f);
}

void swap_memory_check(void)
{
	if (!swap_active() || vm_swappiness == 0) return;
	uint64_t free = buddy_free_pages(), min = wmark_min();
	if (free < vm_wmark_low()) kswapd_wake();
	if (free < min) { unsigned psi = psi_enter(PSI_MEM); swap_reclaim(BATCH, RECLAIM_ANON); psi_leave(psi); }
}

/* Keep free memory between the low and high marks while swap is on. Sleeps up
 * to a second at a time, so a missed wake costs at most that. */
/* Pages out on swap, the header and bad pages left aside. */
static uint64_t swap_used_pages(void)
{
	uint64_t used = 0;
	for (int i = 0; i < SWAP_AREAS; i++) {
		swap_area_t *a = &swap_areas[i];
		if (a->on && a->inuse > 1 + a->bad) used += a->inuse - 1 - a->bad;
	}
	return used;
}

/* Swap drain (Ranix): Linux and Windows leave pages on swap until a process
 * touches them, so swap stays full long after the pressure went, until a
 * reboot. Once nothing has gone out for vm_swap_drain seconds and a quarter of
 * RAM is free, kswapd reads them back, up to 4 MB a second, and stops at the
 * first sign of pressure (a page going out, free memory under the floor). */
#define DRAIN_STEP  64     /* pages per call: the floor is looked at in between */
#define DRAIN_SLICE 1024   /* pages per second at most */
static uint64_t drain_seen_out, drain_quiet_since;

static void swap_drain_tick(void)
{
	uint64_t out = swap_nr_out;
	if (out != drain_seen_out || !vm_swap_drain) {
		drain_seen_out = out;
		drain_quiet_since = kernel_ticks;
		return;
	}
	if (kernel_ticks - drain_quiet_since < (uint64_t)vm_swap_drain * TIMER_HZ) return;
	uint64_t floor = buddy_total_pages() / 4, min = wmark_min();
	if (floor < 8 * min) floor = 8 * min;
	for (long done = 0; done < DRAIN_SLICE; ) {
		if (!swap_used_pages() || buddy_free_pages() < floor + DRAIN_STEP) return;
		if (swap_nr_out != drain_seen_out) return;   /* pressure again */
		long got = swap_drain_some(DRAIN_STEP);
		if (got <= 0) return;                        /* nothing more can come in now */
		done += got;
	}
}

/* Leak scan (Ranix, Rasi 11-25): a process whose memory grows at every scan
 * for LEAK_STREAK scans in a row, by LEAK_MIN_GROWTH at least, is named once in
 * the kernel log and in its /proc/PID/status (VmGrowthScans, VmGrowthKB): the
 * one a reboot would otherwise have hidden. The kernel cannot mend a program's
 * leak; it can say whose it is. A scan that sees it shrink or stay ends the
 * streak. */
#define LEAK_STREAK     8
#define LEAK_MIN_GROWTH (16L << 20)
#define LEAK_TELL_MAX   8
static uint32_t leak_gen;
static uint64_t leak_next;

static void leak_scan_tick(void)
{
	if (!vm_leak_scan) return;
	/* a shorter interval set meanwhile counts from now, not after the old one */
	uint64_t soonest = kernel_ticks + (uint64_t)vm_leak_scan * TIMER_HZ;
	if (leak_next > soonest) leak_next = soonest;
	if (kernel_ticks < leak_next) return;
	leak_next = kernel_ticks + (uint64_t)vm_leak_scan * TIMER_HZ;
	struct { int pid; char name[16]; long from, to; uint32_t n; } tell[LEAK_TELL_MAX];
	int ntell = 0;
	leak_gen++;
	uint64_t f = spin_lock_irq(&sched_lock);
	for (int i = task_next(0); i >= 0; i = task_next(i + 1)) {
		process_t *p = task_peek_locked(i);
		vm_space_t *vs = p ? p->vm : NULL;
		if (!vs || p->pid != p->tgid || vs->leak_gen == leak_gen) continue;   /* a space once */
		vs->leak_gen = leak_gen;
		long size = vs->rss - vs->pt_charged;
		if (size < 0) size = 0;   /* page tables charged before the pages, at fork */
		if (vs->leak_last && size > vs->leak_last) {
			if (!vs->leak_streak) vs->leak_from = vs->leak_last;
			vs->leak_streak++;
		} else {
			vs->leak_streak = 0;
			vs->leak_told = 0;
		}
		vs->leak_last = size;
		if (vs->leak_streak >= LEAK_STREAK && !vs->leak_told && size - vs->leak_from >= LEAK_MIN_GROWTH &&
		    ntell < LEAK_TELL_MAX) {
			vs->leak_told = 1;
			tell[ntell].pid = p->pid;
			memcpy(tell[ntell].name, p->name, sizeof(tell[ntell].name) - 1);
			tell[ntell].name[sizeof(tell[ntell].name) - 1] = '\0';
			tell[ntell].from = vs->leak_from;
			tell[ntell].to = size;
			tell[ntell].n = vs->leak_streak;
			ntell++;
		}
	}
	spin_unlock_irq(&sched_lock, f);
	for (int i = 0; i < ntell; i++)
		kprintf(KERN_WARN "mem: pid %d (%s) grew at each of %u scans, %ld -> %ld KB: a leak?\n",
		        tell[i].pid, tell[i].name, tell[i].n, tell[i].from >> 10, tell[i].to >> 10);
}

static void kswapd(void)
{
	for (;;) {
		uint64_t f = spin_lock_irq(&kswapd_lock);
		sleep_on_locked_until(&kswapd_wq, &kswapd_lock, f, kernel_ticks + TIMER_HZ);
		leak_scan_tick();
		if (swap_active() && vm_swappiness && buddy_free_pages() < vm_wmark_low()) {
			while (buddy_free_pages() < vm_wmark_high() && swap_active())
				if (swap_reclaim(BATCH, RECLAIM_ANON) <= 0) break;
			continue;
		}
		swap_drain_tick();
	}
}

/* Test kernels only. Booted with ranix.test_hooks, a process may ask (prctl
 * PR_RANIX_TEST_HOOK) that the page mprotect or a THP collapse is about to
 * rewrite be swapped out first, right where reclaim on another CPU could do
 * it: a narrow race made certain, so its test fails on code that mishandles
 * it. Without the boot flag the prctl is EINVAL and the hook never fires.
 * arg2 is a bit set: 1 this swap race, 2 a pause inside a pty master's close
 * (kernel/fs/pty.c), 4 a pause in rename between the filesystem's answer and
 * the dentry update (kernel/vfs.c), 8 the same between a create's answer and
 * caching the new name (kernel/vfs.c), 16 the same in a remove between
 * detaching the name's dentries and the filesystem's answer, 32 at once a free
 * slab chunk that links to itself (kernel/mm/heap.c: the kernel must stop and
 * name it, not loop), 128 no memory at the first try for a copy of a page table
 * that fork shared, where munmap and mprotect may not fail (kernel/mm/vm.c), 0 none. */
long swap_test_hook_set(uint64_t on)
{
	process_t *p = task_current();
	if (!cmdline_has("ranix.test_hooks") || on > 255 || !p || !p->vm) return -EINVAL;
	if (on & 32) heap_test_selflink();
	p->vm->test_hook = (uint32_t)on;
	return 0;
}

void swap_test_race(vm_space_t *vs, uint64_t va)
{
	if (vs->test_hook & 1) swap_pageout(vs, va & PAGE_MASK, (va & PAGE_MASK) + PAGE_SIZE);
}

void swap_kswapd_start(void)
{
	if (__atomic_exchange_n(&kswapd_running, 1, __ATOMIC_ACQ_REL)) return;
	proc_create("kswapd", kswapd);
}

/* the low and high watermarks (pages): kswapd, MemAvailable */
uint64_t vm_wmark_low(void)  { return wmark_min() + wmark_step(); }
uint64_t vm_wmark_high(void) { return wmark_min() + 2 * wmark_step(); }

/* An allocation found no free block: the clean ext2 cache goes first, as Linux's
 * direct reclaim does with the page cache. Only locks that are free are taken. */
uint64_t mm_direct_reclaim(uint64_t want)
{
#if IS_ENABLED(CONFIG_FS_EXT2)
	return ext2_try_shrink(want);
#else
	(void)want;
	return 0;
#endif
}
