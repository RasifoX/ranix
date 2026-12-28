/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/export.h>
#include <kernel/psi.h>
#include <kernel/errno.h>
#include <kernel/mm/vm.h>
#include <kernel/mm/buddy.h>
#include <kernel/time.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/mmu.h>
#include <kernel/mm/hugetlb.h>
#include <kernel/mm/oom.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/swap.h>
#include <kernel/irq.h>
#include <kernel/sync.h>
#include <kernel/hal.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/sched.h>
#include <kernel/domain.h>
#include <kernel/smp.h>
#include <kernel/vfs.h>
#include <kernel/cgroup.h>
#include <kernel/rlimit.h>
#include <kernel/mm/filecopy.h>
#include <kernel/vdso.h>
#include <asm/mmu.h>

/* Buddy retries under memory pressure: 0 → kill the biggest user process so its
 * exit frees memory, then retry. Bounded so a kill that frees nothing (e.g. the
 * faulting hog is the victim and only dies on return) can't spin forever. The
 * caller holds the per-space fault_lock; oom_kill_alloc takes only sched_lock
 * (fault_lock → sched_lock is the sole order — no ABBA), never fault_lock, so it
 * cannot self-deadlock. */
#define OOM_RETRIES 8

/* With swap on, a fault that finds no free page first gives up the lock and
 * swaps pages out (FAULT_NOMEM back to vm_handle_fault); only a fault that may
 * kill runs the OOM killer. */
/* FAULT_MEMCG (vm.h): the cgroup's memory.max refused the charge, and
 * vm_handle_fault sends that cgroup's pages to swap outside fault_lock and
 * tries again. On the last try (no swap, or the passes spent) the fault fails,
 * and with memory.oom.group set the rest of the cgroup is killed with it. */
#define RECLAIM_PASSES 4
#define CACHE_WAIT_PASSES 12   /* cgroup_cache_room waits 100 ms in one with only dirty cache */

/* A page of zeros that a program is to have for itself at va, for who fills it before the
 * program's space is in use (exec: a segment's last page). It is marked as such before
 * it is mapped: a page in a file's region without the mark is taken for the file's own,
 * and what the program wrote there is dropped as something the file still has. The
 * caller has charged it. NULL: no memory. */
void *vm_private_page(uint64_t va)
{
	void *pg = pmm_alloc_colour(PMM_KEY_VA(va));
	if (!pg) return NULL;
	memset((void *)PHYS_TO_VIRT(pg), 0, PAGE_SIZE);
	anon_page_mark((uint64_t)pg);
	return pg;
}

/* a page for a user address: at its colour (pmm_alloc_colour) */
static void *vm_alloc_page_oom(uint64_t va, int may_kill)
{
	void *pg = pmm_alloc_colour(PMM_KEY_VA(va));
	for (int i = 0; !pg && may_kill && i < OOM_RETRIES; i++) {
		if (oom_kill_alloc() != OOM_KILLED_OTHER) break;
		pg = pmm_alloc_colour(PMM_KEY_VA(va));
	}
	return pg;
}

int64_t pt_pages, pt_pages_other;   /* see pt_pages_add (vm.h) */

static uint64_t kernel_pt_phys;
static vm_space_t _kernel_vm_space;
vm_space_t *kernel_vm_space = &_kernel_vm_space;

#ifndef ARCH_IOREMAP_END
#define ARCH_IOREMAP_END 0         /* the top of a pointer's range */
#endif
static uint64_t ioremap_vaddr = ARCH_IOREMAP_BASE;

static spinlock_t vm_lock = SPINLOCK_INIT;

void vm_set_kernel_pt(uint64_t phys)
{
	kernel_pt_phys = phys;
}

void vm_init_kernel(uint64_t root_phys)
{
	kernel_pt_phys = root_phys;
	_kernel_vm_space.root = (uint64_t *)root_phys;
	_kernel_vm_space.magic = VM_SPACE_MAGIC;
	_kernel_vm_space.ran = 1;   /* every CPU has it, and none loads it by vm_space_load */
}

void *ioremap(uint64_t phys_addr, size_t size, uint32_t flags)
{
	uint64_t aligned_phys = phys_addr & PAGE_MASK;
	uint64_t offset       = phys_addr & ~PAGE_MASK;
	uint64_t aligned_size = (size + offset + PAGE_SIZE - 1) & PAGE_MASK;

	uint64_t f = spin_lock_irq(&vm_lock);
	uint64_t vaddr = ioremap_vaddr;
	/* The window runs to the top of the address space and is never given back.
	 * Past it the cursor wraps to low addresses, whose page tables the kernel
	 * image shares on x86 (boot pd), and the mapping lands on kernel text. */
	if (aligned_size >= (uint64_t)((uintptr_t)ARCH_IOREMAP_END - (uintptr_t)vaddr)) {
		spin_unlock_irq(&vm_lock, f);
		kprintf(KERN_ERR "mm: ioremap window exhausted, %lu bytes refused\n", (unsigned long)aligned_size);
		return NULL;
	}
	ioremap_vaddr += aligned_size;
	spin_unlock_irq(&vm_lock, f);

	for (uint64_t i = 0; i < aligned_size; i += PAGE_SIZE) {
		vm_map(kernel_vm_space, vaddr + i, aligned_phys + i, flags);
	}

	return (void *)(vaddr + offset);
}

/* Slot-0 invariant: vm_copy/vm_destroy walk only the top-level user slot (x86
 * PML4 index 0, aarch64 L0[0]), each covering the first 512 GB of user VA. The
 * whole user layout — stack top, the 1 GB-hugepage window, and the mmap ceiling
 * below it — must stay inside that slot, or fork would skip and exit would leak
 * the mappings above it (a COW-bypass / page leak). */
#ifndef ARCH_USER_PT_SLOTS
_Static_assert(ARCH_USER_STACK_TOP <= 0x8000000000UL,
               "user stack top must stay within page-table slot 0 (512 GB)");
_Static_assert(HUGE1G_VA_BASE < 0x8000000000UL,
               "1 GB-hugepage window must stay within page-table slot 0 (512 GB)");
#else
_Static_assert(ARCH_USER_STACK_TOP < ARCH_USER_VA_END && HUGE1G_VA_BASE < ARCH_USER_STACK_TOP,
               "user layout must stay inside the user page-table slots");
#endif

/* May a fault map this region at all? PROT_WRITE and PROT_EXEC pages are
 * readable too, as on Linux (x86 has no write-only page, and Linux's
 * protection_map makes a write-only mapping readable on every arch): only
 * PROT_NONE refuses. LTP mmap21 maps a file PROT_WRITE, MAP_SHARED and writes
 * it; Ranix sent SIGSEGV. /proc/PID/maps still shows the -w- asked for. */
static inline int vma_mappable(const vma_t *v)
{
	return (v->flags & (VMA_READ | VMA_WRITE | VMA_EXEC)) != 0;
}

/* A fault below a region that grows down (the main stack, MAP_GROWSDOWN) grows
 * it to the faulting page, as Linux expand_stack: if a region under it that can
 * be touched stays a guard gap (STACK_GUARD_GAP, Linux's 256 pages) away, and
 * it stays within RLIMIT_STACK, the space within RLIMIT_AS, and never below
 * vm.mmap_min_addr, whoever's it is (expand_downwards). A PROT_NONE region under
 * it is a guard already, and one that grows too keeps its own gap. fault_lock
 * held. The grown region, or NULL. */
static vma_t *growsdown_expand(process_t *p, uint64_t vaddr)
{
	/* the first region above vaddr, which must be the one to grow; the one
	 * before it in the list is the highest under vaddr */
	vma_t *g = vma_first_after_locked(p->vm, vaddr);
	if (!g || g->vaddr <= vaddr || !(g->flags & VMA_GROWSDOWN)) return NULL;   /* in a region, or none to grow */
	if (vaddr < MMAP_MIN_ADDR) return NULL;
	const vma_t *under = g->prev;
	if (under && vma_mappable(under) && !(under->flags & VMA_GROWSDOWN) &&
	    vaddr - (under->vaddr + under->size) < STACK_GUARD_GAP) return NULL;
	uint64_t more = g->vaddr - vaddr, lim = p->rlim_set ? p->rlim_cur[RLIMIT_STACK] : RLIMIT_STACK_DEFAULT;
	if (g->size + more > lim) return NULL;
	if (p->rlim_set && p->rlim_cur[RLIMIT_AS] != RLIM_INFINITY && p->vm->mapped + more > p->rlim_cur[RLIMIT_AS]) return NULL;
	p->vm->mapped += more;
	g->vaddr = vaddr;
	g->size += more;
	return g;
}

/* The page of region v at vaddr that nobody has touched yet, or that was dropped
 * since (MADV_DONTNEED): zeros in anonymous memory, the kernel's own page in the
 * vDSO, with the region's protection. Charged to cg. -1 in any other region and
 * in a PROT_NONE one. fault_lock held.
 * ready, when given, is where a page from outside the lock comes in, cleared and
 * charged: with none in it FAULT_FRESH asks for one, and one that is used is taken
 * out. */
static int region_first_page(vm_space_t *vs, void *cg, const vma_t *v, uint64_t vaddr, int may_kill, void **ready)
{
	if (!vma_mappable(v)) return -1;
	uint32_t mf = VM_USER | VM_READ | ((v->flags & VMA_EXEC) ? VM_EXEC : 0);
	if (v->flags & VMA_VDSO) {   /* a write faults again, and copies */
		uint64_t kpg = vdso_page(v->pgoff + (vaddr - v->vaddr));
		return kpg ? vm_map(vs, vaddr, kpg, mf | VM_NOFREE) : -1;
	}
	if (!(v->flags & VMA_ANON)) return -1;
	if (v->flags & VMA_WRITE) mf |= VM_WRITE;
	if (ready && !*ready) return FAULT_FRESH;
	if (!ready && cgroup_charge_mem(vs, cg, PAGE_SIZE) != 0) return FAULT_MEMCG;   /* over memory.max */
	void *pg = ready ? *ready : vm_alloc_page_oom(vaddr, may_kill);
	if (!pg) {
		cgroup_uncharge_mem(vs, PAGE_SIZE);
		return may_kill ? -1 : FAULT_NOMEM;
	}
	if (ready) *ready = NULL;
	else memset((void *)PHYS_TO_VIRT(pg), 0, PAGE_SIZE);
	if (!(v->flags & VMA_SHARED)) anon_page_mark((uint64_t)pg);   /* a private page: it may go to swap */
	if (vm_map(vs, vaddr, (uint64_t)pg, mf) == 0) return 0;
	buddy_free((uint64_t)pg, 0);
	cgroup_uncharge_mem(vs, PAGE_SIZE);
	return -1;
}

/* Pages made outside fault_lock for a first touch, cleared and charged: pg[i] is for
 * the i-th page from the one touched, NULL once it is mapped. */
#define TOUCH_MAX 16
#define TOUCH_SHARE 8   /* ahead of the touches by at most one part in this many */
struct fresh {
	void *pg[TOUCH_MAX];
	int n;
};

/* Memory of the task's own that it may write: where a run of first touches brings more */
static inline int first_page_private(const vma_t *v)
{
	return (v->flags & (VMA_ANON | VMA_WRITE | VMA_SHARED)) == (VMA_ANON | VMA_WRITE);
}

/* The first page of v at vaddr is there: the pages after it that came along with it
 * go in too, up to the end of the region or to one that has something already (a
 * page, one out on swap, a closed one). Returns how many. fault_lock held. */
static int region_next_pages(vm_space_t *vs, const vma_t *v, uint64_t vaddr, struct fresh *ready)
{
	uint32_t mf = VM_USER | VM_READ | VM_WRITE | ((v->flags & VMA_EXEC) ? VM_EXEC : 0);
	int i = 1;
	for (; ready && i < ready->n; i++) {
		uint64_t va = vaddr + (uint64_t)i * PAGE_SIZE;
		if (va >= v->vaddr + v->size || arch_vm_get_paddr(vs->root, va)) break;
		const uint64_t *pte = arch_pte_find(vs, va);
		if (pte && *pte) break;
		anon_page_mark((uint64_t)ready->pg[i]);   /* it may go to swap */
		if (vm_map(vs, va, (uint64_t)ready->pg[i], mf) != 0) break;
		ready->pg[i] = NULL;
	}
	return i - 1;
}

