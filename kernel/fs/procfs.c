/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/ino.h>
#include <kernel/domain.h>
#include <kernel/module.h>
#include <kernel/lib/kfmt.h>
#include <kernel/kout.h>
#include <kernel/keys.h>
#include <kernel/config.h>
#include <kernel/smp.h>
#include <kernel/fscred.h>
#include <kernel/vfs.h>
#include <kernel/pathbuf.h>
#include <kernel/syscall_poll.h>
#include <kernel/eventfd.h>
#include <kernel/sleep.h>
#include <kernel/proc.h>
#include <kernel/mm/vmalloc.h>
#include <kernel/capabilities.h>
#include <kernel/cmdline.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/hugetlb.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/mmu.h>
#include <kernel/mm/swap.h>
#include <kernel/mm/vm.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/kstat.h>
#include <kernel/psi.h>
#include <kernel/sound.h>
#include <kernel/sysrq.h>
#include <kernel/sync.h>
#include <kernel/net/socket.h>
#include <kernel/net/tcp.h>
#include <kernel/net/net.h>
#include <kernel/net/netconsole.h>
#include <kernel/net/ipv6.h>
#include <kernel/net/route.h>
#include <kernel/net/arp.h>
#include <kernel/block.h>
#include <kernel/fs/devfs.h>
#include <kernel/hal.h>

#include <kernel/nsproxy.h>
#include <kernel/asess.h>
#include <kernel/audit.h>
#include <kernel/cgroup.h>
#include <kernel/irq.h>
#include <kernel/hwdiag.h>
#include <kernel/ikconfig.h>
#include <kernel/ksyms.h>
#include <kernel/time.h>
#include <kernel/vdso.h>
#include <kernel/watchdog.h>
#include <kernel/sysvipc.h>
#include <kernel/input_dev.h>
#include <kernel/tty/serial_core.h>
#include <kernel/psi.h>
#include <kernel/rlimit.h>
#include <kernel/fs/textsnap.h>

/*
 * procfs — virtual filesystem at /proc.
 *
 * Content is generated dynamically on every read; no data is stored.
 * pb_t (pointer-buffer) provides snprintf-free string building.
 */

/* ── pb_t: minimal string builder ───────────────────────────── */

typedef struct { char *p; size_t rem; } pb_t;

static void pb_char(pb_t *b, char c)
{
	if (!b->rem) return;
	*b->p++ = c; b->rem--;
}

static void pb_str(pb_t *b, const char *s)
{
	while (*s) pb_char(b, *s++);
}

static void pb_u64(pb_t *b, uint64_t v)
{
	char tmp[20]; int i = 0;
	if (v == 0) { pb_char(b, '0'); return; }
	while (v > 0 && i < 20) { tmp[i++] = (char)('0' + v % 10); v /= 10; }
	for (int j = i - 1; j >= 0; j--) pb_char(b, tmp[j]);
}

static void pb_i64(pb_t *b, int64_t v)
{
	if (v < 0) { pb_char(b, '-'); v = -v; }
	pb_u64(b, (uint64_t)v);
}

static void pb_u64kib(pb_t *b, uint64_t bytes)
{
	pb_u64(b, bytes / 1024);
	pb_str(b, " kB\n");
}

static void pb_hex16(pb_t *b, uint64_t v)
{
	static const char hx[] = "0123456789abcdef";
	for (int i = 15; i >= 0; i--)
		pb_char(b, hx[(v >> (i * 4)) & 0xf]);
}

/* hex without leading zeros (at least one digit) */
static void pb_hexmin(pb_t *b, uint64_t v)
{
	static const char hx[] = "0123456789abcdef";
	int i = 15;
	while (i > 0 && !((v >> (i * 4)) & 0xf)) i--;
	for (; i >= 0; i--) pb_char(b, hx[(v >> (i * 4)) & 0xf]);
}

/* ── fill callbacks ──────────────────────────────────────────── */

static int fill_version(char *buf, size_t sz)
{
	pb_t b = {buf, sz};
	/* Linux's layout (tools parse it), with what built it and what it is */
#if defined(__clang__)
	pb_str(&b, "Ranix version "); pb_str(&b, ranix_uts_release());
	pb_str(&b, " (ranix@ranix) (clang version " __clang_version__ ") ");
#elif defined(__GNUC__)
	pb_str(&b, "Ranix version "); pb_str(&b, ranix_uts_release());
	pb_str(&b, " (ranix@ranix) (gcc version " __VERSION__ ") ");
#else
	pb_str(&b, "Ranix version "); pb_str(&b, ranix_uts_release()); pb_str(&b, " (ranix@ranix) ");
#endif
	pb_str(&b, "#1 SMP Ranix "); pb_str(&b, ranix_version);
	pb_str(&b, " ("); pb_str(&b, ranix_gitrev); pb_str(&b, ") ");
	pb_str(&b, ranix_builddate); pb_char(&b, '\n');
	return (int)(sz - b.rem);
}

static void cpuinfo_str(void *c, const char *s) { pb_str((pb_t *)c, s); }
static void cpuinfo_u64(void *c, uint64_t v)    { pb_u64((pb_t *)c, v); }

/* One stanza per CPU in the arch's own Linux format: "processor" here, the
 * rest from arch_cpuinfo. */
static int fill_cpuinfo(char *buf, size_t sz)
{
	pb_t b = {buf, sz};
	arch_text_t t = { cpuinfo_str, cpuinfo_u64, &b };
	for (int i = 0; i < smp_ncpus; i++) {
		pb_str(&b, "processor\t: "); pb_u64(&b, i); pb_char(&b, '\n');
		arch_cpuinfo(&t, i);
	}
	return (int)(sz - b.rem);
}

uint64_t vm_wmark_low(void), vm_wmark_high(void);   /* kernel/mm/reclaim.c */
uint64_t vm_min_free_kbytes(void);
int      vm_set_min_free_kbytes(uint64_t kb);
uint64_t vm_drop_caches(int what);

/* In Linux's order. Cached is the disk block cache plus file data held in RAM
 * (ramfs, tmpfs, memfd, shm: pagefile_data_total), Shmem all of those but ramfs;
 * MemAvailable is Linux's estimate (si_mem_available): free memory above the
 * reserve (the high watermark: Linux's totalreserve_pages, there being no
 * zones and so no lowmem reserve), plus the file cache and the reclaimable
 * slab, each less the smaller of its half and the low watermark. */
/* The file data in memory, in bytes: the disk block cache (its dirty part) and
 * the in-memory files (ramfs, tmpfs, memfd, shm; shmem all but ramfs, as Linux).
 * meminfo's Cached and vmstat's nr_file_pages are their sum. */
typedef struct { uint64_t blockcache, dirty, ramfiles, shmem; } file_mem_t;

static void file_mem(file_mem_t *m)
{
	uint64_t bc_pages = 0, bc_dirty = 0;
#if IS_ENABLED(CONFIG_FS_EXT2)
	ext2_cache_stats(&bc_pages, &bc_dirty);
#endif
	m->blockcache = bc_pages * PAGE_SIZE;
	m->dirty = bc_dirty * PAGE_SIZE;
	m->shmem = pagefile_shmem_total();   /* memfd, shared anonymous, SysV: Linux's shmem files */
#if IS_ENABLED(CONFIG_FS_TMPFS)
	m->shmem += tmpfs_used_total();
#endif
	m->ramfiles = pagefile_data_total();   /* ramfs, tmpfs, memfd, shm */
	if (m->ramfiles < m->shmem) m->ramfiles = m->shmem;
}

static int fill_meminfo(char *buf, size_t sz)
{
	uint64_t total = buddy_total_pages() * PAGE_SIZE;
	uint64_t free  = pmm_free_pages()    * PAGE_SIZE;
	file_mem_t fm;
	file_mem(&fm);
	uint64_t filecache = fm.blockcache, shmem = fm.shmem;
	uint64_t cached = fm.blockcache + fm.ramfiles;
	if (cached > total - free) cached = total - free;
	uint64_t low = vm_wmark_low() * PAGE_SIZE, reserve = vm_wmark_high() * PAGE_SIZE;
	int64_t avail = (int64_t)free - (int64_t)reserve;
	uint64_t keep = filecache / 2 < low ? filecache / 2 : low;
	avail += (int64_t)(filecache - keep);
	struct heap_stat hs;
	heap_stat(&hs);
	{	/* and the reclaimable slab, less the same reserve (si_mem_available) */
		uint64_t rs = vfs_dcache_bytes();
		if (rs > hs.bytes) rs = hs.bytes;
		uint64_t rk = rs / 2 < low ? rs / 2 : low;
		avail += (int64_t)(rs - rk);
	}
	if (avail < 0) avail = 0;
	if ((uint64_t)avail > total) avail = (int64_t)total;
	uint64_t used = total - free;
	uint64_t anon = used > cached ? used - cached : 0;
	pb_t b = {buf, sz};
	pb_str(&b, "MemTotal:       "); pb_u64kib(&b, total);
	pb_str(&b, "MemFree:        "); pb_u64kib(&b, free);
	pb_str(&b, "MemAvailable:   "); pb_u64kib(&b, (uint64_t)avail);
	pb_str(&b, "Buffers:        "); pb_u64kib(&b, 0);
	pb_str(&b, "Cached:         "); pb_u64kib(&b, cached);
	uint64_t st, sf, sc;
	swap_totals(&st, &sf, &sc);
	pb_str(&b, "SwapCached:     "); pb_u64kib(&b, sc);
	pb_str(&b, "Active:         "); pb_u64kib(&b, anon);
	pb_str(&b, "Inactive:       "); pb_u64kib(&b, cached);
	pb_str(&b, "SwapTotal:      "); pb_u64kib(&b, st);
	pb_str(&b, "SwapFree:       "); pb_u64kib(&b, sf);
	pb_str(&b, "Dirty:          "); pb_u64kib(&b, fm.dirty);
	pb_str(&b, "Shmem:          "); pb_u64kib(&b, shmem);
	/* the kernel's own memory, as Linux lists it: a leak shows here first.
	 * Slab is kmalloc's live bytes (its slab classes and large blocks alike);
	 * SReclaimable the dentry cache's part of it, which the shrinker (and
	 * drop_caches=2) gives back */
	{
		uint64_t slab = hs.bytes, recl = vfs_dcache_bytes();
		if (recl > slab) recl = slab;
		pb_str(&b, "Slab:           "); pb_u64kib(&b, slab);
		pb_str(&b, "SReclaimable:   "); pb_u64kib(&b, recl);
		pb_str(&b, "SUnreclaim:     "); pb_u64kib(&b, slab - recl);
		pb_str(&b, "KernelStack:    "); pb_u64kib(&b, kstack_bytes > 0 ? (uint64_t)kstack_bytes : 0);
		pb_str(&b, "PageTables:     "); pb_u64kib(&b, pt_pages > 0 ? (uint64_t)pt_pages * PAGE_SIZE : 0);
		pb_str(&b, "VmallocUsed:    "); pb_u64kib(&b, vmalloc_used_bytes());
	}
	pb_str(&b, "AnonHugePages:  "); pb_u64kib(&b, huge2m_kb() * 1024);
	/* the 2 MB hugetlb pool (nr_hugepages), as Linux lists it: programs and
	 * LTP's tst_hugepage read Hugepagesize and HugePages_* from here */
	pb_str(&b, "HugePages_Total: "); pb_u64(&b, (uint64_t)huge2m_nr_total()); pb_char(&b, '\n');
	pb_str(&b, "HugePages_Free:  "); pb_u64(&b, (uint64_t)huge2m_nr_free()); pb_char(&b, '\n');
	pb_str(&b, "HugePages_Rsvd:  0\n");
	pb_str(&b, "HugePages_Surp:  0\n");
	pb_str(&b, "Hugepagesize:    "); pb_u64kib(&b, HUGE_2M_SIZE);
	pb_str(&b, "Hugetlb:         "); pb_u64kib(&b, (uint64_t)huge2m_nr_total() * HUGE_2M_SIZE);
	return (int)(sz - b.rem);
}

static int fill_mounts(char *buf, size_t sz)
{
	return (int)vfs_proc_mounts(buf, sz);
}

#include <kernel/board.h>
#include <kernel/pci.h>
#include <kernel/fs/procfs.h>
#include <kernel/fs/procreg.h>
#include <kernel/errno.h>
#include <kernel/csprng.h>
#include <kernel/tty/splash.h>
#include <kernel/init.h>

/* the reader's CLOCK_BOOTTIME, as Linux: suspend and its time namespace counted
 * (it was the tick count, behind both; LTP sysinfo03 compares the two) */
static int fill_uptime(char *buf, size_t sz)
{
	int64_t bs, bn;
	clock_boottime_caller(&bs, &bn);
	uint64_t secs = (uint64_t)bs;
	uint64_t centi = (uint64_t)bn / 10000000ULL;
	pb_t b = {buf, sz};
	pb_u64(&b, secs); pb_char(&b, '.'); pb_u64(&b, centi);
	pb_str(&b, " ");
	/* the second is what all CPUs idled, together */
	uint64_t idle = 0;
	for (int i = 0; i < smp_ncpus; i++) if (all_cpus[i]) idle += all_cpus[i]->idle_ticks;
	pb_u64(&b, idle / TIMER_HZ); pb_char(&b, '.');
	idle = idle % TIMER_HZ * 100 / TIMER_HZ;
	pb_char(&b, (char)('0' + idle / 10)); pb_char(&b, (char)('0' + idle % 10));
	pb_char(&b, '\n');
	return (int)(sz - b.rem);
}

/* user, nice, system and idle time of the CPUs from..to-1, in USER_HZ */
static void pb_cpu_times(pb_t *b, int from, int to)
{
	uint64_t us = 0, sy = 0, id = 0;
	for (int i = from; i < to; i++) {
		if (!all_cpus[i]) continue;
		us += all_cpus[i]->user_ticks;
		sy += all_cpus[i]->sys_ticks;
		id += all_cpus[i]->idle_ticks;
	}
	pb_u64(b, TICKS_USER(us)); pb_str(b, " 0 ");
	pb_u64(b, TICKS_USER(sy)); pb_str(b, " ");
	pb_u64(b, TICKS_USER(id)); pb_str(b, " 0 0 0 0 0 0\n");
}

static int fill_stat(char *buf, size_t sz)
{
	pb_t b = {buf, sz};
	pb_str(&b, "cpu  ");
	pb_cpu_times(&b, 0, smp_ncpus);
	for (int i = 0; i < smp_ncpus; i++) {
		pb_str(&b, "cpu"); pb_u64(&b, i); pb_str(&b, " ");
		pb_cpu_times(&b, i, i + 1);
	}
	{   /* intr: every interrupt taken, then each number's own, as Linux
		 * (the arch's rows of /proc/interrupts are in the total only) */
		uint64_t total = 0, h;
		for (int e = 0; e < KSTAT_ROWS; e++) total += kstat_sum(e);
		for (uint32_t irq = 0; irq < irq_slots(); irq++)
			for (int c = 0; c < smp_ncpus; c++) total += irq_stat(irq, c, &h);
		pb_str(&b, "intr "); pb_u64(&b, total);
		for (uint32_t irq = 0; irq < irq_slots(); irq++) {
			uint64_t n = 0;
			for (int c = 0; c < smp_ncpus; c++) n += irq_stat(irq, c, &h);
			pb_char(&b, ' '); pb_u64(&b, n);
		}
		pb_char(&b, '\n');
	}
	pb_str(&b, "ctxt "); pb_u64(&b, kstat_sum(KSTAT_CTXT)); pb_char(&b, '\n');
	{   /* boot epoch: ps STARTED = btime + starttime/CLK_TCK, vmstat reads it too.
		 * The wall clock less CLOCK_BOOTTIME, as Linux getboottime64: it was less
		 * the tick count, which falls behind the clock when ticks are lost (a
		 * guest), so btime + /proc/uptime ran seconds ahead of the time */
		int64_t sec, nsec;
		ranix_walltime(&sec, &nsec);
		uint64_t bt = clock_boottime_ns();
		int64_t boot = sec - (int64_t)(bt / 1000000000ULL) - (nsec < (int64_t)(bt % 1000000000ULL) ? 1 : 0);
		pb_str(&b, "btime "); pb_u64(&b, boot > 0 ? (uint64_t)boot : 0); pb_char(&b, '\n');
	}
	pb_str(&b, "processes "); pb_u64(&b, kstat_sum(KSTAT_FORKS)); pb_char(&b, '\n');   /* tasks created since boot */
	pb_str(&b, "procs_running "); pb_u64(&b, (uint64_t)sched_running_now()); pb_char(&b, '\n');
	pb_str(&b, "procs_blocked "); pb_u64(&b, (uint64_t)psi_nr_stalled(PSI_RES_IO)); pb_char(&b, '\n');
	return (int)(sz - b.rem);
}

static int fill_loadavg(char *buf, size_t sz)
{
	pb_t b = {buf, sz};
	for (int i = 0; i < 3; i++) {
		uint64_t v = (load_avg[i] + 1024 / 200) * 100 / 1024;   /* rounded, as Linux's FIXED_1/200 */
		pb_u64(&b, v / 100);
		pb_char(&b, '.');
		pb_char(&b, (char)('0' + v / 10 % 10));
		pb_char(&b, (char)('0' + v % 10));
		pb_char(&b, ' ');
	}
	pb_u64(&b, (uint64_t)sched_running_now());
	pb_char(&b, '/');
	pb_u64(&b, (uint64_t)task_nr_threads());          /* tasks that exist, not the pid table's size */
	pb_str(&b, " ");
	pb_u64(&b, (uint64_t)pid_ns_last_nr(current_pid_ns()));   /* the pid handed out last, as the reader numbers it */
	pb_char(&b, '\n');
	return (int)(sz - b.rem);
}

static void pb_u64_right(pb_t *b, uint64_t v, int width)
{
	int digits = 1;
	for (uint64_t t = v; t >= 10; t /= 10) digits++;
	while (width-- > digits) pb_char(b, ' ');
	pb_u64(b, v);
}

/* IRQ numbers are the arch's own (vectors on x86). A device line ends with how
 * it arrives and the name its driver registered, as Linux's; the rows after
 * them are the interrupts no device owns (kernel/kstat.c). */
static int fill_interrupts(char *buf, size_t sz)
{
	pb_t b = {buf, sz};
	int cpus = smp_ncpus < 32 ? smp_ncpus : 32;
	pb_str(&b, "    ");
	for (int c = 0; c < cpus; c++) {
		pb_str(&b, "       CPU");
		pb_u64(&b, (uint64_t)c);
	}
	pb_char(&b, '\n');
	for (uint32_t irq = 0; irq < irq_slots(); irq++) {
		uint64_t handler = 0, total = 0, off = 0;
		for (int c = 0; c < cpus; c++) total += irq_stat(irq, c, &handler);
		if (!handler && !total) continue;
		pb_u64_right(&b, irq, 3);
		pb_char(&b, ':');
		for (int c = 0; c < cpus; c++) {
			uint64_t unused;
			pb_u64_right(&b, irq_stat(irq, c, &unused), 11);
		}
		const char *chip = NULL, *name = irq_name(irq, 0, &chip);
		if (!name && handler) name = ksym_lookup(handler, &off);
		pb_str(&b, "  ");
		pb_str(&b, handler ? (chip ? chip : "IRQ") : "none");
		pb_str(&b, "      ");
		pb_str(&b, name ? name : "unhandled");
		for (int n = 1; (name = irq_name(irq, n, NULL)) != NULL; n++) { pb_str(&b, ", "); pb_str(&b, name); }
		pb_char(&b, '\n');
	}
	for (int e = 0; kstat_row(e); e++) {
		pb_str(&b, kstat_row(e));
		pb_char(&b, ':');
		for (int c = 0; c < cpus; c++) pb_u64_right(&b, kstat_cpu(e, c), 11);
		pb_str(&b, "   ");
		pb_str(&b, kstat_row_desc(e));
		pb_char(&b, '\n');
	}
	return (int)(sz - b.rem);
}

/* ── per-process fill callbacks ──────────────────────────────── */

/* Returns a pinned process (proc_get); every caller must proc_put it. */
static process_t *find_proc(int pid)
{
	return proc_get((pid_t)pid);
}

/* Address-space size in bytes: sum of mapped VMA extents. With no per-page
 * present accounting this is our best VmSize/RSS proxy (Linux RSS counts
 * resident pages; here everything mapped is treated resident). */
/* What procfs reports of a task's address space, read with the space pinned
 * (proc_get_vm: an exiting task's p->vm turns NULL and its space may be freed
 * meanwhile) and its VMA list walked under fault_lock. Reading p->vm in place
 * panicked the kernel when a /proc/PID/maps read met the exit. */
typedef struct {
	uint64_t vm, rss, lck, swap, brk, start_brk, grow_scans, grow_kb, pte, pte_empty;
	uint64_t data, stack, text, lib;   /* of vm: proc(5)'s VmData, VmStk, VmExe, VmLib */
	int      has;   /* the task had an address space */
} proc_vmst_t;

static void proc_vm_stats(process_t *p, proc_vmst_t *s, int want_swap)
{
	memset(s, 0, sizeof(*s));
	vm_space_t *vs = p ? proc_get_vm(p->pid) : NULL;
	if (!vs) return;
	s->has = 1;
	uint64_t lf = spin_lock_irq(&vs->fault_lock);
	for (vma_t *v = vs->vmas; v; v = v->next) {
		s->vm += v->size;
		if (v->flags & VMA_LOCKED) s->lck += v->size;
		if (v->flags & VMA_GROWSDOWN) s->stack += v->size;
		else if ((v->flags & (VMA_WRITE | VMA_SHARED)) == VMA_WRITE) s->data += v->size;
		else if (v->flags & VMA_EXEC && !(v->flags & VMA_WRITE))   /* the heap starts behind the program */
			*(v->vaddr < vs->start_brk ? &s->text : &s->lib) += v->size;
	}
	long n = vs->rss - vs->pt_charged;   /* resident: what it was charged for, less its page tables */
	s->rss = n > 0 ? (uint64_t)n : 0;
	s->brk = vs->brk;
	s->start_brk = vs->start_brk;
	arch_vm_table_stats(vs, &s->pte, &s->pte_empty);
	s->grow_scans = vs->leak_streak;   /* Ranix leak scan: scans in a row it grew at, and by how much */
	s->grow_kb = vs->leak_streak && vs->leak_last > vs->leak_from ? (uint64_t)(vs->leak_last - vs->leak_from) >> 10 : 0;
	spin_unlock_irq(&vs->fault_lock, lf);
	if (want_swap) s->swap = swap_vm_bytes(vs);   /* takes fault_lock itself */
	vm_destroy(vs);
}

/* Resident: what the space was charged for (pages faulted in or allocated up front),
 * less its page tables. Reserved but untouched ranges cost nothing and count nothing. */
static uint64_t proc_rss_bytes(process_t *p)
{
	proc_vmst_t s;
	proc_vm_stats(p, &s, 0);
	return s.rss;
}

/* "NStgid:" / "NSpid:" lines (Linux): the task's number in each pid namespace
 * from the reader's own down to the task's, tab-separated. A sandboxed task
 * (Chromium's renderer) shows two or more. */
static void pb_ns_ids(pb_t *b, const char *label, process_t *t)
{
	/* pidnrs[] runs from the initial namespace (0) to the task's own */
	pid_namespace_t *mine = current_pid_ns();
	int from = 0;
	for (int i = 0; i < t->pid_levels; i++)
		if (t->pidnrs[i].ns == mine) { from = i; break; }
	pb_str(b, label);
	if (t->pid_levels == 0) { pb_char(b, '\t'); pb_u64(b, (uint64_t)t->pid); }
	for (int i = from; i < t->pid_levels; i++) {
		pb_char(b, '\t');
		pb_u64(b, (uint64_t)t->pidnrs[i].nr);
	}
	pb_char(b, '\n');
}

/* 'T' for a task in a job-control stop, 't' in a ptrace stop, else 0 (Linux
 * task_state_array): it sleeps there, but on no event of its own. */
static char proc_stop_char(const process_t *p)
{
	if (p->state != PROC_SLEEPING) return 0;
	return p->ptrace_stop ? 't' : p->job_stopped ? 'T' : 0;
}

/* The CPUs a task may use, as Linux prints a mask: hex in groups of 32 CPUs, the
 * highest first, as wide as the CPUs there are; and as a list of ranges. */
static void pb_cpumask(pb_t *b, const task_cpus_t *m)
{
	static const char hx[] = "0123456789abcdef";
	for (int i = (smp_ncpus + 3) / 4 - 1; i >= 0; i--) {
		int v = 0;
		for (int cpu = i * 4; cpu < i * 4 + 4 && cpu < smp_ncpus; cpu++)
			v |= task_cpus_allows(m, cpu) << (cpu % 4);
		pb_char(b, hx[v]);
		if (i && i % 8 == 0) pb_char(b, ',');
	}
}

static void pb_cpulist(pb_t *b, const task_cpus_t *m)
{
	const char *sep = "";
	for (int cpu = 0; cpu < smp_ncpus; cpu++) {
		if (!task_cpus_allows(m, cpu)) continue;
		int last = cpu;
		while (last + 1 < smp_ncpus && task_cpus_allows(m, last + 1)) last++;
		pb_str(b, sep); pb_u64(b, (uint64_t)cpu);
		if (last > cpu) { pb_char(b, '-'); pb_u64(b, (uint64_t)last); }
		sep = ",";
		cpu = last;
	}
}

/* A task, group or session as the reader's own pid namespace numbers it, 0 when it is not
 * in there: ps in a container goes by these. */
static uint64_t reader_nr(pid_t global) { return global > 0 ? (uint64_t)pid_to_user(global) : 0; }

static int fill_proc_status(char *buf, size_t sz, int pid)
{
	process_t *p = find_proc(pid);
	pb_t b = {buf, sz};
	if (!p) { pb_str(&b, "Name:\t(gone)\n"); return (int)(sz - b.rem); }
	pb_str(&b, "Name:\t"); pb_str(&b, p->name); pb_char(&b, '\n');
	const char *st = proc_stop_char(p) == 'T' ? "T (stopped)"
	               : proc_stop_char(p) == 't' ? "t (tracing stop)"
	               : (p->state == PROC_SLEEPING) ? "S (sleeping)"
	               : (p->state == PROC_ZOMBIE || p->state == PROC_DEAD) ? "Z (zombie)"
	               : "R (running)";
	pb_str(&b, "State:\t"); pb_str(&b, st); pb_char(&b, '\n');
	pb_str(&b, "Tgid:\t"); pb_u64(&b, reader_nr(p->tgid ? p->tgid : p->pid)); pb_char(&b, '\n');
	pb_str(&b, "Pid:\t");  pb_u64(&b, reader_nr(p->pid)); pb_char(&b, '\n');
	pb_str(&b, "PPid:\t"); pb_u64(&b, reader_nr(p->ppid)); pb_char(&b, '\n');
	process_t *leader = find_proc(p->tgid ? p->tgid : p->pid);
	pb_ns_ids(&b, "NStgid:", leader ? leader : p);
	pb_ns_ids(&b, "NSpid:", p);
	if (leader) proc_put(leader);
	pb_str(&b, "TracerPid:\t"); pb_u64(&b, reader_nr(p->tracer)); pb_char(&b, '\n');
	pb_str(&b, "PtraceStop:\t"); pb_u64(&b, (uint64_t)p->ptrace_stop); pb_char(&b, ' ');
	pb_u64(&b, (uint64_t)p->ptrace_stop_reported); pb_char(&b, ' ');
	pb_u64(&b, (uint64_t)p->ptrace_in_syscall); pb_char(&b, ' ');
	pb_u64(&b, (uint64_t)p->ptrace_opts); pb_char(&b, '\n');
	pb_str(&b, "Uid:\t");
	pb_u64(&b, p->uid);  pb_char(&b, '\t');
	pb_u64(&b, p->euid); pb_char(&b, '\t');
	pb_u64(&b, p->suid); pb_char(&b, '\t');
	pb_u64(&b, task_fsuid(p)); pb_char(&b, '\n');
	pb_str(&b, "Gid:\t");
	pb_u64(&b, p->gid);  pb_char(&b, '\t');
	pb_u64(&b, p->egid); pb_char(&b, '\t');
	pb_u64(&b, p->sgid); pb_char(&b, '\t');
	pb_u64(&b, task_fsgid(p)); pb_char(&b, '\n');
	/* each group followed by a space, as Linux prints it (crashpad's parser
	 * insists: "format error: unrecognized Groups format") */
	pb_str(&b, "Groups:\t");
	group_list_t *gl = groups_get(p);
	for (int i = 0; gl && i < gl->n; i++) {
		pb_u64(&b, gl->gid[i]);
		pb_char(&b, ' ');
	}
	groups_put(gl);
	pb_char(&b, '\n');
	proc_vmst_t vst;
	proc_vm_stats(p, &vst, 1);
	uint64_t vm_kb = vst.vm / 1024;
	uint64_t swap_b = vst.swap;   /* swapped pages stay charged */
	uint64_t rss_b = vst.rss;
	uint64_t rss_kb = (rss_b > swap_b ? rss_b - swap_b : 0) / 1024;
	pb_str(&b, "VmPeak:\t"); pb_u64(&b, vm_kb); pb_str(&b, " kB\n");
	pb_str(&b, "VmSize:\t"); pb_u64(&b, vm_kb); pb_str(&b, " kB\n");
	pb_str(&b, "VmHWM:\t");  pb_u64(&b, rss_kb); pb_str(&b, " kB\n");
	pb_str(&b, "VmRSS:\t");  pb_u64(&b, rss_kb); pb_str(&b, " kB\n");
	if (vst.has) {   /* Ranix leak scan: scans in a row it grew at, and by how much */
		pb_str(&b, "VmGrowthScans:\t"); pb_u64(&b, vst.grow_scans); pb_char(&b, '\n');
		pb_str(&b, "VmGrowthKB:\t"); pb_u64(&b, vst.grow_kb); pb_char(&b, '\n');
	}
	pb_str(&b, "VmLck:\t");  pb_u64(&b, vst.lck / 1024); pb_str(&b, " kB\n");
	pb_str(&b, "VmData:\t"); pb_u64(&b, vst.data / 1024); pb_str(&b, " kB\n");
	pb_str(&b, "VmStk:\t");  pb_u64(&b, vst.stack / 1024); pb_str(&b, " kB\n");
	pb_str(&b, "VmExe:\t");  pb_u64(&b, vst.text / 1024); pb_str(&b, " kB\n");
	pb_str(&b, "VmLib:\t");  pb_u64(&b, vst.lib / 1024); pb_str(&b, " kB\n");
	pb_str(&b, "VmPTE:\t");  pb_u64(&b, vst.pte * (PAGE_SIZE / 1024)); pb_str(&b, " kB\n");
	pb_str(&b, "VmSwap:\t"); pb_u64(&b, swap_b / 1024); pb_str(&b, " kB\n");
	pb_str(&b, "Threads:\t"); pb_u64(&b, (uint64_t)proc_thread_count(p->tgid)); pb_char(&b, '\n');
	uint64_t sigign = 0, sigcgt = 0;
	uint64_t slf = spin_lock_irq(&sched_lock);   /* its exec and its exit let go of the table under this */
	for (int _i = 0; p->sighand && _i < NSIG; _i++) {
		void *h = (void *)p->sighand->actions[_i].sa_handler;
		if ((uintptr_t)h == 1) sigign |= SIG_BIT(_i + 1);
		else if (h)            sigcgt |= SIG_BIT(_i + 1);
	}
	spin_unlock_irq(&sched_lock, slf);
	pb_str(&b, "SigPnd:\t"); pb_hex16(&b, p->sig_pending); pb_char(&b, '\n');
	pb_str(&b, "SigBlk:\t"); pb_hex16(&b, p->sig_mask & ~p->sig_waits);    pb_char(&b, '\n');
	pb_str(&b, "SigIgn:\t"); pb_hex16(&b, sigign);         pb_char(&b, '\n');
	pb_str(&b, "SigCgt:\t"); pb_hex16(&b, sigcgt);         pb_char(&b, '\n');
	pb_str(&b, "CapInh:\t"); pb_hex16(&b, p->cap_inheritable); pb_char(&b, '\n');
	pb_str(&b, "CapPrm:\t"); pb_hex16(&b, p->cap_permitted);   pb_char(&b, '\n');
	pb_str(&b, "CapEff:\t"); pb_hex16(&b, p->cap_effective);   pb_char(&b, '\n');
	/* bounding set: caps 0-40, none is ever dropped (see PR_CAPBSET_DROP) */
	pb_str(&b, "CapBnd:\t"); pb_hex16(&b, (1ULL << 41) - 1);  pb_char(&b, '\n');
	pb_str(&b, "CapAmb:\t"); pb_hex16(&b, p->cap_ambient);     pb_char(&b, '\n');
	/* Linux's next line: what prctl(PR_SET_NO_NEW_PRIVS) set (LTP prctl06) */
	pb_str(&b, "NoNewPrivs:\t"); pb_u64(&b, p->no_new_privs ? 1 : 0); pb_char(&b, '\n');
	pb_str(&b, "Seccomp:\t"); pb_u64(&b, (uint64_t)p->seccomp_mode); pb_char(&b, '\n');
	task_cpus_t cpus;
	task_affinity_read(p, &cpus);
	pb_str(&b, "Cpus_allowed:\t");      pb_cpumask(&b, &cpus); pb_char(&b, '\n');
	pb_str(&b, "Cpus_allowed_list:\t"); pb_cpulist(&b, &cpus); pb_char(&b, '\n');
	/* this task's own, in the process's directory too (Linux) */
	pb_str(&b, "voluntary_ctxt_switches:\t");    pb_u64(&b, p->nvcsw);  pb_char(&b, '\n');
	pb_str(&b, "nonvoluntary_ctxt_switches:\t"); pb_u64(&b, p->nivcsw); pb_char(&b, '\n');
	proc_put(p);
	return (int)(sz - b.rem);
}

/* thread: the file is task/TID/stat, which counts that thread alone. The process's
 * directory counts the whole group, its ended threads included, whichever thread
 * the directory is named by. */
static int fill_proc_stat(char *buf, size_t sz, int pid, int thread)
{
	process_t *p = find_proc(pid);
	pb_t b = {buf, sz};
	if (!p) { pb_u64(&b, (uint64_t)pid); pb_str(&b, " (gone) Z 0\n"); return (int)(sz - b.rem); }
	/* /proc/PID/stat: the fields ps/top actually read (state, pgrp, session,
	 * nice, num_threads, vsize, rss) carry real values; the rest stay 0. */
	char st = proc_stop_char(p) ? proc_stop_char(p)
	        : (p->state == PROC_SLEEPING) ? 'S'
	        : (p->state == PROC_ZOMBIE)   ? 'Z'
	        : (p->state == PROC_DEAD)     ? 'X' : 'R';
	int prio = (p->rt_priority > 0) ? -(1 + p->rt_priority) : 20 + p->nice;
	pb_u64(&b, reader_nr(p->pid)); pb_str(&b, " ("); pb_str(&b, p->name); pb_str(&b, ") ");
	pb_char(&b, st); pb_char(&b, ' ');                          /* 3: state */
	pb_u64(&b, reader_nr(p->ppid)); pb_char(&b, ' ');            /* 4: ppid */
	pb_u64(&b, reader_nr(p->pgrp)); pb_char(&b, ' ');            /* 5: pgrp */
	pb_u64(&b, reader_nr(p->sid)); pb_char(&b, ' ');            /* 6: session */
	uint32_t tty = 0;
	pid_t fg = -1;
	uint64_t f = spin_lock_irq(&sched_lock);                    /* a hangup takes the terminal away under it */
	void *ctty = __atomic_load_n(&p->ctty, __ATOMIC_RELAXED);   /* setsid(2) clears both without the lock: read each once */
	const vfs_fops_t *fops = __atomic_load_n(&p->ctty_fops, __ATOMIC_RELAXED);
	if (ctty && fops && fops->ctty_info) fops->ctty_info(ctty, &tty, &fg);
	spin_unlock_irq(&sched_lock, f);
	pb_u64(&b, tty);               pb_char(&b, ' ');            /* 7: tty_nr, 0 for none */
	pb_i64(&b, fg > 0 ? (int64_t)reader_nr(fg) : fg); pb_char(&b, ' ');            /* 8: tpgid */
	/* 9: flags. PF_KTHREAD is how systemd (is_kernel_thread), ps and pkill
	 * tell a kernel thread: without it systemd-shutdown sent SIGKILL to
	 * net_rx, usbd, ext2_flush... and waited for them, and Casper never
	 * powered off. */
	pb_u64(&b, p->kthread ? 0x00200000u : 0); pb_char(&b, ' ');
	uint64_t c[7];
	proc_rusage_counts(p, thread, c, NULL);
	/* 10-13: minflt cminflt majflt cmajflt */
	pb_u64(&b, c[0]);        pb_char(&b, ' ');
	pb_u64(&b, p->cmin_flt); pb_char(&b, ' ');
	pb_u64(&b, c[1]);        pb_char(&b, ' ');
	pb_u64(&b, p->cmaj_flt); pb_char(&b, ' ');
	pb_u64(&b, TICKS_USER(c[5])); pb_char(&b, ' ');                         /* 14: utime  */
	pb_u64(&b, TICKS_USER(c[6])); pb_char(&b, ' ');                         /* 15: stime  */
	pb_u64(&b, TICKS_USER(p->cutime_ticks)); pb_char(&b, ' ');              /* 16: cutime */
	pb_u64(&b, TICKS_USER(p->cstime_ticks)); pb_char(&b, ' ');              /* 17: cstime */
	if (prio < 0) { pb_char(&b, '-'); pb_u64(&b, (uint64_t)(-prio)); }       else pb_u64(&b, (uint64_t)prio);
	pb_char(&b, ' ');                                           /* 18: priority */
	if (p->nice < 0) { pb_char(&b, '-'); pb_u64(&b, (uint64_t)(-p->nice)); } else pb_u64(&b, (uint64_t)p->nice);
	pb_char(&b, ' ');                                           /* 19: nice */
	pb_u64(&b, (uint64_t)proc_thread_count(p->tgid)); pb_char(&b, ' ');  /* 20: num_threads */
	proc_vmst_t vs;
	proc_vm_stats(p, &vs, 0);
	pb_str(&b, "0 ");                                           /* 21: itrealvalue */
	{   /* 22: starttime, USER_HZ ticks since boot on CLOCK_BOOTTIME as the reader
	     * sees it (Linux: timens_add_boottime_ns(start_boottime)), as /proc/uptime is */
		int64_t st = (int64_t)p->start_boot_ns + timens_offset_ns(7 /* CLOCK_BOOTTIME */);
		pb_u64(&b, st > 0 ? (uint64_t)st / (1000000000ULL / USER_HZ) : 0); pb_char(&b, ' ');
	}
	pb_u64(&b, vs.vm); pb_char(&b, ' ');    /* 23: vsize (bytes) */
	pb_u64(&b, vs.rss / PAGE_SIZE); pb_char(&b, ' '); /* 24: rss (pages) */
	pb_str(&b, "0 0 0 0 0 0 0 0 0 0 0 0 0 0 ");               /* 25-38 */
	pb_u64(&b, (uint64_t)p->last_cpu); pb_char(&b, ' ');       /* 39: processor */
	pb_u64(&b, (uint64_t)p->rt_priority); pb_char(&b, ' ');    /* 40: rt_priority */
	pb_u64(&b, (uint64_t)p->sched_policy); pb_char(&b, ' ');   /* 41: policy */
	pb_str(&b, "0 0 0 0 0 ");                                  /* 42-46 */
	/* 47: start_brk, the lowest break brk(2) accepts (a C library may have
	 * moved the break before main: brk(0) is not it). Linux shows it to a
	 * reader that may trace the task, 0 to others. */
	pb_u64(&b, vs.start_brk && proc_may_access(pid) ? vs.start_brk : 0);
	pb_str(&b, " 0 0 0 0 0\n");                                  /* 48-52 */
	proc_put(p);
	return (int)(sz - b.rem);
}

/* /proc/PID/io, as Linux's do_io_accounting: a thread's own, or the process's
 * with its ended threads and the children it has waited for */
static int fill_proc_io(char *buf, size_t sz, int pid, int thread)
{
	process_t *p = find_proc(pid);
	if (!p) return 0;
	task_io_t io;
	proc_rusage_counts(p, thread, NULL, &io);
	if (!thread) task_io_add(&io, &p->cio);
	proc_put(p);
	const struct { const char *name; uint64_t v; } rows[] = {
		{ "rchar: ", io.rchar }, { "wchar: ", io.wchar }, { "syscr: ", io.syscr }, { "syscw: ", io.syscw },
		{ "read_bytes: ", io.read_bytes }, { "write_bytes: ", io.write_bytes },
		{ "cancelled_write_bytes: ", io.cancelled },
	};
	pb_t b = {buf, sz};
	for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) {
		pb_str(&b, rows[i].name); pb_u64(&b, rows[i].v); pb_char(&b, '\n');
	}
	return (int)(sz - b.rem);
}

/* /proc/PID/auxv — the auxiliary vector its image started with, binary. */
static int fill_proc_auxv(char *buf, size_t sz, int pid)
{
	if (!proc_may_access(pid)) return 0;
	process_t *p = find_proc(pid);
	if (!p) return 0;
	size_t n = p->saved_auxv_len;
	if (n > sz) n = sz;
	memcpy(buf, p->saved_auxv, n);
	proc_put(p);
	return (int)n;
}

/* /proc/PID/statm — size resident shared text lib data dt, all in pages. */
/* What a task is blocked in: "nr arg0 arg1 arg2", or "running" in user mode. */
static int fill_proc_syscall(char *buf, size_t sz, int pid)
{
	process_t *p = find_proc(pid);
	pb_t b = {buf, sz};
	process_t *me = task_current();
	if (!p) return 0;
	(void)me;
	{   /* the caller may trace it: procfs_file_read checked */
		arch_context_t *c = p->uctx;
		if (!p->in_syscall || !c) {
			pb_str(&b, "running\n");
		} else {
			pb_u64(&b, (uint64_t)p->last_syscall);     pb_char(&b, ' ');
			pb_u64(&b, (uint64_t)CTX_SYSCALL_ARG0(c)); pb_char(&b, ' ');
			pb_u64(&b, (uint64_t)CTX_SYSCALL_ARG1(c)); pb_char(&b, ' ');
			pb_u64(&b, (uint64_t)CTX_SYSCALL_ARG2(c)); pb_char(&b, '\n');
		}
	}
	proc_put(p);
	return (int)(sz - b.rem);
}

/* /proc/PID/stack: where the task is in the kernel, a return address a line,
 * as Linux's "[<0>] name+off/size" (the address itself hidden as there; the
 * size is not kept here, so 0). Only a task off its CPU has a saved frame: a
 * running one shows nothing, as Linux shows no more than it can trust. */
static int fill_proc_stack(char *buf, size_t sz, int pid)
{
	process_t *p = find_proc(pid);
	pb_t b = {buf, sz};
	if (!p) return 0;
	uint64_t pcs[32];
	int n = task_backtrace(p, pcs, 32);
	for (int i = 0; i < n; i++) {
		uint64_t off = 0;
		const char *s = ksym_lookup(pcs[i], &off);
		pb_str(&b, "[<0>] ");
		if (s) { pb_str(&b, s); pb_str(&b, "+0x"); pb_hexmin(&b, off); pb_str(&b, "/0x0\n"); }
		else   { pb_str(&b, "0x"); pb_hexmin(&b, pcs[i]); pb_char(&b, '\n'); }
	}
	proc_put(p);
	return (int)(sz - b.rem);
}

static int fill_proc_statm(char *buf, size_t sz, int pid)
{
	process_t *p = find_proc(pid);
	pb_t b = {buf, sz};
	proc_vmst_t vst;
	proc_vm_stats(p, &vst, 0);
	uint64_t vmpg = vst.vm / PAGE_SIZE;
	uint64_t size = vmpg ? vmpg : (vst.brk ? vst.brk / PAGE_SIZE : 64);
	/* resident: the pages this space was charged for, not what it reserved; a
	 * browser reserving terabytes for its sandbox is not using them */
	uint64_t res  = p ? vst.rss / PAGE_SIZE : size;
	pb_u64(&b, size);                  pb_char(&b, ' ');   /* size     */
	pb_u64(&b, res);                   pb_str(&b, " 0 ");   /* resident shared */
	pb_u64(&b, vst.text / PAGE_SIZE);  pb_str(&b, " 0 ");   /* text lib */
	pb_u64(&b, (vst.data + vst.stack) / PAGE_SIZE); pb_str(&b, " 0\n"); /* data dt */
	if (p) proc_put(p);
	return (int)(sz - b.rem);
}

static int fill_cmdline(char *buf, size_t sz)
{
	const char *cl = cmdline_str();
	size_t n = strlen(cl);
	if (n >= sz) n = sz - 1;
	memcpy(buf, cl, n);
	buf[n++] = '\n';
	return (int)n;
}

static int fill_proc_cmdline(char *buf, size_t sz, int pid)
{
	process_t *p = find_proc(pid);
	if (!p) return 0;
	pb_t b = {buf, sz};
	uint32_t n = proc_get_cmdline(p, buf, sz);
	if (n) {
		b.rem -= n;
	} else {
		/* kernel threads and not-yet-exec'd tasks have no argv: Linux emits the
		 * comm in [brackets]; keep the bare comm so ps still labels them. */
		pb_str(&b, p->name);
		pb_char(&b, '\0');
	}
	proc_put(p);
	return (int)(sz - b.rem);
}

static int fill_proc_comm(char *buf, size_t sz, int pid)
{
	process_t *p = find_proc(pid);
	if (!p) return 0;
	pb_t b = {buf, sz};
	pb_str(&b, p->name);
	pb_char(&b, '\n');
	proc_put(p);
	return (int)(sz - b.rem);
}

/* /proc/ioports and /proc/iomem: the platform's ranges (arch_ioports_each, the
 * RAM map) and every PCI function's BARs, by address, a BAR inside a window
 * one level in, "start-end : name" as Linux prints a resource tree (4 hex
 * digits for ports, 8 at least for memory). Addresses are 0 for anyone but
 * CAP_SYS_ADMIN, as Linux since 4.19 (they place the kernel and the devices). */
#define RES_MAX 160
typedef struct { uint64_t s, e; char name[20]; int depth, window; } res_ent_t;
typedef struct { res_ent_t *v; int n; } res_list_t;

static void res_add(res_list_t *l, uint64_t s, uint64_t e, const char *name, int depth, int window)
{
	if (l->n >= RES_MAX) return;
	res_ent_t *r = &l->v[l->n++];
	r->s = s; r->e = e; r->depth = depth; r->window = window;
	size_t k = 0;
	while (name[k] && k < sizeof r->name - 1) { r->name[k] = name[k]; k++; }
	r->name[k] = 0;
}

static void res_port_cb(uint32_t s, uint32_t e, const char *name, int depth, void *ud)
{
	res_add(ud, s, e, name, depth, depth == 0 && !strncmp(name, "PCI Bus", 7));
}

static void res_ram_cb(uint64_t base, uint64_t size, void *ud)
{
	res_add(ud, base, base + size - 1, "System RAM", 0, 0);
}

/* the kernel image under System RAM, as Linux lists it: what MemTotal leaves out */
static void res_kernel_image(res_list_t *l)
{
	const struct { const char *name; uint64_t s, e; } part[] = {
		{ "Kernel code",   (uint64_t)(uintptr_t)&__kernel_phys_start,      (uint64_t)(uintptr_t)&__kernel_rodata_phys },
		{ "Kernel rodata", (uint64_t)(uintptr_t)&__kernel_rodata_phys,     (uint64_t)(uintptr_t)&__kernel_rodata_phys_end },
		{ "Kernel data",   (uint64_t)(uintptr_t)&__kernel_rodata_phys_end, (uint64_t)(uintptr_t)&__kernel_bss_phys },
		{ "Kernel bss",    (uint64_t)(uintptr_t)&__kernel_bss_phys,        (uint64_t)(uintptr_t)&__kernel_phys_end },
	};
	for (unsigned i = 0; i < sizeof part / sizeof part[0]; i++)
		if (part[i].e > part[i].s) res_add(l, part[i].s, part[i].e - 1, part[i].name, 1, 0);
}

static int fill_resources(char *buf, size_t sz, int ports)
{
	res_list_t l = { kmalloc(RES_MAX * sizeof(res_ent_t)), 0 };
	if (!l.v) return 0;
	if (ports) arch_ioports_each(res_port_cb, &l);
	else {
		board_foreach_mem_region(res_ram_cb, &l);
		res_kernel_image(&l);
	}
	for (int i = 0; i < pci_func_count(); i++) {
		uint8_t pb, pd, pf;
		if (pci_func_at(i, &pb, &pd, &pf, NULL, NULL)) break;
		char nm[13] = "0000:00:00.0";
		const char *h = "0123456789abcdef";
		nm[5] = h[pb >> 4]; nm[6] = h[pb & 15]; nm[8] = h[pd >> 4]; nm[9] = h[pd & 15]; nm[11] = (char)('0' + pf);
		for (int r = 0; r < PCI_NUM_RES; r++) {
			uint64_t st, size; uint32_t fl;
			if (pci_func_resource(i, r, &st, &size, &fl) || !size) continue;
			if (!!(fl & PCI_RES_IO) != ports) continue;
			int depth = 0;
			for (int w = 0; w < l.n; w++)
				if (l.v[w].window && st >= l.v[w].s && st + size - 1 <= l.v[w].e) depth = 1;
			res_add(&l, st, st + size - 1, nm, depth, 0);
		}
	}
	/* by start, a window before what is in it */
	for (int i = 1; i < l.n; i++)
		for (int j = i; j > 0 && (l.v[j - 1].s > l.v[j].s ||
		                          (l.v[j - 1].s == l.v[j].s && l.v[j - 1].depth > l.v[j].depth)); j--) {
			res_ent_t t = l.v[j]; l.v[j] = l.v[j - 1]; l.v[j - 1] = t;
		}
	int show = capable_task(task_current(), CAP_SYS_ADMIN);
	pb_t b = { buf, sz };
	for (int i = 0; i < l.n; i++) {
		char hex[17];
		for (int d = 0; d < l.v[i].depth; d++) pb_str(&b, "  ");
		for (int k = 0; k < 2; k++) {
			uint64_t x = show ? (k ? l.v[i].e : l.v[i].s) : 0;
			int min = ports ? 4 : 8, hi = 16;
			hex[16] = 0;
			do { hex[--hi] = "0123456789abcdef"[x & 15]; x >>= 4; } while (x || hi > 16 - min);
			pb_str(&b, hex + hi);
			if (!k) pb_char(&b, '-');
		}
		pb_str(&b, " : ");
		pb_str(&b, l.v[i].name);
		pb_char(&b, '\n');
	}
	kfree(l.v);
	return (int)(sz - b.rem);
}

static int fill_proc_filesystems(char *buf, size_t sz)
{
	pb_t b = {buf, sz};
	for (int i = 0; ; i++) {
		const char *name = vfs_fstype_name(i);
		if (!name) break;
		if (!(vfs_fstype_props(name) & FS_ON_DISK)) pb_str(&b, "nodev");
		pb_char(&b, '\t');
		pb_str(&b, name);
		pb_char(&b, '\n');
	}
	return (int)(sz - b.rem);
}

/* A VMA's maps line: start-end perms offset dev:ino path, addresses as
 * Linux's %08lx (at least 8 hex digits, no more padding) */
static void pb_addr(pb_t *b, uint64_t x)
{
	char hex[17]; int hi = 16;
	hex[16] = '\0';
	do { hex[--hi] = "0123456789abcdef"[x & 0xf]; x >>= 4; } while (x || hi > 8);
	pb_str(b, hex + hi);
}

/* The name Linux gives a region without a file, or NULL */
static const char *vma_name(const vm_space_t *vs, const vma_t *v)
{
	uint64_t end = v->vaddr + v->size;
	if (v->flags & VMA_VDSO) return (v->flags & VMA_NOWRITE) ? "[vvar]" : "[vdso]";
	if (vs->stack_top && v->vaddr < vs->stack_top && end >= vs->stack_top) return "[stack]";
	if (v->vaddr < vs->brk && end > vs->start_brk) return "[heap]";
	return NULL;
}

/* the path column: Linux pads the line, col characters so far, to 73 */
static void pb_maps_path(pb_t *b, int col, const char *path)
{
	for (; col < 73; col++) pb_char(b, ' ');
	pb_char(b, ' ');
	pb_str(b, path);
}

static int hex_width(uint64_t x)
{
	int n = 0;
	for (; x; x >>= 4) n++;
	return n < 8 ? 8 : n;
}

static void pb_maps_line(pb_t *b, const vm_space_t *vs, const vma_t *v)
{
	int addrs = hex_width(v->vaddr) + 1 + hex_width(v->vaddr + v->size);
	pb_addr(b, v->vaddr); pb_char(b, '-'); pb_addr(b, v->vaddr + v->size); pb_char(b, ' ');
	pb_char(b, (v->flags & VMA_READ)  ? 'r' : '-');
	pb_char(b, (v->flags & VMA_WRITE) ? 'w' : '-');
	pb_char(b, (v->flags & VMA_EXEC)  ? 'x' : '-');
	pb_char(b, (v->flags & VMA_SHARED) ? 's' : 'p');
	/* a file's region names the file, as Linux: offset, device, inode, path
	 * (the path from column 74). Tools find a program's and a library's
	 * pages this way: gdb, perf, sanitizers, LTP landlock04's ".so" rules.
	 * Every line used to say "00000000 00:00 0". */
	const vfs_file_t *f = v->file;
	if (!f || !f->inode) {
		const char *name = vma_name(vs, v);
		pb_str(b, " 00000000 00:00 0");
		if (name) pb_maps_path(b, addrs + 5 + 17, name);
		pb_char(b, '\n');
		return;
	}
	char hex[17]; int hi = 16; uint64_t off = v->pgoff;
	hex[16] = '\0';
	do { hex[--hi] = "0123456789abcdef"[off & 0xf]; off >>= 4; } while (off || hi > 8);
	pb_char(b, ' '); pb_str(b, hex + hi);
	pb_str(b, " 00:");
	pb_char(b, "0123456789abcdef"[(f->sdev >> 4) & 0xf]);
	pb_char(b, "0123456789abcdef"[f->sdev & 0xf]);
	pb_char(b, ' ');
	char num[24]; int ni = 23; uint64_t ino = f->inode->ino;
	num[23] = '\0';
	do { num[--ni] = (char)('0' + ino % 10); ino /= 10; } while (ino);
	pb_str(b, num + ni);
	const char *name = f->lpath ? f->lpath : f->path;
	if (name[0]) pb_maps_path(b, addrs + 1 + 4 + 1 + (16 - hi) + 1 + 5 + 1 + (23 - ni), name);
	pb_char(b, '\n');
}

static int fill_proc_maps(char *buf, size_t sz, int pid)
{
	pb_t b = {buf, sz};
	if (!proc_may_access(pid)) return (int)(sz - b.rem);   /* ptrace gate; empty on denial */
	process_t *p = find_proc(pid);
	vm_space_t *vs = p ? proc_get_vm(p->pid) : NULL;   /* pinned: see proc_vm_stats */
	if (p) proc_put(p);
	if (!vs) return (int)(sz - b.rem);
	/* under the space's fault_lock: a sibling's munmap frees what it walks */
	uint64_t lf = spin_lock_irq(&vs->fault_lock);
	for (vma_t *v = vs->vmas; v && b.rem; v = v->next) pb_maps_line(&b, vs, v);
	spin_unlock_irq(&vs->fault_lock, lf);
	vm_destroy(vs);
	return (int)(sz - b.rem);
}

/* What a VMA holds: its pages in memory and out on swap, from its page table
 * (vs->fault_lock held). A page the kernel may not take (VM_NOFREE: a device
 * or framebuffer mapping) is not counted, as Linux leaves VM_PFNMAP out. */
typedef struct { uint64_t rss, swap; } smaps_count_t;

static smaps_count_t smaps_count(vm_space_t *vs, const vma_t *v)
{
	smaps_count_t c = {0, 0};
	uint64_t va = v->vaddr, end = v->vaddr + v->size;
	if (v->flags & (VMA_HUGE | VMA_HUGE_1G)) return c;   /* hugetlb: not in Rss (Linux: *_Hugetlb) */
	while (va < end) {
		const uint64_t *pte = arch_pte_next(vs, &va, end);
		if (!pte) break;
		if (swp_pte_is(*pte)) c.swap += PAGE_SIZE;
		else if (arch_pte_page(*pte)) c.rss += PAGE_SIZE;
		va += PAGE_SIZE;
	}
	return c;
}

/* Linux's "%-16s%8lu kB" */
static void pb_kb(pb_t *b, const char *label, uint64_t bytes)
{
	int n = 0;
	while (label[n]) n++;
	pb_str(b, label);
	for (; n < 16; n++) pb_char(b, ' ');
	uint64_t kb = bytes / 1024, t = kb;
	int w = 0;
	do { w++; t /= 10; } while (t);
	for (; w < 8; w++) pb_char(b, ' ');
	pb_u64(b, kb);
	pb_str(b, " kB\n");
}

/* /proc/PID/smaps (rollup 0) and smaps_rollup (1), Linux's fields. What Ranix
 * does not track per page it reports from the mapping: a private mapping's
 * pages are Private_*, a shared one's Shared_* with Pss equal to Rss (no
 * per-page map count); anonymous pages are dirty, file pages clean. */
static int fill_proc_smaps(char *buf, size_t sz, int pid, int rollup)
{
	pb_t b = {buf, sz};
	if (!proc_may_access(pid)) return (int)(sz - b.rem);
	process_t *p = find_proc(pid);
	vm_space_t *vs = p ? proc_get_vm(p->pid) : NULL;   /* pinned: see proc_vm_stats */
	if (!vs) { if (p) proc_put(p); return (int)(sz - b.rem); }
	uint64_t t_size = 0, t_rss = 0, t_anon = 0, t_swap = 0, t_lck = 0, t_sh = 0, t_pd = 0, t_pc = 0, lo = 0, hi = 0;
	uint64_t lf = spin_lock_irq(&vs->fault_lock);
	for (vma_t *v = vs->vmas; v; v = v->next) {
		smaps_count_t c = smaps_count(vs, v);
		int anon = (v->flags & VMA_ANON) != 0, shared = (v->flags & VMA_SHARED) != 0;
		uint64_t lck = (v->flags & VMA_LOCKED) ? c.rss : 0;
		if (!lo || v->vaddr < lo) lo = v->vaddr;
		if (v->vaddr + v->size > hi) hi = v->vaddr + v->size;
		t_size += v->size; t_rss += c.rss; t_swap += c.swap; t_lck += lck;
		if (anon) t_anon += c.rss;
		if (shared) t_sh += c.rss; else if (anon) t_pd += c.rss; else t_pc += c.rss;
		if (rollup) continue;
		pb_maps_line(&b, vs, v);
		pb_kb(&b, "Size:", v->size);
		pb_kb(&b, "KernelPageSize:", PAGE_SIZE);
		pb_kb(&b, "MMUPageSize:", PAGE_SIZE);
		pb_kb(&b, "Rss:", c.rss);
		pb_kb(&b, "Pss:", c.rss);
		pb_kb(&b, "Pss_Dirty:", anon ? c.rss : 0);
		pb_kb(&b, "Shared_Clean:", shared && !anon ? c.rss : 0);
		pb_kb(&b, "Shared_Dirty:", shared && anon ? c.rss : 0);
		pb_kb(&b, "Private_Clean:", !shared && !anon ? c.rss : 0);
		pb_kb(&b, "Private_Dirty:", !shared && anon ? c.rss : 0);
		pb_kb(&b, "Referenced:", c.rss);
		pb_kb(&b, "Anonymous:", anon ? c.rss : 0);
		pb_kb(&b, "KSM:", 0);
		pb_kb(&b, "LazyFree:", 0);
		pb_kb(&b, "AnonHugePages:", 0);
		pb_kb(&b, "ShmemPmdMapped:", 0);
		pb_kb(&b, "FilePmdMapped:", 0);
		pb_kb(&b, "Shared_Hugetlb:", (v->flags & (VMA_HUGE | VMA_HUGE_1G)) && shared ? v->size : 0);
		pb_kb(&b, "Private_Hugetlb:", (v->flags & (VMA_HUGE | VMA_HUGE_1G)) && !shared ? v->size : 0);
		pb_kb(&b, "Swap:", c.swap);
		pb_kb(&b, "SwapPss:", c.swap);
		pb_kb(&b, "Locked:", lck);
		pb_str(&b, "THPeligible:    0\nVmFlags:");
		if (v->flags & VMA_READ)  pb_str(&b, " rd");
		if (v->flags & VMA_WRITE) pb_str(&b, " wr");
		if (v->flags & VMA_EXEC)  pb_str(&b, " ex");
		if (shared) pb_str(&b, " sh");
		pb_str(&b, " mr mw me");
		if (shared) pb_str(&b, " ms");
		if (v->flags & VMA_LOCKED) pb_str(&b, " lo");
		if (v->flags & VMA_DONTFORK) pb_str(&b, " dc");
		if (v->flags & VMA_WIPEONFORK) pb_str(&b, " wf");
		if (v->flags & (VMA_HUGE | VMA_HUGE_1G)) pb_str(&b, " ht");
		if (v->flags & VMA_SEALED) pb_str(&b, " sl");
		pb_char(&b, '\n');
	}
	spin_unlock_irq(&vs->fault_lock, lf);
	if (rollup) {
		pb_addr(&b, lo); pb_char(&b, '-'); pb_addr(&b, hi);
		pb_str(&b, " ---p 00000000 00:00 0                          [rollup]\n");
		pb_kb(&b, "Rss:", t_rss);
		pb_kb(&b, "Pss:", t_rss);
		pb_kb(&b, "Pss_Dirty:", t_anon);
		pb_kb(&b, "Pss_Anon:", t_anon);
		pb_kb(&b, "Pss_File:", t_rss - t_anon);
		pb_kb(&b, "Pss_Shmem:", 0);
		pb_kb(&b, "Shared_Clean:", 0);
		pb_kb(&b, "Shared_Dirty:", t_sh);
		pb_kb(&b, "Private_Clean:", t_pc);
		pb_kb(&b, "Private_Dirty:", t_pd);
		pb_kb(&b, "Referenced:", t_rss);
		pb_kb(&b, "Anonymous:", t_anon);
		pb_kb(&b, "KSM:", 0);
		pb_kb(&b, "LazyFree:", 0);
		pb_kb(&b, "AnonHugePages:", 0);
		pb_kb(&b, "ShmemPmdMapped:", 0);
		pb_kb(&b, "FilePmdMapped:", 0);
		pb_kb(&b, "Shared_Hugetlb:", 0);
		pb_kb(&b, "Private_Hugetlb:", 0);
		pb_kb(&b, "Swap:", t_swap);
		pb_kb(&b, "SwapPss:", t_swap);
		pb_kb(&b, "Locked:", t_lck);
	}
	(void)t_size;
	vm_destroy(vs);
	proc_put(p);
	return (int)(sz - b.rem);
}

/* ── procfs inode types ──────────────────────────────────────── */

/* priv for a virtual file — fill callback + pid */
typedef struct {
	int  pid;   /* -1 for top-level files */
	int  type;  /* proc file type index */
} procfs_inode_priv_t;

#define PROC_F_VERSION   0
#define PROC_F_CONFIGGZ  104   /* /proc/config.gz: kernel/ikconfig.c (101..103 are pressure's) */
#define PROC_F_SYS_THREADS_MAX 105   /* /proc/sys/kernel/threads-max */
#define PROC_F_CPUINFO   1
#define PROC_F_MEMINFO   2
#define PROC_F_MOUNTS    3
#define PROC_F_UPTIME    4
#define PROC_F_STAT      5
#define PROC_F_LOADAVG   6
#define PROC_F_CMDLINE   7
#define PROC_F_CONSOLES  263
#define PROC_F_FILESYSTEMS 8
#define PROC_F_MODULES   9
#define PROC_F_SWAPS     15
#define PROC_F_DEVICES   240
#define PROC_F_MISC      241
#define PROC_F_CGROUPS   166   /* /proc/cgroups: kernel/cgroup.c */
#define PROC_F_VMSTAT    16
#define PROC_F_PARTITIONS 17
#define PROC_F_DISKSTATS 18
#define PROC_F_P_STATUS  10
#define PROC_F_P_STAT    11
#define PROC_F_P_CMDLINE 12
#define PROC_F_P_MAPS    13
#define PROC_F_P_COMM    14
#define PROC_F_P_SMAPS   126   /* /proc/PID/smaps */
#define PROC_F_P_SMAPS_ROLLUP 127   /* /proc/PID/smaps_rollup */
#define PROC_F_P_COREFILTER   128   /* /proc/PID/coredump_filter */
#define PROC_F_P_LIMITS       131   /* /proc/PID/limits */
#define PROC_F_P_LOGINUID     190   /* /proc/PID/loginuid */
#define PROC_F_P_SESSIONID    191   /* /proc/PID/sessionid */
#define PROC_F_SYS_SHM_NEXT_ID 132   /* /proc/sys/kernel/shm_next_id */
#define PROC_F_SYS_MSG_NEXT_ID 133   /* /proc/sys/kernel/msg_next_id */
#define PROC_F_SYS_OSRELEASE   134   /* /proc/sys/kernel/osrelease: uname's release */
#define PROC_F_SYS_KVERSION    135   /* /proc/sys/kernel/version: uname's version */
#define PROC_F_SYS_KEYS_FIRST  136   /* 136..141: /proc/sys/kernel/keys/{maxkeys,maxbytes,root_maxkeys,root_maxbytes,gc_delay,persistent_keyring_expiry} */
#define SYS_KEYS_N             6

/* the key quotas and collector delay kernel/keys.c applies (keys_sysctl);
 * persistent_keyring_expiry is kept for when persistent keyrings exist */
static const char *const sys_keys_names[SYS_KEYS_N] = {
	"maxkeys", "maxbytes", "root_maxkeys", "root_maxbytes", "gc_delay", "persistent_keyring_expiry",
};
_Static_assert(SYS_KEYS_N == KEYS_SYSCTL_N, "one /proc/sys/kernel/keys file per keys_sysctl value");
#define PROC_F_SYS_RANDOM_FIRST 150   /* 150..155: /proc/sys/kernel/random/... */
#define SYS_RANDOM_N            6
/* Linux drivers/char/random.c (5.18+): the pool is a fixed 256 bits and always
 * counted full once seeded; boot_id is one uuid per boot, uuid a new one per read. */
static const char *const sys_random_names[SYS_RANDOM_N] = {
	"entropy_avail", "poolsize", "boot_id", "uuid", "urandom_min_reseed_secs", "write_wakeup_threshold",
};
#define PROC_F_SYS_PIPE_USER_SOFT 129   /* /proc/sys/fs/pipe-user-pages-soft */
#define PROC_F_SYS_PIPE_USER_HARD 130   /* /proc/sys/fs/pipe-user-pages-hard */
static int fill_proc_corefilter(char *buf, size_t sz, int pid);
static int fill_proc_limits(char *buf, size_t sz, int pid);
#define PROC_F_P_STATM   19
#define PROC_F_P_SYSCALL 96
#define PROC_F_P_WCHAN   264
#define PROC_F_P_STACK   165   /* /proc/PID/stack and task/TID/stack */
#define PROC_F_P_AUXV    97
#define PROC_F_P_MOUNTINFO 25
#define PROC_F_P_OOMADJ  98
#define PROC_F_P_OOMSCORE 99
#define PROC_F_NET_DEV   20
#define PROC_F_NET_TCP   21
#define PROC_F_NET_UDP   22
#define PROC_F_NET_ROUTE 23
#define PROC_F_NET_ARP   174   /* /proc/net/arp: the neighbour table (arp.c) */
#define PROC_F_NET_IF6   24
#define PROC_F_NET_UNIX  29
#define PROC_F_NET_PNP   27
#define PROC_F_NET_TCP6  112   /* /proc/net/tcp6 */
#define PROC_F_NET_UDP6  113   /* /proc/net/udp6 */

/* /proc/sys entries */
#define PROC_F_SYS_HZ            30
#define PROC_F_SYS_HOSTNAME      31
#define PROC_F_SYS_OSTYPE        26
#define PROC_F_SYS_PRINTK        106   /* console, default, minimum, boot-time default levels */
#define PROC_F_SYS_INOTIFY_FIRST 107   /* 107..109: /proc/sys/fs/inotify/max_{user_instances,user_watches,queued_events} */
#define PROC_F_SYS_PING_GROUPS    262   /* /proc/sys/net/ipv4/ping_group_range, per network namespace */
#define PROC_F_SYS_IP_FORWARD     110   /* /proc/sys/net/ipv4/ip_forward, per network namespace */
#define PROC_F_SYS_SWAP_DRAIN     111   /* /proc/sys/vm/swap_drain (Ranix): quiet seconds, 0 off */
#define PROC_F_SYS_LEAK_SCAN      114   /* /proc/sys/vm/leak_scan (Ranix): seconds between scans, 0 off */
#define PROC_F_KVM_EXITS 115   /* the host KVM's exits by reason (arch_kvm_exits_fill) */
#define PROC_F_SYS_LEASE_BREAK    116   /* /proc/sys/fs/lease-break-time: seconds a lease holder gets */
#define PROC_F_SYS_NR_OPEN        117   /* /proc/sys/fs/nr_open: RLIMIT_NOFILE's ceiling */
#define PROC_F_SYS_MQ_FIRST       118   /* 118..122: /proc/sys/fs/mqueue/{queues_max,msg_max,msgsize_max,msg_default,msgsize_default} */
#define PROC_F_SYS_DROP_CACHES    123   /* /proc/sys/vm/drop_caches: write 1, 2 or 3 (root) */
#define PROC_F_SYS_MIN_FREE       124   /* /proc/sys/vm/min_free_kbytes: reclaim's floor */
#define PROC_F_SYS_NR_HUGEPAGES   125   /* /proc/sys/vm/nr_hugepages: the 2 MB pool, as sysfs's */
#define PROC_F_SYS_DOMAINNAME    32
#define PROC_F_SYS_OVERCOMMIT    33
#define PROC_F_SYS_NGROUPS_MAX   34
#define PROC_F_SYS_OVERFLOWUID  169   /* kernel.overflowuid, overflowgid: the id an unmapped one shows as */
#define PROC_F_SYS_OVERFLOWGID  170
#define PROC_F_SYS_CAP_LAST_CAP 171   /* kernel.cap_last_cap */
#define PROC_F_SYS_PID_MAX       35
#define PROC_F_SYS_FILE_MAX      36
#define PROC_F_SYS_SOMAXCONN     37
#define PROC_F_SYS_RMEM_DEFAULT  38
#define PROC_F_SYS_WMEM_DEFAULT  39
#define PROC_F_SYS_RMEM_MAX      40
#define PROC_F_SYS_WMEM_MAX      41
#define PROC_F_SYS_NFILE         42
#define PROC_F_SYS_DENTRY        50
#define PROC_F_SYS_RANDOMIZE_VA  43
#define PROC_F_SYS_CORE_PATTERN  44
#define PROC_F_SYS_KPTR_RESTRICT  45
#define PROC_F_SYS_DMESG_RESTRICT 46
#define PROC_F_SYS_MAX_MAP_COUNT  47
#define PROC_F_SYS_SWAPPINESS     48
#define PROC_F_INTERRUPTS         49
#define PROC_F_ASESS_STATUS       90
#define PROC_F_ASESS_TASKS        91
#define PROC_F_ASESS_DENIED       92
#define PROC_F_HWDIAG             93
#define PROC_F_IOPORTS           167   /* /proc/ioports */
#define PROC_F_IOMEM             168   /* /proc/iomem */
#define PROC_F_SYS_RANIX_DEADLINE 94
#define PROC_F_SYS_PTY_MAX     162   /* /proc/sys/kernel/pty/max */
#define PROC_F_SYS_PTY_NR      163   /* /proc/sys/kernel/pty/nr */
#define PROC_F_KEYS              172  /* /proc/keys: kernel/keys.c */
#define PROC_F_KEY_USERS         173  /* /proc/key-users */
#define PROC_F_KMSITES           164  /* /proc/kmalloc_sites (ranix.kmtrack), root and CAP_SYSLOG only */
#define PROC_F_DOMAINS           159  /* /proc/domains (kernel/domain.c), root's: it shows where a domain stopped */
#define PROC_F_SYS_RANIX_NETCON  160   /* /proc/sys/kernel/ranix_netconsole */
#define PROC_F_SYSRQ             161   /* /proc/sysrq-trigger */
#define PROC_F_SYS_PROTECTED_FIRST 186   /* 186..189: /proc/sys/fs/protected_{symlinks,hardlinks,fifos,regular} */
#define PROC_F_SYS_KINT_FIRST    175   /* 175..177: kernel.ctrl-alt-del, kernel.sysrq, kernel.cad_pid */
static int kint_sysctl_get(int i);
static int kint_sysctl_set(int i, int v);
#define PROC_F_P_IO              178   /* /proc/PID/io: the whole process's */
#define PROC_F_T_IO              179   /* /proc/PID/task/TID/io: the thread's */
#define PROC_F_T_STAT            222   /* /proc/PID/task/TID/stat: the thread's */
#define PROC_F_SYS_TAINTED        95
#define PROC_F_SYS_RANIX_SPLASH   100
#define PROC_F_PRESSURE           101  /* 101..103: /proc/pressure/{cpu,memory,io} */
#define PROC_F_SYS_IPC_FIRST      51   /* 51..56: shmmax shmmni shmall msgmax msgmnb msgmni */
#define PROC_F_SYS_SEM            57
#define PROC_F_SYS_PIPE_MAX       61
#define PROC_F_SYS_MMAP_MIN       62
#define PROC_F_SYS_SUID_DUMPABLE  63
#define PROC_F_P_ENVIRON          64
#define PROC_F_P_PAGEMAP          65
#define PROC_F_SYSVIPC_SHM        58   /* 58..60: /proc/sysvipc/{shm,sem,msg} */
#define PROC_F_SYSVIPC_MSG        60
#define PROC_F_TTY_DRIVERS        180
#define PROC_F_TTY_LDISCS         181
#define PROC_F_INPUT_DEVICES      182
#define PROC_F_INPUT_HANDLERS     183
#define PROC_F_SYS_EPOLL_WATCHES  260   /* /proc/sys/fs/epoll/max_user_watches */
#define PROC_F_SYS_MODULES_OFF    261   /* /proc/sys/kernel/modules_disabled */
static const char *const ipc_limit_names[] = { "shmmax", "shmmni", "shmall", "msgmax", "msgmnb", "msgmni" };

/* kernel.kptr_restrict: 0 = show kernel pointers, 1 = hide from non-root, 2 =
 * hide from all. Default 1. No raw kernel pointer reaches /proc today, so this
 * is the policy knob a %pK printer must consult once one is added.
 * kernel.dmesg_restrict: 1 (default) restricts /dev/kmsg reads to privileged. */
int kptr_restrict  = 1;
int dmesg_restrict = 1;

/* /proc/modules: what was loaded from files, drivers in domains and modules */
static int fill_modules(char *buf, size_t sz)
{
	int n = domain_drivers_report(buf, sz);
	return n < 0 || (size_t)n >= sz ? n : n + modules_report(buf + n, sz - (size_t)n);
}

/* /proc/swaps — no swap areas configured; header only (swapon -s). */
static int fill_swaps(char *buf, size_t sz)
{
	return swap_proc_swaps(buf, sz);
}

/* a disk's major and minor, as the first columns of partitions and diskstats */
static void pb_diskno(pb_t *b, const block_device_t *d)
{
	pb_str(b, "   "); pb_u64(b, d->devno >> 8); pb_str(b, " "); pb_u64(b, d->devno & 0xff); pb_str(b, " ");
}

/* v in at least w places */
static void pb_u64w(pb_t *b, uint64_t v, int w)
{
	for (uint64_t t = v; t > 9; t /= 10) w--;
	while (--w > 0) pb_char(b, ' ');
	pb_u64(b, v);
}
/* /proc/devices: the major numbers in use and whose they are, character then
 * block (proc(5)). The names are those of Linux's admin-guide/devices.txt and of
 * what a running one prints; a major not among them goes by its node's name. */
static const struct { uint16_t major; const char *name; } char_majors[] = {
	{ 1, "mem" }, { 4, "/dev/vc/0" }, { 4, "tty" }, { 4, "ttyS" }, { 5, "/dev/tty" }, { 5, "/dev/console" },
	{ 5, "/dev/ptmx" }, { 10, "misc" }, { 13, "input" }, { 14, "sound" }, { 29, "fb" }, { 116, "alsa" },
	{ 136, "pts" }, { 166, "ttyACM" }, { 188, "ttyUSB" }, { 195, "nvidia" }, { 226, "drm" }, { 253, "bsg" }, { 254, "rtc" },
};
#define MISC_MAJOR 10
struct dev_search { unsigned major, minor; const char *name; };   /* the lowest number from here on */

static unsigned rdev_major(dev_t d) { return (unsigned)((d >> 8) & 0xfff); }
static unsigned rdev_minor(dev_t d) { return (unsigned)((d & 0xff) | ((d >> 12) & 0xfff00)); }

static int next_char_major(void *arg, const char *name, mode_t mode, dev_t rdev)
{
	struct dev_search *s = arg;
	unsigned m = rdev_major(rdev);
	if (S_ISCHR(mode) && m >= s->minor && m < s->major) { s->major = m; s->name = name; }
	return 0;
}
static int fill_devices(char *buf, size_t sz)
{
	pb_t b = {buf, sz};
	pb_str(&b, "Character devices:\n");
	for (unsigned from = 0;;) {
		struct dev_search s = { ~0u, from, NULL };
		devfs_each(next_char_major, &s);
		if (!s.name) break;
		int known = 0;
		for (size_t i = 0; i < sizeof char_majors / sizeof char_majors[0]; i++) {
			if (char_majors[i].major != s.major) continue;
			pb_u64w(&b, s.major, 3); pb_char(&b, ' '); pb_str(&b, char_majors[i].name); pb_char(&b, '\n');
			known = 1;
		}
		if (!known) {
			pb_u64w(&b, s.major, 3); pb_char(&b, ' ');
			for (const char *c = s.name; *c && *c != '/'; c++) pb_char(&b, *c);
			pb_char(&b, '\n');
		}
		from = s.major + 1;
	}
	pb_str(&b, "\nBlock devices:\n");
	const char *n;
	unsigned m;
	for (int i = 0; (n = block_major_get(i, &m)); i++) {
		pb_u64w(&b, m, 3); pb_char(&b, ' '); pb_str(&b, n); pb_char(&b, '\n');
	}
	return (int)(sz - b.rem);
}

/* /proc/misc: the minors of the misc major with their drivers' names, which are
 * the nodes' but for a node with a directory of its own. Highest first, as the
 * last registered is on Linux. */
static int next_misc(void *arg, const char *name, mode_t mode, dev_t rdev)
{
	struct dev_search *s = arg;
	unsigned m = rdev_minor(rdev);
	if (S_ISCHR(mode) && rdev_major(rdev) == MISC_MAJOR && m < s->major && (!s->name || m > s->minor)) {
		s->minor = m;
		s->name = name;
	}
	return 0;
}
static int fill_misc(char *buf, size_t sz)
{
	pb_t b = {buf, sz};
	for (unsigned below = ~0u;;) {
		struct dev_search s = { below, 0, NULL };
		devfs_each(next_misc, &s);
		if (!s.name) break;
		pb_u64w(&b, s.minor, 3); pb_char(&b, ' ');
		pb_str(&b, strcmp(s.name, "mapper/control") ? s.name : "device-mapper");
		pb_char(&b, '\n');
		below = s.minor;
	}
	return (int)(sz - b.rem);
}

/* /proc/partitions — registered block devices (lsblk/fdisk/df probe this).
 * #blocks is in 1 KiB units; size_blocks counts 512-byte sectors. */
static int fill_partitions(char *buf, size_t sz)
{
	pb_t b = {buf, sz};
	pb_str(&b, "major minor  #blocks  name\n");
	int n = block_device_count();
	for (int i = 0; i < n; i++) {
		block_device_t *d = block_device_get(i);
		if (!d || !d->size_blocks || d->gone) continue;   /* a pulled disk, a partition no longer there */
		pb_diskno(&b, d);
		pb_u64(&b, d->size_blocks / 2); pb_str(&b, " ");
		pb_str(&b, d->name); pb_char(&b, '\n');
	}
	return (int)(sz - b.rem);
}

/* /proc/diskstats: a line per disk and partition, the fields of its stat file in
 * sysfs behind its number and name (iostat, sar, vmstat -d, df). It said 0 for
 * all of them. */
static int fill_diskstats(char *buf, size_t sz)
{
	pb_t b = {buf, sz};
	int n = block_device_count();
	for (int i = 0; i < n; i++) {
		block_device_t *d = block_device_get(i);
		if (!d || d->gone || (d->parent && !d->size_blocks)) continue;   /* a partition no longer there */
		uint64_t f[BLOCK_STAT_FIELDS];
		block_stat(d, f);
		pb_diskno(&b, d);
		pb_str(&b, d->name);
		for (int k = 0; k < BLOCK_STAT_FIELDS; k++) { pb_char(&b, ' '); pb_u64(&b, f[k]); }
		pb_char(&b, '\n');
	}
	return (int)(sz - b.rem);
}

/* /proc/vmstat — a few real counters tools may read. */
static int fill_vmstat(char *buf, size_t sz)
{
	pb_t b = {buf, sz};
	pb_str(&b, "nr_free_pages "); pb_u64(&b, buddy_free_pages()); pb_char(&b, '\n');
	pb_str(&b, "nr_anon_pages 0\nnr_mapped 0\npgfault 0\npgmajfault 0\n");
	uint64_t in, out;
	swap_counts(&in, &out);
	pb_str(&b, "pswpin "); pb_u64(&b, in); pb_char(&b, '\n');
	pb_str(&b, "pswpout "); pb_u64(&b, out); pb_char(&b, '\n');
	pb_str(&b, "swap_drained "); pb_u64(&b, swap_drained()); pb_char(&b, '\n');   /* Ranix */
	pb_str(&b, "kfree_bad "); pb_u64(&b, heap_bad_frees); pb_char(&b, '\n');   /* Ranix: bad frees since boot */
	struct heap_stat hs;
	heap_stat(&hs);
	pb_str(&b, "kmalloc_live "); pb_u64(&b, hs.blocks); pb_char(&b, '\n');              /* Ranix, these four */
	pb_str(&b, "kmalloc_live_bytes "); pb_u64(&b, hs.bytes); pb_char(&b, '\n');
	pb_str(&b, "kmalloc_slab_bytes "); pb_u64(&b, hs.slab_bytes); pb_char(&b, '\n');    /* of these, in the small classes */
	pb_str(&b, "kmalloc_slab_pages "); pb_u64(&b, hs.slab_pages); pb_char(&b, '\n');    /* and the pages those hold */
	{	/* file data, as meminfo's Cached and Shmem; Ranix: its two sources */
		file_mem_t fm;
		file_mem(&fm);
		pb_str(&b, "nr_file_pages "); pb_u64(&b, (fm.blockcache + fm.ramfiles) / PAGE_SIZE); pb_char(&b, '\n');
		pb_str(&b, "nr_shmem "); pb_u64(&b, fm.shmem / PAGE_SIZE); pb_char(&b, '\n');
		pb_str(&b, "nr_blockcache_pages "); pb_u64(&b, fm.blockcache / PAGE_SIZE); pb_char(&b, '\n');   /* Ranix */
		pb_str(&b, "nr_ramfile_pages "); pb_u64(&b, fm.ramfiles / PAGE_SIZE); pb_char(&b, '\n');        /* Ranix */
	}
	/* page tables as meminfo's PageTables counts them, and the rest (vm.h) */
	pb_str(&b, "nr_page_table_pages "); pb_u64(&b, pt_pages > 0 ? (uint64_t)pt_pages : 0); pb_char(&b, '\n');
	pb_str(&b, "nr_page_table_pages_other "); pb_u64(&b, pt_pages_other > 0 ? (uint64_t)pt_pages_other : 0); pb_char(&b, '\n');   /* Ranix */
	/* Ranix: user pages handed out at another cache colour than asked, and user
	 * mappings made at another colour than their page's (include/kernel/mm/pmm.h) */
	pb_str(&b, "colour_alloc_miss "); pb_u64(&b, pmm_colour_miss); pb_char(&b, '\n');
	pb_str(&b, "direct_reclaim "); pb_u64(&b, buddy_direct_reclaims); pb_char(&b, '\n');
	pb_str(&b, "colour_map_miss "); pb_u64(&b, pmm_colour_map_miss); pb_char(&b, '\n');
	return (int)(sz - b.rem);
}

static int fill_asess_status(uint64_t id, char *buf, size_t sz);
static int fill_asess_tasks(uint64_t id, char *buf, size_t sz);
static int fill_asess_denied(uint64_t id, char *buf, size_t sz);
static int fill_net_dev(char *buf, size_t sz);
static int fill_net_tcp(char *buf, size_t sz);
static int fill_net_inet6(char *buf, size_t sz, int type);
static int fill_net_udp(char *buf, size_t sz);
static int fill_net_route(char *buf, size_t sz);
static int fill_net_arp(char *buf, size_t sz);
static int fill_net_if_inet6(char *buf, size_t sz);
static int fill_net_unix(char *buf, size_t sz);
static int fill_net_pnp(char *buf, size_t sz);

/* static file table for root dir */
static const struct {
	const char *name;
	int         type;
} root_files[] = {
	{ "version",  PROC_F_VERSION  },
	{ "cpuinfo",  PROC_F_CPUINFO  },
	{ "meminfo",  PROC_F_MEMINFO  },
	{ "kmalloc_sites", PROC_F_KMSITES },
	{ "mounts",   PROC_F_MOUNTS   },
	{ "uptime",   PROC_F_UPTIME   },
	{ "stat",     PROC_F_STAT     },
	{ "loadavg",  PROC_F_LOADAVG  },
	{ "cmdline",  PROC_F_CMDLINE  },
	{ "consoles", PROC_F_CONSOLES },
	{ "config.gz", PROC_F_CONFIGGZ },
	{ "filesystems", PROC_F_FILESYSTEMS },
	{ "modules",  PROC_F_MODULES  },
	{ "swaps",    PROC_F_SWAPS    },
	{ "cgroups",  PROC_F_CGROUPS  },
	{ "keys",     PROC_F_KEYS     },
	{ "key-users", PROC_F_KEY_USERS },
	{ "vmstat",   PROC_F_VMSTAT   },
	{ "partitions", PROC_F_PARTITIONS },
	{ "diskstats", PROC_F_DISKSTATS },
	{ "devices",  PROC_F_DEVICES  },
	{ "misc",     PROC_F_MISC     },
	{ "interrupts", PROC_F_INTERRUPTS },
	{ "hwdiag",   PROC_F_HWDIAG   },
	{ "ioports",  PROC_F_IOPORTS  },
	{ "iomem",    PROC_F_IOMEM    },
	{ "kvm_exits", PROC_F_KVM_EXITS },
#if IS_ENABLED(CONFIG_DOMAIN)
	{ "domains",  PROC_F_DOMAINS  },
#endif
	{ "sysrq-trigger", PROC_F_SYSRQ },   /* write-only, root */
};
#define ROOT_FILES_N ((int)(sizeof(root_files) / sizeof(root_files[0])))

/* static file table for per-pid subdirs */
static const struct {
	const char *name;
	int         type;
} pid_files[] = {
	{ "status",  PROC_F_P_STATUS  },
	{ "stat",    PROC_F_P_STAT    },       /* a thread's dir: PROC_F_T_STAT */
	{ "cmdline", PROC_F_P_CMDLINE },
	{ "maps",    PROC_F_P_MAPS    },
	{ "smaps",   PROC_F_P_SMAPS   },
	{ "smaps_rollup", PROC_F_P_SMAPS_ROLLUP },
	{ "io",      PROC_F_P_IO      },       /* a thread's dir: PROC_F_T_IO */
	{ "comm",    PROC_F_P_COMM    },
	{ "statm",   PROC_F_P_STATM   },
	{ "syscall", PROC_F_P_SYSCALL },
	{ "stack",   PROC_F_P_STACK   },
	{ "wchan",   PROC_F_P_WCHAN   },
	{ "auxv",    PROC_F_P_AUXV    },
	{ "mountinfo", PROC_F_P_MOUNTINFO },
	{ "mounts",    PROC_F_MOUNTS },        /* what /proc/mounts shows */
	{ "oom_score_adj", PROC_F_P_OOMADJ },
	{ "coredump_filter", PROC_F_P_COREFILTER },
	{ "limits",          PROC_F_P_LIMITS },
	{ "loginuid",  PROC_F_P_LOGINUID },
	{ "sessionid", PROC_F_P_SESSIONID },
	{ "oom_score", PROC_F_P_OOMSCORE },
	{ "environ",   PROC_F_P_ENVIRON },     /* listed; the lookup makes its own inode */
	{ "pagemap",   PROC_F_P_PAGEMAP },     /* listed; the lookup makes its own inode */
};
#define PID_FILES_N ((int)(sizeof(pid_files) / sizeof(pid_files[0])))

/* ── virtual file ops ────────────────────────────────────────── */

/* drivers/watchdog/wdog_core.c is x86_64 only: weak, so NULL elsewhere */
#pragma weak wdog_deadline_left
#pragma weak wdog_deadline_set
#define PROCFS_MAX_ORDER 8   /* 4 KB << 8 = 1 MB: the most one /proc file renders */
#define PROCFS_MAPS_ORDER 12 /* 16 MB for maps, smaps and mounts: 65530 mappings (vm.max_map_count) fit */

/* /proc/sysvipc/{shm,sem,msg}: one line per object, the columns Linux prints */
static int fill_sysvipc(char *buf, size_t sz, int kind)
{
	static const char *const head[] = {
		"       key      shmid perms                  size  cpid  lpid nattch   uid   gid  cuid  cgid      atime      dtime      ctime                   rss                  swap\n",
		"       key      semid perms      nsems   uid   gid  cuid  cgid      otime      ctime\n",
		"       key      msqid perms      cbytes       qnum lspid lrpid   uid   gid  cuid  cgid      stime      rtime      ctime\n",
	};
	pb_t b = {buf, sz};
	pb_str(&b, head[kind]);
	sysvipc_row_t r;
	for (int i = 0; sysvipc_row(kind, i, &r) >= 0; i++) {
		if (!sysvipc_row(kind, i, &r)) continue;
		pb_i64(&b, r.key); pb_char(&b, ' '); pb_u64(&b, (uint64_t)r.id); pb_char(&b, ' ');
		for (int sh = 6; sh >= 0; sh -= 3) pb_char(&b, (char)('0' + ((r.mode >> sh) & 7)));
		pb_char(&b, ' ');
		if (kind != SYSVIPC_SEM) { pb_u64(&b, r.a); pb_char(&b, ' '); }
		if (kind == SYSVIPC_SHM) {
			pb_i64(&b, r.pid1); pb_char(&b, ' '); pb_i64(&b, r.pid2); pb_char(&b, ' ');
			pb_u64(&b, r.b); pb_char(&b, ' ');
		} else if (kind == SYSVIPC_SEM) {
			pb_u64(&b, r.a); pb_char(&b, ' ');
		} else {
			pb_u64(&b, r.b); pb_char(&b, ' ');
			pb_i64(&b, r.pid1); pb_char(&b, ' '); pb_i64(&b, r.pid2); pb_char(&b, ' ');
		}
		pb_u64(&b, r.uid); pb_char(&b, ' '); pb_u64(&b, r.gid); pb_char(&b, ' ');
		pb_u64(&b, r.cuid); pb_char(&b, ' '); pb_u64(&b, r.cgid); pb_char(&b, ' ');
		pb_i64(&b, r.t1); pb_char(&b, ' '); pb_i64(&b, r.t2);
		if (kind != SYSVIPC_SEM) { pb_char(&b, ' '); pb_i64(&b, r.t3); }
		if (kind == SYSVIPC_SHM) { pb_char(&b, ' '); pb_u64(&b, r.a); pb_str(&b, " 0"); }
		pb_char(&b, '\n');
	}
	return (int)(sz - b.rem);
}

/* The SysV IPC files: /proc/sys/kernel/{shmmax,...,msgmni,sem} and /proc/sysvipc/* */
static int fill_sysvipc_file(int type, char *buf, size_t sz)
{
	if (type >= PROC_F_SYSVIPC_SHM) return fill_sysvipc(buf, sz, type - PROC_F_SYSVIPC_SHM);
	pb_t b = {buf, sz};
	if (type == PROC_F_SYS_SEM) {   /* semmsl semmns semopm semmni */
		pb_u64(&b, sysvipc_limit("semmsl")); pb_char(&b, '\t'); pb_u64(&b, sysvipc_limit("semmns")); pb_char(&b, '\t');
		pb_u64(&b, sysvipc_limit("semopm")); pb_char(&b, '\t'); pb_u64(&b, sysvipc_limit("semmni"));
	} else {
		pb_u64(&b, sysvipc_limit(ipc_limit_names[type - PROC_F_SYS_IPC_FIRST]));
	}
	pb_char(&b, '\n');
	return (int)(sz - b.rem);
}

static int procfs_fds_visible(int pid);

/* /proc/PID/loginuid (in the reader's user namespace) and sessionid: a number
 * with no newline, 4294967295 for none, as Linux prints them */
static int fill_proc_login(char *buf, size_t sz, int type, int pid)
{
	process_t *p = find_proc(pid);
	if (!p) return 0;
	uint32_t v = type == PROC_F_P_LOGINUID ? task_loginuid(p) : task_sessionid(p);
	proc_put(p);
	user_namespace_t *ns = current_user_ns();
	if (type == PROC_F_P_LOGINUID && v != AUDIT_NONE) v = kuid_has_mapping(ns, v) ? from_kuid(ns, v) : AUDIT_NONE;
	pb_t b = {buf, sz};
	pb_u64(&b, v);
	return (int)(sz - b.rem);
}

/* /proc/PID/oom_score_adj and oom_score: 0..2000 for the score, the share of
 * memory plus the adjustment */
static int fill_proc_oom(char *tmp, int type, int pid)
{
	process_t *p = find_proc(pid);
	long v = 0;
	if (p) {
		if (type == PROC_F_P_OOMADJ) v = p->oom_score_adj;
		else {                              /* 0..2000: share of memory plus the adjustment */
			uint64_t tot = buddy_total_pages() * 4096UL;
			v = tot ? (long)((uint64_t)proc_rss_bytes(p) * 1000 / tot) : 0;
			v += p->oom_score_adj;
			if (v < 0) v = 0;
			if (p->oom_score_adj <= -1000) v = 0;
		}
		proc_put(p);
	}
	char nb[24]; int k = 0, neg = v < 0; unsigned long u = neg ? (unsigned long)-v : (unsigned long)v;
	char rv[24]; int r = 0;
	do { rv[r++] = (char)('0' + u % 10); u /= 10; } while (u);
	if (neg) nb[k++] = '-';
	while (r) nb[k++] = rv[--r];
	nb[k++] = '\n';
	memcpy(tmp, nb, (size_t)k);
	return k;
}

/* The /proc/sys files that print one fixed or global value; 0 for any other type. */
/* a version 4 uuid in Linux's text form, as random.c proc_do_uuid */
static int put_uuid(char *tmp, size_t sz, uint8_t u[16])
{
	static const char hex[] = "0123456789abcdef";
	u[6] = (u[6] & 0x0f) | 0x40;
	u[8] = (u[8] & 0x3f) | 0x80;
	int n = 0;
	for (int i = 0; i < 16 && (size_t)n + 3 < sz; i++) {
		if (i == 4 || i == 6 || i == 8 || i == 10) tmp[n++] = '-';
		tmp[n++] = hex[u[i] >> 4];
		tmp[n++] = hex[u[i] & 15];
	}
	tmp[n++] = '\n';
	return n;
}

static int fill_sys_random(char *tmp, size_t sz, int k)
{
	static uint8_t boot_id[16];
	static int boot_id_set;
	uint8_t u[16];
	pb_t b = { tmp, sz };
	switch (k) {
	case 0: case 1: pb_u64(&b, 256); break;
	case 2:
		if (!boot_id_set) { csprng_bytes(boot_id, sizeof(boot_id)); boot_id_set = 1; }
		memcpy(u, boot_id, sizeof(u));
		return put_uuid(tmp, sz, u);
	case 3: csprng_bytes(u, sizeof(u)); return put_uuid(tmp, sz, u);
	case 4: pb_u64(&b, 60); break;
	default: pb_u64(&b, 896); break;
	}
	pb_char(&b, '\n');
	return (int)(sz - b.rem);
}

static int fill_sysctl(char *tmp, size_t sz, int type)
{
	int n = 0;
	switch (type) {
	case PROC_F_SYS_HZ:           { pb_t b = {tmp,sz}; pb_str(&b,"100\n"); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_PRINTK: { pb_t b = {tmp,sz}; pb_u64(&b,(uint64_t)klog_level_to_linux(klog_get_console_level())); pb_str(&b,"\t4\t1\t7\n"); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_OSTYPE:       { pb_t b = {tmp,sz}; pb_str(&b, task_current()->uname_linux ? "Linux" : "Ranix"); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_OSRELEASE: case PROC_F_SYS_KVERSION: {   /* what uname says (LTP newuname01) */
		char ver[65];
		if (type == PROC_F_SYS_KVERSION) ranix_uts_version(ver, sizeof ver);
		pb_t b = {tmp,sz};
		pb_str(&b, type == PROC_F_SYS_OSRELEASE ? ranix_uts_release() : ver); pb_char(&b,'\n'); n=(int)(sz-b.rem);
	} break;
	case PROC_F_SYS_HOSTNAME:     { pb_t b = {tmp,sz}; pb_str(&b,current_uts()->nodename); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_DOMAINNAME:   { pb_t b = {tmp,sz}; pb_str(&b,current_uts()->domainname); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_OVERCOMMIT:   { pb_t b = {tmp,sz}; pb_str(&b,"0\n"); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_NGROUPS_MAX:  { pb_t b = {tmp,sz}; pb_str(&b,"65536\n"); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_OVERFLOWUID: case PROC_F_SYS_OVERFLOWGID:   /* nobody, as unmapped ids read */
		{ pb_t b = {tmp,sz}; pb_str(&b,"65534\n"); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_CAP_LAST_CAP: { pb_t b = {tmp,sz}; pb_u64(&b,(uint64_t)CAP_LAST_CAP); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_PID_MAX:      { pb_t b = {tmp,sz}; pb_u64(&b, (uint64_t)pid_max); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	/* as many tasks as there are pids (kernel/sched.c PID_MAX) */
	case PROC_F_SYS_THREADS_MAX:  { pb_t b = {tmp,sz}; pb_str(&b,"32768\n"); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_FILE_MAX:     { pb_t b = {tmp,sz}; pb_str(&b,"65536\n"); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_SOMAXCONN:    { pb_t b = {tmp,sz}; pb_u64(&b,(uint64_t)net_somaxconn); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_PING_GROUPS: {
		const uint32_t *g = current_net_ns()->ping_gid;
		user_namespace_t *u = task_current()->user_ns;
		pb_t b = { tmp, sz };
		pb_u64(&b, from_kgid(u, g[0])); pb_char(&b, '\t'); pb_u64(&b, from_kgid(u, g[1])); pb_char(&b, '\n');
		n = (int)(sz - b.rem);
		break;
	}
	case PROC_F_SYS_IP_FORWARD:   { pb_t b = {tmp,sz}; pb_str(&b, current_net_ns()->ip_forward ? "1\n" : "0\n"); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_RMEM_DEFAULT: { pb_t b = {tmp,sz}; pb_str(&b,"212992\n"); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_WMEM_DEFAULT: { pb_t b = {tmp,sz}; pb_str(&b,"212992\n"); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_RMEM_MAX:     { pb_t b = {tmp,sz}; pb_str(&b,"134217728\n"); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_WMEM_MAX:     { pb_t b = {tmp,sz}; pb_str(&b,"134217728\n"); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_DENTRY:       { pb_t b = {tmp,sz}; pb_u64(&b,(uint64_t)vfs_dentry_count()); pb_str(&b,"\t0\t45\t0\t0\t0\n"); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_INOTIFY_FIRST:
	case PROC_F_SYS_INOTIFY_FIRST + 1:
	case PROC_F_SYS_INOTIFY_FIRST + 2: {
		unsigned long v = type == PROC_F_SYS_INOTIFY_FIRST ? inotify_max_user_instances :
		                  type == PROC_F_SYS_INOTIFY_FIRST + 1 ? inotify_max_user_watches :
		                  inotify_max_queued_events;
		pb_t b = {tmp,sz}; pb_u64(&b, v); pb_char(&b,'\n'); n=(int)(sz-b.rem);
	} break;
	case PROC_F_SYS_EPOLL_WATCHES: { pb_t b = {tmp,sz}; pb_u64(&b, (uint64_t)epoll_max_watches()); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_PROTECTED_FIRST: case PROC_F_SYS_PROTECTED_FIRST + 1:
	case PROC_F_SYS_PROTECTED_FIRST + 2: case PROC_F_SYS_PROTECTED_FIRST + 3:
		{ pb_t b = {tmp,sz}; pb_u64(&b,(uint64_t)*vfs_protected[type - PROC_F_SYS_PROTECTED_FIRST].v); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_KINT_FIRST: case PROC_F_SYS_KINT_FIRST + 1: case PROC_F_SYS_KINT_FIRST + 2:
		{ pb_t b = {tmp,sz}; pb_u64(&b,(uint64_t)(int64_t)kint_sysctl_get(type - PROC_F_SYS_KINT_FIRST)); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_MQ_FIRST: case PROC_F_SYS_MQ_FIRST + 1: case PROC_F_SYS_MQ_FIRST + 2:
	case PROC_F_SYS_MQ_FIRST + 3: case PROC_F_SYS_MQ_FIRST + 4:
		{ pb_t b = {tmp,sz}; pb_u64(&b,(uint64_t)*mq_sysctl[type - PROC_F_SYS_MQ_FIRST].v); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_NFILE:        { pb_t b = {tmp,sz}; pb_str(&b,"4096\t0\t65536\n"); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_RANDOMIZE_VA: { pb_t b = {tmp,sz}; pb_str(&b,"0\n"); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_CORE_PATTERN: { pb_t b = {tmp,sz}; pb_str(&b,core_pattern); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_KPTR_RESTRICT:  { pb_t b = {tmp,sz}; pb_u64(&b,(uint64_t)kptr_restrict);  pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_RANIX_SPLASH: n = splash_ctl_read(tmp, sz); break;
	case PROC_F_SYS_RANIX_NETCON: n = netconsole_show(tmp, (int)sz); break;
	case PROC_F_SYS_RANIX_DEADLINE: { pb_t b = {tmp,sz}; pb_u64(&b,(uint64_t)(wdog_deadline_left ? wdog_deadline_left() : 0)); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_TTY_DRIVERS: n = serial_drivers(tmp, (int)sz); break;
	case PROC_F_TTY_LDISCS: n = tty_ldiscs_list(tmp, (int)sz); break;
	case PROC_F_INPUT_DEVICES: n = input_dev_proc_devices(tmp, (int)sz); break;
	case PROC_F_INPUT_HANDLERS: {   /* what listens to the devices, and its nodes' first minor */
		pb_t b = {tmp,sz};
		pb_str(&b, "N: Number=0 Name=kbd\nN: Number=1 Name=mousedev Minor=32\n"
		           "N: Number=2 Name=evdev Minor=64\nN: Number=3 Name=joydev Minor=0\n");
		n = (int)(sz - b.rem);
	} break;
	case PROC_F_SYS_IPC_FIRST ... PROC_F_SYSVIPC_MSG:
		n = fill_sysvipc_file(type, tmp, sz); break;
	case PROC_F_SYS_SHM_NEXT_ID: case PROC_F_SYS_MSG_NEXT_ID: {
		pb_t b = {tmp,sz};
		pb_i64(&b, sysvipc_next_id(type == PROC_F_SYS_SHM_NEXT_ID ? SYSVIPC_SHM : SYSVIPC_MSG));
		pb_char(&b,'\n'); n=(int)(sz-b.rem);
	} break;
	case PROC_F_SYS_PIPE_MAX: { pb_t b = {tmp,sz}; pb_u64(&b, pipe_max_size); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_PIPE_USER_SOFT: { pb_t b = {tmp,sz}; pb_u64(&b, pipe_user_pages_soft); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_PIPE_USER_HARD: { pb_t b = {tmp,sz}; pb_u64(&b, pipe_user_pages_hard); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_TAINTED: { pb_t b = {tmp,sz}; pb_str(&b, "0\n"); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_MODULES_OFF: n = ksnprintf(tmp, sz, "%d\n", modules_disabled); break;
	case PROC_F_SYS_DMESG_RESTRICT: { pb_t b = {tmp,sz}; pb_u64(&b,(uint64_t)dmesg_restrict); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_MAX_MAP_COUNT:  { pb_t b = {tmp,sz}; pb_u64(&b, (uint64_t)vm_max_map_count); pb_char(&b, '\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_DROP_CACHES:    { pb_t b = {tmp,sz}; pb_str(&b,"0\n"); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_MIN_FREE:       { pb_t b = {tmp,sz}; pb_u64(&b, vm_min_free_kbytes()); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_NR_HUGEPAGES:   { pb_t b = {tmp,sz}; pb_u64(&b, (uint64_t)huge2m_nr_total()); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_SWAPPINESS:     { pb_t b = {tmp,sz}; pb_u64(&b, (uint64_t)vm_swappiness); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_SWAP_DRAIN:     { pb_t b = {tmp,sz}; pb_u64(&b, (uint64_t)vm_swap_drain); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_LEAK_SCAN:      { pb_t b = {tmp,sz}; pb_u64(&b, (uint64_t)vm_leak_scan); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_MMAP_MIN:       { pb_t b = {tmp,sz}; pb_u64(&b,MMAP_MIN_ADDR); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_SUID_DUMPABLE:  { pb_t b = {tmp,sz}; pb_u64(&b,(uint64_t)suid_dumpable); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_LEASE_BREAK:    { pb_t b = {tmp,sz}; pb_u64(&b,(uint64_t)vfs_lease_break_time); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_NR_OPEN:        { pb_t b = {tmp,sz}; pb_u64(&b,(uint64_t)fs_nr_open); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_PTY_MAX: case PROC_F_SYS_PTY_NR:
		{ pb_t b = {tmp,sz}; pb_u64(&b,(uint64_t)(type == PROC_F_SYS_PTY_MAX ? pty_sysctl_max() : pty_sysctl_nr())); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_KEYS_FIRST ... PROC_F_SYS_KEYS_FIRST + SYS_KEYS_N - 1:
		{ pb_t b = {tmp,sz}; pb_u64(&b,(uint64_t)keys_sysctl[type - PROC_F_SYS_KEYS_FIRST]); pb_char(&b,'\n'); n=(int)(sz-b.rem); } break;
	case PROC_F_SYS_RANDOM_FIRST ... PROC_F_SYS_RANDOM_FIRST + SYS_RANDOM_N - 1:
		n = fill_sys_random(tmp, sz, type - PROC_F_SYS_RANDOM_FIRST); break;
	default: n = 0; break;
	}
	return n;
}


/* Render one /proc file into tmp (sz bytes); returns its length, sz when it
 * did not fit. */
static int procfs_fill(procfs_inode_priv_t *pr, char *tmp, size_t sz)
{
	int n = 0;
	switch (pr->type) {
	case PROC_F_VERSION:  n = fill_version(tmp,  sz); break;
	case PROC_F_CPUINFO:  n = fill_cpuinfo(tmp,  sz); break;
	case PROC_F_MEMINFO:  n = fill_meminfo(tmp,  sz); break;
	case PROC_F_KMSITES:  /* code addresses: the kernel's layout, as /proc/kallsyms */
		n = capable_task(task_current(), CAP_SYSLOG) ? kmt_report(tmp, sz) : 0;
		break;
	case PROC_F_DOMAINS:  n = capable_task(task_current(), CAP_SYSLOG) ? domains_report(tmp, sz) : 0; break;
	case PROC_F_MOUNTS:   n = fill_mounts(tmp,   sz); break;
	case PROC_F_UPTIME:   n = fill_uptime(tmp,   sz); break;
	case PROC_F_STAT:     n = fill_stat(tmp,     sz); break;
	case PROC_F_LOADAVG:  n = fill_loadavg(tmp,  sz); break;
	case PROC_F_PRESSURE:
	case PROC_F_PRESSURE + 1:
	case PROC_F_PRESSURE + 2:
		n = psi_show(pr->type - PROC_F_PRESSURE, tmp, sz); break;
	case PROC_F_INTERRUPTS: n = fill_interrupts(tmp, sz); break;
	case PROC_F_HWDIAG:   n = hwdiag_fill(tmp,   sz); break;
	case PROC_F_IOPORTS:  n = fill_resources(tmp, sz, 1); break;
	case PROC_F_IOMEM:    n = fill_resources(tmp, sz, 0); break;
	case PROC_F_KVM_EXITS: n = arch_kvm_exits_fill(tmp, sz); break;
	case PROC_F_ASESS_STATUS: n = fill_asess_status((uint64_t)pr->pid, tmp, sz); break;
	case PROC_F_ASESS_TASKS:  n = fill_asess_tasks((uint64_t)pr->pid, tmp, sz); break;
	case PROC_F_ASESS_DENIED: n = fill_asess_denied((uint64_t)pr->pid, tmp, sz); break;
	case PROC_F_CMDLINE:  n = fill_cmdline(tmp,  sz); break;
	case PROC_F_CONSOLES: n = serial_proc_consoles(tmp, sz); break;
	case PROC_F_FILESYSTEMS: n = fill_proc_filesystems(tmp, sz); break;
	case PROC_F_MODULES:  n = fill_modules(tmp,  sz); break;
	case PROC_F_SWAPS:    n = fill_swaps(tmp,    sz); break;
	case PROC_F_CGROUPS:  n = cgroup_proc_cgroups(tmp, sz); break;
	case PROC_F_KEYS:     n = keys_proc_keys(tmp, sz); break;
	case PROC_F_KEY_USERS: n = keys_proc_users(tmp, sz); break;
	case PROC_F_VMSTAT:   n = fill_vmstat(tmp,   sz); break;
	case PROC_F_PARTITIONS: n = fill_partitions(tmp, sz); break;
	case PROC_F_DISKSTATS: n = fill_diskstats(tmp, sz); break;
	case PROC_F_DEVICES:  n = fill_devices(tmp, sz); break;
	case PROC_F_MISC:     n = fill_misc(tmp, sz); break;
	case PROC_F_P_STATUS: n = fill_proc_status(tmp, sz, pr->pid); break;
	case PROC_F_P_STAT:
	case PROC_F_T_STAT:   n = fill_proc_stat(tmp, sz, pr->pid, pr->type == PROC_F_T_STAT); break;
	case PROC_F_P_STATM:  n = fill_proc_statm(tmp,  sz, pr->pid); break;
	case PROC_F_P_OOMADJ:
	case PROC_F_P_OOMSCORE: n = fill_proc_oom(tmp, pr->type, pr->pid); break;
	case PROC_F_P_SYSCALL: n = fill_proc_syscall(tmp, sz, pr->pid); break;
	case PROC_F_P_STACK:   n = fill_proc_stack(tmp, sz, pr->pid); break;
	case PROC_F_P_WCHAN:   tmp[0] = '0'; n = 1; break;     /* what Linux says of a task that runs, and to who may not know */
	case PROC_F_P_AUXV:   n = fill_proc_auxv(tmp, sz, pr->pid); break;
	case PROC_F_P_MOUNTINFO: n = (int)vfs_proc_mountinfo(tmp, sz); break;
	case PROC_F_P_CMDLINE:n = fill_proc_cmdline(tmp, sz, pr->pid); break;
	case PROC_F_P_MAPS:   n = fill_proc_maps(tmp,    sz, pr->pid); break;
	case PROC_F_P_SMAPS:  n = fill_proc_smaps(tmp,   sz, pr->pid, 0); break;
	case PROC_F_P_SMAPS_ROLLUP: n = fill_proc_smaps(tmp, sz, pr->pid, 1); break;
	case PROC_F_P_IO:
	case PROC_F_T_IO:     n = fill_proc_io(tmp, sz, pr->pid, pr->type == PROC_F_T_IO); break;
	case PROC_F_P_COREFILTER: n = fill_proc_corefilter(tmp, sz, pr->pid); break;
	case PROC_F_P_LIMITS:     n = fill_proc_limits(tmp, sz, pr->pid); break;
	case PROC_F_P_COMM:   n = fill_proc_comm(tmp,    sz, pr->pid); break;
	case PROC_F_P_LOGINUID:
	case PROC_F_P_SESSIONID: n = fill_proc_login(tmp, sz, pr->type, pr->pid); break;
	case PROC_F_NET_DEV:   n = fill_net_dev(tmp,   sz); break;
	case PROC_F_NET_TCP:   n = fill_net_tcp(tmp,   sz); break;
	case PROC_F_NET_UDP:   n = fill_net_udp(tmp,   sz); break;
	case PROC_F_NET_TCP6:  n = fill_net_inet6(tmp, sz, SOCK_STREAM); break;
	case PROC_F_NET_UDP6:  n = fill_net_inet6(tmp, sz, SOCK_DGRAM); break;
	case PROC_F_NET_ROUTE: n = fill_net_route(tmp, sz); break;
	case PROC_F_NET_ARP:   n = fill_net_arp(tmp,   sz); break;
	case PROC_F_NET_IF6:   n = fill_net_if_inet6(tmp, sz); break;
	case PROC_F_NET_UNIX:  n = fill_net_unix(tmp,  sz); break;
	case PROC_F_NET_PNP:   n = fill_net_pnp(tmp,   sz); break;
	default: n = fill_sysctl(tmp, sz, pr->type); break;
	}
	return n;
}

/* What an open /proc file keeps (f->priv): the rendered text read so far
 * (procfs_file_read), and for mounts the change count it has seen. */
typedef struct {
	textsnap_t       text;
	uint32_t         event;
	mnt_namespace_t *mnt_ns;   /* mounts: whose table it watches, held */
} procfs_snap_t;

/* made as the file is opened: 0 or -ENOMEM */
static int procfs_snap_make(vfs_file_t *f)
{
	procfs_snap_t *sn = kmalloc(sizeof *sn);
	if (!sn) return -ENOMEM;
	memset(sn, 0, sizeof *sn);
	textsnap_init(&sn->text);
	f->priv = sn;
	return 0;
}

static void procfs_snap_text_drop(procfs_snap_t *sn)
{
	if (sn) textsnap_drop(&sn->text);
}

/* textsnap's renderer: a file that cannot be rendered reads as empty */
static int procfs_fill_text(void *arg, char *buf, size_t sz)
{
	int n = procfs_fill(arg, buf, sz);
	return n < 0 ? 0 : n;
}

static int procfs_file_close(vfs_file_t *f)
{
	procfs_snap_t *sn = f->priv;
	procfs_snap_text_drop(sn);
	if (sn) mnt_ns_put(sn->mnt_ns);
	kfree(sn);
	f->priv = NULL;
	return 0;
}

static ssize_t procfs_file_read(vfs_file_t *f, void *buf, size_t len)
{
	procfs_inode_priv_t *pr = f->inode->priv;
	if (!pr) return -1;
	if (pr->type == PROC_F_CONFIGGZ) {   /* bytes, not text: straight from the image */
		size_t size = (size_t)(ikconfig_gz_end - ikconfig_gz);
		if (f->pos < 0 || (size_t)f->pos >= size) return 0;
		size_t n = size - (size_t)f->pos < len ? size - (size_t)f->pos : len;
		if (fop_copy_to(buf, ikconfig_gz + f->pos, n)) return -EFAULT;
		f->pos += (off_t)n;
		return (ssize_t)n;
	}
	/* what a task is doing in the kernel: only to who may trace it (Linux lock_trace) */
	if (pr->type == PROC_F_P_SYSCALL && !procfs_fds_visible(pr->pid)) return -EPERM;
	if ((pr->type == PROC_F_P_IO || pr->type == PROC_F_T_IO) && !procfs_fds_visible(pr->pid)) return -EACCES;
	/* kernel addresses: CAP_SYS_ADMIN too, as Linux proc_pid_stack */
	if (pr->type == PROC_F_P_STACK &&
	    (!procfs_fds_visible(pr->pid) || !capable_task(task_current(), CAP_SYS_ADMIN))) return -EACCES;

	/* The file is rendered when it is read from its start and kept with the
	 * open file; later reads go on from the copy, as Linux's seq_file keeps its
	 * place (textsnap). Each read rendered the whole file again and served one
	 * slice: a process with 20000 mappings read its maps in 12 s, quadratic in
	 * their number. */
	procfs_snap_t *sn = f->priv;
	int longer = pr->type == PROC_F_P_MAPS || pr->type == PROC_F_P_SMAPS ||
	             pr->type == PROC_F_MOUNTS || pr->type == PROC_F_P_MOUNTINFO;
	int maxo = longer ? PROCFS_MAPS_ORDER : PROCFS_MAX_ORDER;
	return textsnap_read(&sn->text, f, buf, len, procfs_fill_text, pr, maxo);
}

/* oom_score_adj: -1000..1000; anyone may make themselves a likelier victim,
 * lowering takes root */
/* /proc/PID/limits: the task's resource limits as Linux's table (fs/proc/base.c
 * lnames, rows by limit number, which the ABI sets: mips orders them its own
 * way), so prlimit(1), ulimit wrappers and monitoring read them; everyone may */
static void pb_pad(pb_t *b, const char *s, int w)
{
	int n = 0;
	for (; s[n]; n++) pb_char(b, s[n]);
	for (; n < w; n++) pb_char(b, ' ');
}

static void pb_limit(pb_t *b, uint64_t v)
{
	char t[24];
	if (v == RLIM_INFINITY) { pb_pad(b, "unlimited", 20); return; }
	int i = 23; t[i] = 0;
	do { t[--i] = (char)('0' + v % 10); v /= 10; } while (v);
	pb_pad(b, t + i, 20);
}

static int fill_proc_limits(char *buf, size_t sz, int pid)
{
	static const struct { const char *name, *unit; } ln[RLIM_NLIMITS] = {
		[RLIMIT_CPU]        = { "Max cpu time",          "seconds" },
		[RLIMIT_FSIZE]      = { "Max file size",         "bytes" },
		[2]                 = { "Max data size",         "bytes" },   /* RLIMIT_DATA */
		[RLIMIT_STACK]      = { "Max stack size",        "bytes" },
		[RLIMIT_CORE]       = { "Max core file size",    "bytes" },
		[RLIMIT_RSS]        = { "Max resident set",      "bytes" },
		[RLIMIT_NPROC]      = { "Max processes",         "processes" },
		[RLIMIT_NOFILE]     = { "Max open files",        "files" },
		[RLIMIT_MEMLOCK]    = { "Max locked memory",     "bytes" },
		[RLIMIT_AS]         = { "Max address space",     "bytes" },
		[10]                = { "Max file locks",        "locks" },   /* RLIMIT_LOCKS */
		[RLIMIT_SIGPENDING] = { "Max pending signals",   "signals" },
		[12]                = { "Max msgqueue size",     "bytes" },   /* RLIMIT_MSGQUEUE */
		[13]                = { "Max nice priority",     0 },
		[14]                = { "Max realtime priority", 0 },
		[15]                = { "Max realtime timeout",  "us" },
	};
	process_t *p = find_proc(pid);
	if (!p) return 0;
	pb_t b = {buf, sz};
	pb_pad(&b, "Limit", 25); pb_char(&b, ' ');
	pb_pad(&b, "Soft Limit", 20); pb_char(&b, ' ');
	pb_pad(&b, "Hard Limit", 20); pb_char(&b, ' ');
	pb_pad(&b, "Units", 10); pb_char(&b, '\n');
	for (int i = 0; i < RLIM_NLIMITS; i++) {
		if (!ln[i].name) continue;
		uint64_t cur, max;
		rlimit_get(p, i, &cur, &max);
		pb_pad(&b, ln[i].name, 25); pb_char(&b, ' ');
		pb_limit(&b, cur); pb_char(&b, ' ');
		pb_limit(&b, max); pb_char(&b, ' ');
		if (ln[i].unit) pb_pad(&b, ln[i].unit, 10);
		pb_char(&b, '\n');
	}
	proc_put(p);
	return (int)(sz - b.rem);
}

/* /proc/PID/coredump_filter: which mappings a core dump holds, "%08x" as Linux */
static int fill_proc_corefilter(char *buf, size_t sz, int pid)
{
	process_t *p = find_proc(pid);
	if (!p) return 0;
	unsigned v = proc_coredump_filter(p);
	proc_put(p);
	if (sz < 10) return 0;
	for (int i = 7; i >= 0; i--) { buf[7 - i] = "0123456789abcdef"[(v >> (i * 4)) & 0xf]; }
	buf[8] = '\n';
	return 9;
}

/* Written as a number in any base strtoul takes (0x.., 0.., decimal), only
 * its nine known bits kept; by whoever may trace the task (Linux's
 * PTRACE_MODE_READ gate on the file) */
static ssize_t corefilter_write(int pid, const void *buf, size_t len)
{
	char tmp[24];
	size_t n = len < sizeof(tmp) - 1 ? len : sizeof(tmp) - 1;
	if (fop_copy_from(tmp, buf, n) != 0) return -EFAULT;
	tmp[n] = '\0';
	int i = 0, base = 10;
	while (tmp[i] == ' ' || tmp[i] == '\t') i++;
	if (tmp[i] == '0' && (tmp[i + 1] == 'x' || tmp[i + 1] == 'X')) { base = 16; i += 2; }
	else if (tmp[i] == '0') base = 8;
	unsigned long v = 0;
	int digits = 0;
	for (;; i++, digits++) {
		char c = tmp[i];
		int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : 99;
		if (d >= base) break;
		v = v * (unsigned)base + (unsigned)d;
	}
	if (!digits && base != 8) return -EINVAL;
	if (!proc_may_access(pid)) return -EACCES;
	process_t *p = find_proc(pid);
	if (!p) return -ESRCH;
	p->coredump_filter_x = (uint16_t)((v & 0x1ff) ^ CORE_FILTER_DEFAULT);
	proc_put(p);
	return (ssize_t)len;
}

static ssize_t oom_adj_write(int pid, const void *buf, size_t len)
{
	char tmp[16];
	size_t n = len < sizeof(tmp) - 1 ? len : sizeof(tmp) - 1;
	if (fop_copy_from(tmp, buf, n) != 0) return -EFAULT;
	tmp[n] = '\0';
	int neg = tmp[0] == '-', i = neg, v = 0;
	if (tmp[i] < '0' || tmp[i] > '9') return -EINVAL;
	for (; tmp[i] >= '0' && tmp[i] <= '9'; i++) v = v * 10 + (tmp[i] - '0');
	if (neg) v = -v;
	if (v < -1000 || v > 1000) return -EINVAL;
	process_t *p = find_proc(pid);
	if (!p) return -ESRCH;
	process_t *me = task_current();
	/* lowering it takes CAP_SYS_RESOURCE (Linux __set_oom_adj); another user's
	 * process takes the capability too */
	int ok = capable_task(me, CAP_SYS_RESOURCE) || ((me->euid == p->uid) && v >= p->oom_score_adj);
	if (ok) p->oom_score_adj = v;
	proc_put(p);
	return ok ? (ssize_t)len : -13;
}

/* kernel.hostname: CAP_SYS_ADMIN over the UTS namespace's owner */
/* hostname (dom 0) or domainname (1): the caller's UTS namespace, as Linux's
 * proc_do_uts_string; domainname said EPERM to root (LTP splice06) */
static ssize_t uts_name_write(const void *buf, size_t len, int dom)
{
	if (len == 0 || len >= 65) return -EINVAL;
	char tmp[65];
	if (fop_copy_from(tmp, buf, len) != 0) return -EFAULT;
	size_t n = len;
	if (n > 0 && tmp[n-1] == '\n') n--;
	if (n >= 65) return -EINVAL;
	if (!uts_ns_may_set()) return -EPERM;   /* CAP_SYS_ADMIN over the namespace's owner */
	if (n > 0) {
		uts_namespace_t *ns = current_uts();
		char *dst = dom ? ns->domainname : ns->nodename;
		memcpy(dst, tmp, n);
		dst[n] = '\0';
		uts_proc_notify();
	}
	return (ssize_t)len;
}

/* /proc/sys/kernel/printk: its first number is the console level, as dmesg -n */
static ssize_t printk_sysctl_write(const void *buf, size_t len)
{
	process_t *c = task_current();
	if (c && !capable_task(c, CAP_SYS_ADMIN)) return -EPERM;   /* uid 0 without the capability is no exception */
	char tmp[16];
	size_t n = len < sizeof(tmp) - 1 ? len : sizeof(tmp) - 1;
	if (fop_copy_from(tmp, buf, n) != 0) return -EFAULT;
	tmp[n] = '\0';
	size_t i = 0;
	while (i < n && (tmp[i] == ' ' || tmp[i] == '\t')) i++;
	if (tmp[i] < '1' || tmp[i] > '8') return -EINVAL;
	klog_set_console_level(klog_level_from_linux(tmp[i] - '0'));
	return (ssize_t)len;
}

/* net.ipv4.ip_forward: 0 or 1, this network namespace's, CAP_NET_ADMIN */
/* "LOW HIGH", group ids of the writer's user namespace; LOW above HIGH is nobody, kept
 * and read as "1 0" */
static ssize_t sysctl_write_ping_groups(const void *buf, size_t len)
{
	process_t *c = task_current();
	if (!capable_task(c, CAP_NET_ADMIN)) return -EPERM;
	char t[32];
	if (!len || len >= sizeof(t)) return -EINVAL;
	if (fop_copy_from(t, buf, len) != 0) return -EFAULT;
	t[len] = '\0';
	uint32_t g[2], *kept = current_net_ns()->ping_gid;
	const char *q = t;
	for (int i = 0; i < 2; i++) {
		uint64_t x = 0;
		while (*q == ' ' || *q == '\t') q++;
		if (*q < '0' || *q > '9') return -EINVAL;
		while (*q >= '0' && *q <= '9') if ((x = x * 10 + (uint64_t)(*q++ - '0')) > 0x7fffffff) return -EINVAL;
		if (*q && *q != ' ' && *q != '\t' && *q != '\n') return -EINVAL;
		g[i] = make_kgid(c->user_ns, (uint32_t)x);
		if (g[i] == (uint32_t)-1) return -EINVAL;
	}
	int none = g[0] > g[1];
	kept[0] = none ? 1 : g[0];
	kept[1] = none ? 0 : g[1];
	return (ssize_t)len;
}
static ssize_t sysctl_write_ip_forward(const void *buf, size_t len)
{
	process_t *c = task_current();
	if (c && !capable_task(c, CAP_NET_ADMIN)) return -EPERM;
	char v;
	if (!len || fop_copy_from(&v, buf, 1) != 0) return len ? -EFAULT : -EINVAL;
	if (v != '0' && v != '1') return -EINVAL;
	current_net_ns()->ip_forward = v == '1';
	return (ssize_t)len;
}
static ssize_t sysctl_write_ipv4(int type, const void *buf, size_t len)
{
	return type == PROC_F_SYS_PING_GROUPS ? sysctl_write_ping_groups(buf, len) : sysctl_write_ip_forward(buf, len);
}

/* fs.inotify.*: a positive int, CAP_SYS_ADMIN, as on Linux */
static ssize_t sysctl_write_inotify(int type, const void *buf, size_t len)
{
	process_t *c = task_current();
	if (c && !capable_task(c, CAP_SYS_ADMIN)) return -EPERM;
	char tmp[24];
	size_t n = len < sizeof(tmp) - 1 ? len : sizeof(tmp) - 1;
	if (fop_copy_from(tmp, buf, n) != 0) return -EFAULT;
	tmp[n] = '\0';
	if (tmp[0] < '0' || tmp[0] > '9') return -EINVAL;
	unsigned long v = 0;
	char *q = tmp;
	for (; *q >= '0' && *q <= '9' && v <= 0x7fffffffUL; q++) v = v * 10 + (unsigned long)(*q - '0');
	if (v == 0 || v > 0x7fffffffUL || (*q && *q != '\n' && *q != ' ')) return -EINVAL;
	if (type == PROC_F_SYS_INOTIFY_FIRST)          inotify_max_user_instances = v;
	else if (type == PROC_F_SYS_INOTIFY_FIRST + 1) inotify_max_user_watches = v;
	else                                           inotify_max_queued_events = v;
	return (ssize_t)len;
}

static ssize_t sysctl_write_root_int(const char *buf, size_t len, long max, int *out);

/* fs.epoll.max_user_watches: root; 0: nobody may watch anything more */
static ssize_t sysctl_write_epoll(const void *buf, size_t len)
{
	int v = -1;
	ssize_t r = sysctl_write_root_int(buf, len, 0x7fffffff, &v);
	if (v >= 0) epoll_set_max_watches(v);
	return r;
}

/* kernel.ctrl-alt-del, kernel.sysrq (plain ints) and kernel.cad_pid (a pid
 * as the reader's namespace numbers it; a write names a task that must
 * exist, ESRCH otherwise, as Linux's proc_do_cad_pid) */
static int kint_sysctl_get(int i)
{
	switch (i) {
	case 0: return __atomic_load_n(&sysctl_ctrl_alt_del, __ATOMIC_RELAXED);
	case 1: return __atomic_load_n(&sysctl_sysrq, __ATOMIC_RELAXED);
	default: return (int)pid_to_user(__atomic_load_n(&cad_pid, __ATOMIC_RELAXED));
	}
}

static int kint_sysctl_set(int i, int v)
{
	switch (i) {
	case 0: __atomic_store_n(&sysctl_ctrl_alt_del, v, __ATOMIC_RELAXED); return 0;
	case 1: __atomic_store_n(&sysctl_sysrq, v, __ATOMIC_RELAXED); return 0;
	default: {
		process_t *p = v > 0 ? proc_get_user(v) : NULL;   /* a task that exists, as the writer numbers it */
		if (!p) return -ESRCH;
		__atomic_store_n(&cad_pid, (pid_t)p->tgid, __ATOMIC_RELAXED);
		proc_put(p);
		return 0;
	}
	}
}

/* kernel.keys.*: Linux security/keys/sysctl.c, proc_dointvec_minmax: quotas from 1, root only */
static ssize_t sysctl_write_keys(int k, const void *buf, size_t len)
{
	int v = keys_sysctl[k];
	ssize_t r = sysctl_write_root_int(buf, len, 0x7fffffff, &v);
	if (r < 0) return r;
	if (v < (k < 4 ? 1 : 0)) return -EINVAL;
	keys_sysctl[k] = v;
	return r;
}

/* A root-only number 0..max (vm.swappiness, vm.swap_drain): a shell's newline,
 * written apart, is taken as nothing. */
static ssize_t sysctl_write_root_int(const char *buf, size_t len, long max, int *out)
{
	process_t *c = task_current();
	if (c && !capable_task(c, CAP_SYS_ADMIN)) return -EPERM;
	char tmp[16];
	size_t n = len < sizeof(tmp) - 1 ? len : sizeof(tmp) - 1;
	if (fop_copy_from(tmp, buf, n) != 0) return -EFAULT;
	tmp[n] = '\0';
	if (tmp[0] == '\n') return (ssize_t)len;
	if (tmp[0] < '0' || tmp[0] > '9') return -EINVAL;
	long v = 0;
	for (char *q = tmp; *q >= '0' && *q <= '9' && v <= max; q++) v = v * 10 + (*q - '0');
	if (v > max) return -EINVAL;
	*out = (int)v;
	return (ssize_t)len;
}

/* fs.nr_open: a word of descriptors at least, as Linux: with 0 no program starts any more */
static ssize_t sysctl_write_nr_open(const void *buf, size_t len)
{
	int v = fs_nr_open;
	ssize_t r = sysctl_write_root_int(buf, len, 0x7FFFFFF8, &v);
	if (r < 0) return r;
	if (v < 8 * (int)sizeof(long)) return -EINVAL;
	fs_nr_open = v;
	return r;
}

/* vm.drop_caches (as Linux: 1 page cache, 2 slab, 3 both, 4 quiet; else EINVAL)
 * and vm.min_free_kbytes, root's */
static ssize_t vm_sysctl_write(int type, const void *buf, size_t len)
{
	int v = 0;
	ssize_t r = sysctl_write_root_int(buf, len, type == PROC_F_SYS_DROP_CACHES ? 4 : 0x7fffffff, &v);
	if (r < 0) return r;
	if (type == PROC_F_SYS_DROP_CACHES) {
		if (v < 1) return -EINVAL;
		vm_drop_caches(v);
		return r;
	}
	if (type == PROC_F_SYS_NR_HUGEPAGES) {   /* the pool, as /sys/kernel/mm/hugepages: pages in use stay */
		huge2m_nr_set(v);
		return r;
	}
	int e = vm_set_min_free_kbytes((uint64_t)v);
	return e ? e : r;
}

/* fs.pipe-max-size (root or CAP_SYS_RESOURCE) and fs.pipe-user-pages-{soft,hard} (root) */
static ssize_t pipe_sysctl_write(int type, const void *buf, size_t len)
{
	if (type == PROC_F_SYS_PIPE_USER_SOFT || type == PROC_F_SYS_PIPE_USER_HARD) {
		int v = 0;
		ssize_t r = sysctl_write_root_int(buf, len, 0x7fffffff, &v);
		if (r < 0) return r;
		if (type == PROC_F_SYS_PIPE_USER_SOFT) pipe_user_pages_soft = (unsigned long)v;
		else pipe_user_pages_hard = (unsigned long)v;
		return r;
	}
	if (type == PROC_F_SYS_PIPE_MAX) {
		process_t *c = task_current();
		if (c && !capable_task(c, CAP_SYS_RESOURCE)) return -EPERM;   /* uid 0 without the capability is no exception */
		char tmp[24];
		size_t n = len < sizeof(tmp) - 1 ? len : sizeof(tmp) - 1;
		if (fop_copy_from(tmp, buf, n) != 0) return -EFAULT;
		tmp[n] = '\0';
		unsigned long v = 0;
		for (char *q = tmp; *q >= '0' && *q <= '9'; q++) v = v * 10 + (unsigned long)(*q - '0');
		if (v < PAGE_SIZE || v > (1UL << 31)) return -EINVAL;
		pipe_max_size = v;
		return (ssize_t)len;
	}
	return -EINVAL;
}

/* kernel.shm_next_id / msg_next_id: -1 or an id (CRIU), CAP_SYS_ADMIN */
static ssize_t next_id_write(int type, const void *buf, size_t len)
{
	if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -EPERM;
	char tmp[24];
	if (len == 0 || len >= sizeof tmp) return -EINVAL;
	if (fop_copy_from(tmp, buf, len) != 0) return -EFAULT;
	size_t k = 0;
	int neg = tmp[0] == '-';
	if (neg) k++;
	long v = 0;
	size_t d0 = k;
	for (; k < len && tmp[k] >= '0' && tmp[k] <= '9' && v < 0x7fffffff; k++) v = v * 10 + (tmp[k] - '0');
	if (k == d0 || (k < len && tmp[k] != '\n')) return -EINVAL;
	int r = sysvipc_set_next_id(type == PROC_F_SYS_SHM_NEXT_ID ? SYSVIPC_SHM : SYSVIPC_MSG, neg ? -v : v);
	return r ? r : (ssize_t)len;
}

/* /proc/sysrq-trigger, as Linux's: root, whatever kernel.sysrq says; the
 * keys are kernel/sysrq.c's, the same the keyboard's Alt+SysRq reaches. */
static ssize_t sysrq_write(const void *buf, size_t len)
{
	if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -EPERM;
	char k;
	if (len == 0) return 0;
	if (fop_copy_from(&k, buf, 1) != 0) return -EFAULT;
	if (k == '\n') return (ssize_t)len;   /* echo's newline, written apart: no key */
	sysrq_handle(k, 0);
	return (ssize_t)len;
}

/* ranix_netconsole: the ranix.netconsole= text, or "off" (root) */
static ssize_t sysctl_netcon_write(const void *buf, size_t len)
{
	if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -EPERM;
	char tmp[128];
	if (len == 0 || len >= sizeof(tmp)) return -EINVAL;
	if (fop_copy_from(tmp, buf, len) != 0) return -EFAULT;
	size_t n = len;
	if (tmp[n - 1] == '\n') n--;
	tmp[n] = '\0';
	int r = netconsole_configure(tmp);
	return r ? r : (ssize_t)len;
}

/* ranix_deadline: seconds (root) */
static ssize_t sysctl_deadline_write(const void *buf, size_t len)
{
	if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -EPERM;
	char tmp[16];
	if (len == 0 || len >= sizeof(tmp)) return -EINVAL;
	if (fop_copy_from(tmp, buf, len) != 0) return -EFAULT;
	size_t n = len;
	if (tmp[n-1] == '\n') n--;
	if (n == 0 || n > 9) return -EINVAL;
	unsigned v = 0;
	for (size_t i = 0; i < n; i++) {
		if (tmp[i] < '0' || tmp[i] > '9') return -EINVAL;
		v = v * 10 + (unsigned)(tmp[i] - '0');
	}
	if (!wdog_deadline_set) return -ENOSYS;   /* no deadline on this arch */
	int r = wdog_deadline_set(v);
	return r ? r : (ssize_t)len;
}

/* /proc/PID/comm and task/TID/comm: a thread names one of its own process
 * (pthread_setname_np), any other writer is EINVAL; a longer name is cut and
 * the write still taken whole, as Linux's comm_write */
static ssize_t comm_write(int pid, const void *buf, size_t len)
{
	char name[TASK_COMM_LEN] = "";
	if (fop_copy_from(name, buf, len < sizeof name ? len : sizeof name - 1) != 0) return -EFAULT;
	process_t *p = find_proc(pid);
	if (!p) return -ESRCH;
	int own = p->tgid == task_current()->tgid;
	if (own) proc_set_comm(p, name);
	proc_put(p);
	return own ? (ssize_t)len : -EINVAL;
}

/* /proc/PID/loginuid: a task says it for itself only, the whole number in one
 * write; 4294967295 takes it away. Parsed as Linux's kstrtou32: one plus sign
 * may lead, one newline may end it. */
static ssize_t loginuid_write(vfs_file_t *f, int pid, const void *buf, size_t len)
{
	process_t *p = find_proc(pid), *me = task_current();
	if (p) proc_put(p);
	if (p != me) return -EPERM;
	if (f->pos) return -EINVAL;
	char tmp[36], *s = tmp;
	size_t n = len < sizeof tmp ? len : sizeof tmp - 1;
	if (fop_copy_from(tmp, buf, n) != 0) return -EFAULT;
	tmp[n] = '\0';
	if (*s == '+') s++;
	if (*s < '0' || *s > '9') return -EINVAL;
	uint64_t v = 0;
	for (; *s >= '0' && *s <= '9'; s++)
		if ((v = v * 10 + (uint64_t)(*s - '0')) > AUDIT_NONE) return -ERANGE;
	if (*s == '\n') s++;
	if (*s) return -EINVAL;
	uint32_t uid = (uint32_t)v;
	int err = uid_from_user(&uid);   /* AUDIT_NONE stays what it is */
	if (!err) err = audit_set_loginuid(uid);
	return err ? err : (ssize_t)len;
}

/* /proc/PID's writable files */
static ssize_t procfs_pid_write(vfs_file_t *f, const void *buf, size_t len)
{
	procfs_inode_priv_t *pr = f->inode->priv;
	if (!pr) return -1;
	switch (pr->type) {
	case PROC_F_P_OOMADJ:     return oom_adj_write(pr->pid, buf, len);
	case PROC_F_P_COREFILTER: return corefilter_write(pr->pid, buf, len);
	case PROC_F_P_COMM:       return comm_write(pr->pid, buf, len);
	case PROC_F_P_LOGINUID:   return loginuid_write(f, pr->pid, buf, len);
	}
	return -EINVAL;   /* read only: root may open it to write, there is nothing to write with */
}

static ssize_t procfs_sysctl_write(vfs_file_t *f, const void *buf, size_t len)
{
	procfs_inode_priv_t *pr = f->inode->priv;
	if (!pr) return -1;

	if (pr->type == PROC_F_SYS_HOSTNAME) return uts_name_write(buf, len, 0);
	if (pr->type == PROC_F_SYS_DOMAINNAME) return uts_name_write(buf, len, 1);
	if (pr->type == PROC_F_SYS_SHM_NEXT_ID || pr->type == PROC_F_SYS_MSG_NEXT_ID)
		return next_id_write(pr->type, buf, len);
	if (pr->type >= PROC_F_SYS_IPC_FIRST && pr->type <= PROC_F_SYS_IPC_FIRST + 5) {   /* the six SysV limits, as Linux */
		if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -EPERM;
		char tmp[24];
		if (len == 0 || len >= sizeof tmp) return -EINVAL;
		if (fop_copy_from(tmp, buf, len) != 0) return -EFAULT;
		uint64_t v = 0; size_t k = 0;
		for (; k < len && tmp[k] >= '0' && tmp[k] <= '9'; k++) {
			uint64_t d = (uint64_t)(tmp[k] - '0');
			if (v > (~0ULL - d) / 10) return -EINVAL;   /* past 64 bits */
			v = v * 10 + d;
		}
		if (k == 0 || (k < len && tmp[k] != '\n')) return -EINVAL;
		if (v > (uint64_t)~0UL) return -EINVAL;   /* an unsigned long's */
		const char *nm = ipc_limit_names[pr->type - PROC_F_SYS_IPC_FIRST];
		int r = nm[0] == 'm' ? sysvipc_set_msg(nm, v) : sysvipc_set_shm(nm, v);
		return r ? r : (ssize_t)len;
	}
	if (pr->type == PROC_F_SYS_CORE_PATTERN) {
		if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -EPERM;
		if (len == 0 || len >= 128) return -EINVAL;
		char tmp[128];
		if (fop_copy_from(tmp, buf, len) != 0) return -EFAULT;
		size_t n = len;
		if (n > 0 && tmp[n-1] == '\n') n--;
		memcpy(core_pattern, tmp, n);
		core_pattern[n] = '\0';
		return (ssize_t)len;
	}
	if (pr->type == PROC_F_SYS_RANIX_SPLASH) {
		if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -EPERM;
		char tmp[16];
		if (len == 0 || len >= sizeof(tmp)) return -EINVAL;
		if (fop_copy_from(tmp, buf, len) != 0) return -EFAULT;
		long r = splash_ctl_write(tmp, len);
		return r ? (ssize_t)r : (ssize_t)len;
	}
	if (pr->type == PROC_F_SYS_RANIX_NETCON) return sysctl_netcon_write(buf, len);
	if (pr->type == PROC_F_SYSRQ) return sysrq_write(buf, len);
	if (pr->type == PROC_F_SYS_RANIX_DEADLINE) return sysctl_deadline_write(buf, len);
	if (pr->type == PROC_F_SYS_DROP_CACHES || pr->type == PROC_F_SYS_MIN_FREE ||
	    pr->type == PROC_F_SYS_NR_HUGEPAGES) return vm_sysctl_write(pr->type, buf, len);
	if (pr->type == PROC_F_SYS_SWAPPINESS) return sysctl_write_root_int(buf, len, 200, &vm_swappiness);
	if (pr->type == PROC_F_SYS_MAX_MAP_COUNT) return sysctl_write_root_int(buf, len, 0x7fffffff, &vm_max_map_count);
	if (pr->type == PROC_F_SYS_SWAP_DRAIN) return sysctl_write_root_int(buf, len, 86400, &vm_swap_drain);
	if (pr->type == PROC_F_SYS_LEAK_SCAN) return sysctl_write_root_int(buf, len, 86400, &vm_leak_scan);
	if (pr->type == PROC_F_SYS_LEASE_BREAK) return sysctl_write_root_int(buf, len, 86400, &vfs_lease_break_time);
	if (pr->type == PROC_F_SYS_NR_OPEN) return sysctl_write_nr_open(buf, len);
	if (pr->type >= PROC_F_SYS_PROTECTED_FIRST && pr->type < PROC_F_SYS_PROTECTED_FIRST + VFS_PROTECTED_N) {
		int i = pr->type - PROC_F_SYS_PROTECTED_FIRST;
		return sysctl_write_root_int(buf, len, vfs_protected[i].max, vfs_protected[i].v);
	}
	if (pr->type >= PROC_F_SYS_KINT_FIRST && pr->type <= PROC_F_SYS_KINT_FIRST + 2) {
		int v = 0;
		ssize_t r = sysctl_write_root_int(buf, len, 0x7fffffff, &v);
		if (r < 0) return r;
		int e = kint_sysctl_set(pr->type - PROC_F_SYS_KINT_FIRST, v);
		return e ? e : r;
	}
	if (pr->type >= PROC_F_SYS_MQ_FIRST && pr->type <= PROC_F_SYS_MQ_FIRST + 4) {
		const mq_sysctl_t *m = &mq_sysctl[pr->type - PROC_F_SYS_MQ_FIRST];
		int v = *m->v;
		ssize_t r = sysctl_write_root_int(buf, len, m->max, &v);
		if (r < 0) return r;
		if (v < m->min) return -EINVAL;   /* Linux's ranges (ipc/mq_sysctl.c) */
		*m->v = v;
		return r;
	}
	if (pr->type >= PROC_F_SYS_INOTIFY_FIRST && pr->type <= PROC_F_SYS_INOTIFY_FIRST + 2) return sysctl_write_inotify(pr->type, buf, len);
	if (pr->type == PROC_F_SYS_EPOLL_WATCHES) return sysctl_write_epoll(buf, len);
	if ((unsigned)(pr->type - PROC_F_SYS_KEYS_FIRST) < SYS_KEYS_N) return sysctl_write_keys(pr->type - PROC_F_SYS_KEYS_FIRST, buf, len);
	if (pr->type == PROC_F_SYS_PTY_MAX) {   /* kernel.pty.max: root, 0..the build's limit */
		int v = pty_sysctl_max();
		ssize_t r = sysctl_write_root_int(buf, len, 0x7fffffff, &v);
		if (r < 0) return r;
		return pty_sysctl_set_max(v) == 0 ? r : -EINVAL;
	}
	if (pr->type == PROC_F_SYS_IP_FORWARD || pr->type == PROC_F_SYS_PING_GROUPS) return sysctl_write_ipv4(pr->type, buf, len);
	if (pr->type == PROC_F_SYS_PID_MAX) {   /* kernel.pid_max: root, 301..PID_MAX_LIMIT (Linux EINVAL outside) */
		int v = 0;
		ssize_t r = sysctl_write_root_int(buf, len, 0x7fffffff, &v);
		if (r < 0) return r;
		if (v < PID_MAX_MIN || v > (int)PID_MAX_LIMIT) return -EINVAL;
		__atomic_store_n(&pid_max, v, __ATOMIC_RELAXED);
		return r;
	}
	if (pr->type == PROC_F_SYS_PIPE_USER_SOFT || pr->type == PROC_F_SYS_PIPE_USER_HARD ||
	    pr->type == PROC_F_SYS_PIPE_MAX) return pipe_sysctl_write(pr->type, buf, len);
	if (pr->type == PROC_F_SYS_SUID_DUMPABLE) {   /* fs.suid_dumpable: 0, 1 or 2, root */
		process_t *c = task_current();
		if (c && !capable_task(c, CAP_SYS_ADMIN)) return -EPERM;
		char tmp[16];
		if (len == 0 || len >= sizeof(tmp)) return -EINVAL;
		if (fop_copy_from(tmp, buf, len) != 0) return -EFAULT;
		size_t n = len, i = 0;
		while (n && (tmp[n-1] == '\n' || tmp[n-1] == ' ' || tmp[n-1] == '\t')) n--;
		while (i < n && (tmp[i] == ' ' || tmp[i] == '\t')) i++;
		if (n - i != 1 || tmp[i] < '0' || tmp[i] > '2') return -EINVAL;
		suid_dumpable = tmp[i] - '0';
		return (ssize_t)len;
	}
	if (pr->type == PROC_F_SYS_PRINTK) return printk_sysctl_write(buf, len);
#if IS_ENABLED(CONFIG_MODULE_LOAD)
	if (pr->type == PROC_F_SYS_MODULES_OFF) {   /* 1, once: no write takes it back */
		if (!capable_task(task_current(), CAP_SYS_MODULE)) return -EPERM;
		char c[2] = "";
		if (!len || len > sizeof(c)) return -EINVAL;
		if (fop_copy_from(c, buf, len) != 0) return -EFAULT;
		if (c[0] != '1' || (len == 2 && c[1] != '\n')) return -EINVAL;
		__atomic_store_n(&modules_disabled, 1, __ATOMIC_SEQ_CST);
		return (ssize_t)len;
	}
#endif
	if (pr->type == PROC_F_SYS_KPTR_RESTRICT || pr->type == PROC_F_SYS_DMESG_RESTRICT) {
		process_t *c = task_current();
		if (c && !capable_task(c, CAP_SYS_ADMIN)) return -EPERM;   /* uid 0 without the capability is no exception */
		char tmp[16];
		size_t n = len < sizeof(tmp) - 1 ? len : sizeof(tmp) - 1;
		if (fop_copy_from(tmp, buf, n) != 0) return -EFAULT;
		tmp[n] = '\0';
		int v = (tmp[0] >= '0' && tmp[0] <= '9') ? tmp[0] - '0' : 0;
		if (pr->type == PROC_F_SYS_KPTR_RESTRICT) { if (v > 2) v = 2; kptr_restrict = v; }
		else                                       dmesg_restrict = v ? 1 : 0;
		return (ssize_t)len;
	}
	return -1;
}

/* maps and auxv of a task the caller may not trace do not open (Linux
 * proc_mem_open: EACCES); the fill functions check again at read */
static int procfs_file_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	(void)flags;
	procfs_inode_priv_t *pr = in->priv;
	if (pr && (pr->type == PROC_F_P_MAPS || pr->type == PROC_F_P_SMAPS ||
	           pr->type == PROC_F_P_SMAPS_ROLLUP || pr->type == PROC_F_P_AUXV) &&
	    !procfs_fds_visible(pr->pid))
		return -EACCES;
	return procfs_snap_make(f);
}

/* /proc files can be watched, as Linux's proc_reg_poll and proc_sys_poll:
 * always readable and writable; /proc/sys/kernel/hostname and domainname add
 * POLLPRI | POLLERR once after a change. systemd-journald watches hostname so,
 * and would not start when epoll refused the file (EPERM). */
static int procfs_sysctl_poll(vfs_file_t *f);
static struct poll_src *procfs_sysctl_poll_src(vfs_file_t *f);
static vfs_fops_t procfs_fops = {
	.open  = procfs_file_open,
	.read  = procfs_file_read,
	.write = procfs_sysctl_write,
	.close = procfs_file_close,
	.poll  = procfs_sysctl_poll,
	.poll_src = procfs_sysctl_poll_src,
};

/* /proc/domains: read as the others; root writes "NAME out" or "NAME in" to
 * have a driver run outside the kernel or in it (kernel/domain.c) */
static ssize_t procfs_domains_write(vfs_file_t *f, const void *buf, size_t len)
{
	char cmd[32];
	(void)f;
	if (!capable_task(task_current(), CAP_SYS_ADMIN)) return -EPERM;
	if (len > sizeof cmd) return -EINVAL;
	if (fop_copy_from(cmd, buf, len) != 0) return -EFAULT;
	long e = domains_command(cmd, len);
	return e < 0 ? e : (ssize_t)len;
}
static vfs_fops_t procfs_domains_fops = {
	.open  = procfs_file_open,
	.read  = procfs_file_read,
	.write = procfs_domains_write,
	.close = procfs_file_close,
	.poll  = procfs_sysctl_poll,
	.poll_src = procfs_sysctl_poll_src,
};

/* A task's own files (/proc/<pid>/maps, status, ...) have no poll method on
 * Linux, mounts and mountinfo aside: epoll refuses them, poll finds them ready. */
static vfs_fops_t procfs_pid_fops = {
	.no_poll = 1,
	.open  = procfs_file_open,
	.read  = procfs_file_read,
	.write = procfs_pid_write,
	.close = procfs_file_close,
};

static int procfs_sys_is_uts(vfs_file_t *f)
{
	procfs_inode_priv_t *pr = f->inode ? f->inode->priv : NULL;
	return pr && (pr->type == PROC_F_SYS_HOSTNAME || pr->type == PROC_F_SYS_DOMAINNAME);
}
static int procfs_sysctl_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	int r = procfs_file_open(in, f, flags);
	if (r) return r;
	((procfs_snap_t *)f->priv)->event = __atomic_load_n(&uts_proc_event, __ATOMIC_ACQUIRE);
	return 0;
}
static int procfs_sysctl_poll(vfs_file_t *f)
{
	int bits = POLLIN_SET | POLLOUT_SET;
	if (procfs_sys_is_uts(f) && f->priv) {
		procfs_snap_t *sn = f->priv;
		uint32_t now = __atomic_load_n(&uts_proc_event, __ATOMIC_ACQUIRE);
		if (sn->event != now) { sn->event = now; bits |= POLLPRI | POLLERR; }
	}
	return bits;
}
static struct poll_src *procfs_sysctl_poll_src(vfs_file_t *f) { return procfs_sys_is_uts(f) ? &uts_proc_src : NULL; }
static vfs_fops_t procfs_sysctl_fops = {
	.open  = procfs_sysctl_open,
	.read  = procfs_file_read,
	.write = procfs_sysctl_write,
	.close = procfs_file_close,
	.poll  = procfs_sysctl_poll,
	.poll_src = procfs_sysctl_poll_src,
};

/* /proc/<pid>/mounts and mountinfo: readable always, and POLLPRI | POLLERR
 * once the mount table changed since the open or the last poll (Linux
 * mounts_poll). The open file keeps the change count it has seen. */
static int procfs_mounts_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	(void)in; (void)flags;
	int r = procfs_snap_make(f);
	if (r) return r;
	procfs_snap_t *sn = f->priv;
	sn->mnt_ns = mnt_ns_get(current_mnt_ns());
	sn->event  = sn->mnt_ns->event;
	return 0;
}

static int procfs_mounts_poll(vfs_file_t *f)
{
	procfs_snap_t *sn = f->priv;
	if (!sn || !sn->mnt_ns) return POLLIN_SET;
	uint32_t now = sn->mnt_ns->event;
	if (sn->event == now) return POLLIN_SET;
	sn->event = now;
	return POLLIN_SET | POLLPRI | POLLERR;
}

static struct poll_src *procfs_mounts_poll_src(vfs_file_t *f)
{
	procfs_snap_t *sn = f->priv;
	return sn && sn->mnt_ns ? &sn->mnt_ns->changed : NULL;
}

static vfs_fops_t procfs_mounts_fops = {
	.open  = procfs_mounts_open,
	.read  = procfs_file_read,
	.poll  = procfs_mounts_poll,
	.poll_src = procfs_mounts_poll_src,
	.close = procfs_file_close,
};

static vfs_fops_t procfs_dir_fops = { 0 };

/* ── inode allocation ────────────────────────────────────────── */

/* Fixed numbers (directories, 0x7ffe..0xbfff) sit below 1<<32. A task's directory
 * has the task's number, and what is in it one by its name there (ino.h). */

/* A name that is a number as this directory would list it: digits, no zero in
 * front, no more than an int holds. Else -1. */
static int proc_name_num(const char *name)
{
	int64_t v = 0;
	if (name[0] == '0' && name[1]) return -1;
	const char *c = name;
	for (; *c >= '0' && *c <= '9' && v <= 0x7fffffff; c++) v = v * 10 + (*c - '0');
	return c == name || *c || v > 0x7fffffff ? -1 : (int)v;
}

/* A file made from a table (PROC_F_* type) outside any /proc/<pid> has one number
 * for its life, the same from stat and from the directory listing, as on Linux:
 * cp, find and tar compare it to tell files apart. */
#define PROC_FILE_INO_BASE (1ULL << 40)
static uint64_t proc_file_ino(int type)
{
	return PROC_FILE_INO_BASE | (uint32_t)(type & 0xfff);
}

/* ── /proc/<pid>/mem — cross-process memory R/W (gdb) ────────────────────────
 * The file offset is the virtual address in the target's address space. */

static ssize_t procfs_mem_rw(vfs_file_t *f, void *ubuf, size_t len, int write)
{
	procfs_inode_priv_t *pr = (procfs_inode_priv_t *)f->inode->priv;
	int err = 0;
	vm_space_t *vm = proc_access_vm(pr->pid, &err);   /* ptrace gate; pinned, vm_destroy to release */
	if (!vm) return err;
	uint64_t vaddr = (uint64_t)f->pos;
	char tmp[256];
	size_t done = 0;
	while (done < len) {
		size_t n = len - done; if (n > sizeof(tmp)) n = sizeof(tmp);
		size_t got;
		if (write) {
			if (fop_copy_from(tmp, (char *)ubuf + done, n) != 0) break;
			got = vm_access_remote(vm, vaddr + done, tmp, n, VM_REMOTE_WRITE);
		} else {
			got = vm_access_remote(vm, vaddr + done, tmp, n, 0);
			if (got && fop_copy_to((char *)ubuf + done, tmp, got) != 0) break;
		}
		done += got;
		if (got < n) break;
	}
	f->pos += (long)done;
	vm_destroy(vm);   /* drop our pin */
	return done ? (ssize_t)done : (len ? -5 : 0);   /* EIO: nothing mapped there */
}

static ssize_t procfs_mem_read(vfs_file_t *f, void *buf, size_t len)
{ return procfs_mem_rw(f, buf, len, 0); }
static ssize_t procfs_mem_write(vfs_file_t *f, const void *buf, size_t len)
{ return procfs_mem_rw(f, (void *)buf, len, 1); }

static int procfs_mem_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	(void)f; (void)flags;
	procfs_inode_priv_t *pr = in->priv;
	return pr && !procfs_fds_visible(pr->pid) ? -EACCES : 0;   /* Linux __mem_open */
}

static vfs_fops_t procfs_mem_fops = { .open = procfs_mem_open, .read = procfs_mem_read, .write = procfs_mem_write };

/* /proc/<pid>/environ: the environment strings exec put on its stack (Linux
 * env_start..env_end), read from its memory; 0400, and only to who may trace it */
static ssize_t procfs_environ_read(vfs_file_t *f, void *ubuf, size_t len)
{
	procfs_inode_priv_t *pr = (procfs_inode_priv_t *)f->inode->priv;
	if (!procfs_fds_visible(pr->pid)) return -EACCES;
	process_t *t = pr->pid ? proc_get((pid_t)pr->pid) : task_current();
	if (!t) return 0;
	uint64_t start = t->env_start, end = t->env_end;
	pid_t pid = t->pid;
	if (pr->pid) proc_put(t);
	if (f->pos < 0 || end <= start || (uint64_t)f->pos >= end - start) return 0;
	vm_space_t *vm = proc_get_vm(pid);   /* pinned; vm_destroy to release */
	if (!vm) return 0;
	uint64_t at = start + (uint64_t)f->pos;
	if (len > end - at) len = (size_t)(end - at);
	char tmp[256];
	size_t done = 0;
	while (done < len) {
		size_t n = len - done; if (n > sizeof(tmp)) n = sizeof(tmp);
		size_t got = vm_access_remote(vm, at + done, tmp, n, VM_REMOTE_PLAIN);
		if (got && fop_copy_to((char *)ubuf + done, tmp, got) != 0) {
			vm_destroy(vm);
			return done ? (ssize_t)done : -EFAULT;
		}
		done += got;
		if (got < n) break;
	}
	vm_destroy(vm);
	f->pos += (off_t)done;
	return (ssize_t)done;
}

static vfs_fops_t procfs_environ_fops = { .open = procfs_mem_open, .read = procfs_environ_read };

static vfs_inode_t *procfs_environ_inode(int pid)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	in->mode = S_IFREG | 0400;
	in->nlink = 1; in->refcount = 1;
	in->fops = &procfs_environ_fops;
	procfs_inode_priv_t *pr = kmalloc(sizeof(*pr));
	if (!pr) { kfree(in); return NULL; }
	memset(pr, 0, sizeof(*pr));
	pr->pid = pid;
	pr->type = PROC_F_P_ENVIRON;
	in->priv = pr;
	return in;
}

/* /proc/<pid>/pagemap: one 64-bit entry for each page of the task's address
 * space, at offset (address / PAGE_SIZE) * 8, as Linux lays it out
 * (Documentation/admin-guide/mm/pagemap.rst): bit 63 present, 62 on swap,
 * 61 a file's or a shared page, 56 mapped only here; bits 0-54 the frame
 * number, or for a swapped page the area (bits 0-4) and slot (5-54). Frame
 * and slot are shown only to an opener with CAP_SYS_ADMIN (Linux 4.2: they
 * locate memory for Rowhammer), else 0. Soft-dirty (bit 55) is not tracked. */
#define PM_PRESENT   (1ULL << 63)
#define PM_SWAP      (1ULL << 62)
#define PM_FILE      (1ULL << 61)
#define PM_EXCLUSIVE (1ULL << 56)
#define PM_FRAME     ((1ULL << 55) - 1)

/* the entry for va (vm->fault_lock held), v the VMA there or NULL */
static uint64_t pagemap_entry(vm_space_t *vm, const vma_t *v, uint64_t va, int show_pfn)
{
	if (!v) return 0;
	uint64_t pa = arch_vm_get_paddr(vm->root, va);
	if (pa) {
		uint64_t e = PM_PRESENT;
		if (show_pfn) e |= (pa >> 12) & PM_FRAME;
		if ((v->file && !(v->flags & VMA_ANON)) || (v->flags & VMA_SHARED)) e |= PM_FILE;
		page_t *pg = paddr_to_page(pa & ~(uint64_t)(PAGE_SIZE - 1));
		if (pg && pg->refcount == 1 && !arch_table_shared(vm, va)) e |= PM_EXCLUSIVE;
		return e;
	}
	const uint64_t *pte = arch_pte_find(vm, va);
	if (pte && swp_pte_is(*pte)) {
		uint64_t e = PM_SWAP;
		if (show_pfn) e |= (swp_area(*pte) | (swp_slot(*pte) << 5)) & PM_FRAME;
		return e;
	}
	return 0;
}

static ssize_t procfs_pagemap_read(vfs_file_t *f, void *ubuf, size_t len)
{
	procfs_inode_priv_t *pr = (procfs_inode_priv_t *)f->inode->priv;
	/* whole entries only (Linux pagemap_read) */
	if (f->pos < 0 || (f->pos & 7) || (len & 7)) return -EINVAL;
	if (!proc_may_access(pr->pid)) return -EPERM;
	int show_pfn = f->priv != NULL;   /* decided at open, by the opener */
	/* the page index first: the address of a far offset overflows 64 bits */
	if ((uint64_t)f->pos / 8 >= ARCH_USER_VA_END / PAGE_SIZE) return 0;
	uint64_t va = ((uint64_t)f->pos / 8) * PAGE_SIZE;
	uint64_t pages = (ARCH_USER_VA_END - va) / PAGE_SIZE;
	if (len / 8 < pages) pages = len / 8;
	vm_space_t *vm = proc_get_vm(pr->pid);   /* pinned; vm_destroy to release */
	if (!vm) return 0;   /* exited, or a kernel thread: no pages */
	uint64_t ent[64];
	size_t done = 0;
	while (pages) {
		unsigned n = pages < 64 ? (unsigned)pages : 64;
		/* under fault_lock, a chunk at a time: the tree finds each page's VMA,
		 * so a read across a hole does not walk page tables */
		uint64_t lf = spin_lock_irq(&vm->fault_lock);
		vma_t *v = vma_first_after_locked(vm, va);
		for (unsigned i = 0; i < n; i++) {
			uint64_t a = va + (uint64_t)i * PAGE_SIZE;
			while (v && v->vaddr + v->size <= a) v = v->next;
			ent[i] = pagemap_entry(vm, v && v->vaddr <= a ? v : NULL, a, show_pfn);
		}
		spin_unlock_irq(&vm->fault_lock, lf);
		if (fop_copy_to((char *)ubuf + done, ent, (size_t)n * 8) != 0) {
			vm_destroy(vm);
			return done ? (ssize_t)done : -EFAULT;
		}
		done += (size_t)n * 8;
		va += (uint64_t)n * PAGE_SIZE;
		pages -= n;
	}
	vm_destroy(vm);
	f->pos += (off_t)done;
	return (ssize_t)done;
}

static int procfs_pagemap_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	int r = procfs_mem_open(in, f, flags);
	if (r) return r;
	f->priv = capable_task(task_current(), CAP_SYS_ADMIN) ? (void *)1 : NULL;
	return 0;
}

static vfs_fops_t procfs_pagemap_fops = { .open = procfs_pagemap_open, .read = procfs_pagemap_read };

static vfs_inode_t *procfs_pagemap_inode(int pid)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	in->mode = S_IFREG | 0400;
	in->nlink = 1; in->refcount = 1;
	in->fops = &procfs_pagemap_fops;
	procfs_inode_priv_t *pr = kmalloc(sizeof(*pr));
	if (!pr) { kfree(in); return NULL; }
	memset(pr, 0, sizeof(*pr));
	pr->pid = pid;
	pr->type = PROC_F_P_PAGEMAP;
	in->priv = pr;
	return in;
}

static vfs_inode_t *procfs_mem_inode(int pid)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	in->mode = S_IFREG | 0600;
	in->nlink = 1; in->refcount = 1;
	in->fops = &procfs_mem_fops;
	procfs_inode_priv_t *pr = kmalloc(sizeof(*pr));
	if (!pr) { kfree(in); return NULL; }
	memset(pr, 0, sizeof(*pr));
	pr->pid = pid;
	in->priv = pr;
	return in;
}

static vfs_inode_t *procfs_inode_file(int pid, int type)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	in->ino     = pid < 0 ? proc_file_ino(type) : 0;
	in->mode    = S_IFREG | (type == PROC_F_P_OOMADJ || type == PROC_F_P_COREFILTER || type == PROC_F_P_COMM || type == PROC_F_P_LOGINUID ? 0644 :
	                         type == PROC_F_SYSRQ ? 0200 : type == PROC_F_KMSITES ? 0400 : type == PROC_F_DOMAINS ? 0600 : 0444);
	in->nlink   = 1;
	in->refcount= 1;
	in->fops    = (type == PROC_F_MOUNTS || type == PROC_F_P_MOUNTINFO) ? &procfs_mounts_fops :
	              type == PROC_F_DOMAINS ? &procfs_domains_fops :
	              pid >= 0 ? &procfs_pid_fops : &procfs_fops;
	if (type == PROC_F_CONFIGGZ) in->size = (uint64_t)(ikconfig_gz_end - ikconfig_gz);   /* as Linux */

	procfs_inode_priv_t *pr = kmalloc(sizeof(*pr));
	if (!pr) { kfree(in); return NULL; }
	memset(pr, 0, sizeof(*pr));
	pr->pid  = pid;
	pr->type = type;
	in->priv = pr;
	return in;
}

/* ── /proc/<pid>/fd/<n> symlink ──────────────────────────────── */

typedef struct { int pid; int fd_n; } procfs_fdlink_priv_t;

static int procfs_fdlink_readlink(vfs_inode_t *in, char *buf, size_t sz)
{
	procfs_fdlink_priv_t *pr = in->priv;
	if (!pr) return -1;
	int self = (pr->pid == 0);
	fd_table_t *fds = self ? task_current()->fds : proc_get_fds((pid_t)pr->pid);
	if (!fds) return -1;
	int ret = -1;
	vfs_file_t *f = fget_raw(fds, pr->fd_n);   /* pin the file across the deref */
	if (f) {
		if (f->inode) {
			/* a file with no path, named as Linux names it */
			char name[64];
			const char *path = f->path;
			mode_t m = f->inode->mode;
			if (!path[0]) {
				kout_t o;
				kout_init(&o, name, sizeof name);
				if ((m & 0xF000) == 0xC000 || S_ISFIFO(m)) {   /* S_IFSOCK, S_IFIFO */
					kout_s(&o, S_ISFIFO(m) ? "pipe:[" : "socket:[");
					kout_u(&o, f->inode->ino);
					kout_c(&o, ']');
				} else {
					kout_s(&o, "anon_inode:");
					kout_s(&o, f->inode->fops && f->inode->fops->anon_name ? f->inode->fops->anon_name : "[unknown]");
				}
				path = name;
			}
			size_t n = strlen(path);
			if (n + 1 <= sz) { memcpy(buf, path, n + 1); ret = 0; }
		}
		fput(f);
	}
	if (!self) fd_table_put(fds);
	return ret;
}

/* The open file itself, pinned, for a walk that cannot follow the text */
static vfs_file_t *procfs_fdlink_file(vfs_inode_t *in)
{
	procfs_fdlink_priv_t *pr = in->priv;
	if (!pr) return NULL;
	int self = (pr->pid == 0);
	fd_table_t *fds = self ? task_current()->fds : proc_get_fds((pid_t)pr->pid);
	if (!fds) return NULL;
	vfs_file_t *f = fget_raw(fds, pr->fd_n);
	if (!self) fd_table_put(fds);
	return f;
}

static vfs_iops_t procfs_fdlink_iops = {
	.readlink = procfs_fdlink_readlink, .link_file = procfs_fdlink_file,
};

static vfs_inode_t *procfs_fdlink_inode(int pid, int fd_n)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	in->mode     = S_IFLNK | 0777;
	in->nlink    = 1;
	in->refcount = 1;
	in->iops     = &procfs_fdlink_iops;
	procfs_fdlink_priv_t *pr = kmalloc(sizeof(*pr));
	if (!pr) { kfree(in); return NULL; }
	pr->pid = pid; pr->fd_n = fd_n;
	in->priv = pr;
	return in;
}

/* ── /proc/<pid>/fd directory ────────────────────────────────── */

typedef struct { int pid; } procfs_fddir_priv_t;

static int procfs_fds_visible(int pid);

/* fd/N of a task the reader may not trace is refused, EACCES as on Linux
 * (proc_fd_access_allowed): the link names the file, and walking it reaches
 * the file's attributes (walk_fdlink) */
static vfs_inode_t *procfs_fddir_lookup(vfs_inode_t *dir, const char *name)
{
	procfs_fddir_priv_t *pp = dir->priv;
	int pid = pp ? pp->pid : 0;
	int fd_n = proc_name_num(name);
	if (!*name) return NULL;
	if (!procfs_fds_visible(pid)) { vfs_walk_refuse(EACCES); return NULL; }   /* Linux: EACCES */
	if (fd_n < 0) return NULL;
	int self = (pid == 0);
	fd_table_t *fds = self ? task_current()->fds : proc_get_fds((pid_t)pid);
	if (!fds) return NULL;
	vfs_inode_t *ret = fd_is_open(fds, fd_n) ? procfs_fdlink_inode(pid, fd_n) : NULL;
	if (!self) fd_table_put(fds);
	return ret;
}

/* the fd table /proc/<pid>/fd and fdinfo list: pid 0 is the reader itself.
 * Release with procfs_fds_put. */
static fd_table_t *procfs_fds_get(int pid)
{
	return pid == 0 ? task_current()->fds : proc_get_fds((pid_t)pid);
}

static void procfs_fds_put(int pid, fd_table_t *fds)
{
	if (pid != 0) fd_table_put(fds);
}

/* The first open fd at or after pos, or -1. The directory position is the fd
 * number (the entry's next_off is fd + 1), as in Linux: a reader that closes
 * fds while it lists them (CPython's subprocess close_fds reads one entry per
 * getdents64) must not skip any, which "the idx-th open fd" did. */
static int procfs_fd_from(fd_table_t *fds, uint32_t pos)
{
	int cap = fd_table_cap(fds);
	for (int i = (int)pos; i < cap; i++)
		if (fd_is_open(fds, i)) return i;
	return -1;
}

/* one directory entry named by the number v */
static void procfs_num_dirent(vfs_dirent_t *out, int v, uint32_t idx, uint32_t mode)
{
	char rev[12]; int ri = 0, ti = 0;
	do { rev[ri++] = (char)('0' + v % 10); v /= 10; } while (v);
	while (ri) out->name[ti++] = rev[--ri];
	out->name[ti] = '\0';
	out->ino      = 0;
	out->mode     = mode;
	out->next_off = idx + 1;
}

static int procfs_fddir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	procfs_fddir_priv_t *pp = dir->priv;
	int pid = pp ? pp->pid : 0;
	if (!procfs_fds_visible(pid)) return -1;
	fd_table_t *fds = procfs_fds_get(pid);
	if (!fds) return -1;
	int i = procfs_fd_from(fds, idx);
	if (i >= 0) procfs_num_dirent(out, i, (uint32_t)i, S_IFLNK | 0777);
	procfs_fds_put(pid, fds);
	return i >= 0 ? 0 : -1;
}

INO_DIR_IOPS(procfs_fddir_iops, procfs_fddir_lookup, procfs_fddir_readdir);

static vfs_inode_t *procfs_fddir_inode(int pid)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	in->mode     = S_IFDIR | 0500;   /* Linux: the task's own (root's when not dumpable) */
	in->nlink    = 2;
	in->refcount = 1;
	in->iops     = &procfs_fddir_iops;
	in->fops     = &procfs_dir_fops;
	procfs_fddir_priv_t *pp = kmalloc(sizeof(*pp));
	if (!pp) { kfree(in); return NULL; }
	pp->pid = pid;
	in->priv = pp;
	return in;
}

/* ── /proc/<pid>/fdinfo: per open fd, its offset and open flags ──
 * Linux format ("pos:\t0\nflags:\t02\nmnt_id:\t0\nino:\t5\n"). As on Linux
 * the directory is 0555 and each file 0444, and the gate is the task: who may
 * not trace it (ptrace_may_access) opens neither, EACCES. Chromium's sandbox
 * chroots into /proc/self/fdinfo/: a directory nothing can be made in. */

typedef struct { int pid; int fd_n; } procfs_fdinfo_priv_t;

/* may the reader see task pid's open files? */
static int procfs_fds_visible(int pid)
{
	process_t *cur = task_current();
	if (pid == 0) return 1;
	process_t *t = proc_get((pid_t)pid);
	if (!t) return 0;
	/* Linux ptrace_may_access(READ): every uid of the target, and it dumpable,
	 * or CAP_SYS_PTRACE; a same-euid setuid or non-dumpable task stays hidden */
	int ok = t->tgid == cur->tgid || ptrace_may_access(t);
	proc_put(t);
	return ok;
}

/* the inode's owner, as Linux task_dump_owner: the task's euid/egid, but root
 * for all except the world-readable directories (itself, task/, fdinfo/) of a
 * task that is not dumpable (1). Set in->mode first. */
static void procfs_owned_by(vfs_inode_t *in, process_t *t)
{
	in->uid = t->euid; in->gid = t->egid;
	if (in->mode != (S_IFDIR | 0555) && task_dumpable(t) != 1) { in->uid = 0; in->gid = 0; }
}

static void procfs_owner(vfs_inode_t *in, int pid)
{
	process_t *t = pid ? proc_get((pid_t)pid) : task_current();
	if (!t) return;
	procfs_owned_by(in, t);
	if (pid) proc_put(t);
}

static int procfs_octal(char *b, unsigned v)
{
	char rev[12]; int r = 0, n = 0;
	b[n++] = '0';
	do { rev[r++] = (char)('0' + (v & 7)); v >>= 3; } while (v);
	while (r) b[n++] = rev[--r];
	return n;
}

static int procfs_decimal(char *b, uint64_t v)
{
	char rev[24]; int r = 0, n = 0;
	do { rev[r++] = (char)('0' + (int)(v % 10)); v /= 10; } while (v);
	while (r) b[n++] = rev[--r];
	return n;
}

static int procfs_cat(char *b, const char *s)
{
	int n = (int)strlen(s);
	memcpy(b, s, (size_t)n);
	return n;
}

static int procfs_fdinfo_format(int pid, int fd_n, char *b, size_t bsz)
{
	fd_table_t *fds = procfs_fds_get(pid);
	if (!fds) return -1;
	vfs_file_t *f = fget_raw(fds, fd_n);   /* pin the file across the deref */
	unsigned flags = f ? (unsigned)f->flags : 0;
	if (f && fd_is_cloexec(fds, fd_n)) flags |= 02000000;   /* O_CLOEXEC, as Linux shows it */
	procfs_fds_put(pid, fds);
	if (!f) return -1;
	int n = 0;
	n += procfs_cat(b + n, "pos:\t");
	n += procfs_decimal(b + n, (uint64_t)(f->pos < 0 ? 0 : f->pos));
	n += procfs_cat(b + n, "\nflags:\t");
	n += procfs_octal(b + n, flags);
	n += procfs_cat(b + n, "\nmnt_id:\t");
	{
		uint32_t id;
		vfs_file_mount_root(f, &id);   /* the mountinfo ID of the mount it was opened through */
		n += procfs_decimal(b + n, id);
	}
	n += procfs_cat(b + n, "\nino:\t");
	n += procfs_decimal(b + n, f->inode ? (uint64_t)f->inode->ino : 0);
	b[n++] = '\n';
	n += eventfd_fdinfo(f, b + n, bsz - (size_t)n);   /* 0 unless an eventfd */
	n += pidfd_fdinfo(f, b + n, bsz - (size_t)n);     /* 0 unless a pidfd */
	fput(f);
	return n;
}

static ssize_t procfs_fdinfo_read(vfs_file_t *f, void *buf, size_t len)
{
	procfs_fdinfo_priv_t *pr = f->inode->priv;
	if (!procfs_fds_visible(pr->pid)) return -EACCES;
	char tmp[256];   /* generic lines (~80) plus an eventfd's three */
	int n = procfs_fdinfo_format(pr->pid, pr->fd_n, tmp, sizeof(tmp));
	if (n < 0) return -ENOENT;   /* closed since the lookup */
	if (f->pos >= (off_t)n) return 0;
	size_t avail = (size_t)(n - f->pos);
	if (len > avail) len = avail;
	if (fop_copy_to(buf, tmp + f->pos, len) != 0) return -EFAULT;
	f->pos += (off_t)len;
	return (ssize_t)len;
}

static vfs_fops_t procfs_fdinfo_fops = { .read = procfs_fdinfo_read };

static vfs_inode_t *procfs_fdinfo_inode(int pid, int fd_n)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	in->mode     = S_IFREG | 0444;   /* as Linux: fdinfo/ is the gate */
	in->nlink    = 1;
	in->refcount = 1;
	in->fops     = &procfs_fdinfo_fops;
	procfs_owner(in, pid);
	procfs_fdinfo_priv_t *pr = kmalloc(sizeof(*pr));
	if (!pr) { kfree(in); return NULL; }
	pr->pid = pid; pr->fd_n = fd_n;
	in->priv = pr;
	return in;
}

static vfs_inode_t *procfs_fdinfodir_lookup(vfs_inode_t *dir, const char *name)
{
	procfs_fddir_priv_t *pp = dir->priv;
	int pid = pp ? pp->pid : 0;
	int fd_n = proc_name_num(name);
	if (!*name) return NULL;
	if (!procfs_fds_visible(pid)) { vfs_walk_refuse(EACCES); return NULL; }
	if (fd_n < 0) return NULL;
	fd_table_t *fds = procfs_fds_get(pid);
	if (!fds) return NULL;
	vfs_inode_t *ret = fd_is_open(fds, fd_n) ? procfs_fdinfo_inode(pid, fd_n) : NULL;
	procfs_fds_put(pid, fds);
	return ret;
}

static int procfs_fdinfodir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	procfs_fddir_priv_t *pp = dir->priv;
	int pid = pp ? pp->pid : 0;
	if (!procfs_fds_visible(pid)) return -1;
	fd_table_t *fds = procfs_fds_get(pid);
	if (!fds) return -1;
	int i = procfs_fd_from(fds, idx);
	if (i >= 0) procfs_num_dirent(out, i, (uint32_t)i, S_IFREG | 0444);
	procfs_fds_put(pid, fds);
	return i >= 0 ? 0 : -1;
}

INO_DIR_IOPS(procfs_fdinfodir_iops, procfs_fdinfodir_lookup, procfs_fdinfodir_readdir);

/* fdinfo/ is 0555 on Linux, its gate a permission check: who may not trace
 * the task opens it EACCES (proc_fdinfo_permission) */
static int procfs_fdinfodir_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	(void)f; (void)flags;
	procfs_fddir_priv_t *pp = in->priv;
	return procfs_fds_visible(pp ? pp->pid : 0) ? 0 : -EACCES;
}

static vfs_fops_t procfs_fdinfodir_fops = { .open = procfs_fdinfodir_open };

static vfs_inode_t *procfs_fdinfodir_inode(int pid)
{
	vfs_inode_t *in = procfs_fddir_inode(pid);
	if (!in) return NULL;
	in->mode = S_IFDIR | 0555;
	in->iops = &procfs_fdinfodir_iops;
	in->fops = &procfs_fdinfodir_fops;
	procfs_owner(in, pid);
	return in;
}

/* ── pid-dir iops ────────────────────────────────────────────── */

typedef struct {
	int pid;
	int thread;   /* /proc/PID/task/TID: a thread's own dir, which has no task/ */
} procfs_piddir_priv_t;

/* ── /proc/<pid>/{exe,cwd,root} symlinks ─────────────────────── */

enum { PIDLINK_EXE = 0, PIDLINK_CWD, PIDLINK_ROOT };
static const char *pid_links[] = { "exe", "cwd", "root" };
#define PID_LINKS_N ((int)(sizeof(pid_links) / sizeof(pid_links[0])))

typedef struct { int pid; int kind; } procfs_pidlink_priv_t;

static int procfs_pidlink_readlink(vfs_inode_t *in, char *buf, size_t sz)
{
	procfs_pidlink_priv_t *pr = in->priv;
	if (!pr) return -1;
	if (!procfs_fds_visible(pr->pid)) return -EACCES;   /* Linux proc_fd_access_allowed */
	process_t *p = pr->pid == 0 ? task_current() : proc_get((pid_t)pr->pid);
	if (!p) return -1;
	const char *src;
	fs_struct_t *fs = NULL;
	fs_path_t *cwd = NULL;
	switch (pr->kind) {
	case PIDLINK_CWD:
		fs = pr->pid ? fs_of_task((struct process *)p) : NULL;   /* held against its exit */
		cwd = fs_cwd_get(pr->pid ? fs : p->fs);
		src = cwd->s;
		break;
	case PIDLINK_ROOT: src = "/"; break;
	default:           src = p->exe_path[0] ? p->exe_path : p->name; break;
	}
	char path[256];
	size_t n = strlen(src);
	if (n >= sizeof(path)) n = sizeof(path) - 1;
	memcpy(path, src, n); path[n] = '\0';
	fs_path_put(cwd);
	fs_put(fs);
	if (pr->pid) proc_put(p);
	if (n + 1 > sz) return -1;
	memcpy(buf, path, n + 1);
	return 0;
}

/* The directory task pid (0: the caller) is in. Another's leads there only from below
 * the caller's root: a chrooted task gets out through nobody's (test_dirfd). */
static vfs_file_t *procfs_cwd_file(int pid)
{
	process_t *me = task_current(), *p = pid ? proc_get((pid_t)pid) : me;
	fs_struct_t *fs = p ? fs_of_task((struct process *)p) : NULL;
	if (pid && p) proc_put(p);
	fs_path_t *cwd = fs_cwd_get(fs);
	vfs_file_t *f = cwd->dir;
	if (f && fs != me->fs) {
		PATHBUF(at);
		vfs_dentry_t *top;
		if (!at || vfs_file_dirpath(f, NULL, at, &top) || top) f = VFS_LINK_NOWHERE;
	}
	if (f != VFS_LINK_NOWHERE) vfs_file_hold(f);
	fs_path_put(cwd);
	fs_put(fs);
	return f;
}

/* exe leads to the image's open file itself (Linux proc_exe_link), cwd to the
 * directory; root goes by its text. */
static vfs_file_t *procfs_pidlink_file(vfs_inode_t *in)
{
	procfs_pidlink_priv_t *pr = in->priv;
	if (!pr || pr->kind == PIDLINK_ROOT || !procfs_fds_visible(pr->pid)) return NULL;
	if (pr->kind == PIDLINK_CWD) return procfs_cwd_file(pr->pid);
	vm_space_t *vm = proc_get_vm((pid_t)(pr->pid ? pr->pid : (int)task_current()->pid));
	if (!vm) return NULL;
	vfs_file_t *f = vm->exe_file;   /* as long as vm is: only exec sets it, before vm is anyone's */
	if (f) atomic_fetch_add32((volatile uint32_t *)&f->refcount, 1);
	vm_destroy(vm);
	return f;
}

static vfs_iops_t procfs_pidlink_iops = {
	.readlink = procfs_pidlink_readlink, .link_file = procfs_pidlink_file,
};

static vfs_inode_t *procfs_pidlink_inode(int pid, int kind)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	in->mode     = S_IFLNK | 0777;
	in->nlink    = 1;
	in->refcount = 1;
	in->iops     = &procfs_pidlink_iops;
	procfs_pidlink_priv_t *pr = kmalloc(sizeof(*pr));
	if (!pr) { kfree(in); return NULL; }
	pr->pid = pid; pr->kind = kind;
	in->priv = pr;
	return in;
}

/* ── /proc/<pid>/ns/{uts,ipc} — namespace identity ("<kind>:[<inum>]") ── */

/* the same order as proc.h's PROC_NS_*: proc_get_ns takes these. time_for_children
 * is the time namespace the next child gets (LTP clock_gettime03 opens it) */
enum { NS_UTS = 0, NS_IPC, NS_TIME, NS_MNT, NS_PID, NS_USER, NS_NET, NS_CGROUP, NS_TIME_CHILDREN };
static const char *ns_kinds[] = { "uts", "ipc", "time", "mnt", "pid", "user", "net", "cgroup",
                                  "time_for_children" };
#define NS_KINDS_N ((int)(sizeof(ns_kinds) / sizeof(ns_kinds[0])))

/* ns: the namespace itself, held while the inode is there, so that a bind mount of the
 * file keeps it after its last task has gone (ip-netns(8), namespaces(7)). NULL for a
 * mount namespace: bound on a mount of its own it would keep itself for ever. */
typedef struct { int pid; int kind; void *ns; } procfs_nslink_priv_t;
static int procfs_ns_ioctl(vfs_file_t *f, uint32_t cmd, uint64_t arg);   /* nsfs ioctls, below */

/* another hold on a namespace the caller has one on */
static void *ns_hold(int kind, void *ns)
{
	switch (kind) {
	case NS_IPC:    return ipc_ns_get(ns);
	case NS_TIME:
	case NS_TIME_CHILDREN: return time_ns_get(ns);
	case NS_MNT:    return mnt_ns_get(ns);
	case NS_PID:    return pid_ns_get(ns);
	case NS_USER:   return user_ns_get(ns);
	case NS_NET:    return net_ns_get(ns);
	case NS_CGROUP: return cgroup_ns_get(ns);
	default:        return uts_ns_get(ns);
	}
}

static void ns_drop(int kind, void *ns)
{
	switch (kind) {
	case NS_IPC:    ipc_ns_put(ns);  break;
	case NS_TIME:
	case NS_TIME_CHILDREN: time_ns_put(ns); break;
	case NS_MNT:    mnt_ns_put(ns);  break;
	case NS_PID:    pid_ns_put(ns);  break;
	case NS_USER:   user_ns_put(ns); break;
	case NS_NET:    net_ns_put(ns);  break;
	case NS_CGROUP: cgroup_ns_put(ns); break;
	default:        uts_ns_put(ns);  break;
	}
}

/* pid's namespace of this kind (pid 0 = caller), held; NULL if gone */
static void *ns_of(int pid, int kind)
{
	static const uint8_t which[] = {
		[NS_UTS] = PROC_NS_UTS, [NS_IPC] = PROC_NS_IPC, [NS_TIME] = PROC_NS_TIME,
		[NS_MNT] = PROC_NS_MNT, [NS_PID] = PROC_NS_PID, [NS_USER] = PROC_NS_USER,
		[NS_NET] = PROC_NS_NET, [NS_CGROUP] = PROC_NS_CGROUP,
		[NS_TIME_CHILDREN] = PROC_NS_TIME_CHILDREN };
	return proc_get_ns(pid ? (pid_t)pid : task_current()->pid, which[kind]);
}

static unsigned long ns_inum(int kind, void *ns)
{
	switch (kind) {
	case NS_IPC:    return ((ipc_namespace_t *)ns)->inum;
	case NS_TIME:
	case NS_TIME_CHILDREN: return ((time_namespace_t *)ns)->inum;
	case NS_MNT:    return ((mnt_namespace_t *)ns)->inum;
	case NS_PID:    return ((pid_namespace_t *)ns)->inum;
	case NS_USER:   return ((user_namespace_t *)ns)->inum;
	case NS_NET:    return ((net_namespace_t *)ns)->inum;
	case NS_CGROUP: return cgroup_ns_inum(ns);
	default:        return ((uts_namespace_t *)ns)->inum;
	}
}

/* the namespace behind the file, with a hold for the caller; NULL if gone */
static void *nslink_take(const procfs_nslink_priv_t *pp)
{
	if (!pp) return NULL;
	return pp->ns ? ns_hold(pp->kind, pp->ns) : ns_of(pp->pid, pp->kind);
}

static void procfs_nslink_release(vfs_inode_t *in)
{
	procfs_nslink_priv_t *pp = in->priv;
	if (pp && pp->ns) ns_drop(pp->kind, pp->ns);
	if (pp) pp->ns = NULL;
}

static int procfs_nslink_readlink(vfs_inode_t *in, char *buf, size_t sz)
{
	procfs_nslink_priv_t *pp = in->priv;
	if (!pp) return -1;
	void *ns = nslink_take(pp);
	if (!ns) return -ENOENT;
	unsigned long inum = ns_inum(pp->kind, ns);
	ns_drop(pp->kind, ns);

	char tmp[40]; int i = 0;
	for (const char *s = pp->kind == NS_TIME_CHILDREN ? "time" : ns_kinds[pp->kind]; *s; s++) tmp[i++] = *s;
	tmp[i++] = ':'; tmp[i++] = '[';
	char rev[20]; int r = 0;
	if (inum == 0) rev[r++] = '0';
	while (inum) { rev[r++] = '0' + (int)(inum % 10); inum /= 10; }
	while (r) tmp[i++] = rev[--r];
	tmp[i++] = ']';
	tmp[i] = '\0';
	if ((size_t)(i + 1) > sz) return -1;
	memcpy(buf, tmp, (size_t)i + 1);
	return 0;
}

static vfs_iops_t procfs_nslink_iops = { .readlink = procfs_nslink_readlink, .release = procfs_nslink_release };

/*
 * Opening the ns link captures the target's namespace and pins it for the
 * life of the fd, so setns(2) can rejoin exactly that namespace even after
 * the target process unshares or exits. Separate fops per kind let setns
 * tell a UTS fd from an IPC one.
 */
static int procfs_utsns_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	(void)flags;
	return (f->priv = nslink_take(in->priv)) ? 0 : -ENOENT;
}

static int procfs_utsns_close(vfs_file_t *f)
{
	uts_ns_put((uts_namespace_t *)f->priv);
	f->priv = NULL;
	return 0;
}

static vfs_fops_t procfs_utsns_fops = {
	.ioctl = procfs_ns_ioctl,
	.open  = procfs_utsns_open,
	.close = procfs_utsns_close,
};

static int procfs_ipcns_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	(void)flags;
	return (f->priv = nslink_take(in->priv)) ? 0 : -ENOENT;
}

static int procfs_ipcns_close(vfs_file_t *f)
{
	ipc_ns_put((ipc_namespace_t *)f->priv);
	f->priv = NULL;
	return 0;
}

static vfs_fops_t procfs_ipcns_fops = {
	.ioctl = procfs_ns_ioctl,
	.open  = procfs_ipcns_open,
	.close = procfs_ipcns_close,
};

static int procfs_timens_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	(void)flags;
	return (f->priv = nslink_take(in->priv)) ? 0 : -ENOENT;
}

static int procfs_timens_close(vfs_file_t *f)
{
	time_ns_put((time_namespace_t *)f->priv);
	f->priv = NULL;
	return 0;
}

static vfs_fops_t procfs_timens_fops = {
	.ioctl = procfs_ns_ioctl,
	.open  = procfs_timens_open,
	.close = procfs_timens_close,
};

static int procfs_mntns_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	(void)flags;
	return (f->priv = nslink_take(in->priv)) ? 0 : -ENOENT;
}

/* The nsfs ioctls on a /proc/<pid>/ns/<kind> file, as Linux's nsfs:
 * NS_GET_NSTYPE gives the CLONE_NEW* flag of its kind; NS_GET_ID (6.18) and
 * NS_GET_MNTNS_ID (mount namespaces only) a 64-bit id, the initial
 * namespaces' fixed ones (nsfs.h: IPC 1 ... MNT 8), others their inode
 * number. systemd 262 asks NS_GET_NSTYPE of the namespace fd it switches
 * back to; ENOTTY failed machine-id-commit on Arch. Anything else ENOTTY. */
#define NS_GET_NSTYPE    0xb703u
#define NS_GET_MNTNS_ID  0x8008b705u
#define NS_GET_ID        0x8008b70du
static int procfs_ns_ioctl(vfs_file_t *f, uint32_t cmd, uint64_t arg)
{
	procfs_nslink_priv_t *pp = f && f->inode ? f->inode->priv : NULL;
	if (!pp) return -ENOTTY;
	static const uint32_t type[] = {
		[NS_UTS] = 0x04000000, [NS_IPC] = 0x08000000, [NS_TIME] = 0x00000080, [NS_MNT] = 0x00020000,
		[NS_PID] = 0x20000000, [NS_USER] = 0x10000000, [NS_NET] = 0x40000000, [NS_CGROUP] = 0x02000000,
		[NS_TIME_CHILDREN] = 0x00000080,
	};
	if (cmd == NS_GET_NSTYPE) return (int)type[pp->kind];
	if (cmd == NS_GET_ID || cmd == NS_GET_MNTNS_ID) {
		if (cmd == NS_GET_MNTNS_ID && pp->kind != NS_MNT) return -EINVAL;
		uint64_t ino = f->inode->ino, id = ino;
		if (ino >= 0xEFFFFFF8ull && ino <= 0xEFFFFFFFull) id = 0xF0000000ull - ino;   /* 0xEFFFFFFF -> 1 ... 0xEFFFFFF8 -> 8 */
		return copy_to_user((void *)(uintptr_t)arg, &id, sizeof(id)) ? -EFAULT : 0;
	}
	return -ENOTTY;
}

static int procfs_mntns_close(vfs_file_t *f)
{
	mnt_ns_put((mnt_namespace_t *)f->priv);
	f->priv = NULL;
	return 0;
}

static vfs_fops_t procfs_mntns_fops = {
	.ioctl = procfs_ns_ioctl,
	.open  = procfs_mntns_open,
	.close = procfs_mntns_close,
};

static int procfs_pidns_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	(void)flags;
	return (f->priv = nslink_take(in->priv)) ? 0 : -ENOENT;
}

static int procfs_pidns_close(vfs_file_t *f)
{
	pid_ns_put((pid_namespace_t *)f->priv);
	f->priv = NULL;
	return 0;
}

static vfs_fops_t procfs_pidns_fops = {
	.ioctl = procfs_ns_ioctl,
	.open  = procfs_pidns_open,
	.close = procfs_pidns_close,
};

static int procfs_userns_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	(void)flags;
	return (f->priv = nslink_take(in->priv)) ? 0 : -ENOENT;
}

static int procfs_userns_close(vfs_file_t *f)
{
	user_ns_put((user_namespace_t *)f->priv);
	f->priv = NULL;
	return 0;
}

static vfs_fops_t procfs_userns_fops = {
	.ioctl = procfs_ns_ioctl,
	.open  = procfs_userns_open,
	.close = procfs_userns_close,
};

static int procfs_netns_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	(void)flags;
	return (f->priv = nslink_take(in->priv)) ? 0 : -ENOENT;
}

static int procfs_netns_close(vfs_file_t *f)
{
	net_ns_put((net_namespace_t *)f->priv);
	f->priv = NULL;
	return 0;
}

static vfs_fops_t procfs_netns_fops = {
	.ioctl = procfs_ns_ioctl,
	.open  = procfs_netns_open,
	.close = procfs_netns_close,
};

static int procfs_cgroupns_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	(void)flags;
	return (f->priv = nslink_take(in->priv)) ? 0 : -ENOENT;
}

static int procfs_cgroupns_close(vfs_file_t *f)
{
	cgroup_ns_put((struct cgroup_namespace *)f->priv);
	f->priv = NULL;
	return 0;
}

static vfs_fops_t procfs_cgroupns_fops = {
	.ioctl = procfs_ns_ioctl,
	.open  = procfs_cgroupns_open,
	.close = procfs_cgroupns_close,
};

/* setns(2) helpers: the namespace an open ns fd refers to, or NULL */
uts_namespace_t *nsfile_to_uts(vfs_file_t *f)
{
	if (!f || !f->inode || f->inode->fops != &procfs_utsns_fops) return NULL;
	return (uts_namespace_t *)f->priv;
}

ipc_namespace_t *nsfile_to_ipc(vfs_file_t *f)
{
	if (!f || !f->inode || f->inode->fops != &procfs_ipcns_fops) return NULL;
	return (ipc_namespace_t *)f->priv;
}

time_namespace_t *nsfile_to_time(vfs_file_t *f)
{
	if (!f || !f->inode || f->inode->fops != &procfs_timens_fops) return NULL;
	return (time_namespace_t *)f->priv;
}

mnt_namespace_t *nsfile_to_mnt(vfs_file_t *f)
{
	if (!f || !f->inode || f->inode->fops != &procfs_mntns_fops) return NULL;
	return (mnt_namespace_t *)f->priv;
}

pid_namespace_t *nsfile_to_pid(vfs_file_t *f)
{
	if (!f || !f->inode || f->inode->fops != &procfs_pidns_fops) return NULL;
	return (pid_namespace_t *)f->priv;
}

user_namespace_t *nsfile_to_user(vfs_file_t *f)
{
	if (!f || !f->inode || f->inode->fops != &procfs_userns_fops) return NULL;
	return (user_namespace_t *)f->priv;
}

net_namespace_t *nsfile_to_net(vfs_file_t *f)
{
	if (!f || !f->inode || f->inode->fops != &procfs_netns_fops) return NULL;
	return (net_namespace_t *)f->priv;
}

struct cgroup_namespace *nsfile_to_cgroup(vfs_file_t *f)
{
	if (!f || !f->inode || f->inode->fops != &procfs_cgroupns_fops) return NULL;
	return (struct cgroup_namespace *)f->priv;
}

static vfs_inode_t *procfs_nslink_inode(int pid, int kind)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	/* Like Linux nsfs: the inode number is the namespace's identity, so
	 * stat() on /proc/A/ns/mnt and /proc/B/ns/mnt agree when A and B share
	 * it (gdb's linux_ns_same relies on this). */
	void *ns = ns_of(pid, kind);
	in->ino      = ns ? ns_inum(kind, ns) : 0;
	in->mode     = S_IFLNK | 0777;
	in->nlink    = 1;
	in->refcount = 1;
	in->iops     = &procfs_nslink_iops;
	in->nsfs     = 1;   /* systemd 262 checks fstatfs of a namespace fd for NSFS_MAGIC */
	in->fops     = (kind == NS_IPC)  ? &procfs_ipcns_fops  :
	               (kind == NS_TIME || kind == NS_TIME_CHILDREN) ? &procfs_timens_fops :
	               (kind == NS_MNT)  ? &procfs_mntns_fops  :
	               (kind == NS_PID)  ? &procfs_pidns_fops  :
	               (kind == NS_USER) ? &procfs_userns_fops :
	               (kind == NS_NET)  ? &procfs_netns_fops  :
	               (kind == NS_CGROUP) ? &procfs_cgroupns_fops : &procfs_utsns_fops;
	procfs_nslink_priv_t *pp = kmalloc(sizeof(*pp));
	if (ns && (!pp || kind == NS_MNT)) { ns_drop(kind, ns); ns = NULL; }
	if (!pp) { kfree(in); return NULL; }
	pp->pid = pid; pp->kind = kind; pp->ns = ns;
	in->priv = pp;
	return in;
}

static vfs_inode_t *procfs_nsdir_lookup(vfs_inode_t *dir, const char *name)
{
	procfs_fddir_priv_t *pp = dir->priv;
	int pid = pp ? pp->pid : 0;
	for (int k = 0; k < NS_KINDS_N; k++)
		if (strcmp(name, ns_kinds[k]) == 0) return procfs_nslink_inode(pid, k);
	return NULL;
}

static int procfs_nsdir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	if (idx >= (uint32_t)NS_KINDS_N) return -1;
	(void)dir;
	const char *n = ns_kinds[idx];
	int nlen = 0; while (n[nlen]) nlen++;
	out->ino      = 0;
	out->mode     = S_IFLNK | 0777;
	out->next_off = idx + 1;
	memcpy(out->name, n, nlen); out->name[nlen] = '\0';
	return 0;
}

INO_DIR_IOPS(procfs_nsdir_iops, procfs_nsdir_lookup, procfs_nsdir_readdir);

static vfs_inode_t *procfs_nsdir_inode(int pid)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	in->mode     = S_IFDIR | 0555;
	in->nlink    = 2;
	in->refcount = 1;
	in->iops     = &procfs_nsdir_iops;
	in->fops     = &procfs_dir_fops;
	procfs_fddir_priv_t *pp = kmalloc(sizeof(*pp));
	if (!pp) { kfree(in); return NULL; }
	pp->pid = pid;
	in->priv = pp;
	return in;
}

/* ── /proc/<pid>/timens_offsets — read/write the time ns offsets ── */

static int procfs_off_fmt(char *b, const char *name, long sec, long nsec)
{
	int i = 0;
	for (const char *s = name; *s; s++) b[i++] = *s;
	b[i++] = ' ';
	long v = sec;
	if (v < 0) { b[i++] = '-'; v = -v; }
	char rev[24]; int r = 0;
	if (v == 0) rev[r++] = '0';
	while (v) { rev[r++] = '0' + (int)(v % 10); v /= 10; }
	while (r) b[i++] = rev[--r];
	b[i++] = ' ';
	v = nsec; r = 0;
	if (v < 0) { b[i++] = '-'; v = -v; }
	if (v == 0) rev[r++] = '0';
	while (v) { rev[r++] = '0' + (int)(v % 10); v /= 10; }
	while (r) b[i++] = rev[--r];
	b[i++] = '\n';
	return i;
}

/* whose file this is: /proc/self's is the caller's */
static pid_t timens_off_pid(const vfs_file_t *f)
{
	const procfs_fddir_priv_t *pr = f->inode->priv;
	return (pid_t)(pr && pr->pid ? pr->pid : (int)task_current()->pid);
}

static ssize_t procfs_timens_off_read(vfs_file_t *f, void *buf, size_t len)
{
	time_namespace_t *ns = proc_get_ns(timens_off_pid(f), PROC_NS_TIME_CHILDREN);
	if (!ns) {   /* it has ended, and there is nothing to tell, or it is gone */
		process_t *p = proc_get(timens_off_pid(f));
		proc_put(p);
		return p ? 0 : -ESRCH;
	}
	char tmp[96]; int n = 0;
	n += procfs_off_fmt(tmp + n, "monotonic", ns->mono_sec, ns->mono_nsec);
	n += procfs_off_fmt(tmp + n, "boottime",  ns->boot_sec, ns->boot_nsec);
	time_ns_put(ns);
	if (f->pos >= (off_t)n) return 0;
	size_t avail = (size_t)(n - f->pos);
	if (len > avail) len = avail;
	if (fop_copy_to(buf, tmp + f->pos, len) != 0) return -EFAULT;
	f->pos += (off_t)len;
	return (ssize_t)len;
}

/* The lines of a write to timens_offsets, set in ns */
static int timens_off_set(time_namespace_t *ns, const char *s)
{
	/* each line "<clock> <sec> <nsec>", the clock by name or by number, as Linux's
	 * proc_timens_set_offset: monotonic or 1, boottime or 7, anything else
	 * EINVAL, nsec 0..999999999. The number was not read (LTP writes "1 10 0"):
	 * the offset stayed 0 (clock_gettime03, sysinfo03, timerfd04). */
	while (*s) {
		while (*s == ' ' || *s == '\t' || *s == '\n') s++;
		if (!*s) break;
		const char *name = s;
		while (*s && *s != ' ' && *s != '\t') s++;
		size_t nl = (size_t)(s - name);
		int which = (nl == 9 && !memcmp(name, "monotonic", 9)) || (nl == 1 && name[0] == '1') ? 'm'
		          : (nl == 8 && !memcmp(name, "boottime", 8)) || (nl == 1 && name[0] == '7') ? 'b' : 0;
		if (!which) return -EINVAL;
		while (*s == ' ' || *s == '\t') s++;
		int neg = 0; if (*s == '-') { neg = 1; s++; }
		long sec = 0; while (*s >= '0' && *s <= '9') sec = sec * 10 + (*s++ - '0');
		if (neg) sec = -sec;
		while (*s == ' ' || *s == '\t') s++;
		int neg2 = 0; if (*s == '-') { neg2 = 1; s++; }
		long nsec = 0; while (*s >= '0' && *s <= '9') nsec = nsec * 10 + (*s++ - '0');
		if (neg2) nsec = -nsec;
		if (nsec < 0 || nsec >= 1000000000L) return -EINVAL;
		while (*s && *s != '\n') s++;

		vdso_timens_used = 1;
		vdso_time_changed();   /* monotonic clocks take the syscall from now on */
		if (which == 'm') { ns->mono_sec = sec; ns->mono_nsec = nsec; }
		else { ns->boot_sec = sec; ns->boot_nsec = nsec; }
	}
	return 0;
}

static ssize_t procfs_timens_off_write(vfs_file_t *f, const void *buf, size_t len)
{
	time_namespace_t *ns = proc_get_ns(timens_off_pid(f), PROC_NS_TIME_CHILDREN);
	if (!ns) return -ESRCH;
	/* offsets may only be set on a pending time ns (one no task has joined) */
	time_namespace_t *now = proc_get_ns(timens_off_pid(f), PROC_NS_TIME);
	char kb[128];
	if (len >= sizeof(kb)) len = sizeof(kb) - 1;
	int e = ns == now ? -EACCES : fop_copy_from(kb, buf, len) != 0 ? -EFAULT : 0;
	kb[len] = '\0';
	if (!e) e = timens_off_set(ns, kb);
	time_ns_put(now);
	time_ns_put(ns);
	return e ? e : (ssize_t)len;
}

static vfs_fops_t procfs_timens_off_fops = {
	.read  = procfs_timens_off_read,
	.write = procfs_timens_off_write,
};

static vfs_inode_t *procfs_timens_off_inode(int pid)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	in->mode     = S_IFREG | 0644;
	in->nlink    = 1;
	in->refcount = 1;
	in->fops     = &procfs_timens_off_fops;
	procfs_fddir_priv_t *pp = kmalloc(sizeof(*pp));
	if (!pp) { kfree(in); return NULL; }
	pp->pid = pid;
	in->priv = pp;
	return in;
}

/* ── /proc/<pid>/{uid,gid}_map — user namespace id mappings ──── */

typedef struct { int pid; int is_gid; } procfs_uidmap_priv_t;

/* An open one holds the user namespace its task was in then, and who opened it. */
typedef struct { user_namespace_t *ns; user_ns_opener_t by; } procfs_idmap_open_t;

static int procfs_idmap_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	(void)flags;
	procfs_uidmap_priv_t *pr = in->priv;
	process_t *me = task_current();
	user_namespace_t *ns = proc_get_ns(pr->pid ? (pid_t)pr->pid : (pid_t)me->pid, PROC_NS_USER);
	if (!ns) return -ESRCH;
	procfs_idmap_open_t *o = kmalloc(sizeof(*o));
	if (!o) { user_ns_put(ns); return -ENOMEM; }
	*o = (procfs_idmap_open_t){ ns, { user_ns_get(me->user_ns), me->euid, me->egid, me->cap_effective } };
	f->priv = o;
	return 0;
}

static int procfs_idmap_close(vfs_file_t *f)
{
	procfs_idmap_open_t *o = f->priv;
	if (!o) return 0;
	user_ns_put(o->ns);
	user_ns_put(o->by.ns);
	kfree(o);
	f->priv = NULL;
	return 0;
}

static ssize_t procfs_idmap_give(vfs_file_t *f, void *buf, size_t len, const char *text, size_t n)
{
	if (f->pos >= (off_t)n) return 0;
	if (len > n - (size_t)f->pos) len = n - (size_t)f->pos;
	if (fop_copy_to(buf, text + f->pos, len) != 0) return -EFAULT;
	f->pos += (off_t)len;
	return (ssize_t)len;
}

#define IDMAP_LINE 33   /* three numbers of width 10 */
static ssize_t procfs_uidmap_read(vfs_file_t *f, void *buf, size_t len)
{
	const procfs_idmap_open_t *o = f->priv;
	int is_gid = ((procfs_uidmap_priv_t *)f->inode->priv)->is_gid, n = 0;
	uint32_t v[3];
	while (user_ns_map_line(o->ns, o->by.ns, is_gid, n, v)) n++;
	char *t = kmalloc((size_t)n * IDMAP_LINE + 1);
	if (!t) return -ENOMEM;
	for (int i = 0; i < n && user_ns_map_line(o->ns, o->by.ns, is_gid, i, v); i++) {
		char *e = t + i * IDMAP_LINE;
		memset(e, ' ', IDMAP_LINE);
		for (int k = 0; k < 3; k++) {
			char *d = e + k * 11 + 10;
			do *--d = (char)('0' + v[k] % 10); while (v[k] /= 10);
		}
		e[IDMAP_LINE - 1] = '\n';
	}
	ssize_t r = procfs_idmap_give(f, buf, len, t, (size_t)n * IDMAP_LINE);
	kfree(t);
	return r;
}

/* one write, at the start of the file, is all of a map */
static ssize_t procfs_uidmap_write(vfs_file_t *f, const void *buf, size_t len)
{
	const procfs_idmap_open_t *o = f->priv;
	if (f->pos || len >= PAGE_SIZE) return -EINVAL;
	char *t = kmalloc(len + 1);
	if (!t) return -ENOMEM;
	long r = fop_copy_from(t, buf, len) ? -EFAULT : 0;
	t[len] = '\0';
	if (!r) r = user_ns_write_map(o->ns, &o->by, t, ((procfs_uidmap_priv_t *)f->inode->priv)->is_gid);
	kfree(t);
	if (r) return r;
	f->pos = (off_t)len;
	return (ssize_t)len;
}

static vfs_fops_t procfs_uidmap_fops = {
	.open = procfs_idmap_open, .read = procfs_uidmap_read, .write = procfs_uidmap_write, .close = procfs_idmap_close,
};

/* /proc/<pid>/setgroups: "allow" or "deny" for the task's user namespace. Who
 * may write is asked at the open. */
static int procfs_setgroups_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	int r = procfs_idmap_open(in, f, flags);
	if (r || (flags & 3) == O_RDONLY) return r;
	const procfs_idmap_open_t *o = f->priv;
	if (user_ns_opener_capable(&o->by, o->ns, CAP_SYS_ADMIN)) return 0;
	procfs_idmap_close(f);
	return -EACCES;
}

static ssize_t procfs_setgroups_read(vfs_file_t *f, void *buf, size_t len)
{
	const procfs_idmap_open_t *o = f->priv;
	const char *t = o->ns->setgroups_denied ? "deny\n" : "allow\n";
	return procfs_idmap_give(f, buf, len, t, strlen(t));
}

static ssize_t procfs_setgroups_write(vfs_file_t *f, const void *buf, size_t len)
{
	const procfs_idmap_open_t *o = f->priv;
	char kb[8];
	if (f->pos || len >= sizeof(kb)) return -EINVAL;
	if (fop_copy_from(kb, buf, len) != 0) return -EFAULT;
	kb[len] = '\0';
	int r = user_ns_set_setgroups(o->ns, kb);
	if (r) return r;
	f->pos = (off_t)len;
	return (ssize_t)len;
}

static vfs_fops_t procfs_setgroups_fops = {
	.open = procfs_setgroups_open, .read = procfs_setgroups_read, .write = procfs_setgroups_write, .close = procfs_idmap_close,
};

static vfs_inode_t *procfs_uidmap_inode(int pid, int is_gid)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	in->mode     = S_IFREG | 0644;
	in->nlink    = 1;
	in->refcount = 1;
	in->fops     = is_gid == 2 ? &procfs_setgroups_fops : &procfs_uidmap_fops;   /* 2: setgroups */
	/* the task's own, as on Linux: its user may open it to map itself */
	process_t *t = pid ? proc_get((pid_t)pid) : task_current();
	if (t) { in->uid = t->euid; in->gid = t->egid; if (pid) proc_put(t); }
	procfs_uidmap_priv_t *pr = kmalloc(sizeof(*pr));
	if (!pr) { kfree(in); return NULL; }
	pr->pid = pid; pr->is_gid = is_gid;
	in->priv = pr;
	return in;
}

/* ── /proc/<pid>/cgroup — cgroup v2 membership ("0::<path>") ── */

static int procfs_cgroup_fill(void *arg, char *buf, size_t sz)
{
	procfs_fddir_priv_t *pr = arg;
	int pid = pr ? pr->pid : 0;
	process_t *p = pid == 0 ? task_current() : proc_get((pid_t)pid);
	if (!p) return -ESRCH;
	memcpy(buf, "0::", 3);
	int n = cgroup_proc_path(p, buf + 3, (int)sz - 4);   /* a path of any depth */
	if (pid) proc_put(p);
	if (n >= (int)sz - 4) return (int)sz;
	buf[3 + n] = '\n';
	return 3 + n + 1;
}

static ssize_t procfs_cgroup_read(vfs_file_t *f, void *buf, size_t len)
{
	procfs_snap_t *sn = f->priv;
	return textsnap_read(&sn->text, f, buf, len, procfs_cgroup_fill, f->inode->priv, PROCFS_MAX_ORDER);
}

static int procfs_cgroup_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	(void)in; (void)flags;
	return procfs_snap_make(f);
}

static vfs_fops_t procfs_cgroup_fops = { .open = procfs_cgroup_open, .read = procfs_cgroup_read, .close = procfs_file_close };

static vfs_inode_t *procfs_cgroup_inode(int pid)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	in->mode     = S_IFREG | 0444;
	in->nlink    = 1;
	in->refcount = 1;
	in->fops     = &procfs_cgroup_fops;
	procfs_fddir_priv_t *pp = kmalloc(sizeof(*pp));
	if (!pp) { kfree(in); return NULL; }
	pp->pid = pid;
	in->priv = pp;
	return in;
}

/* ── /proc/asess/<id>/, /proc/<pid>/asess/ ───────────────────── */

static int fill_asess_status(uint64_t id, char *buf, size_t sz)
{
	static const char *const states[] = { "created", "running", "dead" };
	asess_view_t v;
	if (asess_view(id, &v) != 0) return 0;
	pb_t b = { buf, sz };
	pb_str(&b, "id: ");        pb_u64(&b, v.id);        pb_char(&b, '\n');
	pb_str(&b, "label: ");     pb_str(&b, v.label);     pb_char(&b, '\n');
	pb_str(&b, "state: ");     pb_str(&b, states[v.state]); pb_char(&b, '\n');
	pb_str(&b, "uid: ");       pb_u64(&b, v.uid);       pb_char(&b, '\n');
	pb_str(&b, "tasks: ");     pb_u64(&b, v.tasks);     pb_char(&b, '\n');
	pb_str(&b, "max_tasks: "); pb_u64(&b, v.max_tasks); pb_char(&b, '\n');
	pb_str(&b, "denied: ");    pb_u64(&b, v.denied);    pb_char(&b, '\n');
	pb_str(&b, "mem_cur: ");   pb_u64(&b, (uint64_t)v.mem_cur); pb_char(&b, '\n');
	pb_str(&b, "mem_max: ");   pb_u64(&b, (uint64_t)v.mem_max); pb_char(&b, '\n');
	return (int)(sz - b.rem);
}

/* one line per task, numbered as the reader's pid namespace numbers it */
static int fill_asess_tasks(uint64_t id, char *buf, size_t sz)
{
	asess_view_t v;
	if (asess_view(id, &v) != 0) return 0;
	pb_t b = { buf, sz };
	pid_namespace_t *ns = current_pid_ns();
	int i = 0;
	for (process_t *p = NULL; (p = task_each(p, &i)); ) {
		if (asess_id_of(p) != id) continue;
		int nr = task_pid_nr_ns(p, ns);
		if (nr) { pb_u64(&b, (uint64_t)nr); pb_char(&b, '\n'); }
	}
	return (int)(sz - b.rem);
}

static int fill_asess_denied(uint64_t id, char *buf, size_t sz)
{
	asess_view_t v;
	if (asess_view(id, &v) != 0) return 0;
	pb_t b = { buf, sz };
	for (uint32_t i = 0; i < v.nrecent; i++) {
		static const char *const rule[] = { "gate", "fs", "net" };
		int r = v.recent[i].rule;
		pb_str(&b, "rule="); pb_str(&b, r >= 0 && r <= 2 ? rule[r] : "gate");
		pb_str(&b, " syscall="); pb_u64(&b, (uint64_t)v.recent[i].nr);
		pb_str(&b, " pid=");              pb_u64(&b, (uint64_t)v.recent[i].pid);
		pb_char(&b, '\n');
	}
	return (int)(sz - b.rem);
}

static const struct { const char *name; int type; } asess_files[] = {
	{ "status", PROC_F_ASESS_STATUS },
	{ "tasks",  PROC_F_ASESS_TASKS  },
	{ "denied", PROC_F_ASESS_DENIED },
};
#define ASESS_FILES_N ((int)(sizeof(asess_files) / sizeof(asess_files[0])))

static vfs_inode_t *procfs_asessdir_lookup(vfs_inode_t *dir, const char *name)
{
	procfs_fddir_priv_t *pp = dir->priv;
	for (int i = 0; pp && i < ASESS_FILES_N; i++)
		if (strcmp(name, asess_files[i].name) == 0)
			return procfs_inode_file(pp->pid, asess_files[i].type);
	return NULL;
}

static int procfs_asessdir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx >= (uint32_t)ASESS_FILES_N) return -1;
	const char *n = asess_files[idx].name;
	int nlen = 0; while (n[nlen]) nlen++;
	out->ino      = 0;
	out->mode     = S_IFREG | 0444;
	out->next_off = idx + 1;
	memcpy(out->name, n, nlen); out->name[nlen] = '\0';
	return 0;
}

INO_DIR_IOPS(procfs_asessdir_iops, procfs_asessdir_lookup, procfs_asessdir_readdir);

static vfs_inode_t *procfs_asessdir_inode(uint64_t id)
{
	asess_view_t v;
	if (!id || asess_view(id, &v) != 0) return NULL;
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	in->mode     = S_IFDIR | 0555;
	in->nlink    = 2;
	in->refcount = 1;
	in->iops     = &procfs_asessdir_iops;
	in->fops     = &procfs_dir_fops;
	in->no_cache = 1;
	procfs_fddir_priv_t *pp = kmalloc(sizeof(*pp));
	if (!pp) { kfree(in); return NULL; }
	pp->pid  = (int)id;
	in->priv = pp;
	return in;
}

static vfs_inode_t *procfs_asessroot_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	uint64_t id = 0;
	const char *p = name;
	while (*p >= '0' && *p <= '9') id = id * 10 + (uint64_t)(*p++ - '0');
	return *p || p == name ? NULL : procfs_asessdir_inode(id);
}

static int procfs_asessroot_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	uint64_t id = asess_nth_visible(idx);
	if (!id) return -1;
	char rev[20]; int r = 0, n = 0;
	do { rev[r++] = (char)('0' + id % 10); id /= 10; } while (id);
	while (r) out->name[n++] = rev[--r];
	out->name[n] = '\0';
	out->ino      = 0;
	out->mode     = S_IFDIR | 0555;
	out->next_off = idx + 1;
	return 0;
}

INO_DIR_IOPS(procfs_asessroot_iops, procfs_asessroot_lookup, procfs_asessroot_readdir);

static vfs_inode_t *procfs_asessroot_inode(void)
{
	static vfs_inode_t d;
	if (!d.ino) {
		d.ino = 0xb000; d.mode = S_IFDIR | 0555; d.nlink = 2; d.refcount = 1;
		d.iops = &procfs_asessroot_iops; d.fops = &procfs_dir_fops;
		d.no_cache = 1; d.cached = 1; d.static_inode = 1;
	}
	return &d;
}

static vfs_inode_t *procfs_taskdir_inode(int pid);

static vfs_inode_t *procfs_piddir_entry(int pid, const char *name, int thread);

/* Each entry with Linux's mode, and owned as task_dump_owner says */
static vfs_inode_t *procfs_piddir_lookup(vfs_inode_t *dir, const char *name)
{
	procfs_piddir_priv_t *pp = dir->priv;
	process_t *t = NULL;
	if (!procfs_dir_task(dir, &t) || !t) return NULL;
	vfs_inode_t *in = procfs_piddir_entry(pp->pid, name, pp->thread);
	if (!in || strcmp(name, "asess") == 0) { proc_put(t); return in; }
	if (strcmp(name, "syscall") == 0 || strcmp(name, "io") == 0 || strcmp(name, "auxv") == 0 || strcmp(name, "stack") == 0)
		in->mode = S_IFREG | 0400;
	procfs_owned_by(in, t);
	/* a task's own fds stay open to it, dumpable or not (Linux
	 * proc_fd_permission: its own thread group). The inode is made for this
	 * walk, so it can carry the walker as its owner. */
	if (strcmp(name, "fd") == 0) {
		process_t *me = task_current();
		if (t->tgid == me->tgid) {
			in->uid = task_fsuid((struct process *)me);
			in->gid = task_fsgid((struct process *)me);
		}
	}
	proc_put(t);
	return in;
}

/* A file that says one thing of a process and another of one thread, in task/TID */
static int thread_file(int type)
{
	return type == PROC_F_P_IO ? PROC_F_T_IO : type == PROC_F_P_STAT ? PROC_F_T_STAT : type;
}

static vfs_inode_t *procfs_piddir_entry(int pid, const char *name, int thread)
{
	/* as Linux, a thread's dir has no task/: task/TID/task/TID/... recursed
	 * without end (LTP proc01 walked it until a path overflowed its buffer) */
	if (strcmp(name, "task") == 0)
		return thread ? NULL : procfs_taskdir_inode(pid);
	if (strcmp(name, "fd") == 0)
		return procfs_fddir_inode(pid);
	if (strcmp(name, "fdinfo") == 0)
		return procfs_fdinfodir_inode(pid);
	if (strcmp(name, "ns") == 0)
		return procfs_nsdir_inode(pid);
	if (strcmp(name, "timens_offsets") == 0)
		return procfs_timens_off_inode(pid);
	if (strcmp(name, "uid_map") == 0)
		return procfs_uidmap_inode(pid, 0);
	if (strcmp(name, "gid_map") == 0)
		return procfs_uidmap_inode(pid, 1);
	if (strcmp(name, "setgroups") == 0)
		return procfs_uidmap_inode(pid, 2);
	if (strcmp(name, "cgroup") == 0)
		return procfs_cgroup_inode(pid);
	if (strcmp(name, "mem") == 0)
		return procfs_mem_inode(pid);
	if (strcmp(name, "environ") == 0)
		return procfs_environ_inode(pid);
	if (strcmp(name, "pagemap") == 0)
		return procfs_pagemap_inode(pid);
	if (strcmp(name, "asess") == 0) {
		process_t *t = pid ? proc_get((pid_t)pid) : task_current();
		uint64_t id = t ? asess_id_of(t) : 0;
		if (pid) proc_put(t);
		return procfs_asessdir_inode(id);
	}
	for (int i = 0; i < PID_LINKS_N; i++) {
		if (strcmp(pid_links[i], name) == 0)
			return procfs_pidlink_inode(pid, i);
	}
	for (int i = 0; i < PID_FILES_N; i++) {
		if (strcmp(pid_files[i].name, name) == 0)
			return procfs_inode_file(pid, thread ? thread_file(pid_files[i].type) : pid_files[i].type);
	}
	return NULL;
}

static int procfs_piddir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	procfs_piddir_priv_t *pp = dir->priv;
	/* the last entry is task/, which a thread's own dir does not have */
	if (idx >= (uint32_t)(PID_FILES_N + 4 + PID_LINKS_N) - (pp && pp->thread ? 1 : 0)) return -1;
	if (idx < PID_FILES_N) {
		out->ino      = 0;
		out->mode     = S_IFREG | 0444;
		out->next_off = idx + 1;
		const char *n = pid_files[idx].name;
		int nlen = 0; while (n[nlen]) nlen++;
		memcpy(out->name, n, nlen); out->name[nlen] = '\0';
	} else if (idx == PID_FILES_N) {
		out->ino      = 0;
		out->mode     = S_IFDIR | 0555;
		out->next_off = idx + 1;
		memcpy(out->name, "fd", 3);
	} else if (idx < (uint32_t)(PID_FILES_N + 1 + PID_LINKS_N)) {
		const char *n = pid_links[idx - PID_FILES_N - 1];
		int nlen = 0; while (n[nlen]) nlen++;
		out->ino      = 0;
		out->mode     = S_IFLNK | 0777;
		out->next_off = idx + 1;
		memcpy(out->name, n, nlen); out->name[nlen] = '\0';
	} else if (idx == (uint32_t)(PID_FILES_N + 1 + PID_LINKS_N)) {
		out->ino      = 0;
		out->mode     = S_IFDIR | 0555;
		out->next_off = idx + 1;
		memcpy(out->name, "ns", 3);
	} else if (idx == (uint32_t)(PID_FILES_N + 2 + PID_LINKS_N)) {
		out->ino      = 0;
		out->mode     = S_IFREG | 0644;
		out->next_off = idx + 1;
		memcpy(out->name, "timens_offsets", 15);
	} else {
		out->ino      = 0;
		out->mode     = S_IFDIR | 0555;
		out->next_off = idx + 1;
		memcpy(out->name, "task", 5);
	}
	return 0;
}

static int procfs_piddir_stat(vfs_inode_t *in, vfs_stat_t *out)
{
	out->ino   = in->ino;
	out->mode  = in->mode;
	out->nlink = in->nlink;
	out->uid   = in->uid;   /* the task's euid: ps reads the owner from here */
	out->gid   = in->gid;
	out->size  = 0;
	return 0;
}

static vfs_iops_t procfs_piddir_iops;

/* Is in a /proc/<pid> directory, which Linux takes as a pidfd? *t is then its task,
 * with a reference, or NULL when that has ended: by the number, not the pid alone,
 * which may be another task's by now. */
int procfs_dir_task(const vfs_inode_t *in, process_t **t)
{
	*t = NULL;
	if (!in || in->iops != &procfs_piddir_iops || !in->priv) return 0;
	const procfs_piddir_priv_t *pp = in->priv;
	*t = proc_get((pid_t)pp->pid);
	if (*t && ino_born((*t)->born, pp->thread) != in->ino) {
		proc_put(*t);
		*t = NULL;
	}
	return 1;
}

INO_DIR_IOPS(procfs_piddir_iops, procfs_piddir_lookup, procfs_piddir_readdir, .stat = procfs_piddir_stat);

/* /proc/<pid> of t, or as thread its task/<pid>: with the task's number, not the
 * pid's, which another gets later. The caller holds t. */
static vfs_inode_t *procfs_piddir_inode(process_t *t, int thread)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	in->ino     = ino_born(t->born, thread);
	in->mode    = S_IFDIR | 0555;
	in->nlink   = 2;
	in->refcount= 1;
	in->iops    = &procfs_piddir_iops;
	in->fops    = &procfs_dir_fops;

	procfs_piddir_priv_t *pp = kmalloc(sizeof(*pp));
	if (!pp) { kfree(in); return NULL; }
	pp->pid  = (int)t->pid;
	pp->thread = thread;
	in->priv = pp;
	procfs_owned_by(in, t);
	return in;
}

/* ── /proc/<pid>/task/ — per-thread directories ──────────────────
 * task/<tid>/ is itself a pid-dir (same files as /proc/<tid>). ps -T,
 * top -H and gdb thread enumeration read this; we list every live thread
 * of the tgid, with the main thread (tid == tgid) always present. */
static vfs_inode_t *procfs_taskdir_lookup(vfs_inode_t *dir, const char *name)
{
	procfs_piddir_priv_t *pp = dir->priv;
	if (!pp) return NULL;
	int tid = proc_name_num(name);
	process_t *t = tid > 0 ? proc_get((pid_t)tid) : NULL;
	if (!t) return NULL;
	/* a thread that has exited is gone from task/, though its slot may wait
	 * to be reaped: Chromium stops a thread and polls for task/<tid> to vanish */
	int ok = (t->tgid == (pid_t)pp->pid) && t->state != PROC_DEAD &&
	         (t->state != PROC_ZOMBIE || t->pid == t->tgid);
	/* another number than /proc/<tid>'s: the leader's task/<tid> has its pid */
	vfs_inode_t *in = ok ? procfs_piddir_inode(t, 1) : NULL;
	proc_put(t);
	return in;
}
/* Enumerate the tgid's live threads. Each readdir(idx) returns the idx-th
 * matching thread; the leader (tid == tgid) is index 0 and always present. */
static int procfs_taskdir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	procfs_piddir_priv_t *pp = dir->priv;
	int tgid = pp ? pp->pid : 0;
	uint32_t seen = 0;
	int i = 0;
	for (process_t *p = NULL; (p = task_each(p, &i)); ) {
		if (p->tgid != (pid_t)tgid) continue;
		if (p->state == PROC_DEAD || p->state == PROC_ZOMBIE) continue;
		if (seen == idx) {
			uint64_t tid = (uint64_t)p->pid;
			out->ino = ino_born(p->born, 1);
			out->mode = S_IFDIR | 0555; out->next_off = idx + 1;
			int nl = 0; char rev[20]; uint64_t v = tid;
			if (v == 0) rev[nl++] = '0';
			while (v) { rev[nl++] = (char)('0' + v % 10); v /= 10; }
			int o = 0; for (int j = nl - 1; j >= 0; j--) out->name[o++] = rev[j];
			out->name[o] = '\0';
			proc_put(p);
			return 0;
		}
		seen++;
	}
	return -1;
}
/* nlink is 2 + live threads, as on Linux: Chromium's sandbox tells "one
 * thread left" by st_nlink == 3 and waits for a stopped thread to leave. */
static int procfs_taskdir_stat(vfs_inode_t *in, vfs_stat_t *out)
{
	procfs_piddir_priv_t *pp = in->priv;
	int tgid = pp ? pp->pid : 0;
	int n = 0;
	int i = 0;
	for (process_t *p = NULL; (p = task_each(p, &i)); ) {
		if (p->tgid != (pid_t)tgid) continue;
		if (p->state == PROC_DEAD || p->state == PROC_ZOMBIE) continue;
		n++;
	}
	out->ino = in->ino; out->mode = in->mode; out->nlink = 2 + (n ? n : 1); out->size = 0;
	return 0;
}
INO_DIR_IOPS(procfs_taskdir_iops, procfs_taskdir_lookup, procfs_taskdir_readdir, .stat = procfs_taskdir_stat);
static vfs_inode_t *procfs_taskdir_inode(int pid)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	in->mode    = S_IFDIR | 0555;
	in->nlink   = 2;
	in->refcount= 1;
	in->iops    = &procfs_taskdir_iops;
	in->fops    = &procfs_dir_fops;
	procfs_piddir_priv_t *pp = kmalloc(sizeof(*pp));
	if (!pp) { kfree(in); return NULL; }
	pp->pid  = pid;
	pp->thread = 0;
	in->priv = pp;
	return in;
}

/* ── /proc/net fill functions ────────────────────────────────── */

static void pb_hex8(pb_t *b, uint32_t v)
{
	static const char hx[] = "0123456789ABCDEF";
	for (int i = 7; i >= 0; i--)
		pb_char(b, hx[(v >> (i * 4)) & 0xF]);
}

static void pb_hex4(pb_t *b, uint16_t v)
{
	static const char hx[] = "0123456789ABCDEF";
	pb_char(b, hx[(v >> 12) & 0xF]);
	pb_char(b, hx[(v >>  8) & 0xF]);
	pb_char(b, hx[(v >>  4) & 0xF]);
	pb_char(b, hx[(v      ) & 0xF]);
}

/* Right-justified columns; a value wider than the column still prints whole. */
static void pb_col(pb_t *b, const char *s, int width)
{
	int n = (int)strlen(s);
	while (n++ < width) pb_char(b, ' ');
	pb_str(b, s);
}

static void pb_u64col(pb_t *b, uint64_t v, int width)
{
	char tmp[21];
	pb_t t = {tmp, sizeof(tmp) - 1};
	pb_u64(&t, v);
	tmp[sizeof(tmp) - 1 - t.rem] = '\0';
	pb_col(b, tmp, width);
}

/* A space and a column, so that a number wider than its column stays one of its
 * own: a reader counts the fields of the line. */
static void pb_u64field(pb_t *b, uint64_t v, int width)
{
	pb_char(b, ' ');
	pb_u64col(b, v, width);
}

static int fill_net_dev(char *buf, size_t sz)
{
	pb_t b = {buf, sz};
	pb_str(&b, "Inter-|   Receive                                                |  Transmit\n");
	pb_str(&b, " face |bytes    packets errs drop fifo frame compressed multicast|bytes    packets errs drop fifo colls carrier compressed\n");
	for (int i = 0; ; i++) {
		netdev_t *dev = net_dev(i);
		if (!dev) break;
		pb_col(&b, dev->name, 6);
		pb_char(&b, ':');
		pb_u64field(&b, dev->rx_bytes, 7);
		pb_u64field(&b, dev->rx_packets, 7);
		pb_u64field(&b, 0, 4);               /* errs */
		pb_u64field(&b, dev->rx_dropped, 4);
		pb_str(&b, "    0     0          0         0");   /* fifo..multicast */
		pb_u64field(&b, dev->tx_bytes, 8);
		pb_u64field(&b, dev->tx_packets, 7);
		pb_u64field(&b, 0, 4);               /* errs */
		pb_u64field(&b, dev->tx_dropped, 4);
		pb_str(&b, "    0     0       0          0\n");   /* fifo..compressed */
	}
	return (int)(sz - b.rem);
}

/* /proc/net/{tcp,udp,route}: Linux prints an IPv4 address as the network-order
 * word read in the CPU's own order (%08X of a __be32): 0100007F for 127.0.0.1
 * on a little-endian CPU, 7F000001 on a big-endian one. A fixed byte swap was
 * right on x86 only; the modem's busybox route read 0.1.168.192. */
static void pb_addr_hex(pb_t *b, uint32_t host)
{
	pb_hex8(b, htonl(host));
}

/* An IPv6 address as Linux prints it in /proc/net/{tcp6,udp6}: its four 32-bit
 * words, each read in the CPU's own order. */
static void pb_addr6_hex(pb_t *b, const in6_addr_t *a)
{
	for (int i = 0; i < 4; i++) {
		uint32_t w;
		memcpy(&w, (const uint8_t *)a + 4 * i, 4);
		pb_hex8(b, w);
	}
}

/* /proc/net/tcp6 and udp6: AF_INET6 sockets, in the IPv4 files' columns (netstat,
 * ss and busybox netstat read both; without them netstat -tln printed an error) */
static int fill_net_inet6(char *buf, size_t sz, int type)
{
	pb_t b = {buf, sz};
	pb_str(&b, "  sl  local_address                         remote_address                        "
	           "st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n");
	int sl = 0;
	for (int i = 0; i < gsock_cap; i++) {
		socket_t *s = gsock[i];
		if (!s || s->type != type || s->domain != AF_INET6) continue;
		pb_str(&b, "   ");
		pb_u64(&b, (uint64_t)sl);
		pb_str(&b, ": ");
		pb_addr6_hex(&b, &s->local_ip6);
		pb_char(&b, ':');
		pb_hex4(&b, s->local_port);
		pb_char(&b, ' ');
		pb_addr6_hex(&b, &s->remote_ip6);
		pb_char(&b, ':');
		pb_hex4(&b, s->remote_port);
		pb_char(&b, ' ');
		unsigned st = type != SOCK_STREAM ? 0x07
		            : tcp_state_abi(s->tcp_state);
		static const char hx[] = "0123456789ABCDEF";
		pb_char(&b, hx[st >> 4]);
		pb_char(&b, hx[st & 0xF]);
		pb_str(&b, " 00000000:00000000 00:00000000 00000000 ");
		pb_u64col(&b, s->own.uid, 5);
		pb_str(&b, "        0 ");
		pb_u64(&b, (uint64_t)(0x10000 + i));
		pb_str(&b, " 1 0000000000000000\n");
		sl++;
	}
	return (int)(sz - b.rem);
}

static int fill_net_tcp(char *buf, size_t sz)
{
	pb_t b = {buf, sz};
	pb_str(&b, "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n");
	int sl = 0;
	for (int i = 0; i < gsock_cap; i++) {
		socket_t *s = gsock[i];
		if (!s || s->type != SOCK_STREAM || s->domain != AF_INET) continue;
		/* format: "   N: LLLLLLLL:PPPP RRRRRRRR:PPPP SS 00000000:00000000 ..." */
		pb_str(&b, "   ");
		pb_u64(&b, (uint64_t)sl);
		pb_str(&b, ": ");
		uint32_t la = s->local_ip;
		pb_addr_hex(&b, la);
		pb_char(&b, ':');
		pb_hex4(&b, s->local_port);
		pb_str(&b, " ");
		uint32_t ra = s->remote_ip;
		pb_addr_hex(&b, ra);
		pb_char(&b, ':');
		pb_hex4(&b, s->remote_port);
		pb_str(&b, " ");
		unsigned st = tcp_state_abi(s->tcp_state);
		static const char hx[] = "0123456789ABCDEF";
		pb_char(&b, hx[st >> 4]);
		pb_char(&b, hx[st & 0xF]);
		pb_str(&b, " 00000000:00000000 00:00000000 00000000 ");
		pb_u64col(&b, s->own.uid, 5);       /* who opened it: a door has an owner */
		pb_str(&b, "        0 ");
		pb_u64(&b, (uint64_t)(0x10000 + i));
		pb_str(&b, " 1 0000000000000000 100 0 0 10 0\n");
		sl++;
	}
	return (int)(sz - b.rem);
}

static int fill_net_udp(char *buf, size_t sz)
{
	pb_t b = {buf, sz};
	pb_str(&b, "  sl  local_address rem_address   st tx_queue rx_queue tr tm->when retrnsmt   uid  timeout inode\n");
	int sl = 0;
	for (int i = 0; i < gsock_cap; i++) {
		socket_t *s = gsock[i];
		if (!s || s->type != SOCK_DGRAM || s->domain != AF_INET) continue;
		pb_str(&b, "   ");
		pb_u64(&b, (uint64_t)sl);
		pb_str(&b, ": ");
		uint32_t la = s->local_ip;
		pb_addr_hex(&b, la);
		pb_char(&b, ':');
		pb_hex4(&b, s->local_port);
		pb_str(&b, " 00000000:0000 07 00000000:00000000 00:00000000 00000000     0        0 ");
		pb_u64(&b, (uint64_t)(0x10000 + i));
		pb_str(&b, " 1 0000000000000000\n");
		sl++;
	}
	return (int)(sz - b.rem);
}

/* /proc/net/route: the IPv4 table (route.c) of the reader's namespace */
static int fill_net_route(char *buf, size_t sz)
{
	pb_t b = {buf, sz};
	pb_str(&b, "Iface\tDestination\tGateway \tFlags\tRefCnt\tUse\tMetric\tMask\t\tMTU\tWindow\tIRTT\n");
	route4_t r;
	for (int i = 0; route4_get(current_net_ns(), i, &r) == 0; i++) {
		pb_str(&b, r.dev->name);
		pb_char(&b, '\t');
		pb_addr_hex(&b, r.dst);
		pb_char(&b, '\t');
		pb_addr_hex(&b, r.gw);
		pb_str(&b, r.gw ? "\t0003\t0\t0\t" : "\t0001\t0\t0\t");   /* RTF_UP, RTF_GATEWAY */
		pb_u64(&b, r.metric);
		pb_char(&b, '\t');
		pb_addr_hex(&b, r.mask);
		pb_str(&b, "\t0\t0\t0\n");
	}
	return (int)(sz - b.rem);
}

/* /proc/net/arp: the reader's namespace's neighbours, in Linux's columns.
 * Flags 0x2 (ATF_COM) is a resolved one; 0x0 one still being asked about. */
static int fill_net_arp(char *buf, size_t sz)
{
	static const char hx[] = "0123456789abcdef";
	pb_t b = {buf, sz};
	pb_str(&b, "IP address       HW type     Flags       HW address            Mask     Device\n");
	arp_neigh_t n;
	net_namespace_t *ns = current_net_ns();
	for (int i = 0, r; (r = arp_neigh_get(ns, i, &n)) >= 0; i++) {
		if (r) continue;
		char ip[16], mac[18];
		int k = 0;
		for (int o = 3; o >= 0; o--) {
			unsigned v = (n.ip >> (o * 8)) & 255;
			if (v >= 100) ip[k++] = (char)('0' + v / 100);
			if (v >= 10)  ip[k++] = (char)('0' + v / 10 % 10);
			ip[k++] = (char)('0' + v % 10);
			if (o) ip[k++] = '.';
		}
		ip[k] = 0;
		for (int m = 0; m < 6; m++) {
			mac[m * 3] = hx[n.mac[m] >> 4];
			mac[m * 3 + 1] = hx[n.mac[m] & 15];
			mac[m * 3 + 2] = m < 5 ? ':' : 0;
		}
		pb_pad(&b, ip, 17);
		pb_str(&b, "0x1         ");
		pb_str(&b, n.complete ? "0x2         " : "0x0         ");
		pb_pad(&b, mac, 22);
		pb_str(&b, "*        ");
		pb_str(&b, n.dev->name);
		pb_char(&b, '\n');
	}
	return (int)(sz - b.rem);
}

/* /proc/net/pnp: the DNS servers the DHCP leases gave, in resolv.conf form, as
 * Linux's kernel autoconfig prints them. The kernel's own /etc/resolv.conf goes
 * to the root the boot started in; a root switched to later links its
 * /etc/resolv.conf here and so follows every lease, renewal and link change.
 * The default route's device comes first, a server is listed once, a device
 * that is down (or a gadget's link beside a card, keep_dns) gives none; three at most, as
 * resolvers read no more (MAXNS). */
static int fill_net_pnp(char *buf, size_t sz)
{
	pb_t b = {buf, sz};
	netdev_t *first = NULL;
	uint32_t best = 0xffffffffu;
	route4_t r;
	for (int i = 0; route4_get(current_net_ns(), i, &r) == 0; i++)
		if (r.dst == 0 && r.mask == 0 && r.dev && r.metric < best && netdev_usable(r.dev)) {
			best = r.metric;
			first = r.dev;
		}
	pb_str(&b, "#PROTO: DHCP\n");
	uint32_t seen[3];
	int ns = 0;
	for (int i = -1; ns < 3; i++) {
		netdev_t *dev = i < 0 ? first : net_dev(i);
		if (i >= 0 && !dev) break;
		if (!dev || (i >= 0 && dev == first)) continue;
		if (!netdev_dns_counts(dev)) continue;
		int dup = 0;
		for (int k = 0; k < ns; k++) dup |= seen[k] == dev->dns;
		if (dup) continue;
		seen[ns++] = dev->dns;
		pb_str(&b, "nameserver ");
		for (int k = 0; k < 4; k++) {
			pb_u64(&b, (dev->dns >> (24 - k * 8)) & 0xff);
			pb_char(&b, k < 3 ? '.' : '\n');
		}
	}
	return (int)(sz - b.rem);
}

/* one /proc/net/if_inet6 line: 32-hex addr, ifindex, prefixlen, scope, flags, name */
static void pb_if6(pb_t *b, const in6_addr_t *a, int ifindex,
                   int prefixlen, int scope, const char *name)
{
	static const char hx[] = "0123456789abcdef";
	for (int i = 0; i < 16; i++) {
		pb_char(b, hx[(a->s6[i] >> 4) & 0xf]);
		pb_char(b, hx[a->s6[i] & 0xf]);
	}
	pb_char(b, ' '); pb_char(b, hx[(ifindex >> 4) & 0xf]); pb_char(b, hx[ifindex & 0xf]);
	pb_char(b, ' '); pb_char(b, hx[(prefixlen >> 4) & 0xf]); pb_char(b, hx[prefixlen & 0xf]);
	pb_char(b, ' '); pb_char(b, hx[(scope >> 4) & 0xf]); pb_char(b, hx[scope & 0xf]);
	pb_char(b, ' '); pb_char(b, '8'); pb_char(b, '0');   /* IFA_F_PERMANENT */
	pb_char(b, ' '); pb_char(b, ' '); pb_char(b, ' '); pb_char(b, ' ');
	pb_str(b, name); pb_char(b, '\n');
}

static int fill_net_if_inet6(char *buf, size_t sz)
{
	pb_t b = {buf, sz};
	netdev_t *lodev = &current_net_ns()->lo;
	if (!in6_is_unspec(&lodev->ip6))   /* gone while IPv6 is off on lo */
		pb_if6(&b, &lodev->ip6, net_ifindex(lodev), 128, 0x10, "lo");   /* host scope */
	for (int i = 0; ; i++) {
		netdev_t *dev = net_dev(i);
		if (!dev) break;
		int lo = dev == lodev;   /* loopback: ::1 above, then root's */
		int ifindex = net_ifindex(dev);
		if (!lo && in6_is_ll(&dev->ip6_ll))
			pb_if6(&b, &dev->ip6_ll, ifindex, 64, 0x20, dev->name);  /* link scope */
		if (!lo && !in6_is_unspec(&dev->ip6))
			pb_if6(&b, &dev->ip6, ifindex, 64, 0x00, dev->name);     /* global scope */
		netaddr6_t c;   /* added by root (RTM_NEWADDR) */
		for (uint32_t k = 0; ipv6_conf_get(dev, k, &c) == 0; k++)
			pb_if6(&b, &c.addr, ifindex, c.plen, in6_is_ll(&c.addr) ? 0x20 : 0x00, dev->name);
	}
	return (int)(sz - b.rem);
}

/* /proc/net/unix: Num RefCount Protocol Flags Type St Inode Path
 * (ss -x / netstat -x / lsof resolve AF_UNIX sockets from here). */
static int fill_net_unix(char *buf, size_t sz)
{
	pb_t b = {buf, sz};
	pb_str(&b, "Num       RefCount Protocol Flags    Type St Inode Path\n");
	for (int i = 0; i < gsock_cap; i++) {
		socket_t *s = gsock[i];
		if (!s || s->domain != AF_UNIX) continue;
		int listening = (s->type == SOCK_STREAM && s->tcp_state == TCP_LISTEN);
		int connected = (s->unix_peer != NULL);
		/* kernel object address (Num) */
		pb_str(&b, "0000000000000000: ");
		pb_str(&b, "0000000"); pb_u64(&b, (uint64_t)s->refcount); pb_char(&b, ' ');
		pb_str(&b, "00000000 ");                                  /* Protocol */
		pb_str(&b, listening ? "00010000 " : "00000000 ");        /* Flags (ACC for listeners) */
		pb_hex8(&b, (uint32_t)(s->type & SOCK_TYPE_MASK));        /* Type */
		pb_char(&b, ' ');
		pb_str(&b, listening ? "01" : connected ? "03" : "01");   /* St: LISTEN/CONNECTED/UNCONNECTED */
		pb_char(&b, ' ');
		pb_u64(&b, (uint64_t)(0x10000 + i));                      /* Inode (synthesized) */
		if (s->unix_path_len > 0 && s->unix_path[0]) {
			pb_char(&b, ' ');
			pb_str(&b, s->unix_path);
		} else if (s->unix_path_len > 0) {
			pb_str(&b, " @");                                     /* abstract namespace */
		}
		pb_char(&b, '\n');
	}
	return (int)(sz - b.rem);
}

static const struct { const char *name; int type; } net_files[] = {
	{ "dev",     PROC_F_NET_DEV   },
	{ "tcp",     PROC_F_NET_TCP   },
	{ "udp",     PROC_F_NET_UDP   },
	{ "tcp6",    PROC_F_NET_TCP6  },
	{ "udp6",    PROC_F_NET_UDP6  },
	{ "route",   PROC_F_NET_ROUTE },
	{ "arp",     PROC_F_NET_ARP   },
	{ "if_inet6",PROC_F_NET_IF6   },
	{ "unix",    PROC_F_NET_UNIX  },
	{ "pnp",     PROC_F_NET_PNP   },
};
/* Each table's count is the table's own: a hand-written 19 hid sem and msgmni
 * once an entry was added to /proc/sys/kernel. */
#define NET_FILES_N ((int)(sizeof(net_files) / sizeof(net_files[0])))

static vfs_inode_t *procfs_netdir_inode(void);

static vfs_inode_t *procfs_netdir_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	for (int i = 0; i < NET_FILES_N; i++)
		if (strcmp(net_files[i].name, name) == 0)
			return procfs_inode_file(-1, net_files[i].type);
	return procreg_lookup("net", name);
}

static int procfs_netdir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx >= (uint32_t)NET_FILES_N) return procreg_readdir("net", NULL, idx - (uint32_t)NET_FILES_N, idx + 1, out);
	out->ino      = proc_file_ino(net_files[idx].type);
	out->mode     = S_IFREG | 0444;
	out->next_off = idx + 1;
	const char *n = net_files[idx].name;
	int nlen = 0; while (n[nlen]) nlen++;
	memcpy(out->name, n, nlen); out->name[nlen] = '\0';
	return 0;
}

static int procfs_netdir_stat(vfs_inode_t *in, vfs_stat_t *out)
{
	out->ino = in->ino; out->mode = in->mode; out->nlink = 2; out->size = 0;
	return 0;
}

static vfs_iops_t procfs_netdir_iops = {
	.lookup  = procfs_netdir_lookup,
	.readdir = procfs_netdir_readdir,
	.stat    = procfs_netdir_stat,
};

static vfs_inode_t *procfs_netdir_inode(void)
{
	static vfs_inode_t ndir;
	static int init = 0;
	if (!init) {
		memset(&ndir, 0, sizeof(ndir));
		ndir.ino      = 0x9000;
		ndir.mode     = S_IFDIR | 0555;
		ndir.nlink    = 2;
		ndir.refcount = 1;
		ndir.iops     = &procfs_netdir_iops;
		ndir.fops     = &procfs_dir_fops;
		ndir.cached   = 1;
		ndir.static_inode = 1;
		init = 1;
	}
	return &ndir;
}

/* ── /proc/sys ───────────────────────────────────────────────── */

typedef struct { const char *name; int type; } procfs_sysfile_t;

static procfs_sysfile_t sys_kernel_files[] = {
	{ "ostype",        PROC_F_SYS_OSTYPE      }, /* uname's sysname, as on Linux */
	{ "osrelease",     PROC_F_SYS_OSRELEASE   },
	{ "version",       PROC_F_SYS_KVERSION    },
	{ "printk",        PROC_F_SYS_PRINTK      }, /* the console's log level (dmesg -n) */
	{ "hostname",      PROC_F_SYS_HOSTNAME    },
	{ "domainname",    PROC_F_SYS_DOMAINNAME  },
	{ "ngroups_max",   PROC_F_SYS_NGROUPS_MAX },
	{ "overflowuid",   PROC_F_SYS_OVERFLOWUID },   /* bubblewrap reads both before it maps ids */
	{ "overflowgid",   PROC_F_SYS_OVERFLOWGID },
	{ "cap_last_cap",  PROC_F_SYS_CAP_LAST_CAP },
	{ "pid_max",       PROC_F_SYS_PID_MAX     },
	{ "threads-max",   PROC_F_SYS_THREADS_MAX },
	{ "randomize_va_space", PROC_F_SYS_RANDOMIZE_VA },
	{ "core_pattern",  PROC_F_SYS_CORE_PATTERN },
	{ "kptr_restrict",  PROC_F_SYS_KPTR_RESTRICT  },
	{ "dmesg_restrict", PROC_F_SYS_DMESG_RESTRICT },
#if IS_ENABLED(CONFIG_MODULE_LOAD)
	{ "modules_disabled", PROC_F_SYS_MODULES_OFF },
#endif
	{ "ranix_deadline", PROC_F_SYS_RANIX_DEADLINE },
	{ "ranix_netconsole", PROC_F_SYS_RANIX_NETCON },   /* the log as UDP (kernel/net/netconsole.c) */
	{ "ranix_splash",   PROC_F_SYS_RANIX_SPLASH },   /* the boot screen (kernel/tty/splash.c) */
	{ "tainted",        PROC_F_SYS_TAINTED },
	{ "ctrl-alt-del",   PROC_F_SYS_KINT_FIRST },       /* kernel/sysrq.c */
	{ "sysrq",          PROC_F_SYS_KINT_FIRST + 1 },
	{ "cad_pid",        PROC_F_SYS_KINT_FIRST + 2 },   /* nothing taints this kernel: always 0 */
	{ "shmmax",         PROC_F_SYS_IPC_FIRST + 0 },   /* SysV IPC limits, writable as Linux's */
	{ "shmmni",         PROC_F_SYS_IPC_FIRST + 1 },
	{ "shmall",         PROC_F_SYS_IPC_FIRST + 2 },
	{ "msgmax",         PROC_F_SYS_IPC_FIRST + 3 },
	{ "msgmnb",         PROC_F_SYS_IPC_FIRST + 4 },
	{ "msgmni",         PROC_F_SYS_IPC_FIRST + 5 },
	{ "shm_next_id",    PROC_F_SYS_SHM_NEXT_ID },
	{ "msg_next_id",    PROC_F_SYS_MSG_NEXT_ID },
	{ "sem",            PROC_F_SYS_SEM },
};
#define SYS_KERNEL_N ((int)(sizeof(sys_kernel_files) / sizeof(sys_kernel_files[0])))

/* /proc/sys/vm — overcommit_memory lives here in Linux (not under kernel.*) */
static procfs_sysfile_t sys_vm_files[] = {
	{ "max_map_count",     PROC_F_SYS_MAX_MAP_COUNT },
	{ "overcommit_memory", PROC_F_SYS_OVERCOMMIT    },
	{ "swappiness",        PROC_F_SYS_SWAPPINESS    },
	{ "swap_drain",        PROC_F_SYS_SWAP_DRAIN    },   /* Ranix */
	{ "leak_scan",         PROC_F_SYS_LEAK_SCAN     },   /* Ranix */
	{ "mmap_min_addr",     PROC_F_SYS_MMAP_MIN      },   /* read-only */
	{ "drop_caches",       PROC_F_SYS_DROP_CACHES   },
	{ "min_free_kbytes",   PROC_F_SYS_MIN_FREE      },
	{ "nr_hugepages",      PROC_F_SYS_NR_HUGEPAGES  },
};
#define SYS_VM_N ((int)(sizeof(sys_vm_files) / sizeof(sys_vm_files[0])))

static procfs_sysfile_t sys_net_core_files[] = {
	{ "somaxconn",       PROC_F_SYS_SOMAXCONN    },
	{ "rmem_default",    PROC_F_SYS_RMEM_DEFAULT },
	{ "wmem_default",    PROC_F_SYS_WMEM_DEFAULT },
	{ "rmem_max",        PROC_F_SYS_RMEM_MAX     },
	{ "wmem_max",        PROC_F_SYS_WMEM_MAX     },
};
#define SYS_NET_CORE_N ((int)(sizeof(sys_net_core_files) / sizeof(sys_net_core_files[0])))

static procfs_sysfile_t sys_fs_files[] = {
	{ "pipe-max-size", PROC_F_SYS_PIPE_MAX },
	{ "pipe-user-pages-soft", PROC_F_SYS_PIPE_USER_SOFT },
	{ "pipe-user-pages-hard", PROC_F_SYS_PIPE_USER_HARD },
	{ "file-max",    PROC_F_SYS_FILE_MAX },
	{ "file-nr",     PROC_F_SYS_NFILE    },
	{ "dentry-state", PROC_F_SYS_DENTRY  },
	{ "suid_dumpable", PROC_F_SYS_SUID_DUMPABLE },
	{ "lease-break-time", PROC_F_SYS_LEASE_BREAK },
	{ "nr_open", PROC_F_SYS_NR_OPEN },
	{ "protected_symlinks",  PROC_F_SYS_PROTECTED_FIRST },
	{ "protected_hardlinks", PROC_F_SYS_PROTECTED_FIRST + 1 },
	{ "protected_fifos",     PROC_F_SYS_PROTECTED_FIRST + 2 },
	{ "protected_regular",   PROC_F_SYS_PROTECTED_FIRST + 3 },
};
#define SYS_FS_N ((int)(sizeof(sys_fs_files) / sizeof(sys_fs_files[0])))

/* forward declarations */
static vfs_inode_t *procfs_sysdir_inode(void);
static vfs_inode_t *procfs_syskerneldir_inode(void);
static vfs_inode_t *procfs_sysnetcoredir_inode(void);
static vfs_inode_t *procfs_sysfsdir_inode(void);
static vfs_inode_t *procfs_sysvmdir_inode(void);
/* generic sysfile inode */
static vfs_inode_t *procfs_sysfile_inode(int type)
{
	vfs_inode_t *in = procfs_inode_file(-1, type);
	if (in) in->fops = &procfs_sysctl_fops;
	if (in && (type == PROC_F_SYS_HOSTNAME ||
	           type == PROC_F_SYS_DOMAINNAME ||
	           type == PROC_F_SYS_KPTR_RESTRICT ||
	           type == PROC_F_SYS_DMESG_RESTRICT ||
	           type == PROC_F_SYS_MODULES_OFF ||
	           type == PROC_F_SYS_PRINTK ||
	           type == PROC_F_SYS_PIPE_MAX ||
	           type == PROC_F_SYS_PIPE_USER_SOFT || type == PROC_F_SYS_PIPE_USER_HARD ||
	           (type >= PROC_F_SYS_INOTIFY_FIRST && type <= PROC_F_SYS_INOTIFY_FIRST + 2) ||
	           type == PROC_F_SYS_EPOLL_WATCHES ||
	           (type >= PROC_F_SYS_MQ_FIRST && type <= PROC_F_SYS_MQ_FIRST + 4) ||
	           (type >= PROC_F_SYS_KEYS_FIRST && type < PROC_F_SYS_KEYS_FIRST + SYS_KEYS_N) ||
	           type == PROC_F_SYS_IP_FORWARD || type == PROC_F_SYS_PING_GROUPS ||
	           type == PROC_F_SYS_PTY_MAX ||
	           type == PROC_F_SYS_PID_MAX ||
	           type == PROC_F_SYS_SUID_DUMPABLE ||
	           type == PROC_F_SYS_CORE_PATTERN ||
	           type == PROC_F_SYS_SWAPPINESS ||
	           type == PROC_F_SYS_MAX_MAP_COUNT ||
	           type == PROC_F_SYS_MIN_FREE ||
	           type == PROC_F_SYS_NR_HUGEPAGES ||
	           type == PROC_F_SYS_SWAP_DRAIN ||
	           type == PROC_F_SYS_LEAK_SCAN ||
	           type == PROC_F_SYS_LEASE_BREAK ||
	           type == PROC_F_SYS_NR_OPEN ||
	           (type >= PROC_F_SYS_PROTECTED_FIRST && type < PROC_F_SYS_PROTECTED_FIRST + VFS_PROTECTED_N) ||
	           type == PROC_F_SYS_RANIX_DEADLINE ||
	           type == PROC_F_SYS_RANIX_NETCON ||
	           type == PROC_F_SYS_RANIX_SPLASH ||
	           type == PROC_F_SYS_SHM_NEXT_ID || type == PROC_F_SYS_MSG_NEXT_ID ||
	           (type >= PROC_F_SYS_IPC_FIRST && type <= PROC_F_SYS_IPC_FIRST + 5)))   /* shm{max,mni,all}, msg{max,mnb,mni} */
		in->mode = S_IFREG | 0644;
	if (in && type == PROC_F_SYS_DROP_CACHES) in->mode = S_IFREG | 0200;   /* write-only, as Linux */
	if (in && type >= PROC_F_SYS_KINT_FIRST && type <= PROC_F_SYS_KINT_FIRST + 2)
		in->mode = S_IFREG | (type == PROC_F_SYS_KINT_FIRST + 2 ? 0600 : 0644);   /* cad_pid root's, as Linux */
	/* /proc/sys is cached below "sys" (dcache_ok): the cache may drop it and
	 * the next lookup makes it again */
	if (in) in->lookup_copy = 1;
	return in;
}

/* /proc/sys/kernel/keys */
static vfs_inode_t *procfs_syskeysdir_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	for (int i = 0; i < SYS_KEYS_N; i++)
		if (strcmp(sys_keys_names[i], name) == 0)
			return procfs_sysfile_inode(PROC_F_SYS_KEYS_FIRST + i);
	return NULL;
}
static int procfs_syskeysdir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx >= SYS_KEYS_N) return -1;
	out->ino = proc_file_ino(PROC_F_SYS_KEYS_FIRST + (int)idx); out->mode = S_IFREG | 0644; out->next_off = idx + 1;
	size_t nlen = strlen(sys_keys_names[idx]);
	memcpy(out->name, sys_keys_names[idx], nlen + 1);
	return 0;
}
static int procfs_syssubdir_stat(vfs_inode_t *in, vfs_stat_t *out);
static vfs_iops_t procfs_syskeysdir_iops = {
	.lookup  = procfs_syskeysdir_lookup,
	.readdir = procfs_syskeysdir_readdir,
	.stat    = procfs_syssubdir_stat,
};
static vfs_inode_t *procfs_syskeysdir_inode(void)
{
	static vfs_inode_t d; static int init = 0;
	if (!init) {
		memset(&d, 0, sizeof(d)); d.ino = 0xa110; d.mode = S_IFDIR | 0555;
		d.nlink = 2; d.refcount = 1; d.iops = &procfs_syskeysdir_iops;
		d.fops = &procfs_dir_fops; d.cached = 1; d.static_inode = 1; init = 1;
	}
	return &d;
}

/* /proc/sys/kernel/pty: max (root may lower or raise it up to the build's limit), nr */
static const char *const sys_pty_names[2] = { "max", "nr" };
static vfs_inode_t *procfs_sysptydir_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	for (int i = 0; i < 2; i++)
		if (strcmp(sys_pty_names[i], name) == 0) return procfs_sysfile_inode(PROC_F_SYS_PTY_MAX + i);
	return NULL;
}
static int procfs_sysptydir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx >= 2) return -1;
	out->ino = proc_file_ino(PROC_F_SYS_PTY_MAX + (int)idx);
	out->mode = S_IFREG | (idx ? 0444 : 0644); out->next_off = idx + 1;
	size_t nlen = strlen(sys_pty_names[idx]);
	memcpy(out->name, sys_pty_names[idx], nlen + 1);
	return 0;
}
static vfs_iops_t procfs_sysptydir_iops = {
	.lookup  = procfs_sysptydir_lookup,
	.readdir = procfs_sysptydir_readdir,
	.stat    = procfs_syssubdir_stat,
};
static vfs_inode_t *procfs_sysptydir_inode(void)
{
	static vfs_inode_t d; static int init = 0;
	if (!init) {
		memset(&d, 0, sizeof(d)); d.ino = 0xa112; d.mode = S_IFDIR | 0555;
		d.nlink = 2; d.refcount = 1; d.iops = &procfs_sysptydir_iops;
		d.fops = &procfs_dir_fops; d.cached = 1; d.static_inode = 1; init = 1;
	}
	return &d;
}

/* /proc/sys/kernel/random: read-only here (Linux lets root write the two numbers; nothing uses them) */
static vfs_inode_t *procfs_sysrandomdir_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	for (int i = 0; i < SYS_RANDOM_N; i++)
		if (strcmp(sys_random_names[i], name) == 0)
			return procfs_sysfile_inode(PROC_F_SYS_RANDOM_FIRST + i);
	return NULL;
}
static int procfs_sysrandomdir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx >= SYS_RANDOM_N) return -1;
	out->ino = proc_file_ino(PROC_F_SYS_RANDOM_FIRST + (int)idx); out->mode = S_IFREG | 0444; out->next_off = idx + 1;
	size_t nlen = strlen(sys_random_names[idx]);
	memcpy(out->name, sys_random_names[idx], nlen + 1);
	return 0;
}
static vfs_iops_t procfs_sysrandomdir_iops = {
	.lookup  = procfs_sysrandomdir_lookup,
	.readdir = procfs_sysrandomdir_readdir,
	.stat    = procfs_syssubdir_stat,
};
static vfs_inode_t *procfs_sysrandomdir_inode(void)
{
	static vfs_inode_t d; static int init = 0;
	if (!init) {
		memset(&d, 0, sizeof(d)); d.ino = 0xa111; d.mode = S_IFDIR | 0555;
		d.nlink = 2; d.refcount = 1; d.iops = &procfs_sysrandomdir_iops;
		d.fops = &procfs_dir_fops; d.cached = 1; d.static_inode = 1; init = 1;
	}
	return &d;
}

/* /proc/sys/kernel */
static vfs_inode_t *procfs_syskerneldir_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	for (int i = 0; i < SYS_KERNEL_N; i++)
		if (strcmp(sys_kernel_files[i].name, name) == 0)
			return procfs_sysfile_inode(sys_kernel_files[i].type);
	if (strcmp(name, "keys") == 0) return procfs_syskeysdir_inode();
	if (strcmp(name, "random") == 0) return procfs_sysrandomdir_inode();
	if (strcmp(name, "pty") == 0) return procfs_sysptydir_inode();
	return NULL;
}
static int procfs_syskerneldir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx >= (uint32_t)SYS_KERNEL_N && idx <= (uint32_t)SYS_KERNEL_N + 2) {
		static const char *const sub[3] = { "keys", "random", "pty" };
		static const uint64_t sub_ino[3] = { 0xa110, 0xa111, 0xa112 };
		uint32_t k = idx - (uint32_t)SYS_KERNEL_N;
		out->ino = sub_ino[k]; out->mode = S_IFDIR | 0555; out->next_off = idx + 1;
		memcpy(out->name, sub[k], strlen(sub[k]) + 1);
		return 0;
	}
	if (idx > (uint32_t)SYS_KERNEL_N + 2) return -1;
	out->ino = proc_file_ino(sys_kernel_files[idx].type); out->mode = S_IFREG | 0444; out->next_off = idx + 1;
	const char *n = sys_kernel_files[idx].name;
	int nlen = 0; while (n[nlen]) nlen++;
	memcpy(out->name, n, nlen); out->name[nlen] = '\0';
	return 0;
}
static int procfs_syssubdir_stat(vfs_inode_t *in, vfs_stat_t *out)
{
	out->ino = in->ino; out->mode = in->mode; out->nlink = 2; out->size = 0;
	return 0;
}
static vfs_iops_t procfs_syskerneldir_iops = {
	.lookup  = procfs_syskerneldir_lookup,
	.readdir = procfs_syskerneldir_readdir,
	.stat    = procfs_syssubdir_stat,
};
static vfs_inode_t *procfs_syskerneldir_inode(void)
{
	static vfs_inode_t d; static int init = 0;
	if (!init) {
		memset(&d, 0, sizeof(d)); d.ino = 0xa100; d.mode = S_IFDIR | 0555;
		d.nlink = 2; d.refcount = 1; d.iops = &procfs_syskerneldir_iops;
		d.fops = &procfs_dir_fops; d.cached = 1; d.static_inode = 1; init = 1;
	}
	return &d;
}

/* /proc/sys/net/core */
static vfs_inode_t *procfs_sysnetcoredir_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	for (int i = 0; i < SYS_NET_CORE_N; i++)
		if (strcmp(sys_net_core_files[i].name, name) == 0)
			return procfs_sysfile_inode(sys_net_core_files[i].type);
	return NULL;
}
static int procfs_sysnetcoredir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx >= (uint32_t)SYS_NET_CORE_N) return -1;
	out->ino = proc_file_ino(sys_net_core_files[idx].type); out->mode = S_IFREG | 0444; out->next_off = idx + 1;
	const char *n = sys_net_core_files[idx].name;
	int nlen = 0; while (n[nlen]) nlen++;
	memcpy(out->name, n, nlen); out->name[nlen] = '\0';
	return 0;
}
static vfs_iops_t procfs_sysnetcoredir_iops = {
	.lookup  = procfs_sysnetcoredir_lookup,
	.readdir = procfs_sysnetcoredir_readdir,
	.stat    = procfs_syssubdir_stat,
};
static vfs_inode_t *procfs_sysnetcoredir_inode(void)
{
	static vfs_inode_t d; static int init = 0;
	if (!init) {
		memset(&d, 0, sizeof(d)); d.ino = 0xa200; d.mode = S_IFDIR | 0555;
		d.nlink = 2; d.refcount = 1; d.iops = &procfs_sysnetcoredir_iops;
		d.fops = &procfs_dir_fops; d.cached = 1; d.static_inode = 1; init = 1;
	}
	return &d;
}

/* /proc/sys/net/ipv4/conf: all, default and one directory per device of the
 * reader's network namespace, as Linux's devinet sysctls. Only what Ranix acts on
 * or what has no effect on Linux either is here: tag (a label), rp_filter (is a
 * packet's source behind the device it came in on: ip.c), arp_notify (a gratuitous
 * ARP request when a device comes up or its address changes) and route_localnet
 * (127/8 may come and go through it) everywhere, and forwarding, which is
 * net.ipv4.ip_forward: one for the whole namespace, set through all, and the only
 * value the others take. A value Ranix would only keep and never apply
 * (accept_redirects...) is not offered as if it worked.
 * Read and written in the namespace of the task doing it (LTP clone09: a child in
 * a new namespace sees its own lo/tag, started from that namespace's default).
 *
 * /proc/sys/net/ipv6/conf is laid out the same way, as Linux's addrconf
 * sysctls, with what NetworkManager reads and sets on every device it takes
 * over (it gave up on IPv6 with "kernel does not support IPv6" without them):
 *   accept_ra     0: Router Advertisements teach the kernel nothing and it
 *                 sends no solicitation (the manager reads them itself);
 *                 else it learns from them. There is no IPv6 forwarding here,
 *                 so Linux's 1 and 2 do the same.
 *   disable_ipv6  not 0: the device's IPv6 addresses go and nothing is sent or
 *                 taken in; back to 0, its link-local returns unless its
 *                 address generation mode is none. all sets every device and
 *                 the default, as Linux.
 *   forwarding    0: IPv6 packets not for this machine are not routed here,
 *                 so 0 is what it is and the only value it takes.
 *   hop_limit     the hop limit of unicast packets sent, 1 to 255.
 *   use_tempaddr  0 or below: no temporary (privacy) addresses, the only way
 *                 here; above 0 is refused rather than kept and ignored.
 * all's accept_ra, hop_limit and use_tempaddr are only kept, as on Linux,
 * where no device reads them there. */
#define CONF_ALL     (-1)
#define CONF_DEFAULT (-2)
#define CONF_FWD     IP4_CNF_N   /* below it: IP4_* */
#define CONF6_ACCEPT_RA 0
#define CONF6_DISABLE   1
#define CONF6_FWD       2
#define CONF6_HOPS      3
#define CONF6_TEMPADDR  4
typedef struct { int which; int attr; int v6; } procfs_conf_priv_t;   /* which: ifindex, ALL or DEFAULT */
typedef struct { int which; int v6; } procfs_confdir_priv_t;

static ip4_cnf_t *conf4_set(net_namespace_t *ns, int which)
{
	if (which == CONF_ALL) return &ns->ip4_cnf_all;
	if (which == CONF_DEFAULT) return &ns->ip4_cnf_default;
	netdev_t *d = net_dev_by_index(ns, which);
	return d ? &d->ip4_cnf : NULL;
}
static int *conf_value(int which, int attr)
{
	net_namespace_t *ns = current_net_ns();
	if (attr == CONF_FWD) return which < 0 || net_dev_by_index(ns, which) ? &ns->ip_forward : NULL;
	ip4_cnf_t *c = conf4_set(ns, which);
	return c ? &c->v[attr] : NULL;
}
static int procfs_conf4_write(int which, int attr, int x)
{
	net_namespace_t *ns = current_net_ns();
	ip4_cnf_t *c = conf4_set(ns, which);
	if (!c) return -ENODEV;
	c->v[attr] = x;
	__atomic_fetch_or(&c->own, 1u << attr, __ATOMIC_RELAXED);
	if (which == CONF_DEFAULT)
		for_each_netdev(d, ns) if (!(d->ip4_cnf.own >> attr & 1) && !d->ip) d->ip4_cnf.v[attr] = x;
	return 0;
}
static ip6_cnf_t *conf6_set(net_namespace_t *ns, int which)
{
	if (which == CONF_ALL) return &ns->ip6_cnf_all;
	if (which == CONF_DEFAULT) return &ns->ip6_cnf_default;
	netdev_t *d = net_dev_by_index(ns, which);
	return d ? &d->ip6_cnf : NULL;
}
static int *conf6_field(ip6_cnf_t *c, int attr)
{
	switch (attr) {
	case CONF6_ACCEPT_RA: return &c->accept_ra;
	case CONF6_DISABLE:   return &c->disable_ipv6;
	case CONF6_HOPS:      return &c->hop_limit;
	case CONF6_TEMPADDR:  return &c->use_tempaddr;
	default:              return NULL;
	}
}
static ssize_t procfs_conf_read(vfs_file_t *f, void *buf, size_t len)
{
	procfs_conf_priv_t *pv = f->inode->priv;
	long x;
	if (pv->v6) {
		ip6_cnf_t *c = conf6_set(current_net_ns(), pv->which);
		if (!c) return -ENODEV;                   /* the device went away */
		int *v = conf6_field(c, pv->attr);
		x = v ? *v : 0;                           /* forwarding: never */
	} else {
		int *v = conf_value(pv->which, pv->attr);
		if (!v) return -ENODEV;
		x = *v;
	}
	char t[24];
	pb_t b = { t, sizeof(t) };
	if (x < 0) { pb_char(&b, '-'); x = -x; }
	pb_u64(&b, (uint64_t)x); pb_char(&b, '\n');
	size_t n = sizeof(t) - b.rem;
	if ((uint64_t)f->pos >= n) return 0;
	size_t k = n - (size_t)f->pos < len ? n - (size_t)f->pos : len;
	if (fop_copy_to(buf, t + f->pos, k) != 0) return -EFAULT;
	f->pos += (off_t)k;
	return (ssize_t)k;
}
/* an IPv6 value, x already an int: what it does is in the comment above */
static int procfs_conf6_write(int which, int attr, long x)
{
	net_namespace_t *ns = current_net_ns();
	ip6_cnf_t *c = conf6_set(ns, which);
	if (!c) return -ENODEV;
	switch (attr) {
	case CONF6_FWD:      return x ? -EOPNOTSUPP : 0;
	case CONF6_HOPS:     if (x < 1 || x > 255) return -EINVAL; break;
	case CONF6_TEMPADDR: if (x > 0) return -EOPNOTSUPP; break;
	case CONF6_DISABLE:
		if (which >= 0) {
			netdev_t *d = net_dev_by_index(ns, which);
			if (!d) return -ENODEV;
			ipv6_dev_set_disabled(d, (int)x);
			return 0;
		}
		if (which == CONF_ALL) {
			ns->ip6_cnf_default.disable_ipv6 = (int)x;
			netdev_t *d;
			for (int i = 0; (d = net_dev_in(ns, i)) != NULL; i++) ipv6_dev_set_disabled(d, (int)x);
		}
		break;
	}
	*conf6_field(c, attr) = (int)x;
	return 0;
}
/* an int, as proc_dointvec; the namespace's CAP_NET_ADMIN, as Linux's net sysctls */
static ssize_t procfs_conf_write(vfs_file_t *f, const void *buf, size_t len)
{
	procfs_conf_priv_t *pv = f->inode->priv;
	process_t *c = task_current();
	if (c && !capable_task(c, CAP_NET_ADMIN)) return -EPERM;
	char t[24];
	size_t n = len < sizeof(t) - 1 ? len : sizeof(t) - 1;
	if (fop_copy_from(t, buf, n) != 0) return -EFAULT;
	t[n] = '\0';
	char *q = t;
	while (*q == ' ' || *q == '\t') q++;
	int neg = *q == '-';
	if (neg) q++;
	if (*q < '0' || *q > '9') return -EINVAL;
	long x = 0;
	while (*q >= '0' && *q <= '9') { x = x * 10 + (*q++ - '0'); if (x > 0x80000000L) return -EINVAL; }
	if (*q && *q != '\n' && *q != ' ') return -EINVAL;
	if (neg) x = -x;
	if (x > 0x7fffffffL) return -EINVAL;
	if (pv->v6) {
		int r = procfs_conf6_write(pv->which, pv->attr, x);
		return r ? r : (ssize_t)len;
	}
	if (pv->attr != CONF_FWD) {
		int r = procfs_conf4_write(pv->which, pv->attr, (int)x);
		return r ? r : (ssize_t)len;
	}
	int *v = conf_value(pv->which, pv->attr);
	if (!v) return -ENODEV;
	if (pv->which != CONF_ALL && *v != (x != 0)) return -EOPNOTSUPP;     /* no device has one of its own */
	*v = x != 0;   /* Linux takes any true as 1 */
	return (ssize_t)len;
}
static int procfs_conf_stat(vfs_inode_t *in, vfs_stat_t *out)
{
	out->ino = in->ino; out->mode = in->mode; out->nlink = 1; out->size = 0;
	return 0;
}
static vfs_iops_t procfs_conf_file_iops = { .stat = procfs_conf_stat };
static vfs_fops_t procfs_conf_file_fops = { .read = procfs_conf_read, .write = procfs_conf_write };

/* inode numbers: IPv4's files 0xa230xxxx and directories 0xa231xxxx, IPv6's
 * 0xa240xxxx and 0xa241xxxx */
static uint64_t conf_file_ino(int v6, int which, int attr)
{
	return (v6 ? 0xa2400000ULL : 0xa2300000ULL) + ((uint64_t)(uint32_t)(which + 8) << 4) + (uint64_t)attr;
}
static uint64_t conf_dir_ino(int v6, int which)
{
	return (v6 ? 0xa2410000ULL : 0xa2310000ULL) + (uint64_t)(uint32_t)(which + 8);
}

static vfs_inode_t *procfs_conf_file(int which, int attr, int v6)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	procfs_conf_priv_t *pv = kmalloc(sizeof(*pv));
	if (!in || !pv) { kfree(in); kfree(pv); return NULL; }
	memset(in, 0, sizeof(*in));
	pv->which = which; pv->attr = attr; pv->v6 = v6;
	in->ino = conf_file_ino(v6, which, attr);
	in->mode = S_IFREG | 0644; in->nlink = 1; in->refcount = 1;
	in->priv = pv; in->iops = &procfs_conf_file_iops; in->fops = &procfs_conf_file_fops;
	return in;
}

static const char *const conf_attr_names[IP4_CNF_N + 1] = {
	[IP4_TAG] = "tag", [IP4_RP_FILTER] = "rp_filter", [IP4_ARP_NOTIFY] = "arp_notify",
	[IP4_ROUTE_LOCALNET] = "route_localnet", [CONF_FWD] = "forwarding",   /* last */
};
static const char *const conf6_attr_names[5] = {
	"accept_ra", "disable_ipv6", "forwarding", "hop_limit", "use_tempaddr",
};
static int conf_nattrs(int which, int v6) { (void)which; return v6 ? 5 : IP4_CNF_N + 1; }
static const char *conf_attr_name(int v6, int i) { return v6 ? conf6_attr_names[i] : conf_attr_names[i]; }

static vfs_inode_t *procfs_confdev_lookup(vfs_inode_t *dir, const char *name)
{
	procfs_confdir_priv_t *dp = dir->priv;
	for (int i = 0; i < conf_nattrs(dp->which, dp->v6); i++)
		if (strcmp(name, conf_attr_name(dp->v6, i)) == 0) return procfs_conf_file(dp->which, i, dp->v6);
	return NULL;
}
static int procfs_confdev_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	procfs_confdir_priv_t *dp = dir->priv;
	if ((int)idx >= conf_nattrs(dp->which, dp->v6)) return -1;
	const char *nm = conf_attr_name(dp->v6, (int)idx);
	out->ino = conf_file_ino(dp->v6, dp->which, (int)idx);
	out->mode = S_IFREG | 0644; out->next_off = idx + 1;
	memcpy(out->name, nm, strlen(nm) + 1);
	return 0;
}
static vfs_iops_t procfs_confdev_iops = {
	.lookup = procfs_confdev_lookup, .readdir = procfs_confdev_readdir, .stat = procfs_syssubdir_stat,
};
static vfs_inode_t *procfs_confdev_dir(int which, int v6)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	procfs_confdir_priv_t *pv = kmalloc(sizeof(*pv));
	if (!in || !pv) { kfree(in); kfree(pv); return NULL; }
	memset(in, 0, sizeof(*in));
	pv->which = which; pv->v6 = v6;
	in->ino = conf_dir_ino(v6, which);
	in->mode = S_IFDIR | 0555; in->nlink = 2; in->refcount = 1;
	in->priv = pv; in->iops = &procfs_confdev_iops; in->fops = &procfs_dir_fops;
	in->no_cache = 1;   /* per namespace: another reader's names */
	return in;
}
static vfs_inode_t *procfs_confdir_lookup_fam(const char *name, int v6)
{
	if (strcmp(name, "all") == 0) return procfs_confdev_dir(CONF_ALL, v6);
	if (strcmp(name, "default") == 0) return procfs_confdev_dir(CONF_DEFAULT, v6);
	netdev_t *d = net_dev_by_name(current_net_ns(), name);
	return d ? procfs_confdev_dir(net_ifindex(d), v6) : NULL;
}
static int procfs_confdir_readdir_fam(uint32_t idx, vfs_dirent_t *out, int v6)
{
	const char *nm;
	int which;
	if (idx == 0) { nm = "all"; which = CONF_ALL; }
	else if (idx == 1) { nm = "default"; which = CONF_DEFAULT; }
	else {
		netdev_t *d = net_dev_in(current_net_ns(), (int)idx - 2);
		if (!d) return -1;
		nm = d->name; which = net_ifindex(d);
	}
	out->ino = conf_dir_ino(v6, which);
	out->mode = S_IFDIR | 0555; out->next_off = idx + 1;
	size_t n = strlen(nm);
	memcpy(out->name, nm, n + 1);
	return 0;
}
static vfs_inode_t *procfs_confdir_lookup(vfs_inode_t *dir, const char *name)
{ (void)dir; return procfs_confdir_lookup_fam(name, 0); }
static int procfs_confdir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{ (void)dir; return procfs_confdir_readdir_fam(idx, out, 0); }
static vfs_inode_t *procfs_conf6dir_lookup(vfs_inode_t *dir, const char *name)
{ (void)dir; return procfs_confdir_lookup_fam(name, 1); }
static int procfs_conf6dir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{ (void)dir; return procfs_confdir_readdir_fam(idx, out, 1); }
static vfs_iops_t procfs_confdir_iops = {
	.lookup = procfs_confdir_lookup, .readdir = procfs_confdir_readdir, .stat = procfs_syssubdir_stat,
};
static vfs_iops_t procfs_conf6dir_iops = {
	.lookup = procfs_conf6dir_lookup, .readdir = procfs_conf6dir_readdir, .stat = procfs_syssubdir_stat,
};
static vfs_inode_t *procfs_confdir_inode(void)
{
	static vfs_inode_t d; static int init = 0;
	if (!init) {
		memset(&d, 0, sizeof(d)); d.ino = 0xa221; d.mode = S_IFDIR | 0555;
		d.nlink = 2; d.refcount = 1; d.iops = &procfs_confdir_iops;
		d.fops = &procfs_dir_fops; d.no_cache = 1; d.cached = 1; d.static_inode = 1; init = 1;
	}
	return &d;
}
static vfs_inode_t *procfs_conf6dir_inode(void)
{
	static vfs_inode_t d; static int init = 0;
	if (!init) {
		memset(&d, 0, sizeof(d)); d.ino = 0xa251; d.mode = S_IFDIR | 0555;
		d.nlink = 2; d.refcount = 1; d.iops = &procfs_conf6dir_iops;
		d.fops = &procfs_dir_fops; d.no_cache = 1; d.cached = 1; d.static_inode = 1; init = 1;
	}
	return &d;
}

/* /proc/sys/net/ipv6: conf */
static vfs_inode_t *procfs_sysnetipv6dir_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	return strcmp(name, "conf") == 0 ? procfs_conf6dir_inode() : NULL;
}
static int procfs_sysnetipv6dir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx != 0) return -1;
	out->ino = 0xa251; out->mode = S_IFDIR | 0555; out->next_off = 1;
	memcpy(out->name, "conf", 5);
	return 0;
}
static vfs_iops_t procfs_sysnetipv6dir_iops = {
	.lookup  = procfs_sysnetipv6dir_lookup,
	.readdir = procfs_sysnetipv6dir_readdir,
	.stat    = procfs_syssubdir_stat,
};
static vfs_inode_t *procfs_sysnetipv6dir_inode(void)
{
	static vfs_inode_t d; static int init = 0;
	if (!init) {
		memset(&d, 0, sizeof(d)); d.ino = 0xa250; d.mode = S_IFDIR | 0555;
		d.nlink = 2; d.refcount = 1; d.iops = &procfs_sysnetipv6dir_iops;
		d.fops = &procfs_dir_fops; d.cached = 1; d.static_inode = 1; init = 1;
	}
	return &d;
}

/* /proc/sys/net/ipv4: ip_forward, conf and ping_group_range */
static vfs_inode_t *procfs_sysnetipv4dir_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	if (strcmp(name, "conf") == 0) return procfs_confdir_inode();
	if (strcmp(name, "ping_group_range") == 0) return procfs_sysfile_inode(PROC_F_SYS_PING_GROUPS);
	return strcmp(name, "ip_forward") == 0 ? procfs_sysfile_inode(PROC_F_SYS_IP_FORWARD) : NULL;
}
static int procfs_sysnetipv4dir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx == 1) {
		out->ino = 0xa221; out->mode = S_IFDIR | 0555; out->next_off = 2;
		memcpy(out->name, "conf", 5);
		return 0;
	}
	if (idx == 2) {
		out->ino = proc_file_ino(PROC_F_SYS_PING_GROUPS); out->mode = S_IFREG | 0644; out->next_off = 3;
		memcpy(out->name, "ping_group_range", 17);
		return 0;
	}
	if (idx != 0) return -1;
	out->ino = proc_file_ino(PROC_F_SYS_IP_FORWARD); out->mode = S_IFREG | 0644; out->next_off = 1;
	memcpy(out->name, "ip_forward", 11);
	return 0;
}
static vfs_iops_t procfs_sysnetipv4dir_iops = {
	.lookup  = procfs_sysnetipv4dir_lookup,
	.readdir = procfs_sysnetipv4dir_readdir,
	.stat    = procfs_syssubdir_stat,
};
static vfs_inode_t *procfs_sysnetipv4dir_inode(void)
{
	static vfs_inode_t d; static int init = 0;
	if (!init) {
		memset(&d, 0, sizeof(d)); d.ino = 0xa220; d.mode = S_IFDIR | 0555;
		d.nlink = 2; d.refcount = 1; d.iops = &procfs_sysnetipv4dir_iops;
		d.fops = &procfs_dir_fops; d.cached = 1; d.static_inode = 1; init = 1;
	}
	return &d;
}

/* /proc/sys/net: core, ipv4, ipv6 and what other protocols register (procreg.h) */
static vfs_inode_t *procfs_sysnetdir_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	if (strcmp(name, "core") == 0) return procfs_sysnetcoredir_inode();
	if (strcmp(name, "ipv4") == 0) return procfs_sysnetipv4dir_inode();
	if (strcmp(name, "ipv6") == 0) return procfs_sysnetipv6dir_inode();
	return procreg_lookup("sys/net", name);
}
static int procfs_sysnetdir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	static const char *const names[] = { "core", "ipv4", "ipv6", NULL };
	static const uint64_t inos[3] = { 0xa200, 0xa220, 0xa250 };
	if (idx > 2) return procreg_readdir("sys/net", names, idx - 3, idx + 1, out);
	out->ino = inos[idx]; out->mode = S_IFDIR | 0555; out->next_off = idx + 1;
	memcpy(out->name, names[idx], 5);
	return 0;
}
static vfs_iops_t procfs_sysnetdir_iops = {
	.lookup  = procfs_sysnetdir_lookup,
	.readdir = procfs_sysnetdir_readdir,
	.stat    = procfs_syssubdir_stat,
};
static vfs_inode_t *procfs_sysnetdir_inode(void)
{
	static vfs_inode_t d; static int init = 0;
	if (!init) {
		memset(&d, 0, sizeof(d)); d.ino = 0xa210; d.mode = S_IFDIR | 0555;
		d.nlink = 2; d.refcount = 1; d.iops = &procfs_sysnetdir_iops;
		d.fops = &procfs_dir_fops; d.cached = 1; d.static_inode = 1; init = 1;
	}
	return &d;
}

/* /proc/sys/fs/inotify */
static const char *const sys_inotify_names[] = { "max_user_instances", "max_user_watches", "max_queued_events" };
static vfs_inode_t *procfs_sysinotifydir_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	for (int i = 0; i < 3; i++)
		if (strcmp(sys_inotify_names[i], name) == 0)
			return procfs_sysfile_inode(PROC_F_SYS_INOTIFY_FIRST + i);
	return NULL;
}
static int procfs_sysinotifydir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx >= 3) return -1;
	out->ino = proc_file_ino(PROC_F_SYS_INOTIFY_FIRST + (int)idx); out->mode = S_IFREG | 0644; out->next_off = idx + 1;
	const char *n = sys_inotify_names[idx];
	int nlen = 0; while (n[nlen]) nlen++;
	memcpy(out->name, n, nlen); out->name[nlen] = '\0';
	return 0;
}
static vfs_iops_t procfs_sysinotifydir_iops = {
	.lookup  = procfs_sysinotifydir_lookup,
	.readdir = procfs_sysinotifydir_readdir,
	.stat    = procfs_syssubdir_stat,
};
static vfs_inode_t *procfs_sysinotifydir_inode(void)
{
	static vfs_inode_t d; static int init = 0;
	if (!init) {
		memset(&d, 0, sizeof(d)); d.ino = 0xa310; d.mode = S_IFDIR | 0555;
		d.nlink = 2; d.refcount = 1; d.iops = &procfs_sysinotifydir_iops;
		d.fops = &procfs_dir_fops; d.cached = 1; d.static_inode = 1; init = 1;
	}
	return &d;
}

/* /proc/sys/fs/epoll */
static vfs_inode_t *procfs_sysepolldir_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	return strcmp(name, "max_user_watches") == 0 ? procfs_sysfile_inode(PROC_F_SYS_EPOLL_WATCHES) : NULL;
}
static int procfs_sysepolldir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx) return -1;
	out->ino = proc_file_ino(PROC_F_SYS_EPOLL_WATCHES); out->mode = S_IFREG | 0644; out->next_off = 1;
	memcpy(out->name, "max_user_watches", 17);
	return 0;
}
static vfs_iops_t procfs_sysepolldir_iops = {
	.lookup  = procfs_sysepolldir_lookup,
	.readdir = procfs_sysepolldir_readdir,
	.stat    = procfs_syssubdir_stat,
};
static vfs_inode_t procfs_sysepolldir = {
	.ino = 0xa330, .mode = S_IFDIR | 0555, .nlink = 2, .refcount = 1, .iops = &procfs_sysepolldir_iops,
	.fops = &procfs_dir_fops, .cached = 1, .static_inode = 1,
};

/* /proc/sys/fs/mqueue */
static vfs_inode_t *procfs_sysmqdir_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	for (int i = 0; i < 5; i++)
		if (strcmp(mq_sysctl[i].name, name) == 0) return procfs_sysfile_inode(PROC_F_SYS_MQ_FIRST + i);
	return NULL;
}
static int procfs_sysmqdir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx >= 5) return -1;
	out->ino = proc_file_ino(PROC_F_SYS_MQ_FIRST + (int)idx); out->mode = S_IFREG | 0644; out->next_off = idx + 1;
	const char *n = mq_sysctl[idx].name;
	int nlen = 0; while (n[nlen]) nlen++;
	memcpy(out->name, n, nlen); out->name[nlen] = '\0';
	return 0;
}
static vfs_iops_t procfs_sysmqdir_iops = {
	.lookup  = procfs_sysmqdir_lookup,
	.readdir = procfs_sysmqdir_readdir,
	.stat    = procfs_syssubdir_stat,
};
static vfs_inode_t *procfs_sysmqdir_inode(void)
{
	static vfs_inode_t d; static int init = 0;
	if (!init) {
		memset(&d, 0, sizeof(d)); d.ino = 0xa320; d.mode = S_IFDIR | 0555;
		d.nlink = 2; d.refcount = 1; d.iops = &procfs_sysmqdir_iops;
		d.fops = &procfs_dir_fops; d.cached = 1; d.static_inode = 1; init = 1;
	}
	return &d;
}

/* /proc/sys/fs/binfmt_misc: empty, that filesystem's mount point */
static vfs_inode_t *procfs_emptydir_lookup(vfs_inode_t *dir, const char *name) { (void)dir; (void)name; return NULL; }
static int procfs_emptydir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out) { (void)dir; (void)idx; (void)out; return -1; }
static vfs_iops_t procfs_emptydir_iops = {
	.lookup  = procfs_emptydir_lookup,
	.readdir = procfs_emptydir_readdir,
	.stat    = procfs_syssubdir_stat,
};
static vfs_inode_t procfs_binfmtdir = {
	.ino = 0xa340, .mode = S_IFDIR | 0555, .nlink = 2, .refcount = 1, .iops = &procfs_emptydir_iops,
	.fops = &procfs_dir_fops, .cached = 1, .static_inode = 1,
};

/* /proc/sys/fs */
static vfs_inode_t *procfs_sysfsdir_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	for (int i = 0; i < SYS_FS_N; i++)
		if (strcmp(sys_fs_files[i].name, name) == 0)
			return procfs_sysfile_inode(sys_fs_files[i].type);
	if (strcmp(name, "inotify") == 0) return procfs_sysinotifydir_inode();
	if (strcmp(name, "mqueue") == 0) return procfs_sysmqdir_inode();
	if (strcmp(name, "epoll") == 0) return &procfs_sysepolldir;
	if (IS_ENABLED(CONFIG_BINFMT_MISC) && strcmp(name, "binfmt_misc") == 0) return &procfs_binfmtdir;
	return NULL;
}
static int procfs_sysfsdir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx == (uint32_t)SYS_FS_N) {
		out->ino = 0xa310; out->mode = S_IFDIR | 0555; out->next_off = idx + 1;
		memcpy(out->name, "inotify", 8);
		return 0;
	}
	if (idx == (uint32_t)SYS_FS_N + 1) {
		out->ino = 0xa320; out->mode = S_IFDIR | 0555; out->next_off = idx + 1;
		memcpy(out->name, "mqueue", 7);
		return 0;
	}
	if (idx == (uint32_t)SYS_FS_N + 2) {
		out->ino = 0xa330; out->mode = S_IFDIR | 0555; out->next_off = idx + 1;
		memcpy(out->name, "epoll", 6);
		return 0;
	}
	if (IS_ENABLED(CONFIG_BINFMT_MISC) && idx == (uint32_t)SYS_FS_N + 3) {
		out->ino = procfs_binfmtdir.ino; out->mode = S_IFDIR | 0555; out->next_off = idx + 1;
		memcpy(out->name, "binfmt_misc", 12);
		return 0;
	}
	if (idx > (uint32_t)SYS_FS_N + 2) return -1;
	out->ino = proc_file_ino(sys_fs_files[idx].type); out->mode = S_IFREG | 0444; out->next_off = idx + 1;
	const char *n = sys_fs_files[idx].name;
	int nlen = 0; while (n[nlen]) nlen++;
	memcpy(out->name, n, nlen); out->name[nlen] = '\0';
	return 0;
}
static vfs_iops_t procfs_sysfsdir_iops = {
	.lookup  = procfs_sysfsdir_lookup,
	.readdir = procfs_sysfsdir_readdir,
	.stat    = procfs_syssubdir_stat,
};
static vfs_inode_t *procfs_sysfsdir_inode(void)
{
	static vfs_inode_t d; static int init = 0;
	if (!init) {
		memset(&d, 0, sizeof(d)); d.ino = 0xa300; d.mode = S_IFDIR | 0555;
		d.nlink = 2; d.refcount = 1; d.iops = &procfs_sysfsdir_iops;
		d.fops = &procfs_dir_fops; d.cached = 1; d.static_inode = 1; init = 1;
	}
	return &d;
}

/* /proc/sys/vm */
static vfs_inode_t *procfs_sysvmdir_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	for (int i = 0; i < SYS_VM_N; i++)
		if (strcmp(sys_vm_files[i].name, name) == 0)
			return procfs_sysfile_inode(sys_vm_files[i].type);
	return NULL;
}
static int procfs_sysvmdir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx >= (uint32_t)SYS_VM_N) return -1;
	out->ino = proc_file_ino(sys_vm_files[idx].type); out->mode = S_IFREG | 0444; out->next_off = idx + 1;
	const char *n = sys_vm_files[idx].name;
	int nlen = 0; while (n[nlen]) nlen++;
	memcpy(out->name, n, nlen); out->name[nlen] = '\0';
	return 0;
}
static vfs_iops_t procfs_sysvmdir_iops = {
	.lookup  = procfs_sysvmdir_lookup,
	.readdir = procfs_sysvmdir_readdir,
	.stat    = procfs_syssubdir_stat,
};
static vfs_inode_t *procfs_sysvmdir_inode(void)
{
	static vfs_inode_t d; static int init = 0;
	if (!init) {
		memset(&d, 0, sizeof(d)); d.ino = 0xa400; d.mode = S_IFDIR | 0555;
		d.nlink = 2; d.refcount = 1; d.iops = &procfs_sysvmdir_iops;
		d.fops = &procfs_dir_fops; d.cached = 1; d.static_inode = 1; init = 1;
	}
	return &d;
}

/* /proc/sysvipc */
static const char *const sysvipc_names[] = { "shm", "sem", "msg" };
static vfs_inode_t *procfs_sysvipcdir_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	for (int i = 0; i < 3; i++)
		if (strcmp(sysvipc_names[i], name) == 0)
			return procfs_sysfile_inode(PROC_F_SYSVIPC_SHM + i);
	return NULL;
}
static int procfs_sysvipcdir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx >= 3) return -1;
	out->ino = proc_file_ino(PROC_F_SYSVIPC_SHM + (int)idx); out->mode = S_IFREG | 0444; out->next_off = idx + 1;
	memcpy(out->name, sysvipc_names[idx], 4);
	return 0;
}
static vfs_iops_t procfs_sysvipcdir_iops = {
	.lookup  = procfs_sysvipcdir_lookup,
	.readdir = procfs_sysvipcdir_readdir,
	.stat    = procfs_syssubdir_stat,
};
static vfs_inode_t *procfs_sysvipcdir_inode(void)
{
	static vfs_inode_t d; static int init = 0;
	if (!init) {
		memset(&d, 0, sizeof(d)); d.ino = 0xa500; d.mode = S_IFDIR | 0555;
		d.nlink = 2; d.refcount = 1; d.iops = &procfs_sysvipcdir_iops;
		d.fops = &procfs_dir_fops; d.cached = 1; d.static_inode = 1; init = 1;
	}
	return &d;
}

/* /proc/tty: which terminal is which device. ps reads drivers to name them */
static const char *const procfs_tty_names[] = { "drivers", "ldiscs" };
static vfs_inode_t *procfs_ttydir_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	for (int i = 0; i < 2; i++)
		if (strcmp(procfs_tty_names[i], name) == 0)
			return procfs_inode_file(-1, PROC_F_TTY_DRIVERS + i);
	return NULL;
}
static int procfs_ttydir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx >= 2) return -1;
	out->ino = proc_file_ino(PROC_F_TTY_DRIVERS + (int)idx); out->mode = S_IFREG | 0444; out->next_off = idx + 1;
	memcpy(out->name, procfs_tty_names[idx], strlen(procfs_tty_names[idx]) + 1);
	return 0;
}
static vfs_iops_t procfs_ttydir_iops = {
	.lookup  = procfs_ttydir_lookup,
	.readdir = procfs_ttydir_readdir,
	.stat    = procfs_syssubdir_stat,
};
static vfs_inode_t *procfs_ttydir_inode(void)
{
	static vfs_inode_t d; static int init = 0;
	if (!init) {
		memset(&d, 0, sizeof(d)); d.ino = 0xa700; d.mode = S_IFDIR | 0555;
		d.nlink = 2; d.refcount = 1; d.iops = &procfs_ttydir_iops;
		d.fops = &procfs_dir_fops; d.cached = 1; d.static_inode = 1; init = 1;
	}
	return &d;
}

/* /proc/bus holds input/, and that the input devices and what listens to them */
static const char *const procfs_input_names[] = { "devices", "handlers" };
static vfs_inode_t *procfs_inputdir_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	for (int i = 0; i < 2; i++)
		if (strcmp(procfs_input_names[i], name) == 0)
			return procfs_inode_file(-1, PROC_F_INPUT_DEVICES + i);
	return NULL;
}
static int procfs_inputdir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx >= 2) return -1;
	out->ino = proc_file_ino(PROC_F_INPUT_DEVICES + (int)idx); out->mode = S_IFREG | 0444; out->next_off = idx + 1;
	memcpy(out->name, procfs_input_names[idx], strlen(procfs_input_names[idx]) + 1);
	return 0;
}
static vfs_iops_t procfs_inputdir_iops = {
	.lookup  = procfs_inputdir_lookup,
	.readdir = procfs_inputdir_readdir,
	.stat    = procfs_syssubdir_stat,
};
static vfs_inode_t procfs_inputdir = {
	.ino = 0xa810, .mode = S_IFDIR | 0555, .nlink = 2, .refcount = 1, .iops = &procfs_inputdir_iops,
	.fops = &procfs_dir_fops, .cached = 1, .static_inode = 1,
};
static vfs_inode_t *procfs_busdir_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	return strcmp(name, "input") == 0 ? &procfs_inputdir : NULL;
}
static int procfs_busdir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx) return -1;
	out->ino = procfs_inputdir.ino; out->mode = procfs_inputdir.mode; out->next_off = 1;
	memcpy(out->name, "input", 6);
	return 0;
}
static vfs_iops_t procfs_busdir_iops = {
	.lookup  = procfs_busdir_lookup,
	.readdir = procfs_busdir_readdir,
	.stat    = procfs_syssubdir_stat,
};
static vfs_inode_t procfs_busdir = {
	.ino = 0xa800, .mode = S_IFDIR | 0555, .nlink = 3, .refcount = 1, .iops = &procfs_busdir_iops,
	.fops = &procfs_dir_fops, .cached = 1, .static_inode = 1,
};

/* /proc/pressure: stall information (kernel/psi.c), in PSI_RES_* order */
static const char *const pressure_names[] = { "cpu", "memory", "io" };
static vfs_inode_t *procfs_pressuredir_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	for (int i = 0; i < 3; i++)
		if (strcmp(pressure_names[i], name) == 0)
			return procfs_inode_file(-1, PROC_F_PRESSURE + i);
	return NULL;
}
static int procfs_pressuredir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx >= 3) return -1;
	out->ino = proc_file_ino(PROC_F_PRESSURE + (int)idx); out->mode = S_IFREG | 0444; out->next_off = idx + 1;
	size_t l = strlen(pressure_names[idx]);
	memcpy(out->name, pressure_names[idx], l + 1);
	return 0;
}
static vfs_iops_t procfs_pressuredir_iops = {
	.lookup  = procfs_pressuredir_lookup,
	.readdir = procfs_pressuredir_readdir,
	.stat    = procfs_syssubdir_stat,
};
static vfs_inode_t *procfs_pressuredir_inode(void)
{
	static vfs_inode_t d; static int init = 0;
	if (!init) {
		memset(&d, 0, sizeof(d)); d.ino = 0xa600; d.mode = S_IFDIR | 0555;
		d.nlink = 2; d.refcount = 1; d.iops = &procfs_pressuredir_iops;
		d.fops = &procfs_dir_fops; d.cached = 1; d.static_inode = 1; init = 1;
	}
	return &d;
}

/* /proc/sys root — contains kernel/, net/, fs/, vm/ */
/* /proc/sys/user: max_user_namespaces, of the reader's own user namespace. Whoever
 * holds CAP_SYS_RESOURCE there may write it, whatever the file's owner, as Linux. */
static ssize_t procfs_maxuserns_read(vfs_file_t *f, void *buf, size_t len)
{
	char t[16];
	pb_t b = { t, sizeof(t) };
	pb_u64(&b, (uint64_t)user_ns_max()); pb_char(&b, '\n');
	size_t n = sizeof(t) - b.rem;
	if ((uint64_t)f->pos >= n) return 0;
	size_t k = n - (size_t)f->pos < len ? n - (size_t)f->pos : len;
	if (fop_copy_to(buf, t + f->pos, k) != 0) return -EFAULT;
	f->pos += (off_t)k;
	return (ssize_t)k;
}
static ssize_t procfs_maxuserns_write(vfs_file_t *f, const void *buf, size_t len)
{
	char t[24], *q = t;
	(void)f;
	if (len >= sizeof(t)) return -EINVAL;
	if (fop_copy_from(t, buf, len) != 0) return -EFAULT;
	t[len] = '\0';
	while (*q == ' ' || *q == '\t') q++;
	if (*q < '0' || *q > '9') return -EINVAL;
	long x = 0;
	while (*q >= '0' && *q <= '9') { x = x * 10 + (*q++ - '0'); if (x > 0x7fffffffL) return -EINVAL; }
	if (*q && *q != '\n' && *q != ' ' && *q != '\t') return -EINVAL;
	int r = user_ns_set_max((int)x);
	return r ? r : (ssize_t)len;
}
static int procfs_maxuserns_stat(vfs_inode_t *in, vfs_stat_t *out)
{
	out->ino = in->ino; out->mode = S_IFREG | 0644; out->nlink = 1; out->size = 0;
	return 0;
}
static vfs_iops_t procfs_maxuserns_iops = { .stat = procfs_maxuserns_stat };
static vfs_fops_t procfs_maxuserns_fops = { .read = procfs_maxuserns_read, .write = procfs_maxuserns_write };
static vfs_inode_t *procfs_sysuserdir_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	if (strcmp(name, "max_user_namespaces") != 0) return NULL;
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	in->ino = 0xa501; in->nlink = 1; in->refcount = 1;
	in->mode = S_IFREG | (ns_capable_task(task_current(), current_user_ns(), CAP_SYS_RESOURCE) ? 0666 : 0644);
	in->iops = &procfs_maxuserns_iops; in->fops = &procfs_maxuserns_fops;
	return in;
}
static int procfs_sysuserdir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	if (idx) return -1;
	out->ino = 0xa501; out->mode = S_IFREG | 0644; out->next_off = 1;
	memcpy(out->name, "max_user_namespaces", 20);
	return 0;
}
static vfs_iops_t procfs_sysuserdir_iops = {
	.lookup = procfs_sysuserdir_lookup, .readdir = procfs_sysuserdir_readdir, .stat = procfs_syssubdir_stat,
};
static vfs_inode_t *procfs_sysuserdir_inode(void)
{
	static vfs_inode_t d = { .ino = 0xa500, .mode = S_IFDIR | 0555, .nlink = 2, .refcount = 1,
		.iops = &procfs_sysuserdir_iops, .fops = &procfs_dir_fops, .cached = 1, .static_inode = 1,
		.no_cache = 1 /* who may write is another answer for another reader */ };
	return &d;
}

static vfs_inode_t *procfs_sysdir_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;
	if (strcmp(name, "kernel") == 0) return procfs_syskerneldir_inode();
	if (strcmp(name, "net")    == 0) return procfs_sysnetdir_inode();
	if (strcmp(name, "fs")     == 0) return procfs_sysfsdir_inode();
	if (strcmp(name, "vm")     == 0) return procfs_sysvmdir_inode();
	if (strcmp(name, "user")   == 0) return procfs_sysuserdir_inode();
	return NULL;
}
static int procfs_sysdir_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;
	static const char *subdirs[] = { "kernel", "net", "fs", "vm", "user" };
	if (idx >= 5) return -1;
	static const uint16_t inos[] = { 0xa100, 0xa210, 0xa300, 0xa400, 0xa500 };   /* as the directories themselves say */
	out->ino = inos[idx]; out->mode = S_IFDIR | 0555; out->next_off = idx + 1;
	const char *n = subdirs[idx];
	int nlen = 0; while (n[nlen]) nlen++;
	memcpy(out->name, n, nlen); out->name[nlen] = '\0';
	return 0;
}
static int procfs_sysdir_stat(vfs_inode_t *in, vfs_stat_t *out)
{
	out->ino = in->ino; out->mode = in->mode; out->nlink = 7; out->size = 0;
	return 0;
}
static vfs_iops_t procfs_sysdir_iops = {
	.lookup  = procfs_sysdir_lookup,
	.readdir = procfs_sysdir_readdir,
	.stat    = procfs_sysdir_stat,
};
static vfs_inode_t *procfs_sysdir_inode(void)
{
	static vfs_inode_t d; static int init = 0;
	if (!init) {
		memset(&d, 0, sizeof(d)); d.ino = 0xa000; d.mode = S_IFDIR | 0555;
		d.nlink = 7; d.refcount = 1; d.iops = &procfs_sysdir_iops;
		d.fops = &procfs_dir_fops; d.cached = 1; d.static_inode = 1; d.dcache_ok = 1; init = 1;
	}
	return &d;
}

/* ── root iops ───────────────────────────────────────────────── */

static int procfs_self_readlink(vfs_inode_t *in, char *buf, size_t sz)
{
	(void)in;
	process_t *cur = task_current();
	/* the process, not the thread: a second thread's self is its group's pid
	 * as Linux (it read its own tid, which is thread-self's job) */
	process_t *lead = (cur && cur->tgid && cur->tgid != cur->pid) ? proc_get(cur->tgid) : NULL;
	uint64_t pid = lead ? (uint64_t)task_vpid(lead) : cur ? (uint64_t)task_vpid(cur) : 0;
	if (lead) proc_put(lead);
	/* "N", as on Linux: relative, so it is walked inside this procfs whatever the
	 * reader's root (a /proc fd held from before a chroot reaches self/ too) */
	char tmp[32]; int ti = 0;
	if (pid == 0) { tmp[ti++] = '0'; }
	else {
		char rev[20]; int ri = 0;
		uint64_t v = pid;
		while (v) { rev[ri++] = '0' + (int)(v % 10); v /= 10; }
		for (int j = ri - 1; j >= 0; j--) tmp[ti++] = rev[j];
	}
	tmp[ti] = '\0';
	if (sz < (size_t)ti + 1) return -1;
	memcpy(buf, tmp, (size_t)ti + 1);
	return 0;
}

static vfs_iops_t procfs_self_iops = {
	.readlink = procfs_self_readlink,
};

/* /proc/thread-self: "PID/task/TID" for the calling thread, as Linux 3.17+ (glibc
 * and systemd read a thread's own files through it), relative like self */
static int procfs_thread_self_readlink(vfs_inode_t *in, char *buf, size_t sz)
{
	process_t *cur = task_current();
	if (procfs_self_readlink(in, buf, sz)) return -1;
	size_t n = 0;
	while (buf[n]) n++;
	uint64_t tid = cur ? (uint64_t)task_vpid(cur) : 0;
	char rev[20]; int ri = 0;
	do { rev[ri++] = '0' + (int)(tid % 10); tid /= 10; } while (tid);
	if (n + 6 + (size_t)ri + 1 > sz) return -1;
	memcpy(buf + n, "/task/", 6);
	n += 6;
	while (ri) buf[n++] = rev[--ri];
	buf[n] = '\0';
	return 0;
}

static vfs_iops_t procfs_thread_self_iops = {
	.readlink = procfs_thread_self_readlink,
};

static vfs_inode_t *procfs_thread_self_inode(void)
{
	static vfs_inode_t ts;
	static int init = 0;
	if (!init) {
		memset(&ts, 0, sizeof(ts));
		ts.ino      = 0x7ffd;
		ts.mode     = S_IFLNK | 0777;
		ts.nlink    = 1;
		ts.refcount = 1;
		ts.iops     = &procfs_thread_self_iops;
		ts.cached   = 1;   /* static: never freed */
		ts.static_inode = 1;
		init = 1;
	}
	return &ts;
}

static vfs_inode_t *procfs_self_inode(void)
{
	static vfs_inode_t self_inode;
	static int init = 0;
	if (!init) {
		memset(&self_inode, 0, sizeof(self_inode));
		self_inode.ino     = 0x7ffe;
		self_inode.mode    = S_IFLNK | 0777;
		self_inode.nlink   = 1;
		self_inode.refcount= 1;
		self_inode.iops    = &procfs_self_iops;
		self_inode.cached  = 1; /* static — must not be freed by vfs_inode_free */
		self_inode.static_inode = 1;
		init = 1;
	}
	return &self_inode;
}

static vfs_inode_t *procfs_root_lookup(vfs_inode_t *dir, const char *name)
{
	(void)dir;

	/* "self" → symlink that resolves to /proc/<current_pid> at traversal time */
	if (strcmp(name, "self") == 0)
		return procfs_self_inode();
	if (strcmp(name, "thread-self") == 0)
		return procfs_thread_self_inode();

	/* "net" subdirectory */
	if (strcmp(name, "net") == 0)
		return procfs_netdir_inode();

	/* "sys" subdirectory: the same for every reader, cached (dcache_ok) */
	if (strcmp(name, "sys") == 0)
		return procfs_sysdir_inode();
	if (strcmp(name, "sysvipc") == 0)
		return procfs_sysvipcdir_inode();
	if (strcmp(name, "pressure") == 0)
		return procfs_pressuredir_inode();
	if (strcmp(name, "tty") == 0)
		return procfs_ttydir_inode();
	if (strcmp(name, "bus") == 0)
		return &procfs_busdir;
#if IS_ENABLED(CONFIG_SND)
	if (strcmp(name, "asound") == 0)
		return snd_proc_root();
#endif

	if (strcmp(name, "asess") == 0)
		return procfs_asessroot_inode();

	/* static files */
	for (int i = 0; i < ROOT_FILES_N; i++)
		if (strcmp(root_files[i].name, name) == 0) {
			vfs_inode_t *in = procfs_inode_file(-1, root_files[i].type);
			/* one dentry, which the cache may drop and remake (lookup_copy) */
			if (in) { in->dcache_ok = 1; in->lookup_copy = 1; }
			return in;
		}

	/* numeric PID dirs: the name is a pid as seen in the caller's pid namespace;
	 * translate it to the global task (and reject pids not visible in this ns).
	 * The idle task, pid 0, is none: it runs when no process does. */
	int vnr = proc_name_num(name);
	if (vnr > 0) {
		process_t *tp = proc_get_user((pid_t)vnr);
		if (!tp) return NULL;
		vfs_inode_t *in = procfs_piddir_inode(tp, 0);
		proc_put(tp);
		return in;
	}

	return procreg_lookup("", name);
}

/* The names registered in /proc itself come last: their cookies start past every
 * task's. */
#define ROOT_MORE 0x40000000u
static int procfs_root_more(uint32_t idx, vfs_dirent_t *out)
{
	static const char *const has[] = { "net", "sys", NULL };
	return procreg_readdir("", has, idx, ROOT_MORE + idx + 1, out);
}

/* What the root lists after its files and before the processes; the numbers are
 * the ones of the inodes procfs_root_lookup hands out */
static const struct { const char *name; uint32_t ino, mode; } root_dirs[] = {
	{ "self", 0x7ffe, S_IFLNK | 0777 },     { "net", 0x9000, S_IFDIR | 0555 },
	{ "sys", 0xa000, S_IFDIR | 0555 },      { "asess", 0xb000, S_IFDIR | 0555 },
	{ "sysvipc", 0xa500, S_IFDIR | 0555 },  { "pressure", 0xa600, S_IFDIR | 0555 },
	{ "thread-self", 0x7ffd, S_IFLNK | 0777 }, { "tty", 0xa700, S_IFDIR | 0555 },
	{ "bus", 0xa800, S_IFDIR | 0555 },
#if IS_ENABLED(CONFIG_SND)
	{ "asound", SND_PROC_INO, S_IFDIR | 0555 },
#endif
};
#define ROOT_DIRS_N (sizeof(root_dirs) / sizeof(root_dirs[0]))

static int procfs_root_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir;

	if (idx >= ROOT_MORE) return procfs_root_more(idx - ROOT_MORE, out);
	/* static files first */
	if (idx < ROOT_FILES_N) {
		out->ino      = proc_file_ino(root_files[idx].type);
		out->mode     = S_IFREG | (root_files[idx].type == PROC_F_SYSRQ ? 0200 : 0444);
		out->next_off = idx + 1;
		const char *n = root_files[idx].name;
		int nlen = 0; while (n[nlen]) nlen++;
		memcpy(out->name, n, nlen); out->name[nlen] = '\0';
		return 0;
	}
	idx -= ROOT_FILES_N;

	if (idx < ROOT_DIRS_N) {
		out->ino      = root_dirs[idx].ino;
		out->mode     = root_dirs[idx].mode;
		out->next_off = ROOT_FILES_N + idx + 1;
		memcpy(out->name, root_dirs[idx].name, strlen(root_dirs[idx].name) + 1);
		return 0;
	}
	idx -= ROOT_DIRS_N;

	/* per-process dirs: the idx-th process visible in the caller's pid namespace,
	 * named by its pid as seen in that namespace (vnr). */
	pid_namespace_t *cur_ns = current_pid_ns();
	/* idx is the cookie of the last call: a place in the task table, so a
	 * listing is one pass and not one pass per entry */
	int i = (int)idx;
	for (process_t *p = NULL; (p = task_each(p, &i)); ) {
		if (p->tgid && p->tgid != p->pid) continue;  /* threads: /proc/<pid>/task */
		int vnr = task_pid_nr_ns(p, cur_ns);
		if (vnr <= 0) {
			if (cur_ns != &init_pid_ns) continue;   /* not visible in this ns */
			vnr = (int)p->pid;                      /* root ns sees every task */
			if (vnr <= 0) continue;                 /* but the idle one, as the lookup */
		}
		{
			out->ino      = ino_born(p->born, 0);
			out->mode     = S_IFDIR | 0555;
			out->next_off = ROOT_FILES_N + ROOT_DIRS_N + (uint32_t)i;
			char tmp[16]; int ti = 0;
			uint32_t v = (uint32_t)vnr;
			{ char rev[10]; int ri = 0; while (v) { rev[ri++] = '0' + (v % 10); v /= 10; } for (int j = ri-1; j >= 0; j--) tmp[ti++] = rev[j]; }
			memcpy(out->name, tmp, ti); out->name[ti] = '\0';
			proc_put(p);
			return 0;
		}
	}
	return procfs_root_more(0, out);
}

static int procfs_root_stat(vfs_inode_t *in, vfs_stat_t *out)
{
	out->ino   = in->ino;
	out->mode  = in->mode;
	out->nlink = in->nlink;
	out->size  = 0;
	return 0;
}

static vfs_iops_t procfs_root_iops = {
	.lookup  = procfs_root_lookup,
	.readdir = procfs_root_readdir,
	.stat    = procfs_root_stat,
};

/* The /proc of an agent session: pid directories of its namespace, and only the
 * host-wide files a program needs in order to run. The kernel command line and
 * the disk, module and interrupt tables stay out. */
static int procfs_session_allows(const char *name)
{
	static const char *const allowed[] = {
		"self", "thread-self", "sys", "version", "cpuinfo", "meminfo", "mounts", "uptime", "stat",
		"loadavg", "filesystems", "pressure",
	};
	if (name[0] >= '0' && name[0] <= '9') return 1;
	for (unsigned i = 0; i < sizeof(allowed) / sizeof(allowed[0]); i++)
		if (strcmp(allowed[i], name) == 0) return 1;
	return 0;
}

static vfs_inode_t *procfs_session_lookup(vfs_inode_t *dir, const char *name)
{
	return procfs_session_allows(name) ? procfs_root_lookup(dir, name) : NULL;
}

static int procfs_session_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	/* the root's cookies, filtered: the next call goes on where this one stopped */
	for (uint32_t i = idx; procfs_root_readdir(dir, i, out) == 0; i = out->next_off)
		if (procfs_session_allows(out->name))
			return 0;
	return -1;
}

static vfs_iops_t procfs_session_iops = {
	.lookup  = procfs_session_lookup,
	.readdir = procfs_session_readdir,
	.stat    = procfs_root_stat,
};

/* ── mount ───────────────────────────────────────────────── */

int procfs_mount(vfs_mount_t *mnt, void *data)
{
	vfs_inode_t *root_inode = kmalloc(sizeof(*root_inode));
	if (!root_inode) return -1;
	memset(root_inode, 0, sizeof(*root_inode));
	root_inode->ino      = 1;
	root_inode->mode     = S_IFDIR | 0555;
	root_inode->nlink    = 2;
	root_inode->refcount = 1;
	root_inode->iops     = data && strcmp(data, ASESS_MOUNT_OPT) == 0 ? &procfs_session_iops
	                                                                  : &procfs_root_iops;
	root_inode->fops     = &procfs_dir_fops;
	root_inode->no_cache = 1; /* PID dirs are dynamic — never cache children */

	vfs_dentry_t *root_dentry = vfs_dentry_create(NULL, "/", root_inode);
	if (!root_dentry) { kfree(root_inode); return -1; }

	mnt->root = root_dentry;
	return vfs_simple_sb(mnt, NULL);
}

void procfs_register(void)
{
	vfs_register_fs("proc", procfs_mount);
}