/* Nothing mapped at vaddr: a region's first page there, or a stack growing.
 * -1, for SIGSEGV, outside any region that has such pages. */
static inline int fault_not_present(process_t *p, uint64_t vaddr, int may_kill, struct fresh *ready)
{
	vma_t *v = vma_find_locked(p->vm, vaddr);
	if (!v) v = growsdown_expand(p, vaddr);
	p->fault_nowhere = !v;
	if (!v) return -1;
	int ret = region_first_page(p->vm, p->cgroup, v, vaddr, may_kill, ready ? &ready->pg[0] : NULL);
	if (ret == 0 && first_page_private(v)) {   /* elsewhere a page brought along has no use */
		int n = 1 + region_next_pages(p->vm, v, vaddr, ready);
		p->min_flt += (uint64_t)n - 1;   /* getrusage: as many as the pages would have cost one by one */
		p->touch_run += n;
		if (p->touch_run > TOUCH_MAX * TOUCH_SHARE) p->touch_run = TOUCH_MAX * TOUCH_SHARE;
		p->touch_next = vaddr + (uint64_t)n * PAGE_SIZE;
		p->touch_end = v->vaddr + v->size;
	}
	return ret;
}

	/* 1 GB hugepage COW: copy the whole block (hugetlb pages are
	 * never split). Shared or sole-owner blocks just go writable. */
static inline int fault_huge_1g(process_t *p, vma_t *v, uint64_t vaddr, uint64_t paddr)
{
	int ret = -1;
	if (!(v->flags & VMA_WRITE)) return ret;
	uint64_t base = paddr & HUGE_1G_MASK;
	uint64_t va1g = vaddr & HUGE_1G_MASK;
	if (!(v->flags & VMA_SHARED) && huge1g_refcount(base) > 1) {
		uint64_t nb = huge1g_alloc();
		if (!nb) return ret;
		memcpy((void *)PHYS_TO_VIRT(nb), (void *)PHYS_TO_VIRT(base), HUGE_1G_SIZE);
		if (vm_map_huge_1g(p->vm, va1g, nb, VM_USER | VM_READ | VM_WRITE) == 0) {
			huge1g_put(base);
			ret = 0;
		} else {
			huge1g_put(nb);
		}
	} else {
		ret = vm_map_huge_1g(p->vm, va1g, base, VM_USER | VM_READ | VM_WRITE);
	}
	return ret;
}

int vm_leaf_kernel_shared(vm_space_t *vs, uint64_t va)
{
	const uint64_t *pte = arch_pte_find(vs, va);
	return pte && !swp_pte_is(*pte) && !arch_pte_page(*pte);
}

__attribute__((weak)) void arch_pte_rights(vm_space_t *vs, uint64_t va, uint64_t *pte, uint64_t pa, uint32_t fl) { (void)pte; vm_map(vs, va, pa, fl); }

/* Somebody else has the page pg too, which v maps privately: a store takes a copy. The
 * file's own page counts, though this may be its only mapping (a hole's zeros, a page
 * the cache let go): a store into it stayed the file's page to all that asks. */
static int page_others(const vma_t *v, page_t *pg)
{
	return pg && (pmm_shared(pg) || (v && v->file && !(pg->flags & PG_ANON)));
}

static void unmap_range(vm_space_t *vs, uint64_t lo, uint64_t hi, int keep);

/* An arch whose fork copies every table: each is its space's own. */
__attribute__((weak)) int arch_pte_own(vm_space_t *vs, uint64_t va, uint64_t **w)
{
	if (w) *w = (uint64_t *)(uintptr_t)arch_pte_find(vs, va);
	return 0;
}
__attribute__((weak)) long arch_table_leave(vm_space_t *vs, uint64_t va, uint64_t end) { (void)vs; (void)va; (void)end; return -1; }
__attribute__((weak)) int  arch_table_shared(vm_space_t *vs, uint64_t va) { (void)vs; (void)va; return 0; }
__attribute__((weak)) void arch_tables_settle(vm_space_t *vs) { (void)vs; }

/* The table at va for a fault that changes it. fault_lock held. 0, or what the fault
 * returns: FAULT_NOMEM, with may_kill -1, and 0 in *again's place to run the access
 * again when only vm_tables_settle is due. */
static int fault_own_table(vm_space_t *vs, uint64_t va, int may_kill, int *again)
{
	int r = arch_pte_own(vs, va, NULL);
	for (int i = 0; r == -ENOMEM && may_kill && i < OOM_RETRIES; i++) {
		if (oom_kill_alloc() != OOM_KILLED_OTHER) break;
		r = arch_pte_own(vs, va, NULL);
	}
	*again = r == -EAGAIN;
	return !r || *again ? 0 : may_kill ? -1 : FAULT_NOMEM;
}

/* arch_pte_own where it must not fail: the caller goes to vm_table_room and starts
 * again. Test kernels (PR_RANIX_TEST_HOOK 128): it has to each time a table is shared. */
static int own_or_room(vm_space_t *vs, uint64_t va, uint64_t **w)
{
	if ((vs->test_hook & 128) && !vs->pt_spare && arch_table_shared(vs, va)) return -ENOMEM;
	return arch_pte_own(vs, va, w);
}

/* Pages for the tables of a task that is being killed. A munmap of part of a shared
 * table needs one, and the memory others wait for comes back only when that task has got
 * through its call. fork, which makes the shared tables, fills this up. */
#define TABLES_KEPT 64
static uint64_t   kept[TABLES_KEPT];
static int        kept_n;
static spinlock_t kept_lock = SPINLOCK_INIT;

void vm_tables_keep(void)
{
	while (__atomic_load_n(&kept_n, __ATOMIC_RELAXED) < TABLES_KEPT) {
		void *pg = buddy_alloc(0);
		if (!pg) return;
		uint64_t f = spin_lock_irq(&kept_lock);
		if (kept_n < TABLES_KEPT) { kept[kept_n++] = (uint64_t)pg; pg = NULL; }
		spin_unlock_irq(&kept_lock, f);
		if (pg) buddy_free((uint64_t)pg, 0);
	}
}

static uint64_t kept_take(void)
{
	uint64_t f = spin_lock_irq(&kept_lock);
	uint64_t pg = kept_n ? kept[--kept_n] : 0;
	spin_unlock_irq(&kept_lock, f);
	return pg;
}

/* A page for a table's copy that must not fail; waits for it. */
uint64_t vm_table_page(void)
{
	for (;;) {
		uint64_t pg = (uint64_t)buddy_alloc(0);
		if (!pg && fatal_signal_pending(task_current())) pg = kept_take();
		if (pg) return pg;
		if (swap_reclaim(32, RECLAIM_ANON) <= 0 && oom_kill_alloc_ex(1) != OOM_KILLED_OTHER)
			task_sleep_until(kernel_ticks + 1);
	}
}

/* pg is the space's spare from now on, or free when it has one. */
void vm_table_give(vm_space_t *vs, uint64_t pg)
{
	uint64_t lf = spin_lock_irq(&vs->fault_lock);
	if (!vs->pt_spare) { vs->pt_spare = pg; pg = 0; }
	spin_unlock_irq(&vs->fault_lock, lf);
	if (pg) buddy_free(pg, 0);
}

void vm_table_room(vm_space_t *vs)
{
	vm_tables_settle(vs);
	while (!__atomic_load_n(&vs->pt_spare, __ATOMIC_RELAXED)) vm_table_give(vs, vm_table_page());
}

/* A shared mapping of a file that is to be asked before a store: its page as it is
 * may be one given for reading, before an mprotect. */
static int store_asks(const vma_t *v)
{
	return (v->flags & VMA_SHARED) && v->file && v->file->inode->fops && v->file->inode->fops->mmap_ask_write;
}

/* What region m allows on its page pa, whose leaf entry is pte (NULL: a large
 * page). Not the write where the first store has something to do yet: a shared
 * copy's page, one that others hold or that may be a copy other CPUs do not see
 * yet (cow_flushing), and the kernel's own page (vDSO), never written in place. */
static uint32_t page_rights(vm_space_t *vs, const vma_t *m, uint64_t pa, const uint64_t *pte)
{
	uint32_t mf = m ? m->flags : 0;
	uint32_t fl = VM_USER | ((mf & VMA_READ) ? VM_READ : 0) | ((mf & VMA_WRITE) ? VM_WRITE : 0) | ((mf & VMA_EXEC) ? VM_EXEC : 0);
	if (!(fl & VM_WRITE)) return fl;
	page_t *pg = paddr_to_page(pa);
	if ((mf & VMA_MKWRITE) || store_asks(m) ||
	    (!(mf & VMA_SHARED) && (page_others(m, pg) || vs->cow_flushing || (pte && !arch_pte_page(*pte)))))
		fl &= ~(uint32_t)VM_WRITE;
	return fl;
}

/* The page at va takes the rights its region has now: with none (PROT_NONE)
 * its entry is closed, and what it holds stays. A page others hold (fork, the
 * file cache) stays read-only in a private mapping: the write fault copies.
 * fault_lock held. 0: done, or out on swap; 1: nothing there; negative: no room to
 * make its table this space's own (arch_pte_own), nothing done. */
int vm_protect_page(vm_space_t *vs, uint64_t va)
{
	uint64_t pa = arch_vm_get_paddr(vs->root, va);
	if (!pa) {
		const uint64_t *pte = arch_pte_find(vs, va);
		return !(pte && swp_pte_is(*pte));
	}
	vma_t *m = vma_find_locked(vs, va);
	uint32_t mf = m ? m->flags : 0;
	if (mf & VMA_HUGE_1G) {   /* never split: the whole block, at its first page */
		if (va & (HUGE_1G_SIZE - 1)) return 0;
		uint32_t fl = VM_USER | ((mf & VMA_READ) ? VM_READ : 0) | ((mf & VMA_WRITE) ? VM_WRITE : 0) | ((mf & VMA_EXEC) ? VM_EXEC : 0);
		if (!(mf & VMA_SHARED) && huge1g_refcount(pa) > 1) fl &= ~(uint32_t)VM_WRITE;
		vm_map_huge_1g(vs, va, pa, fl);
		return 0;
	}
	int r = own_or_room(vs, va, NULL);   /* first: page_rights asks who else has the page */
	if (r) return r;
	vm_map(vs, va, pa, page_rights(vs, m, pa, arch_pte_find(vs, va)));
	return 0;
}

/* Every page in [lo, hi) of the caller's space takes its region's rights: the
 * tables are followed, so what was never touched costs nothing and what was is
 * found wherever it lies. A batch of entries at a time under fault_lock, as
 * reclaim may turn any present one into a swap entry; the other CPUs' TLBs are
 * the caller's. */
#define PROTECT_BATCH 256
void vm_protect_range(vm_space_t *vs, uint64_t lo, uint64_t hi)
{
	while (lo < hi) {
		int left = vs->test_hook & 1 ? 1 : PROTECT_BATCH, r = 0;
		uint64_t from = lo;
		vma_t *m = NULL;
		swap_test_race(vs, lo);     /* test kernels: reclaim strikes here (PR_RANIX_TEST_HOOK) */
		uint64_t lf = spin_lock_irq(&vs->fault_lock);
		while (left > 0 && lo < hi) {
			uint64_t at = lo, *pte;
			const uint64_t *any = arch_pte_next(vs, &at, hi);
			uint64_t big = vm_next_huge(vs, lo, at);
			if (big < at) {      /* a 2 MB page gets a table here, and goes on as its pages */
				m = vma_find_locked(vs, big);
				vm_protect_page(vs, big);
				lo = m && (m->flags & VMA_HUGE_1G) ? (big | (HUGE_1G_SIZE - 1)) + 1 : big + PAGE_SIZE;
				left -= 16;
				continue;
			}
			uint64_t stop = (at | (HUGE_PAGE_SIZE - 1)) + 1;      /* a leaf table's end */
			if (stop > hi) stop = hi;
			if (!any) { lo = hi; break; }
			lo = at;
			if ((r = own_or_room(vs, at, &pte))) break;
			for (; at < stop && left > 0; at += PAGE_SIZE, pte++, left--) {
				if (!*pte || swp_pte_is(*pte)) continue;
				uint64_t pa = arch_pte_page(*pte);
				if (!pa) pa = arch_vm_get_paddr(vs->root, at);       /* not one of the allocator's */
				if (!pa) continue;
				if (!m || at < m->vaddr || at >= m->vaddr + m->size) m = vma_find_locked(vs, at);
				arch_pte_rights(vs, at, pte, pa, page_rights(vs, m, pa, pte));
			}
			lo = at;
		}
		arch_tlb_flush_local(vs, from, lo < hi ? lo : hi);
		spin_unlock_irq(&vs->fault_lock, lf);
		if (r) vm_table_room(vs);
		else vm_tables_settle(vs);
	}
}

void vm_ro_known(vm_space_t *vs, uint32_t made)
{
	uint64_t lf = spin_lock_irq(&vs->fault_lock);
	if ((int32_t)(made - vs->ro_known) > 0) vs->ro_known = made;
	spin_unlock_irq(&vs->fault_lock, lf);
}

/* Between fork's making a page read-only and its flush a thread on another CPU goes
 * on storing to it by what its TLB holds. That page is the child's as well by then:
 * a copy for the parent taken in that time would miss those stores. So whoever wants
 * to copy sees to the flush first, and looks again. No lock held. */
static void cow_settle(vm_space_t *vs)
{
	uint64_t lf = spin_lock_irq(&vs->fault_lock);
	uint32_t made = vs->ro_made;
	spin_unlock_irq(&vs->fault_lock, lf);
	vm_tlb_drop(vs);
	vm_ro_known(vs, made);
}

/* What a copy-on-write under fault_lock leaves for after it (cow_end). */
typedef struct {
	uint64_t old;    /* the page a copy took the place of: to free */
	uint64_t page;   /* to go writable once no other CPU reads the old one */
	int      ours;   /* page is this caller's own copy: cow_flushing counts it */
	uint32_t exec;   /* VM_EXEC to keep across the remap */
	int      ro;     /* the mapping allows no write (fault_own): read-only it stays */
} cow_t;

/* Write to a page shared after fork: copy it, map the copy, and hand back the old
 * page (c->old) to free once fault_lock is dropped. The copy is writable at once
 * where no other thread runs. Else it is handed back (c->page) for cow_flushed to
 * make so: a thread would write to it while another CPU still read the old page. */
static inline int fault_cow_copy(process_t *p, uint64_t vaddr, uint64_t paddr, cow_t *c, int may_kill)
{
	int ret = -1, threads = p->vm->refcount > 1;
	if (cgroup_charge_mem(p->vm, p->cgroup, PAGE_SIZE) != 0)   /* over memory.max */
		return FAULT_MEMCG;
	void *new_p = vm_alloc_page_oom(vaddr, may_kill);
	if (!new_p) { cgroup_uncharge_mem(p->vm, PAGE_SIZE); return may_kill ? ret : FAULT_NOMEM; }
	memcpy((void *)PHYS_TO_VIRT(new_p), (void *)PHYS_TO_VIRT(paddr), PAGE_SIZE);
	anon_page_mark((uint64_t)new_p);   /* the copy is this space's own */
	if (c->exec)
		arch_sync_icache_page((uint64_t)new_p, vaddr);
	if (vm_map(p->vm, vaddr, (uint64_t)new_p, VM_USER | VM_READ | (threads || c->ro ? 0 : VM_WRITE) | c->exec) == 0) {
		/* The free and the shootdown come past fault_lock: a sibling spinning
		 * for the lock IRQ-off must be able to ack the IPI. */
		c->old = paddr;
		if (threads) { c->page = (uint64_t)new_p; c->ours = 1; p->vm->cow_flushing++; }
		ret = 0;
	} else {
		pmm_free(new_p);
		cgroup_uncharge_mem(p->vm, PAGE_SIZE);
	}
	return ret;
}

/* Make the other CPUs let go of what they read at va before, then let the copy
 * there go writable, unless it was unmapped, protected, shared or swapped out
 * meanwhile. done: this caller mapped it (cow_flushing counts it). */
static void cow_flushed(vm_space_t *vs, uint64_t va, uint64_t copy, uint32_t cow_exec, int done)
{
	arch_tlb_flush_range(vs, va, va + PAGE_SIZE);
	uint64_t lf = spin_lock_irq(&vs->fault_lock);
	vma_t *v = vma_find_locked(vs, va);
	page_t *pg = paddr_to_page(copy);
	int own = !arch_pte_own(vs, va, NULL);   /* no room: it stays read-only, for the next store to see to */
	if (own && v && (v->flags & VMA_WRITE) && arch_vm_get_paddr(vs->root, va) == copy && pg && !pmm_shared(pg))
		vm_map(vs, va, copy, VM_USER | VM_READ | VM_WRITE | cow_exec);
	vs->cow_flushing -= done;
	spin_unlock_irq(&vs->fault_lock, lf);
	vm_tables_settle(vs);
}

/* A write to the private page pa, mapped at va, fault_lock held: it goes writable
 * where it is when this space alone has it, else a copy takes its place. */
static inline int fault_cow(process_t *p, const vma_t *v, uint64_t va, uint64_t pa, cow_t *c, int may_kill)
{
	if (page_others(v, paddr_to_page(pa))) return fault_cow_copy(p, va, pa, c, may_kill);
	if (p->vm->cow_flushing) {
		/* perhaps a sibling's copy whose shootdown is still under way: waiting
		 * for it could take long (it may be preempted), another does no harm */
		c->page = pa;
		return 0;
	}
	return vm_map(p->vm, va, pa, VM_USER | VM_READ | (c->ro ? 0 : VM_WRITE) | c->exec);
}

/* The private page pa, mapped at va by v, becomes this space's own for a device to
 * hold: a page of a 2 MB block gets an entry of its own, for fork to see, and one
 * that somebody else has too gives way to a copy. */
static int fault_own(process_t *p, const vma_t *v, uint64_t va, uint64_t pa, cow_t *c, int may_kill)
{
	if (v->flags & VMA_EXEC) c->exec = VM_EXEC;
	c->ro = !(v->flags & VMA_WRITE);
	if (!arch_pte_find(p->vm, va) && vm_map(p->vm, va, pa, VM_USER | VM_READ | c->exec)) return -1;
	return fault_cow(p, v, va, pa, c, may_kill);
}

static inline void cow_end(vm_space_t *vs, uint64_t va, const cow_t *c)
{
	if (c->page)
		cow_flushed(vs, va, c->page, c->exec, c->ours);
	else if (c->old && vm_tlb_elsewhere(vs))
		arch_tlb_flush_range(vs, va, va + PAGE_SIZE);
	if (c->old) user_page_unmapped(vs, c->old);
}

/* Set around a fault the kernel causes on purpose (the null page selftest):
 * the error log is for faults nobody expected. */
static int fault_quiet;
void vm_fault_quiet(int on) { fault_quiet = on; }

/* The page at vaddr is out on swap (e, read under fault_lock, which the
 * caller holds): drop the lock and read it in. A PROT_NONE region stays out,
 * and so does a page the kernel touched under a spinlock: reading may sleep.
 * A write to a page others still hold faults again and copies. */
static int fault_swapped(process_t *p, uint64_t vaddr, uint64_t e, uint64_t lf, int may_sleep)
{
	int readable = may_sleep;
	vma_t *v = vma_find_locked(p->vm, vaddr);
	if (v) readable &= vma_mappable(v);
	spin_unlock_irq(&p->vm->fault_lock, lf);
	if (!readable) return -1;
	int r = swap_fault(p->vm, vaddr, e, 0);
	if (r == 0) p->maj_flt++;
	return r;
}

#define FAULT_AROUND 16   /* pages: Linux's fault_around_bytes, 64 KB */
_Static_assert(FAULT_AROUND <= FS_MAP_PAGES_MAX, "a fault-around window must fit one mmap_pages call");

/* The lazily filled file VMA covering vaddr, else NULL (fault_lock held). */
static vma_t *file_vma_at(vm_space_t *vs, uint64_t vaddr)
{
	vma_t *v = vma_find_locked(vs, vaddr);
	return v && v->file ? v : NULL;
}

/* si_code of an access refused at addr: SEGV_ACCERR where something is mapped,
 * only not for this access (present: the page is there), SEGV_MAPERR where
 * nothing is. A kernel address is never "mapped": that is not a program's to
 * learn. */
int vm_segv_code(vm_space_t *vs, uint64_t addr, int present)
{
	if (addr >= ARCH_USER_VA_END) return SEGV_MAPERR;
	if (present) return SEGV_ACCERR;
	uint64_t f = spin_lock_irq(&vs->fault_lock);
	int mapped = vma_find_locked(vs, addr) != NULL;
	spin_unlock_irq(&vs->fault_lock, f);
	return mapped ? SEGV_ACCERR : SEGV_MAPERR;
}

/* A fresh page holding the file's bytes at off (zeros past its end): a private
 * mapping's own page of a file read through read(). 0 with no memory. */
/* 0 with *ioerr set: the file's read failed, and the page must not go in as
 * zeros (a program would run them: SIGBUS instead, as Linux's filemap_fault) */
static uint64_t file_read_page(vfs_file_t *f, uint64_t off, uint64_t uva, int *ioerr)
{
	void *pg = pmm_alloc_colour(PMM_KEY_VA(uva));   /* at the colour of where it is mapped */
	if (!pg) return 0;
	void *va = (void *)PHYS_TO_VIRT(pg);
	memset(va, 0, PAGE_SIZE);
	vfs_file_t tmp = *f;      /* its own position, as mmap_file_copy reads */
	tmp.pos = (off_t)off;
	if (vfs_kread(&tmp, va, PAGE_SIZE) < 0) {
		pmm_free(pg);
		*ioerr = 1;
		return 0;
	}
	anon_page_mark((uint64_t)pg);
	return (uint64_t)pg;
}

/* A page of a file mapping, at its first touch (mmap_file_pages leaves them to
 * here, as Linux's filemap_fault). The file may read from disk, so fault_lock
 * (held on entry) is dropped around it, holding the file; then the page goes in
 * only if the range still maps that file at that offset and no sibling put a
 * page there first. Shared writable: mapped writable, the file's own page.
 * Private: read-only, or for a write a copy made here, before anybody could read
 * the file's page at that address: no second fault, no word to the other CPUs.
 * With no room for one the write retries into the COW path, which can make some.
 * A file with no mmap_page (tmpfs, ramfs, ext2 with small blocks; private
 * mappings only) is read into a page of the mapping's own, charged to it.
 * Not from a fault taken under a spinlock (may_sleep 0): it cannot read. */
/* A file's page (tmpfs, a memfd, MAP_SHARED anonymous memory) could not be
 * had. With memory short, the way out is what Linux does: the flusher writes
 * dirty data back so its clean cache can be given up (the allocator does that
 * on every try), and only then the OOM killer. QEMU's display buffer, a memfd,
 * faulted on a laptop whose cache was full of a test image just written: the
 * fault had no retry, and QEMU died of SIGSEGV (Casper, 12-19). With memory
 * to spare the file itself said no (tmpfs size=, not ramfs's reserve, which a
 * mapping is not asked for): that is SIGBUS, not a wait. */
#define FILE_PAGE_WAITS  100   /* 20 ms each: two flusher passes */
static uint64_t fault_file_retry(vfs_file_t *f, uint64_t off, int swrite)
{
	uint64_t phys = 0;
	for (int i = 0; !phys; i++) {
		if (buddy_free_pages() > buddy_total_pages() / 64) break;   /* not memory: the file's limit */
		if (i < FILE_PAGE_WAITS) {
			task_sleep_until(kernel_ticks + (TIMER_HZ / 50 ? TIMER_HZ / 50 : 1));
		} else if (i >= FILE_PAGE_WAITS + OOM_RETRIES || oom_kill_alloc_ex(1) != OOM_KILLED_OTHER) {
			break;
		}
		phys = f->inode->fops->mmap_page(f, (off_t)off, swrite);
	}
	return phys;
}

/* A copy of the page pa for a private mapping at va, charged to the space; 0: no
 * room, or nothing that can be copied. No lock held. */
static uint64_t private_copy(vm_space_t *vs, uint64_t va, uint64_t pa)
{
	if (!paddr_to_page(pa) || cgroup_charge_mem(vs, NULL, PAGE_SIZE) != 0) return 0;
	void *pg = pmm_alloc_colour(PMM_KEY_VA(va));
	if (!pg) { cgroup_uncharge_mem(vs, PAGE_SIZE); return 0; }
	memcpy((void *)PHYS_TO_VIRT(pg), (void *)PHYS_TO_VIRT(pa), PAGE_SIZE);
	anon_page_mark((uint64_t)pg);
	return (uint64_t)pg;
}

/* The pages around a file's page that came in, each only into a still empty page of the
 * same mapping: at address a the file's byte a + delta. One that went in is 0 in phys
 * then. fault_lock held. */
static void map_near(vm_space_t *vs, const vma_t *now, uint64_t delta, const uint64_t *near, uint64_t *phys, int n, uint32_t mf)
{
	for (int i = 0; i < n; i++) {
		if (!phys[i] || near[i] < now->vaddr || near[i] >= now->vaddr + now->size ||
		    arch_vm_get_paddr(vs->root, near[i]) || now->pgoff + (near[i] - now->vaddr) != near[i] + delta)
			continue;
		if (vm_map(vs, near[i], phys[i], mf) == 0) phys[i] = 0;
	}
}

static int fault_file(vm_space_t *vs, vma_t *v, uint64_t vaddr, int is_write, uint64_t lf, int may_sleep)
{
	uint64_t page = vaddr & ~(uint64_t)(PAGE_SIZE - 1);
	if (!may_sleep || !vma_mappable(v) || (is_write && !(v->flags & VMA_WRITE))) {
		spin_unlock_irq(&vs->fault_lock, lf);
		return -1;
	}
	vfs_file_t *f = v->file;
	uint64_t off = v->pgoff + (page - v->vaddr);
	/* Past the page holding a regular file's end: SIGBUS, as Linux (the page
	 * with the end reads zeros after it). Ranix mapped a page there: LTP mmap13
	 * got no signal, futex_wake05 read a word of a truncated file. Only a
	 * regular file has such an end: a device's mapping (a framebuffer, a DRM
	 * buffer) has size 0 and pages of its own. */
	if (S_ISREG(f->inode->mode) &&
	    off >= ((f->inode->size + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1))) {
		spin_unlock_irq(&vs->fault_lock, lf);
		return VM_FAULT_SIGBUS;
	}
	int swrite = (v->flags & VMA_SHARED) && (v->flags & VMA_WRITE);
	/* An active swap file's blocks are swap's: no store through a mapping may
	 * reach them, as write(2) gets ETXTBSY (Linux: page_mkwrite refuses
	 * IS_SWAPFILE, SIGBUS). A read maps the page read-only, so a later store
	 * comes back through vm_fault's shared write path, which says the same. */
	if (swrite && f->inode->swapfile) {
		if (is_write) { spin_unlock_irq(&vs->fault_lock, lf); return VM_FAULT_SIGBUS; }
		swrite = 0;
	}
	uint32_t mf = VM_USER | VM_READ | (swrite ? VM_WRITE : 0) | ((v->flags & VMA_EXEC) ? VM_EXEC : 0);
	int own = !f->inode->fops->mmap_page, copy = is_write && !own && !(v->flags & VMA_SHARED);
	const uint32_t kind = VMA_READ | VMA_WRITE | VMA_EXEC | VMA_SHARED;
	uint32_t was = v->flags & kind;
	/* a device's memory: no RAM to count or to free, and its own memory type */
	int dev = !own && f->inode->fops->mmap_keep_pages;
	if (dev) mf |= VM_NOFREE | (f->inode->fops->mmap_uncached ? VM_NOCACHE : f->inode->fops->mmap_wc ? VM_WC : 0);
	/* fault-around, as Linux maps the cached pages near a fault: the empty
	 * pages of the aligned window around this one, inside the VMA and the
	 * file. Only where they cost nothing more than the cache's page (no own
	 * copy, no block allocated for a shared write), and not around a write: what
	 * is next to it is likely to be written too. A library's text then
	 * comes in a window at a time, not a fault a page: an import-heavy CPython
	 * start was 3% slower than mapping it all at mmap time without it. */
	uint64_t near[FAULT_AROUND], nphys[FAULT_AROUND];
	int nn = 0;
	if (!own && !swrite && !copy && !dev) {
		uint64_t lo = page & ~(uint64_t)(FAULT_AROUND * PAGE_SIZE - 1), hi = lo + FAULT_AROUND * PAGE_SIZE;
		if (lo < v->vaddr) lo = v->vaddr;
		if (hi > v->vaddr + v->size) hi = v->vaddr + v->size;
		for (uint64_t a = lo; a < hi && nn < FAULT_AROUND; a += PAGE_SIZE) {
			if (a == page) continue;
			if (v->pgoff + (a - v->vaddr) >= f->inode->size) break;   /* past the file's end */
			if (!arch_vm_get_paddr(vs->root, a)) near[nn++] = a;
		}
	}
	atomic_fetch_add32((volatile uint32_t *)&f->refcount, 1);
	uint32_t gen = __atomic_load_n(&f->inode->map_gen, __ATOMIC_SEQ_CST);
	spin_unlock_irq(&vs->fault_lock, lf);

	int ret = -1;
	uint64_t phys = 0;
	if (own) {
		if (v->flags & VMA_WRITE) mf |= VM_WRITE;   /* the page is this mapping's alone */
		if (cgroup_charge_mem(vs, NULL, PAGE_SIZE) == 0) {   /* over memory.max: none */
			int ioerr = 0;
			phys = file_read_page(f, off, page, &ioerr);
			if (!phys) cgroup_uncharge_mem(vs, PAGE_SIZE);
			if (ioerr) ret = VM_FAULT_SIGBUS;
		}
	} else {
		/* a read-only window takes what is cached in one call; the rest, and
		 * whatever the file cannot give that way, page by page */
		int batch = !swrite && f->inode->fops->mmap_pages;
		if (batch) {
			off_t offs[FAULT_AROUND];
			uint64_t got[FAULT_AROUND];
			offs[0] = (off_t)off;
			for (int i = 0; i < nn && i + 1 < FAULT_AROUND; i++) offs[i + 1] = (off_t)(off + (near[i] - page));
			if (nn + 1 > FAULT_AROUND) nn = FAULT_AROUND - 1;
			f->inode->fops->mmap_pages(f, offs, nn + 1, got);
			phys = got[0];
			for (int i = 0; i < nn; i++) nphys[i] = got[i + 1];
		}
		if (!phys) phys = f->inode->fops->mmap_page(f, (off_t)off, swrite);
		if (!phys && may_sleep) phys = fault_file_retry(f, off, swrite);
		if (!phys) ret = VM_FAULT_SIGBUS;   /* no page for the file: SIGBUS as Linux's shmem, not SIGSEGV */
		uint64_t mine = phys && copy ? private_copy(vs, page, phys) : 0;
		if (mine) {
			anon_page_put(phys);
			phys = mine;
			own = 1;
			mf |= VM_WRITE;
		}
		for (int i = 0; i < nn; i++)
			if (!batch || !nphys[i])
				nphys[i] = phys ? f->inode->fops->mmap_page(f, (off_t)(off + (near[i] - page)), 0) : 0;
	}
	for (int i = 0; i < nn; i++)
		if (nphys[i] && (mf & VM_EXEC)) arch_sync_icache_page(nphys[i], near[i]);
	if (phys) {
		if (mf & VM_EXEC) arch_sync_icache_page(phys, page);
		lf = spin_lock_irq(&vs->fault_lock);
		vma_t *now = file_vma_at(vs, page);
		int room = arch_pte_own(vs, page, NULL);
		if (room) {                          /* the table is shared since a fork, and there was no room for a copy */
			now = NULL;
			ret = room == -ENOMEM ? FAULT_NOMEM : 0;
		}
		if (now && (now->flags & kind) != was) {
			now = NULL;                      /* a sibling's mprotect or mmap came between: the access runs again */
			ret = 0;
		}
		if (__atomic_load_n(&f->inode->map_gen, __ATOMIC_SEQ_CST) != gen) {
			now = NULL;                      /* these may not be the file's pages any more: again too */
			ret = 0;
		}
		if (arch_vm_get_paddr(vs->root, page)) {
			ret = 0;                         /* a sibling's fault put it in first */
		} else if (now && now->file == f && now->pgoff + (page - now->vaddr) == off &&
		           vm_map(vs, page, phys, mf) == 0) {
			ret = 0;
			phys = 0;                        /* the mapping's now */
		}
		if (now && now->file == f) map_near(vs, now, off - page, near, nphys, nn, mf);
		spin_unlock_irq(&vs->fault_lock, lf);
		vm_tables_settle(vs);
		if (phys && !dev && anon_page_put(phys) && own) cgroup_uncharge_mem(vs, PAGE_SIZE);
	}
	for (int i = 0; i < nn; i++)
		if (nphys[i]) anon_page_put(nphys[i]);
	fput(f);
	return ret;
}

/* A remote access (ptrace, /proc/<pid>/mem) to a file page not touched yet:
 * bring it in. 1: it is in now. */
static int file_fault_at(vm_space_t *vs, uint64_t va)
{
	uint64_t lf = spin_lock_irq(&vs->fault_lock);
	vma_t *v = file_vma_at(vs, va);
	if (!v || arch_vm_get_paddr(vs->root, va)) { spin_unlock_irq(&vs->fault_lock, lf); return 0; }
	return fault_file(vs, v, va, 0, lf, 1) == 0;
}

/* A read of the closed page at vaddr: its region may allow it by now. fault_lock held. */
static int fault_closed(vm_space_t *vs, uint64_t vaddr)
{
	vma_t *v = vma_find_locked(vs, vaddr);
	if (!v || !vma_mappable(v)) return -1;
	vm_protect_page(vs, (v->flags & VMA_HUGE_1G) ? vaddr & HUGE_1G_MASK : vaddr);
	return 0;
}

/* One try at the fault under the space's fault_lock. may_kill: an allocation
 * that fails runs the OOM killer; else it returns FAULT_NOMEM. may_sleep: no
 * spinlock was held at the fault, so a page may be read in from swap. ready:
 * region_first_page. */
static int fault_try(process_t *p, uint64_t vaddr, int is_write, int may_kill, int may_sleep, struct fresh *ready)
{
	/* Threads share one address space, so two CPUs can fault the same PTE
	 * at once. Without serialization both would run the COW copy-and-free
	 * and drop the shared page's refcount twice for one logical reference,
	 * freeing it while a forked sibling still maps it. Resolve under the
	 * per-space lock and re-read the PTE so a second arrival sees the
	 * already-private page and only re-maps it. */
	uint64_t lf = spin_lock_irq(&p->vm->fault_lock);
	while (is_write && p->vm->ro_made != p->vm->ro_known) {
		spin_unlock_irq(&p->vm->fault_lock, lf);
		cow_settle(p->vm);
		lf = spin_lock_irq(&p->vm->fault_lock);
	}
	uint64_t paddr = arch_vm_get_paddr(p->vm->root, vaddr);
	int ret = -1, again;
	cow_t cow = { 0 };      /* an old page to free and shoot down after fault_lock */

	if (!paddr) {
		const uint64_t *pte = arch_pte_find(p->vm, vaddr);
		if (pte && swp_pte_is(*pte)) return fault_swapped(p, vaddr, *pte, lf, may_sleep);
		vma_t *fv = file_vma_at(p->vm, vaddr);
		if (fv) return fault_file(p->vm, fv, vaddr, is_write == 1, lf, may_sleep);
		ret = fault_own_table(p->vm, vaddr, may_kill, &again);
		if (!ret && !again) ret = fault_not_present(p, vaddr, may_kill, ready);
		goto out;
	}
	/* What comes now changes the entry, and for a write asks who else has the page:
	 * in this space's own table only. */
	if (is_write || arch_vm_closed(p->vm, vaddr)) {
		ret = fault_own_table(p->vm, vaddr, may_kill, &again);
		if (ret || again) goto out;
		ret = -1;
	}

	/* A read that found the page there lost the race to a sibling's fault on
	 * the same page: the handlers only come here for a not-present read. Or the
	 * page is closed (PROT_NONE): refused, unless its region allows access by
	 * now, a sibling's mprotect not having come to this page yet. A write needs
	 * no such look: its region's rights decide below, open or closed. */
	if (!is_write) {
		ret = arch_vm_closed(p->vm, vaddr) ? fault_closed(p->vm, vaddr) : 0;
		goto out;
	}

	/* Find the VMA covering this page. VMA_SHARED is mapped writable directly
	 * (not COW'd). A write to a page whose VMA lacks VMA_WRITE is a real
	 * protection violation — e.g. an mprotect'd read-only region — so leave
	 * ret = -1 and let the caller raise SIGSEGV. Pages with no VMA (heap/brk)
	 * fall through to the COW path below. */
	int in_vma = 0;
	vma_t *v = vma_find_locked(p->vm, vaddr);
	if (is_write == FAULT_OWN) {
		int own = v && vma_mappable(v) && !(v->flags & (VMA_SHARED | VMA_HUGE | VMA_HUGE_1G)) &&
		          paddr_to_page(paddr) && !vm_leaf_kernel_shared(p->vm, vaddr);
		ret = own ? fault_own(p, v, vaddr, paddr, &cow, may_kill) : 0;
		goto out;
	}
	if (v) {
		if (v->flags & VMA_EXEC) cow.exec = VM_EXEC;   /* preserve executability across the COW remap */
		if (v->flags & VMA_HUGE_1G) {
			ret = fault_huge_1g(p, v, vaddr, paddr);
			goto out;
		}
		if (v->flags & VMA_SHARED) {
			if (!(v->flags & VMA_WRITE)) goto out;   /* read-only shared: real protection fault */
			if (v->file && v->file->inode->swapfile) { ret = VM_FAULT_SIGBUS; goto out; }   /* swap's blocks (fault_file) */
			if (store_asks(v)) {      /* its page for reading goes, and the store faults in one for writing */
				if (!may_sleep) goto out;
				spin_unlock_irq(&p->vm->fault_lock, lf);
				uint64_t at = vaddr & ~(uint64_t)(PAGE_SIZE - 1);
				unmap_range(p->vm, at, at + PAGE_SIZE, 1);   /* a private page a sibling mapped there since stays */
				return 0;
			}
			if (v->flags & VMA_MKWRITE) {
				/* a shared copy of a file: its blocks first (they may need the
				 * disk, so not under fault_lock); none left is SIGBUS, as Linux */
				if (!may_sleep) goto out;
				spin_unlock_irq(&p->vm->fault_lock, lf);
				if (filecopy_mkwrite(p->vm, vaddr, paddr)) return VM_FAULT_SIGBUS;
				lf = spin_lock_irq(&p->vm->fault_lock);
				paddr = arch_vm_get_paddr(p->vm->root, vaddr);
				v = vma_find_locked(p->vm, vaddr);
				/* gone or changed meanwhile: the access runs again and faults anew */
				if (!paddr || !v || !(v->flags & VMA_SHARED) || !(v->flags & VMA_WRITE)) { ret = 0; goto out; }
				ret = fault_own_table(p->vm, vaddr, may_kill, &again);   /* a fork meanwhile */
				if (ret || again) goto out;
			}
			ret = vm_map(p->vm, vaddr, paddr, VM_USER | VM_READ | VM_WRITE | cow.exec);
			goto out;
		}
		if (!(v->flags & VMA_WRITE)) goto out;
		in_vma = 1;
	}

	/* Permission fault on a mapped page — COW */
	page_t *pg = paddr_to_page(paddr);
	if (!pg) {
		/* No page behind it: device memory has nothing to copy, so a writable
		 * mapping of it just goes writable. vm_map keeps its cache type. */
		if (in_vma) ret = vm_map(p->vm, vaddr, paddr, VM_USER | VM_READ | VM_WRITE | cow.exec);
		goto out;
	}

	/* The kernel's own page (vDSO, vvar) never goes writable in place: a
	 * writable private mapping gets its own copy and the page stays where it
	 * is; with no mapping that allows the write, it is SIGSEGV, as Linux. */
	if (vm_leaf_kernel_shared(p->vm, vaddr)) {
		if (in_vma) ret = fault_cow_copy(p, vaddr, paddr, &cow, may_kill);
		cow.old = 0;
		goto out;
	}
	ret = fault_cow(p, v, vaddr, paddr, &cow, may_kill);

out:
	spin_unlock_irq(&p->vm->fault_lock, lf);
	vm_tables_settle(p->vm);
	cow_end(p->vm, vaddr, &cow);
	return ret;
}

/* n pages for a first touch at vaddr, cleared and charged; fewer when memory or the
 * cgroup has no room for all. No lock held. */
static void fresh_make(process_t *p, uint64_t vaddr, int n, struct fresh *fr)
{
	fr->n = 0; fr->pg[0] = NULL;
	if (n > 1 && buddy_free_pages() < 2 * vm_wmark_low()) n = 1;
	if (cgroup_charge_mem(p->vm, p->cgroup, (long)n * PAGE_SIZE) != 0) {
		if (n == 1 || cgroup_charge_mem(p->vm, p->cgroup, PAGE_SIZE) != 0) return;
		n = 1;
	}
	for (; fr->n < n; fr->n++) {
		void *page = pmm_alloc_colour(PMM_KEY_VA(vaddr + (uint64_t)fr->n * PAGE_SIZE));
		if (!page) break;
		memset((void *)PHYS_TO_VIRT(page), 0, PAGE_SIZE);
		fr->pg[fr->n] = page;
	}
	if (fr->n < n) cgroup_uncharge_mem(p->vm, (long)(n - fr->n) * PAGE_SIZE);
}

/* The pages there was no use for go back */
static void fresh_drop(process_t *p, struct fresh *fr)
{
	long left = 0;
	for (int i = 0; i < fr->n; i++)
		if (fr->pg[i]) { buddy_free((uint64_t)fr->pg[i], 0); left++; }
	if (left) cgroup_uncharge_mem(p->vm, left * PAGE_SIZE);
	fr->n = 0;
}

/* How many pages a first touch at vaddr should bring, 0: just its own. One that goes on
 * where the last ended brings an eighth of what the run has so far, up to TOUCH_MAX and the
 * end of the region: a program that fills memory in order enters the kernel once for 16
 * pages, and at no time has it more than an eighth above what it touched. One that jumps
 * about, or touches fewer than 16 pages in order, gets those pages and no more. */
static int touch_window(process_t *p, uint64_t vaddr)
{
	if (vaddr != p->touch_next || vaddr >= p->touch_end) { p->touch_run = 0; return 0; }
	uint64_t n = (uint64_t)p->touch_run / TOUCH_SHARE, room = (p->touch_end - vaddr) / PAGE_SIZE;
	if (n < 2) return 0;
	return (int)(n < room ? n : room);
}

/* The same. Where other threads may want fault_lock, a first page is taken,
 * charged and cleared outside it: that is most of such a fault's time, and under
 * the lock the threads of a program touched new memory one at a time. A thread
 * that touched a new page near here just before brings one along, and one that goes
 * through memory in order several (touch_window); else the first try says whether
 * one is wanted, and the second starts from the top, for all may have changed. With
 * none to be had the fault goes the way that can make room. */
#define FRESH_NEAR (2UL << 20)
static int fault_resolve(process_t *p, uint64_t vaddr, int is_write, int may_kill, int may_sleep)
{
	struct fresh fr = { .n = 0 };
	int alone = p->vm->refcount <= 1, n = touch_window(p, vaddr);
	if (!n && !alone && vaddr - p->fresh_va + FRESH_NEAR < 2 * FRESH_NEAR) n = 1;
	if (n) fresh_make(p, vaddr, n, &fr);
	p->touch_next = 0;   /* 0: nothing is mapped so low; fault_not_present says where a run goes on */
	int ret = fault_try(p, vaddr, is_write, may_kill, may_sleep, alone && !fr.n ? NULL : &fr);
	if (ret == FAULT_FRESH) {
		fresh_make(p, vaddr, 1, &fr);
		ret = fault_try(p, vaddr, is_write, may_kill, may_sleep, fr.n ? &fr : NULL);
	}
	p->fresh_va = fr.n && !fr.pg[0] ? vaddr : 0;
	fresh_drop(p, &fr);
	return ret;
}

/* May another CPU translate through vs now? Not when its only thread is the
 * caller: a CPU that thread ran on before has switched to another space, or to
 * the kernel's when it went idle (vm_activate), and drops the entries when it
 * comes back. A space that is not the caller's may be running anywhere, one
 * thread or not; but one that has run nowhere yet, a new child's, is in no TLB:
 * a CPU that takes it up from now on (vm_space_load) sees the entries as they are,
 * for either it sees them or we see ran. */
int vm_tlb_elsewhere(vm_space_t *vs)
{
	process_t *p = task_current();
	if (p && p->vm == vs) return vs->refcount > 1;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	return __atomic_load_n(&vs->ran, __ATOMIC_RELAXED);
}

/* All of vs's translations go, on this CPU too when it runs vs: a sibling thread
 * may have left some here before the caller came to this CPU. (Both halves are on
 * one CPU: the kernel is not preemptible.) */
void vm_tlb_drop(vm_space_t *vs)
{
	process_t *p = task_current();
	if (p && p->vm == vs) arch_tlb_flush_local(vs, 0, ARCH_USER_VA_END);
	arch_tlb_flush_range(vs, 0, 0);
}

/* What an architecture may do better. The local flush comes under the same
 * fault_lock as the clearing: a task that moved to another CPU in between would
 * leave the stale translations behind. */
__attribute__((weak)) void arch_pte_drop(vm_space_t *vs, uint64_t va, uint64_t *pte) { arch_pte_set(vs, va, pte, 0); }
__attribute__((weak)) void arch_tlb_flush_local(vm_space_t *vs, uint64_t lo, uint64_t hi) { (void)vs; (void)lo; (void)hi; }
__attribute__((weak)) uint64_t vm_next_huge(vm_space_t *vs, uint64_t va, uint64_t end) { (void)vs; (void)va; return end; }

/* Unmap [lo, hi) a batch at a time: one flush here, one shootdown and one visit
 * to the cgroup's counters for up to VM_UNMAP_BATCH pages instead of one per
 * page. A threaded process giving back a 2 GB heap paid half a million IPI round
 * trips that way, 15 s in the kernel without a yield (found by test_fuzz).
 * arch_pte_next shows only 4 KB entries; the huge mappings go after them. */
#define VM_UNMAP_BATCH 128
/* An entry whose page the mapping has for itself: a private copy, in memory or out on swap. */
static int pte_own(uint64_t e)
{
	uint64_t pa = arch_pte_page(e);
	page_t *pg = pa ? paddr_to_page(pa) : NULL;
	return pg ? pg->flags & PG_ANON : swp_pte_is(e);
}

/* What unmap_range leaves: nothing, a private mapping's own copies, or every page
 * that the mapping holds, so that only device memory goes. */
enum { KEEP_NONE, KEEP_OWN, KEEP_HELD };
static int pte_kept(uint64_t e, int keep)
{
	/* a page that is not held is mapped VM_NOFREE, and arch_pte_page has 0 for it */
	if (keep == KEEP_HELD) return arch_pte_page(e) || swp_pte_is(e);
	return keep && pte_own(e);
}
#define TABLE_SPAN  HUGE_PAGE_SIZE   /* what a leaf table covers, on every arch */
static void unmap_range(vm_space_t *vs, uint64_t lo, uint64_t hi, int keep)
{
	lo &= PAGE_MASK;
	for (uint64_t va = lo; va < hi; ) {
		uint64_t old[VM_UNMAP_BATCH];
		int n = 0, r = 0;
		long left = 0;   /* pages in tables that others keep */
		const uint64_t *pte = NULL;
		uint64_t *w, first = 0, past = 0;
		uint64_t lf = spin_lock_irq(&vs->fault_lock);
		for (int look = 0; n < VM_UNMAP_BATCH && look < 4096 && (pte = arch_pte_next(vs, &va, hi)); look++) {
			long all = keep || (va & (TABLE_SPAN - 1)) ? -1 : arch_table_leave(vs, va, hi);
			if (all >= 0) {
				if (!past) first = va;
				left += all;
				past = va += TABLE_SPAN;
				look += 63;
				continue;
			}
			if (*pte && !pte_kept(*pte, keep)) {
				if ((r = own_or_room(vs, va, &w))) break;
				if (!past) first = va;
				old[n++] = *w;
				arch_pte_drop(vs, va, w);
				past = va + PAGE_SIZE;
			}
			va += PAGE_SIZE;
		}
		if (past) arch_tlb_flush_local(vs, first, past);
		spin_unlock_irq(&vs->fault_lock, lf);
		if (past && vm_tlb_elsewhere(vs)) arch_tlb_flush_range(vs, first, past);
		if (left) cgroup_unmap_mem(vs, left * PAGE_SIZE);
		vm_tables_settle(vs);
		int pages = 0;
		for (int i = 0; i < n; i++) {
			uint64_t pa = arch_pte_page(old[i]);
			if (pa) old[pages++] = pa;
			else if (swp_pte_is(old[i])) swap_entry_unmapped(vs, old[i]);
		}
		if (pages) user_pages_unmapped(vs, old, pages);
		if (r) vm_table_room(vs);
		cond_resched();
	}
	for (uint64_t v = lo; !keep; v += PAGE_SIZE) {
		uint64_t lf = spin_lock_irq(&vs->fault_lock);
		v = vm_next_huge(vs, v, hi);
		spin_unlock_irq(&vs->fault_lock, lf);
		if (v >= hi) break;
		vm_unmap(vs, v);
		cond_resched();
	}
}

void vm_unmap_range(vm_space_t *vs, uint64_t lo, uint64_t hi) { unmap_range(vs, lo, hi, 0); }

/* arches without it: tables stay until the space goes */
__attribute__((weak)) uint64_t vm_skip_empty(vm_space_t *vs, uint64_t vaddr) { (void)vs; return vaddr; }
__attribute__((weak)) void arch_vm_tables_flush(vm_space_t *vs) { arch_tlb_flush_range(vs, 0, 0); }
__attribute__((weak)) void arch_vm_trim_tables(vm_space_t *vs, uint64_t lo, uint64_t hi) { (void)vs; (void)lo; (void)hi; }

int vm_map_one(vm_space_t *vs, uint64_t va, uint64_t pa, uint32_t flags)
{
	uint64_t lf = spin_lock_irq(&vs->fault_lock);
	int r = vm_map(vs, va, pa, flags);
	spin_unlock_irq(&vs->fault_lock, lf);
	return r;
}

uint64_t vm_page_at(vm_space_t *vs, uint64_t va)
{
	uint64_t lf = spin_lock_irq(&vs->fault_lock);
	uint64_t pa = arch_vm_get_paddr(vs->root, va);
	spin_unlock_irq(&vs->fault_lock, lf);
	return pa;
}

int vm_map_block(vm_space_t *vs, uint64_t va, uint64_t pa, uint32_t flags, int huge1g)
{
	uint64_t lf = spin_lock_irq(&vs->fault_lock);
	int r = huge1g ? vm_map_huge_1g(vs, va, pa, flags) : vm_map_huge(vs, va, pa, flags);
	uint64_t t = vs->pt_unhooked;
	vs->pt_unhooked = 0;
	spin_unlock_irq(&vs->fault_lock, lf);
	if (t) vm_table_gone(vs, t);
	return r;
}

void vm_table_gone(vm_space_t *vs, uint64_t t)
{
	/* this CPU dropped what it knew when the entry was replaced (vm_map_huge) */
	arch_vm_tables_flush(vs);
	buddy_free(t, 0);
	pt_pages_add(vs, -1);
	cgroup_uncharge_tables(vs, 1);
}

/* A leaf table covers TABLE_SPAN. Every unmapped span may have left one empty; a
 * span that a region still reaches into has not (a small munmap in a large heap),
 * and costs nothing further. The look goes over all of the space's tables, so it
 * waits until the spans are half as many as the tables: a table is looked at
 * twice per unmapped span at most, one that is mapped again meanwhile is used
 * again, and what lies empty is bounded by what is in use. */
#define LOOSE_MIN   16
void vm_tables_loosened(vm_space_t *vs, uint64_t lo, uint64_t hi)
{
	uint64_t first = lo & ~(uint64_t)(TABLE_SPAN - 1), last = (hi - 1) & ~(uint64_t)(TABLE_SPAN - 1);
	uint64_t spans = (last - first) / TABLE_SPAN + 1;
	uint64_t lf = spin_lock_irq(&vs->fault_lock);
	vma_t *v = vma_first_after_locked(vs, first);
	int below = v && v->vaddr < lo;
	if (below) spans--;
	if (v && v->vaddr < hi) v = vma_first_after_locked(vs, hi);
	if (v && v->vaddr < last + TABLE_SPAN && !(below && first == last)) spans--;
	vs->pt_loose += spans;
	int look = spans && vs->pt_loose >= LOOSE_MIN + (uint64_t)vs->pt_charged / PAGE_SIZE / 2;
	if (look) vs->pt_loose = 0;
	spin_unlock_irq(&vs->fault_lock, lf);
	if (look) arch_vm_trim_tables(vs, 0, ARCH_USER_VA_END);
}

void pagefault_disable(void) { process_t *p = task_current(); if (p) p->pagefault_off++; }
void pagefault_enable(void)  { process_t *p = task_current(); if (p && p->pagefault_off) p->pagefault_off--; }
int  pagefault_disabled(void) { process_t *p = task_current(); return p && p->pagefault_off; }

/* Memory is out and a fault may sleep: as Linux's pagefault_out_of_memory, the
 * OOM killer runs with no lock held, where it can wait for the memory of a
 * victim already on its way out (a large one takes a while to give it back),
 * and the fault is tried again. Under fault_lock it could only spin a few ms
 * per try: a bystander's fault ran out of tries while the victim was still
 * freeing and the bystander died of SIGSEGV (the test suite's shell, 12-21).
 * Ends when the page comes, when this task is the one killed, or when there
 * is no victim left to take. */
static int fault_oom_retry(process_t *p, uint64_t vaddr, int is_write)
{
	int ret = FAULT_NOMEM;
	for (int i = 0; ret == FAULT_NOMEM && i < OOM_RETRIES; i++) {
		if (fatal_signal_pending(p) || oom_kill_alloc_ex(1) != OOM_KILLED_OTHER) break;
		ret = fault_resolve(p, vaddr, is_write, 0, 1);
	}
	return ret == FAULT_NOMEM ? -1 : ret;
}

/* A cgroup at memory.max that could not make room: Linux's memcg OOM. The
 * largest task in the cgroup whose limit refused goes (it was always this one,
 * and a small task's fault killed it next to a large sibling), and the fault is
 * tried again once that memory is back. With memory.oom.group set the whole
 * cgroup goes instead. No lock held. */
static int fault_memcg_oom(process_t *p, uint64_t vaddr, int is_write, void *over)
{
	if (cgroup_oom_group_kill(p->cgroup, over)) {
		cgroup_mem_event(p->cgroup, CG_MEV_OOM_KILL);
		return FAULT_MEMCG;
	}
	int ret = FAULT_MEMCG;
	for (int i = 0; ret == FAULT_MEMCG && i < OOM_RETRIES; i++) {
		if (fatal_signal_pending(p) || oom_kill_in(over, 1) != OOM_KILLED_OTHER) break;
		ret = fault_resolve(p, vaddr, is_write, 0, 1);
	}
	return ret == FAULT_NOMEM ? fault_oom_retry(p, vaddr, is_write) : ret;
}

int vm_handle_fault(uint64_t vaddr, int is_write)
{
	return vm_handle_fault_irq(vaddr, is_write, 0);
}

/* irqs_on: the faulting context had interrupts on (a user page, or a syscall
 * copying user memory). Only then may the fault sleep - reclaim, a swap read:
 * the exception came in with interrupts off, and a CPU that sleeps with them
 * off never wakes. They are turned back on for that work, as Linux does. */
int vm_handle_fault_irq(uint64_t vaddr, int is_write, int irqs_on)
{
	vaddr &= PAGE_MASK;
	/* Only user addresses are resolved here: nothing above user space is
	 * ever demand-mapped for a process, from either mode, and the page
	 * tables there are the kernel's, shared by every address space. */
	if (vaddr >= ARCH_USER_VA_END) return -1;
	process_t *p = task_current();
	if (!p || !p->vm) {
		if (!fault_quiet) kprintf(KERN_ERR "mm: fault with no vm pid=%d\n", p ? (int)p->pid : -1);
		return -1;
	}
	if (p->pagefault_off) return -1;   /* pagefault_disable: the copy's fixup answers EFAULT */
	if (task_in_domain(p)) return -1;  /* p->vm is not the address space it runs in; that one is mapped whole */

	/* Reclaim may sleep: not for a fault the kernel took under a spinlock. */
	int may_sleep = irqs_on && spin_held_count() == 0;
	uint64_t irqf = irq_save();
	if (may_sleep) { irq_enable(); swap_memory_check(); }
	int ret;
	uint64_t maj = p->maj_flt;   /* a swap read in fault_swapped counts major */
	for (int pass = 0; ; pass++) {
		int last = !may_sleep || !swap_active() || pass >= RECLAIM_PASSES;
		/* a fault that may sleep runs the OOM killer below, with the lock dropped */
		ret = fault_resolve(p, vaddr, is_write, last && !may_sleep, may_sleep);
		if (last || (ret != FAULT_NOMEM && ret != FAULT_MEMCG)) break;
		unsigned psi = psi_enter(PSI_MEM);   /* a fault that waits for reclaim */
		if (ret == FAULT_MEMCG) {
			long pages;   /* all it is over by: page tables, or a memory.max set lower, may have taken it far past */
			void *over = cgroup_mem_over(p->vm, p->cgroup, PAGE_SIZE, &pages);
			if (over) swap_reclaim_cg(over, pages + 63);   /* none: someone else's uncharge made room */
		} else {
			swap_reclaim(32, RECLAIM_ANON);
		}
		psi_leave(psi);
	}
	if (ret == FAULT_NOMEM) ret = fault_oom_retry(p, vaddr, is_write);
	/* without swap the cgroup's page cache is what can make room: its clean
	 * blocks, then its dirty ones once the flusher has written them */
	for (int pass = 0; ret == FAULT_MEMCG && may_sleep && !swap_active() && pass < CACHE_WAIT_PASSES; pass++) {
		void *over = cgroup_mem_over(p->vm, p->cgroup, PAGE_SIZE, NULL);
		if (over && !cgroup_cache_room(over)) break;
		ret = fault_resolve(p, vaddr, is_write, 1, may_sleep);
	}
	if (ret == FAULT_MEMCG) {
		/* the cgroup could not make room: an OOM in it, as Linux's memcg OOM.
		 * The group kill walks the task list: only with no lock held. */
		void *over = may_sleep ? cgroup_mem_over(p->vm, p->cgroup, PAGE_SIZE, NULL) : NULL;
		if (over) {
			cgroup_mem_event(over, CG_MEV_OOM);           /* memory.events */
			ret = fault_memcg_oom(p, vaddr, is_write, over);
		}
		if (ret == FAULT_MEMCG) ret = -1;
	}
	/* memory.high: a cgroup above it gives pages back, and the task waits,
	 * before it goes on, as Linux's mem_cgroup_handle_over_high */
	if (ret == 0 && may_sleep && p->mem_high_due) cgroup_handle_high();
	if (ret == 0 && p->maj_flt == maj) p->min_flt++;
	irq_restore(irqf);
	return ret;
}

/* A fault found no region at vaddr. Is there one now, with no change of the layout
 * under way? */
static int region_came(process_t *p, uint64_t vaddr)
{
	vm_space_t *vs = p->vm;
	uint64_t irqf = irq_save();
	irq_enable();
	int came = 0;
	if (mutex_lock_killable(&vs->map_lock) == 0) {
		uint64_t lf = spin_lock_irq(&vs->fault_lock);
		came = vma_find_locked(vs, vaddr) != NULL;
		spin_unlock_irq(&vs->fault_lock, lf);
		mutex_unlock(&vs->map_lock);
	}
	irq_restore(irqf);
	return came;
}

/* A fault from user mode. A thread that replaces a mapping (mmap MAP_FIXED, mremap
 * and shmat to a given address) takes the old one away before the new one is there;
 * for the program that is one step. So a fault that finds nothing waits until no
 * change is under way, and only if there is nothing then either is it refused. The
 * page is brought in with the lock given back: that may take long. Not for a fault of
 * the kernel's own, which may hold what the other thread waits for. */
int vm_user_fault(uint64_t vaddr, int is_write, int irqs_on)
{
	process_t *p = task_current();
	for (;;) {
		if (p) p->fault_nowhere = 0;
		int r = vm_handle_fault_irq(vaddr, is_write, irqs_on);
		if (r != -1 || !irqs_on || !p || !p->vm || !p->fault_nowhere || !region_came(p, vaddr & PAGE_MASK)) return r;
	}
}

/* Copy between kbuf and another address space, page by page through the direct
 * map under that space's fault_lock. Nothing is dereferenced by user address, so
 * an unmapped or read-only target page cannot fault the kernel, and a write
 * breaks COW in the target rather than reaching its fork relatives. Returns the
 * bytes copied. Device memory has no direct-map alias and stops the copy. A
 * PROT_NONE page reads and writes as any, and stays closed, unless the caller
 * asks for no more than the program itself may do (VM_REMOTE_PLAIN: Linux's
 * access without FOLL_FORCE). */
size_t vm_access_remote(vm_space_t *vs, uint64_t va, void *kbuf, size_t n, int how)
{
	int write = how & VM_REMOTE_WRITE;
	process_t *cur = task_current();
	size_t done = 0;
	uint64_t asked = 0;
	while (done < n) {
		uint64_t a = va + done, pgva = a & PAGE_MASK;
		size_t off = a - pgva, chunk = PAGE_SIZE - off;
		if (chunk > n - done) chunk = n - done;
		if (!access_ok((void *)a, chunk)) break;

		uint64_t cow_old = 0;
		int copied = 0;
		uint64_t lf = spin_lock_irq(&vs->fault_lock);
		uint64_t pa = arch_vm_get_paddr(vs->root, pgva);
		page_t *pg = pa ? paddr_to_page(pa) : NULL;
		vma_t *hv = vma_find_locked(vs, pgva);
		uint32_t vf = hv ? hv->flags : 0;
		/* memfd_secret's pages: only their own mappings reach them (Linux
		 * refuses get_user_pages on secretmem), so no ptrace, /proc/<pid>/mem
		 * or process_vm_readv, not even of oneself */
		/* nor the vvar page, which is the kernel's own (Linux: VM_PFNMAP) */
		if ((vf & VMA_SECRET) || (vf & (VMA_VDSO | VMA_NOWRITE)) == (VMA_VDSO | VMA_NOWRITE) ||
		    ((how & VM_REMOTE_PLAIN) && !(vf & (write ? VMA_WRITE : VMA_READ)))) {
			spin_unlock_irq(&vs->fault_lock, lf);
			break;
		}
		if (!pg) {
			/* memory its owner has not touched yet: zeros to read, which need no
			 * page (a core dump reads all of it), and a page to write to */
			const uint64_t *pte = arch_pte_find(vs, pgva);
			int fresh = !pa && hv && vma_mappable(hv) && !(pte && swp_pte_is(*pte));
			int zeros = fresh && !write && (vf & VMA_ANON);
			int in = fresh && !zeros && region_first_page(vs, cur->cgroup, hv, pgva, 1, NULL) == 0;
			spin_unlock_irq(&vs->fault_lock, lf);
			if (zeros) { memset((uint8_t *)kbuf + done, 0, chunk); done += chunk; continue; }
			if (in) continue;
			if (!pa && swap_fault_at(vs, pgva, 1) == 1) continue;   /* was out on swap: read in, again */
			if (!pa && file_fault_at(vs, pgva)) continue;          /* a file page not touched yet */
			break;
		}
		if (write) {
			/* A forced write (ptrace, /proc/<pid>/mem) to a mapping without
			 * write permission must copy the page, which only a private
			 * mapping may do: a shared one would reach the file (or the
			 * shared memory) itself, so it is refused, as Linux's
			 * check_vma_flags refuses FOLL_FORCE on a non-COW mapping. */
			if ((vf & VMA_HUGE_1G) || ((vf & VMA_SHARED) && !(vf & VMA_WRITE))) {
				spin_unlock_irq(&vs->fault_lock, lf);
				break;
			}
			/* a file to be asked before a store: what is mapped may be its page for
			 * reading. It goes, and file_fault_at brings the one for writing. */
			if (hv && store_asks(hv) && asked != pgva + 1) {
				asked = pgva + 1;
				spin_unlock_irq(&vs->fault_lock, lf);
				unmap_range(vs, pgva, pgva + PAGE_SIZE, 1);   /* a private copy a sibling put there stays */
				continue;
			}
			/* the kernel's own page, the vDSO's: copied for this space alone (a
			 * debugger's breakpoint) */
			int kpage = !(vf & VMA_SHARED) && vm_leaf_kernel_shared(vs, pgva);
			if (!(vf & VMA_SHARED) && vs->ro_made != vs->ro_known) {
				spin_unlock_irq(&vs->fault_lock, lf);
				cow_settle(vs);
				continue;
			}
			int own = (vf & VMA_SHARED) ? 0 : arch_pte_own(vs, pgva, NULL);   /* page_others asks who has the page */
			if (own) {
				spin_unlock_irq(&vs->fault_lock, lf);
				vm_table_room(vs);
				continue;
			}
			if (!(vf & VMA_SHARED) && (page_others(hv, pg) || kpage)) {
				void *np = NULL;
				if (cgroup_charge_mem(vs, cur->cgroup, PAGE_SIZE) == 0) {
					np = vm_alloc_page_oom(pgva, 1);
					if (!np) cgroup_uncharge_mem(vs, PAGE_SIZE);
				}
				if (!np) { spin_unlock_irq(&vs->fault_lock, lf); break; }
				memcpy((void *)PHYS_TO_VIRT(np), (void *)PHYS_TO_VIRT(pa), PAGE_SIZE);
				anon_page_mark((uint64_t)np);
				/* stays read-only: the target's own next write takes the normal path */
				uint32_t mf = VM_USER | (arch_vm_closed(vs, pgva) ? 0 : VM_READ | ((vf & VMA_EXEC) ? VM_EXEC : 0));
				if (vm_map(vs, pgva, (uint64_t)np, mf) != 0) {
					pmm_free(np);
					cgroup_uncharge_mem(vs, PAGE_SIZE);
					spin_unlock_irq(&vs->fault_lock, lf);
					break;
				}
				vs->cow_flushing++;
				copied = 1;
				cow_old = kpage ? 0 : pa;   /* the kernel's page stays its own */
				pa = (uint64_t)np;
			}
			memcpy((uint8_t *)PHYS_TO_VIRT(pa) + off, (uint8_t *)kbuf + done, chunk);
			/* a mapped page written through the kernel's view: to memory, for a
			 * D-cache that can hold the two views apart (MIPS) */
			arch_clean_dcache((uintptr_t)PHYS_TO_VIRT(pa) + off, chunk);
			arch_sync_icache((uintptr_t)PHYS_TO_VIRT(pa) + off, chunk);   /* a debugger's breakpoint */
		} else {
			memcpy((uint8_t *)kbuf + done, (uint8_t *)PHYS_TO_VIRT(pa) + off, chunk);
		}
		spin_unlock_irq(&vs->fault_lock, lf);
		if (copied) {
			arch_tlb_flush_range(vs, pgva, pgva + PAGE_SIZE);
			lf = spin_lock_irq(&vs->fault_lock);
			vs->cow_flushing--;
			spin_unlock_irq(&vs->fault_lock, lf);
			if (cow_old) user_page_unmapped(vs, cow_old);
		}
		done += chunk;
	}
	vm_tables_settle(vs);
	return done;
}

/* Hold the page at va as it stands under fault_lock: 1 with its address in *pa, 0
 * when the fault path has to go first (faulted: it has been), -1 when the page may
 * not be held. Private memory is made this space's own in the same lock section,
 * for a device that only reads and in memory that is read-only now too: from here on
 * what the program writes and what the device sees is one page (PG_SOLE). */
static int pin_page_locked(process_t *p, uint64_t va, int write, int faulted, uint64_t *pa, cow_t *c)
{
	vm_space_t *vs = p->vm;
	vma_t *v = vma_find_locked(vs, va);
	if (!v) return faulted ? -1 : 0;               /* a stack may grow to it */
	if (!vma_mappable(v) || (write && !(v->flags & VMA_WRITE)) ||
	    (v->flags & (VMA_HUGE | VMA_HUGE_1G))) return -1;
	int own = !(v->flags & VMA_SHARED);
	if (!own && write && !faulted) return 0;       /* a file is asked first: it may refuse */
	*pa = arch_vm_get_paddr(vs->root, va);
	if (!*pa) return 0;
	page_t *pg = paddr_to_page(*pa);
	if (!pg || !(pg->flags & PG_MANAGED)) return -1;
	if (own && vm_leaf_kernel_shared(vs, va)) {    /* the vDSO: the fault path copies it for a write */
		if (write) return 0;
		own = 0;
	}
	if (own) {
		if (vs->ro_made != vs->ro_known) return 0;     /* the fault path waits for fork's flush */
		if (arch_pte_own(vs, va, NULL)) return 0;      /* no room for a table of its own: as below */
		if (fault_own(p, v, va, *pa, c, 0)) return 0;  /* no memory: the fault path makes room */
		*pa = arch_vm_get_paddr(vs->root, va);
		atomic_or32(&paddr_to_page(*pa)->flags, PG_ANON | PG_SOLE);
	}
	vs->has_pinned = 1;
	pmm_pin((void *)*pa);
	return 1;
}

/* The caller's page at va, brought in through the normal fault path and held with
 * one extra reference. A device that reaches the page by its physical address (a
 * KVM guest's memory through EPT) cannot take a page fault, so the page must stay
 * where it is: fork copies it for the child, and swap and the 2 MB collapse leave
 * it alone. Hugepage regions are refused: their 4 KB parts are not separate pages
 * to hold. Returns the physical address, 0 on failure. It goes on for as long as
 * the page comes in and is gone again before it is held, or until a fatal signal. */
uint64_t vm_pin_user_page(uint64_t va, int write)
{
	process_t *p = task_current();
	if (!p || !p->vm || !access_ok((void *)va, PAGE_SIZE)) return 0;
	va &= PAGE_MASK;
	for (int faulted = 0; ; faulted = 1) {
		uint64_t pa = 0;
		cow_t cow = { 0 };
		uint64_t lf = spin_lock_irq(&p->vm->fault_lock);
		int r = pin_page_locked(p, va, write, faulted, &pa, &cow);
		spin_unlock_irq(&p->vm->fault_lock, lf);
		vm_tables_settle(p->vm);
		cow_end(p->vm, va, &cow);
		if (r) return r > 0 ? pa : 0;
		if (kloop_should_stop() || vm_handle_fault_irq(va, write ? 1 : FAULT_OWN, 1) != 0) return 0;
	}
}
EXPORT(vm_pin_user_page);

int vm_fork_any(vm_space_t *vs)
{
	for (vma_t *v = vs->vmas; v; v = v->next)
		if (v->flags & (VMA_DONTFORK | VMA_WIPEONFORK)) return 1;
	return 0;
}

int vm_fork_policy(vm_space_t *vs, uint64_t va, fork_cache_t *c)
{
	if (va >= c->start && va < c->end) return c->pol;
	for (vma_t *v = vs->vmas; v; v = v->next) {
		if (va < v->vaddr || va >= v->vaddr + v->size) continue;
		c->start = v->vaddr;
		c->end = v->vaddr + v->size;
		c->pol = (v->flags & VMA_DONTFORK) ? FORK_SKIP : (v->flags & VMA_WIPEONFORK) ? FORK_WIPE : FORK_SHARE;
		return c->pol;
	}
	c->start = va & PAGE_MASK;   /* outside every VMA: a share, as before */
	c->end = c->start + PAGE_SIZE;
	c->pol = FORK_SHARE;
	return FORK_SHARE;
}

/* Only a task's own page can part from its device by a write after the fork; a
 * file's or a shared one stays the page both have (Linux copy_present_pte asks
 * PageAnon first), and only a space that pinned a page can have one (Linux
 * MMF_HAS_PINNED). */
int vm_fork_must_copy(const vm_space_t *vs, uint64_t pa)
{
	return vs->has_pinned && pmm_must_stay(pa);
}

uint64_t vm_fork_copy_page(uint64_t pa)
{
	void *n = pmm_alloc_colour(pa >> PAGE_SHIFT);   /* the child maps it where the parent has it */
	if (!n) return 0;
	memcpy((void *)PHYS_TO_VIRT((uint64_t)n), (const void *)PHYS_TO_VIRT(pa), PAGE_SIZE);
	anon_page_mark((uint64_t)n);
	return (uint64_t)n;
}

/* Drop a vm_pin_user_page hold. vs is the space it was taken in: when this was
 * the last reference (the owner unmapped the page meanwhile), the memory charge
 * the owner's unmap left in place goes with it. */
void vm_unpin_user_page(vm_space_t *vs, uint64_t pa)
{
	page_t *pg = paddr_to_page(pa);
	int anon = pg && (pg->flags & PG_ANON);
	pmm_unpin((void *)pa);
	if (anon_page_put(pa) && anon && vs) cgroup_uncharge_unmapped(vs, PAGE_SIZE);   /* its unmap took it off the resident size */
}
EXPORT(vm_unpin_user_page);

void vm_space_load(vm_space_t *vs)
{
	if (!__atomic_load_n(&vs->ran, __ATOMIC_RELAXED)) __atomic_exchange_n(&vs->ran, 1, __ATOMIC_SEQ_CST);   /* vm_tlb_elsewhere */
	arch_vm_switch((uint64_t)vs->root, vs->asid);
}

void vm_activate(void)
{
	task_t *t = task_current();
	if ((uint64_t)t < ARCH_KERNEL_VA_MIN) {
		kprintf(KERN_ERR "mm: vm_activate bad current=%p\n", t);
		kpanic("vm_activate: invalid cpu->current");
	}
	vm_space_t *vs = domain_space(t);
	if (vs) {
		arch_set_user_kstack(domain_trap_stack(t, (uint64_t)(uintptr_t)kstack_top(t)));
		vm_space_load(vs);
	} else if (kernel_pt_phys) {
		arch_vm_switch(kernel_pt_phys, 0);
	}
}

/* Walks of unmap_file begun and ended. A fork copies the pages before its child is on
 * the list of spaces: a walk under way in that time may not have seen the child. None
 * was if as many had begun after it as had ended before. */
static uint32_t file_walks, file_walks_done;
uint32_t vm_file_walks(void) { return __atomic_load_n(&file_walks, __ATOMIC_SEQ_CST); }
uint32_t vm_file_walks_done(void) { return __atomic_load_n(&file_walks_done, __ATOMIC_SEQ_CST); }

/* Can the pages of what v maps be taken away by a walk? */
static int walk_takes(const vma_t *v)
{
	const vfs_inode_t *in = v->file ? v->file->inode : NULL;
	return in && in->fops->mmap_page && (S_ISREG(in->mode) || in->fops->mmap_keep_pages);
}

/* Every page of a file leaves vs, but not its own copies: they fault in again. */
void vm_file_pages_forget(vm_space_t *vs)
{
	uint64_t at = 0, lo = 0, hi = 0;
	do {
		hi = 0;
		uint64_t lf = spin_lock_irq(&vs->fault_lock);
		for (vma_t *v = vs->vmas; v && !hi; v = v->next)
			if (v->vaddr >= at && walk_takes(v)) {
				lo = v->vaddr;
				hi = v->vaddr + v->size;
			}
		spin_unlock_irq(&vs->fault_lock, lf);
		if (hi) unmap_range(vs, lo, hi, 1);
		at = hi;
	} while (hi);
}

/* Does i stand for the same file as in? */
static int same_file(const vfs_inode_t *i, const vfs_inode_t *in)
{
	return i == in || (in->fops && in->fops->maps_changed && i->fops == in->fops && i->priv == in->priv);
}

/* The pages of in's bytes [from, to) leave vs's mappings. */
static void space_unmap_file(vm_space_t *vs, const vfs_inode_t *in, uint64_t from, uint64_t to, int keep_own)
{
	uint64_t lo[8], hi[8], at = 0;
	uint64_t going_lo, going_hi;
	int k, found = 0;
	uint64_t lf = spin_lock_irq(&vs->fault_lock);
	vs->walkers++;
	spin_unlock_irq(&vs->fault_lock, lf);
	do {   /* eight mappings at a time, as many times as it takes */
		k = 0;
		lf = spin_lock_irq(&vs->fault_lock);
		for (vma_t *v = vs->vmas; v && k < 8; v = v->next) {
			if (v->vaddr < at || !v->file || v->pgoff + v->size <= from || v->pgoff >= to) continue;
			if (!same_file(v->file->inode, in)) continue;
			lo[k] = v->vaddr + (from > v->pgoff ? from - v->pgoff : 0);
			hi[k++] = v->vaddr + (to - v->pgoff < v->size ? to - v->pgoff : v->size);
		}
		going_lo = vs->going_lo;
		going_hi = vs->going_hi;
		spin_unlock_irq(&vs->fault_lock, lf);
		for (int j = 0; j < k; j++) unmap_range(vs, lo[j], hi[j], keep_own);
		if (k) at = hi[k - 1];
		found |= k;
	} while (k == 8);
	lf = spin_lock_irq(&vs->fault_lock);
	vs->walkers--;
	spin_unlock_irq(&vs->fault_lock, lf);
	/* Memory of a device is not held by its mappings and may be another's at once. So
	 * here it is not left to a munmap or madvise that is still at it, nor to a flush
	 * of theirs that is still on its way. */
	if (!in->fops || !in->fops->mmap_keep_pages) return;
	if (going_lo < going_hi) unmap_range(vs, going_lo, going_hi, KEEP_HELD);
	if ((found || going_lo < going_hi) && vm_tlb_elsewhere(vs)) arch_tlb_flush_range(vs, 0, 0);
}

/* The pages of in's bytes [from, to) leave every mapping, but not the mappings
 * themselves: the next touch asks the file. */
static void unmap_file(vfs_inode_t *in, uint64_t from, uint64_t to, int keep_own)
{
	/* before the look at who maps it: a fault that asked the file too early sees
	 * the new count (fault_file), or has mapped its page and the walk takes it */
	int mapped;
	if (in->fops && in->fops->maps_changed) mapped = in->fops->maps_changed(in);
	else {
		__atomic_add_fetch(&in->map_gen, 1, __ATOMIC_SEQ_CST);
		mapped = __atomic_load_n(&in->vma_maps, __ATOMIC_SEQ_CST) != 0;
	}
	/* mapped nowhere: nothing to walk (each O_TRUNC open of an unmapped file
	 * walked every address space, IRQs off a space at a time: 150 us an open,
	 * LTP writev03 ran each filesystem to its time limit) */
	if (!mapped) return;
	__atomic_add_fetch(&file_walks, 1, __ATOMIC_SEQ_CST);
	for (vm_space_t *vs = vm_space_next(NULL); vs; vs = vm_space_next(vs))
		space_unmap_file(vs, in, from, to, keep_own);
	__atomic_add_fetch(&file_walks_done, 1, __ATOMIC_SEQ_CST);
}

/* A file shrank to len: every mapping's pages past the page holding the new
 * end go, as Linux's truncate_pagecache (unmap_mapping_range), private copies
 * included, so the next touch there is SIGBUS (fault_file) rather than a page
 * of what the file no longer has. Ranix left the pages mapped: a word read
 * after the truncate was the old data. */
void vm_unmap_file_beyond(vfs_inode_t *in, uint64_t len)
{
	unmap_file(in, (len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1), ~(uint64_t)0, 0);
}
EXPORT(vm_unmap_file_beyond);

/* The file has other pages at [from, to) than it had: a hole there got a block, and
 * a mapping that read the hole has a page of zeros, or the blocks went and it has
 * their old bytes. A write's data stayed unseen in the mapping for good that way
 * (containerd's database read zeros for a page it had just written). A private
 * mapping's own copies stay. Call it with the file changed and its lock not held. */
void vm_file_pages_changed(vfs_inode_t *in, uint64_t from, uint64_t to)
{
	unmap_file(in, from & ~(uint64_t)(PAGE_SIZE - 1), (to + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1), 1);
}

/* The mappings of inode in across every address space: only the shared
 * writable ones if writable, and counting stops at stop_at when that is not 0.
 * Takes each space's fault lock in turn: call it holding no lock. A SysV
 * segment's attach count (shm_nattch) is this, as Linux counts a VMA per
 * attachment. */
int vm_file_vma_count(vfs_inode_t *in, int writable, int stop_at)
{
	if (!__atomic_load_n(&in->vma_maps, __ATOMIC_ACQUIRE)) return 0;
	int found = 0;
	for (vm_space_t *vs = vm_space_next(NULL); vs; vs = vm_space_next(vs)) {
		uint64_t lf = spin_lock_irq(&vs->fault_lock);
		for (vma_t *v = vs->vmas; v && (!stop_at || found < stop_at); v = v->next)
			found += v->file && v->file->inode == in &&
			         (!writable || ((v->flags & VMA_SHARED) && (v->flags & VMA_WRITE)));
		spin_unlock_irq(&vs->fault_lock, lf);
		if (stop_at && found >= stop_at) { vm_space_put(vs); break; }   /* the walk's reference */
	}
	return found;
}

/* Whether any address space maps inode shared and writable (F_SEAL_WRITE says
 * EBUSY then, as Linux's mapping_writably_mapped). */
int vm_file_shared_writable(vfs_inode_t *in) { return vm_file_vma_count(in, 1, 1) > 0; }
