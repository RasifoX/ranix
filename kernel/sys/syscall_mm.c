/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── memory-management syscalls ──────────────────────────────────────────────
 * The user side of the virtual-memory layer: growing the heap (brk), mapping
 * and unmapping regions (mmap/munmap), and changing their protection
 * (mprotect). Each mapped region is tracked by a VMA (see vma_add in syscall.c)
 * so the page-fault handler knows a region's intent — anonymous vs file-backed,
 * shared vs private, and which permissions it carries. madvise acts on the hints
 * that matter without a page cache (prefault, drop, lazy-free, hugepage, page
 * out to swap); msync writes shared file copies back. mlock prefaults a range
 * (from swap too) and keeps reclaim off it.
 *
 * Compiled as part of syscall.c (textual include), so the static helpers it
 * relies on — vma_add and the PROT_, MAP_ and VMA_ flag macros — are in scope.
 * ───────────────────────────────────────────────────────────────────────── */

/* Order-0 user page with OOM fallback: on a dry buddy, kill the biggest user
 * process and retry so a growth request can be satisfied from the reclaimed
 * memory instead of failing outright. Bounded — a kill freeing nothing
 * (the requester itself is the victim, dying only on syscall return) falls
 * through to ENOMEM rather than spinning. */
static void *mm_alloc_page_oom(uint64_t va)
{
	uint64_t key = PMM_KEY_VA(va);              /* at the colour of the address it goes to */
	void *pg = pmm_alloc_colour(key);
	if (pg) return pg;
	unsigned psi = psi_enter(PSI_MEM);           /* waiting for memory from here on */
	for (int i = 0; !pg && i < 8; i++) {
		if (swap_active() && swap_reclaim(32, RECLAIM_ANON) > 0) { pg = pmm_alloc_colour(key); continue; }   /* swap first */
		if (oom_kill_alloc_ex(1) != OOM_KILLED_OTHER) break;
		pg = pmm_alloc_colour(key);
	}
	psi_leave(psi);
	return pg;
}

static int anon_commit_refused(uint64_t len);
static long map_allowed(process_t *p, uint64_t addr, size_t len, int prot, int flags);
static void mm_prefault(process_t *p, uint64_t addr, size_t len);

/* Grow or shrink the heap. addr==0 queries the current break. */
static uint64_t brk_set(process_t *p, uint64_t addr)
{
	vm_space_t *vm = p->vm;
	/* brk is the address asked for, as Linux keeps mm->brk (LTP brk01: an
	 * unaligned break read back rounded up); the heap is mapped to the page
	 * that holds it */
	uint64_t was = vm->brk;
	uint64_t cur = (was + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
	if (addr == 0 || !access_ok((void *)addr, 1)) return was;   /* rejects kernel-range brk */
	/* below the heap's start is the program's own data, not heap to give
	 * back: refused, the break stays (Linux: brk < mm->start_brk) */
	if (addr < vm->start_brk) return was;

	uint64_t new_brk = (addr + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);

	if (new_brk < cur) {
		/* Shrink: free pages above new_brk, and the heap region with them */
		vm_unmap_region(p, new_brk, cur - new_brk);
		vm->brk = addr;
		return addr;
	}
	/* The heap is anonymous memory like any other, a region whose pages come
	 * on first touch (Linux do_brk_flags): growing it commits nothing. It
	 * passes the checks every new mapping does and the overcommit heuristic,
	 * and may not reach another mapping. Ranix mapped every page here at
	 * once, so a few large brk calls by any user filled RAM before a page was
	 * used. */
	if (new_brk > cur) {
		uint64_t grow = new_brk - cur;
		if (anon_commit_refused(grow) ||
		    map_allowed(p, cur, grow, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED))
			return was;
		uint64_t cf = spin_lock_irq(&vm->fault_lock);
		int hit = vma_overlaps_locked(vm, cur, new_brk);
		spin_unlock_irq(&vm->fault_lock, cf);
		if (hit) return was;
		uint32_t vf = VMA_USER | VMA_ANON | VMA_READ | VMA_WRITE | (p->mlock_future ? VMA_LOCKED : 0);
		vma_replace(p, cur, grow, vf);
		if (p->mlock_future) mm_prefault(p, cur, grow);   /* mlockall(MCL_FUTURE): locked, so present */
	}
	vm->brk = addr;
	return addr;
}

static long sys_brk(uint64_t addr)
{
	process_t *p = task_current();
	mutex_lock(&p->vm->map_lock);
	uint64_t r = brk_set(p, addr);
	mutex_unlock(&p->vm->map_lock);
	return (long)r;
}

/* Map an anonymous or file-backed region. Anonymous pages are zero-filled on
 * demand here; file-backed pages are read in a page at a time. The resulting
 * region is recorded as a VMA carrying the requested protection. */
#define MAP_POPULATE_ 0x8000
#define MAP_NORESERVE_ 0x4000

/* vm.overcommit_memory 0, Linux's heuristic (__vm_enough_memory with
 * OVERCOMMIT_GUESS): one request for more than all of RAM and swap together is
 * ENOMEM. It is what /proc/sys/vm/overcommit_memory has always said; without
 * it a malloc loop growing until NULL (LTP mallocstress) filled the 94 TB mmap
 * window with untouched reservations and ran for ten minutes. Every way a task
 * asks for new anonymous memory asks here: mmap, brk, mremap (through mmap). */
static int anon_commit_refused(uint64_t len)
{
	uint64_t st = 0, sf = 0, sc = 0;
	swap_totals(&st, &sf, &sc);
	return len / PAGE_SIZE > buddy_total_pages() + st / PAGE_SIZE;
}

/* Which mappings are accounted, as Linux's accountable_mapping: private
 * writable ones and shared anonymous ones, not MAP_NORESERVE or PROT_NONE (a
 * runtime's big reservation is one of those). Ranix's 2 MB MAP_HUGETLB is not
 * drawn from the nr_hugepages pool but from all of memory, so it is accounted
 * as ordinary memory; the 1 GB kind comes from its reserved pool. */
static int overcommit_refuses(size_t len, int prot, int flags)
{
	if (flags & MAP_NORESERVE_) return 0;
	if ((flags & MAP_HUGETLB) && ((flags >> MAP_HUGE_SHIFT) & 0x3F) == 30) return 0;
	int acct = ((prot & PROT_WRITE) && !(flags & MAP_SHARED)) ||
	           ((flags & MAP_ANONYMOUS) && (flags & MAP_SHARED) && prot != 0);
	if (!acct) return 0;
	return anon_commit_refused(len);
}

__attribute__((weak)) uint64_t vm_skip_empty(vm_space_t *vs, uint64_t vaddr) { (void)vs; return vaddr; }

static void unmap_span(process_t *p, uint64_t lo, uint64_t hi)
{
	vm_unmap_range(p->vm, lo, hi);
}

/* Back out a mapping of len bytes charged up front and built as far as v.
 * Unmapping uncharges what was mapped; the rest never got a page. */
static void map_undo(process_t *p, uint64_t va, uint64_t v, uint64_t len)
{
	vm_unmap_range(p->vm, va, v);
	cgroup_uncharge_mem(p->vm, (long)(len - (v - va)));
}

#define USER_SPAN ARCH_USER_VA_END   /* the end of user space (asm/mmu.h) */

/* PROT_* as the VMA's permission bits. */
static uint32_t vma_prot(int prot)
{
	uint32_t vf = 0;
	if (prot & PROT_READ)  vf |= VMA_READ;
	if (prot & PROT_WRITE) vf |= VMA_WRITE;
	if (prot & PROT_EXEC)  vf |= VMA_EXEC;
	return vf;
}

/* bytes the space maps (its VMAs), for RLIMIT_AS and mlockall */
static uint64_t mapped_bytes(process_t *p)
{
	uint64_t cf = spin_lock_irq(&p->vm->fault_lock);
	uint64_t used = p->vm->mapped;   /* kept with the VMAs: walking them made each mmap O(n) */
	spin_unlock_irq(&p->vm->fault_lock, cf);
	return used;
}

/* RLIMIT_AS: would a mapping of len bytes push the address space over the
 * soft limit? (rlim_set==0 means uninitialized → unlimited.) */
static int mmap_over_rlimit(process_t *p, size_t len)
{
	if (p->rlim_set && p->rlim_cur[RLIMIT_AS] != RLIM_INFINITY) {
		uint64_t req = (len + 0xFFF) & ~0xFFFULL;
		if (mapped_bytes(p) + req > p->rlim_cur[RLIMIT_AS]) return 1;
	}
	return 0;
}

/* RLIMIT_MEMLOCK (Linux can_do_mlock, mlock_future_ok): locked memory cannot be
 * reclaimed, so a task without CAP_IPC_LOCK may hold at most the limit locked,
 * and nothing at all when the limit is 0. Locked memory is counted as the
 * space's VMA_LOCKED bytes (Linux mm->locked_vm). Until a limit is set
 * (rlim_set) it is unlimited, as before. */
static uint64_t memlock_limit(process_t *p)
{
	if (!p->rlim_set || capable_task((struct process *)p, CAP_IPC_LOCK)) return RLIM_INFINITY;
	return p->rlim_cur[RLIMIT_MEMLOCK];
}

/* locked bytes in the space; *inside: how many of them lie in [start, end) */
static uint64_t locked_bytes(process_t *p, uint64_t start, uint64_t end, uint64_t *inside)
{
	uint64_t total = 0, in = 0;
	uint64_t cf = spin_lock_irq(&p->vm->fault_lock);
	for (vma_t *v = p->vm->vmas; v; v = v->next) {
		if (!(v->flags & VMA_LOCKED)) continue;
		total += v->size;
		uint64_t lo = v->vaddr > start ? v->vaddr : start;
		uint64_t hi = v->vaddr + v->size < end ? v->vaddr + v->size : end;
		if (hi > lo) in += hi - lo;
	}
	spin_unlock_irq(&p->vm->fault_lock, cf);
	if (inside) *inside = in;
	return total;
}

/* Is every page of [start, end) mapped? mlock, munlock and madvise of a hole
 * are ENOMEM. A page counts when a VMA covers it, or, outside every VMA, when
 * the page tables hold it (present or swapped out): the heap (brk) and the
 * stack have no VMA here, and a hole check by VMAs alone called them holes
 * (madvise of the heap said ENOMEM where Linux says EINVAL for a locked one). */
static int range_mapped(vm_space_t *vs, uint64_t start, uint64_t end)
{
	uint64_t cur = start;
	uint64_t cf = spin_lock_irq(&vs->fault_lock);
	while (cur < end) {
		int moved = 0;
		for (vma_t *v = vs->vmas; v; v = v->next)
			if (cur >= v->vaddr && cur < v->vaddr + v->size) { cur = v->vaddr + v->size; moved = 1; }
		if (moved) continue;
		uint64_t *pte = arch_pte_find(vs, cur);
		if (!arch_vm_get_paddr(vs->root, cur) && !(pte && swp_pte_is(*pte))) break;
		cur += PAGE_SIZE;
	}
	spin_unlock_irq(&vs->fault_lock, cf);
	return cur >= end;
}

/* A new mapping that will be locked (MAP_LOCKED, or after mlockall(MCL_FUTURE)):
 * EPERM for MAP_LOCKED at limit 0, EAGAIN past the limit, as Linux do_mmap. */
static long mmap_memlock_check(process_t *p, size_t len, int flags)
{
	if (!(flags & MAP_LOCKED) && !p->mlock_future) return 0;
	uint64_t lim = memlock_limit(p);
	if (lim == RLIM_INFINITY) return 0;
	if ((flags & MAP_LOCKED) && lim == 0) return -EPERM;
	uint64_t req = (len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
	return locked_bytes(p, 0, 0, NULL) + req > lim ? -EAGAIN : 0;
}

/* MAP_FIXED_NOREPLACE: MAP_FIXED that fails with EEXIST over anything already
 * there. Wine lays out its address space with it. 0: the range is free. */
static long mmap_noreplace_check(process_t *p, uint64_t addr, size_t len)
{
	if (addr & (PAGE_SIZE - 1)) return -EINVAL;
	if (!access_ok((void *)addr, len)) return -ENOMEM;
	uint64_t end = addr + ((len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1));
	int hit = arch_vm_get_paddr(p->vm->root, addr) != 0 || swap_pte_at(p->vm, addr);   /* the heap has no VMA */
	uint64_t cf = spin_lock_irq(&p->vm->fault_lock);
	if (!hit) hit = vma_overlaps_locked(p->vm, addr, end);
	spin_unlock_irq(&p->vm->fault_lock, cf);
	if (hit) return -EEXIST;
	return 0;
}

/* What a new mapping of len bytes must pass, whatever call makes it (mmap, shmat,
 * brk), before anything is changed; at addr with MAP_FIXED or MAP_FIXED_NOREPLACE in
 * flags. In the order of Linux's do_mmap. (shmat and brk had checks of their own, and
 * the ones added to mmap since then never reached them.) */
static long map_allowed(process_t *p, uint64_t addr, size_t len, int prot, int flags)
{
	const int fixed = flags & (MAP_FIXED | MAP_FIXED_NOREPLACE);
	/* vm.max_map_count: past it no mapping is made */
	if (p->vm && p->vm->map_count > (uint32_t)vm_max_map_count) return -ENOMEM;
	/* user space only: a PTE over the kernel half would be every space's */
	if (fixed && addr && !access_ok((void *)addr, len)) return -ENOMEM;
	if (fixed && addr < MMAP_MIN_ADDR && !capable_task(p, CAP_SYS_RAWIO)) return -EPERM;
	if ((flags & MAP_FIXED_NOREPLACE) && addr) {
		long e = mmap_noreplace_check(p, addr, len);
		if (e) return e;
	}
	long ml = mmap_memlock_check(p, len, flags);
	if (ml) return ml;
	if (mmap_over_rlimit(p, len)) return -ENOMEM;
	/* a sealed mapping (mseal) is not replaced */
	if (fixed && addr && vma_range_sealed(p->vm, addr, addr + ((len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1))))
		return -EPERM;
	/* JITs (V8, the JVM, LuaJIT) need W+X by default, as on Linux. A process
	 * that wants W^X opts in with prctl(PR_SET_MDWE) and keeps it across exec. */
	if (p->mdwe && (prot & PROT_WRITE) && (prot & PROT_EXEC)) return -EACCES;
	return 0;
}

/* MAP_HUGETLB: whole pages of 2 MB, or of 1 GB with MAP_HUGE_1GB, taken at
 * once. Without access there is nothing to take, and the region is plain. */
static int mmap_wants_huge(int prot, int flags)
{
	return (flags & MAP_HUGETLB) && prot != 0;
}

static uint64_t mmap_huge_size(int flags)
{
	return (flags & MAP_HUGE_MASK) == MAP_HUGE_1GB ? HUGE_1G_SIZE : HUGE_PAGE_SIZE;
}

/* The first len free bytes at or above a placement cursor, below end, at off
 * modulo cmask; the cursor moves past them. What lies above the cursor is there
 * by the program's own choice of address (MAP_FIXED, a hint) or grew past it
 * (mremap), and is stepped over: without the look, the next mapping landed on
 * it. fault_lock held. 0, or -ENOMEM: no room above the cursor. */
static long area_at_cursor_locked(vm_space_t *vs, uint64_t *cursor, uint64_t end, size_t len,
                                  uint64_t cmask, uint64_t off, uint64_t *vap)
{
	for (uint64_t from = *cursor; ; ) {
		uint64_t va = from + ((off - from) & cmask);
		if (va < from || va + len < va || va + len > end) return -ENOMEM;
		vma_t *v = vma_first_after_locked(vs, va);
		if (!v || v->vaddr >= va + len) {
			*vap = va;
			*cursor = va + len;
			return 0;
		}
		from = v->vaddr + v->size;
	}
}

/* MAP_HUGETLB | MAP_HUGE_1GB: back the region with 1 GB blocks from the
 * reserved pool, in the process's own high VA window. Eagerly populated. */
static long mmap_huge_1g(process_t *p, uint64_t addr, size_t len, int prot, int flags, uint32_t vmflags)
{
	uint64_t va;
	/* The window ends below the stack's top, inside user space, and a
	 * fixed address must be user space too. */
	uint64_t ceil = (uint64_t)ARCH_USER_STACK_TOP & HUGE_1G_MASK;   /* no wrap on 32-bit arches */
	if ((flags & MAP_FIXED) && addr) {
		va = addr;
		if (va + len < va || va + len > ARCH_USER_VA_END) return -ENOMEM;
	} else {
		uint64_t cf = spin_lock_irq(&p->vm->fault_lock);
		long r = area_at_cursor_locked(p->vm, &p->vm->huge1g_next, ceil, len, HUGE_1G_SIZE - 1, 0, &va);
		spin_unlock_irq(&p->vm->fault_lock, cf);
		if (r) return r;
	}
	if ((flags & MAP_FIXED) && addr) vm_unmap_region(p, va, len);
	if (cgroup_charge_mem(p->vm, p->cgroup, (long)len) != 0) { cgroup_oom_kill(cgroup_mem_over(p->vm, p->cgroup, (long)len, NULL)); return -ENOMEM; }
	for (uint64_t v = va; v < va + len; v += HUGE_1G_SIZE) {
		uint64_t blk = huge1g_alloc();
		if (!blk || vm_map_huge_1g(p->vm, v, blk, vmflags) != 0) {
			if (blk) huge1g_put(blk);
			for (uint64_t u = va; u < v; u += HUGE_1G_SIZE) vm_unmap(p->vm, u);
			cgroup_uncharge_mem(p->vm, (long)(len - (v - va)));
			return -ENOMEM;
		}
		memset((void *)PHYS_TO_VIRT(blk), 0, HUGE_1G_SIZE);
	}
	uint32_t vf = VMA_USER | VMA_ANON | VMA_HUGE | VMA_HUGE_1G | vma_prot(prot);
	if (flags & MAP_SHARED) vf |= VMA_SHARED;
	vma_replace(p, va, len, vf);
	return (long)va;
}

static long vm_pick_area_locked(process_t *p, size_t len, uint64_t cmask, uint64_t off, uint64_t *vap);

/* MAP_HUGETLB: back the region with 2 MB blocks. Length and address are whole
 * blocks (mmap_generic); pages are populated eagerly so there is no
 * demand-fault path to teach about blocks. */
static long mmap_huge_2m(process_t *p, uint64_t addr, size_t len, int prot, int flags, uint32_t vmflags)
{
	uint64_t va = addr;
	if (!((flags & MAP_FIXED) && addr)) {
		uint64_t cf = spin_lock_irq(&p->vm->fault_lock);
		long r = vm_pick_area_locked(p, len, HUGE_PAGE_SIZE - 1, 0, &va);
		spin_unlock_irq(&p->vm->fault_lock, cf);
		if (r) return r;
	}
	if ((flags & MAP_FIXED) && addr) vm_unmap_region(p, va, len);
	if (cgroup_charge_mem(p->vm, p->cgroup, (long)len) != 0) { cgroup_oom_kill(cgroup_mem_over(p->vm, p->cgroup, (long)len, NULL)); return -ENOMEM; }
	for (uint64_t v = va; v < va + len; v += HUGE_PAGE_SIZE) {
		void *blk = buddy_alloc(9);   /* 2 MB = 512 pages */
		if (!blk || vm_map_huge(p->vm, v, (uint64_t)blk, vmflags) != 0) {
			if (blk) buddy_free((uint64_t)blk, 9);
			for (uint64_t u = va; u < v; u += HUGE_PAGE_SIZE) vm_unmap(p->vm, u);
			cgroup_uncharge_mem(p->vm, (long)(len - (v - va)));
			return -ENOMEM;
		}
		memset((void *)PHYS_TO_VIRT(blk), 0, HUGE_PAGE_SIZE);
	}
	uint32_t vf = VMA_USER | VMA_ANON | VMA_HUGE | vma_prot(prot);
	if (flags & MAP_SHARED) vf |= VMA_SHARED;
	vma_replace(p, va, len, vf);
	return (long)va;
}

#ifdef ARCH_MMAP32_END
/* MAP_32BIT: the next free stretch of the arch's low window, as Linux's
 * [1 GB, 2 GB) on x86_64; ENOMEM once it is used up. */
static long mmap_pick_va32(process_t *p, size_t len, uint64_t cmask, uint64_t off, uint64_t *vap)
{
	uint64_t cf = spin_lock_irq(&p->vm->fault_lock);
	if (!p->vm->mmap32_next) p->vm->mmap32_next = ARCH_MMAP32_BASE;
	long r = area_at_cursor_locked(p->vm, &p->vm->mmap32_next, ARCH_MMAP32_END, len, cmask, off, vap);
	spin_unlock_irq(&p->vm->fault_lock, cf);
	return r;
}
#endif

/* Pick the address of a page-granular mapping: the caller's for MAP_FIXED,
 * else the next free stretch of the mmap window. A file mapping starts at the
 * cache colour of its file offset, as Linux's colour alignment on MIPS, so
 * every task maps a file page where the kernel caches it (pmm_alloc_colour);
 * a shared one placed elsewhere by MAP_FIXED is refused there. 0, -EINVAL, or
 * -ENOMEM: no room. */
/* Where kernel-chosen mappings end: below the 1 GB-hugepage window where there
 * is one, else the arch's own end (asm/mmu.h ARCH_USER_MMAP_END: mips keeps
 * room under its stack at 0x7fff0000; 252 GB meant nothing in 2 GB). */
static uint64_t mmap_window_end(void)
{
#ifdef ARCH_USER_MMAP_END
	return ARCH_USER_MMAP_END;
#else
	return HUGE1G_VA_BASE;
#endif
}

/* A page or a swapped-out page at a. Caller holds fault_lock, which
 * swap_pte_at takes itself: called from here it deadlocked the modem. */
static int page_in_use_locked(process_t *p, uint64_t a)
{
	if (arch_vm_get_paddr(p->vm->root, a)) return 1;
	uint64_t *pte = arch_pte_find(p->vm, a);
	return pte && swp_pte_is(*pte);
}

/* The VMA holding a, or NULL. Caller holds fault_lock. */
static vma_t *vma_at_locked(process_t *p, uint64_t a)
{
	return vma_find_locked(p->vm, a);
}

/* A free len-byte range for a kernel-chosen mapping, va == off modulo the
 * colour mask. The cursor moves up past each mapping; when it reaches the end
 * of the window the first hole from the bottom is taken. The cursor alone
 * never reused what munmap gave back, so on mips (2 GB of user space) a loop
 * of 16 MB mmap/munmap pairs walked past 0x80000000 into kernel space and
 * faulted there. Free means no VMA and no page (the heap has no VMA). The
 * search is one pass up the window: a VMA is jumped whole, a page in use moves
 * the start past it, and no page is looked at twice (restarting the check at
 * every conflict held fault_lock, IRQs off, long enough for the modem's
 * watchdog). Caller holds fault_lock. 0, or -ENOMEM. */
static long vm_pick_area_locked(process_t *p, size_t len, uint64_t cmask, uint64_t off, uint64_t *vap)
{
	uint64_t ceil = mmap_window_end();
	if (area_at_cursor_locked(p->vm, &p->vm->mmap_next, ceil, len, cmask, off, vap) == 0) return 0;
	uint64_t c = ARCH_USER_MMAP_BASE;
	c += (off - c) & cmask;
	for (uint64_t a = c; ; ) {
		if (c + len < c || c + len > ceil) return -ENOMEM;
		if (a >= c + len) { *vap = c; return 0; }   /* [c, c+len) all free */
		vma_t *v = vma_at_locked(p, a);
		uint64_t past;
		if (v) past = v->vaddr + v->size;
		else if (page_in_use_locked(p, a)) past = a + PAGE_SIZE;
		else {
			/* no page here: on past what has no page table at all, up to the
			 * next VMA (one may have no page yet). Page by page a hole of
			 * terabytes held fault_lock, IRQs off, for seconds: mallocstress
			 * deadlocked the other CPUs waiting for it. */
			uint64_t nx = vm_skip_empty(p->vm, a);
			vma_t *up = vma_first_after_locked(p->vm, a);
			if (up && nx > up->vaddr) nx = up->vaddr;
			a = nx > a ? nx : a + PAGE_SIZE;
			continue;
		}
		c = (past + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
		c += (off - c) & cmask;
		a = c;
	}
}

static long mmap_pick_va(process_t *p, uint64_t addr, size_t len, int flags, uint64_t off,
                         uint64_t align, uint64_t *vap)
{
	uint64_t cmask = (uint64_t)(pmm_colours() - 1) << PAGE_SHIFT;
	/* va = off modulo the mask: with off a multiple of align, va is one too */
	if (align > PAGE_SIZE) cmask |= (align - 1) & ~(uint64_t)(PAGE_SIZE - 1);
	int file = !(flags & MAP_ANONYMOUS);
	if ((flags & MAP_FIXED) && addr) {
		if (file && (flags & MAP_SHARED) && ((addr - off) & cmask)) return -EINVAL;
		*vap = addr & ~(uint64_t)(PAGE_SIZE - 1);
		return 0;
	}
	if (!file) cmask = 0;
#ifdef ARCH_MMAP32_END
	if (flags & MAP_32BIT) return mmap_pick_va32(p, len, cmask, off, vap);
#endif
	/* The cursor lives on the (thread-shared) address space; pick under
	 * fault_lock so two threads mmap'ing at once get distinct ranges. No room
	 * in the window is ENOMEM, as on Linux (vm_pick_area_locked). */
	uint64_t cf = spin_lock_irq(&p->vm->fault_lock);
	long r = vm_pick_area_locked(p, len, cmask, off, vap);
	spin_unlock_irq(&p->vm->fault_lock, cf);
	return r;
}

/* Anonymous memory at va. Private anonymous memory is demand-zero, whatever
 * its protection: vm_handle_fault supplies each page from the VMA on first
 * touch, charged then, to the task that touches it (Linux do_anonymous_page).
 * Nothing is committed here; the pages MAP_POPULATE, MAP_LOCKED or
 * mlockall(MCL_FUTURE) want up front come through the same fault path after
 * the VMA exists (mmap_place: mm_prefault), so they count in the task's
 * resident size as they arrive and a fatal signal stops the filling. */
static long mmap_anon(process_t *p, uint64_t va, size_t len, int prot, int flags, uint32_t vmflags)
{
	(void)vmflags;
	uint32_t vf = VMA_USER | VMA_ANON | vma_prot(prot);
	if ((flags & MAP_LOCKED) || p->mlock_future) vf |= VMA_LOCKED;
	if (flags & MAP_GROWSDOWN) vf |= VMA_GROWSDOWN;
	vma_replace(p, va, len, vf);
	return (long)va;
}

/* A file-backed mapping as sys_mmap checked it. f stays pinned by the caller. */
typedef struct {
	process_t  *p;
	vfs_file_t *f;
	uint64_t    va, off;
	size_t      len;
	int         prot, flags, ro_shared;
	int         noexec;     /* the file's mount is noexec: never PROT_EXEC */
	uint32_t    vmflags;
} mmap_file_t;

/* Freshly mapped instructions must reach the instruction cache (where the
 * arch keeps the two caches apart). */
static void mmap_sync_icache(uint64_t pa, uint64_t va) { arch_sync_icache_page(pa, va); }

/* The file hands out its own pages one at a time (mmap_page fop), each when it
 * is first touched (mm/vm.c, fault_file), as Linux's filemap_fault: the VMA
 * holds the file and the offset. Taking them all here made a mapping cost its
 * whole size at once: a 2 GB sparse file could not be mapped in 2 GB of RAM
 * (every hole a zero page), and a large one cost its read up front. MAP_FIXED
 * cleared the range before (vm_unmap_region). */
static long mmap_file_pages(const mmap_file_t *m)
{
	process_t *p = m->p;
	uint64_t va = m->va; size_t len = m->len;
	uint32_t vf = VMA_USER | vma_prot(m->prot);
	if (m->flags & MAP_SHARED) vf |= VMA_SHARED;
	if (m->ro_shared) vf |= VMA_NOWRITE;
	if (m->noexec) vf |= VMA_NOEXEC;
	long r = vma_replace_file(p, va, len, vf, m->f, m->off);
	return r < 0 ? r : (long)va;
}

/* An in-memory file with no name, len bytes of zeros whose pages come on first
 * touch: shared anonymous memory and SysV segments (Linux: shmem files). The
 * caller holds the one reference returned; each mapping takes its own. */
static vfs_file_t *shmem_file_new(size_t len)
{
	vfs_inode_t *in = ramfs_create_anon();
	if (!in) return NULL;
	vfs_file_t *f = in->iops->truncate(in, (off_t)len) < 0 ? NULL : kmalloc(sizeof(*f));
	if (!f) { in->iops->evict(in); return NULL; }
	memset(f, 0, sizeof(*f));
	f->inode    = in;
	f->flags    = O_RDWR;
	f->refcount = 1;
	atomic_fetch_add32((volatile uint32_t *)&in->open_refs, 1);
	return f;
}

/* Map such a file shared at va (picked and cleared by the caller); read-only
 * stays so (mprotect cannot add PROT_WRITE, as Linux without VM_MAYWRITE). */
static long shmem_file_map(process_t *p, uint64_t va, size_t len, int prot, int rdonly, vfs_file_t *f)
{
	uint32_t vmflags = VM_USER | (prot & PROT_READ ? VM_READ : 0) | (prot & PROT_WRITE ? VM_WRITE : 0) |
	                   (prot & PROT_EXEC ? VM_EXEC : 0);
	mmap_file_t m = { .p = p, .f = f, .va = va, .off = 0, .len = len, .prot = prot,
	                  .flags = MAP_SHARED, .ro_shared = rdonly, .vmflags = vmflags };
	return mmap_file_pages(&m);
}

/* Shared anonymous memory is a file with no name, as Linux's shmem_zero_setup:
 * its pages come on first touch (fault_file), and they are the file's, so a
 * fork child, and a mremap that moves the mapping, share every page, touched
 * before the fork or after. Ranix allocated the whole size at mmap time (a
 * shared 1 GB cost 1 GB at once; mincore showed untouched pages in memory,
 * MLOCK_ONFAULT counted them: LTP mlock201), and mremap made a private copy.
 * The file is marked a memfd's kind: core dumps file it as anonymous shared, as
 * Linux a shmem file without links. It goes with the last mapping. */
static long mmap_shared_anon(process_t *p, uint64_t va, size_t len, int prot, int flags, uint32_t vmflags)
{
	(void)flags; (void)vmflags;
	vfs_file_t *f = shmem_file_new(len);
	if (!f) return -ENOMEM;
	f->inode->memfd = 1;
	long r = shmem_file_map(p, va, len, prot, 0, f);
	fput(f);   /* the mapping's reference keeps it */
	return r;
}

/* Mapping backed by an inode-owned page via the mmap fop. Two kinds:
 *  - cacheable (ramfs/tmpfs): the fop returns a page of the file's own
 *    write-back buffer. MAP_SHARED maps it directly so stores land in the
 *    file and are seen by read() and other mappers. The fop's extra page ref
 *    is the mapping's: unmap and exit drop it, so the page outlives the file
 *    while mapped.
 *    MAP_PRIVATE takes the copy path (mmap_file_copy) for COW semantics.
 *  - device/hugetlb: non-cacheable, no write-back. */
static long mmap_file_fop(const mmap_file_t *m)
{
	process_t *p = m->p; vfs_file_t *f = m->f;
	uint64_t va = m->va; size_t len = m->len;
	int cacheable = f->inode->fops->mmap_cacheable;
	uint64_t file_off = m->off;
	uint32_t pte_flags = m->vmflags | (cacheable ? 0 : VM_NOCACHE);
	/* write-combining where the arch has it (each arch's vm maps VM_WC to its
	 * nearest: PAT WC on x86_64, Normal-NC on aarch64) */
	if (f->inode->fops->mmap_wc) pte_flags = (pte_flags & ~(uint32_t)VM_NOCACHE) | VM_WC;
	if (f->inode->fops->mmap_keep_pages) pte_flags |= VM_NOFREE;
	for (uint64_t v = va; v < va + len; v += PAGE_SIZE) {
		uint64_t phys = 0;
		int err = 0;
		if (f->inode->fops->mmap_pa) err = f->inode->fops->mmap_pa(f, (off_t)file_off, &phys);
		else if (!(phys = f->inode->fops->mmap(f, (off_t)file_off))) err = -EINVAL;   /* offset past backing */
		if (err) {
			for (uint64_t u = va; u < v; u += PAGE_SIZE) vm_unmap(p->vm, u);
			return err;
		}
		vm_map(p->vm, v, phys, pte_flags);
		file_off += PAGE_SIZE;
	}
	uint32_t vf = VMA_USER | vma_prot(m->prot);
	if ((cacheable || f->inode->fops->mmap_keep_pages) && (m->flags & MAP_SHARED))
		vf |= VMA_SHARED;
	if (m->ro_shared) vf |= VMA_NOWRITE;
	if (m->noexec) vf |= VMA_NOEXEC;
	vma_replace(p, va, len, vf);
	return (long)va;
}

/* Copy: read the file into fresh pages, eagerly. MAP_SHARED pages are shared
 * across fork, and what changes in them goes back to the file (filecopy.h). */
static long mmap_file_copy(const mmap_file_t *m)
{
	process_t *p = m->p; vfs_file_t *f = m->f;
	uint64_t va = m->va; size_t len = m->len;
	if (!f->inode->fops || !f->inode->fops->read) return -ENODEV;
	/* a private mapping of a regular file: each page read in when touched
	 * (mm/vm.c, fault_file), into a page of its own. Shared copies stay eager:
	 * what is written to them goes back through filecopy. */
	if (!(m->flags & MAP_SHARED) && S_ISREG(f->inode->mode)) {
		uint32_t vf = VMA_USER | vma_prot(m->prot);
		if (m->noexec) vf |= VMA_NOEXEC;
		long r = vma_replace_file(p, va, len, vf, f, m->off);
		return r < 0 ? r : (long)va;
	}
	if (len / PAGE_SIZE > buddy_total_pages()) return -ENOMEM;      /* copied eagerly */
	if (cgroup_charge_mem(p->vm, p->cgroup, (long)len) != 0) return -ENOMEM;
	/* a shared writable copy of a file that can give blocks at the first store
	 * (fops->mkwrite): its pages start read-only, the fault asks the file */
	int mkwrite = (m->flags & MAP_SHARED) && !m->ro_shared &&   /* PROT_READ too: mprotect may add write */
	              S_ISREG(f->inode->mode) && f->inode->fops->write && f->inode->fops->mkwrite;
	uint32_t pteflags = mkwrite ? m->vmflags & ~(uint32_t)VM_WRITE : m->vmflags;

	uint64_t file_off = m->off;
	for (uint64_t v = va; v < va + len; v += PAGE_SIZE) {
		void *pg = pmm_alloc_colour(PMM_KEY_VA(v));   /* shared: v is aligned to the file's page index */
		if (!pg) { map_undo(p, va, v, len); return -ENOMEM; }
		void *pg_virt = (void *)PHYS_TO_VIRT(pg);
		memset(pg_virt, 0, PAGE_SIZE);

		/* read one page from file at current offset via a temporary file handle */
		vfs_file_t tmp_f = *f;
		tmp_f.pos = (off_t)file_off;
		ssize_t nr = vfs_kread(&tmp_f, pg_virt, PAGE_SIZE);
		if (nr < 0) {   /* the file could not give the page (a dead disk): no mapping, never zeros in its place */
			pmm_free(pg);
			map_undo(p, va, v, len);
			return nr;
		}
		file_off += PAGE_SIZE;

		if (!(m->flags & MAP_SHARED)) anon_page_mark((uint64_t)pg);   /* a private copy */
		vm_map(p->vm, v, (uint64_t)pg, pteflags);
		if (m->prot & PROT_EXEC) mmap_sync_icache((uint64_t)pg, v);
	}
	uint32_t vf = VMA_USER | vma_prot(m->prot);
	if (m->flags & MAP_SHARED) vf |= VMA_SHARED;
	if (mkwrite) vf |= VMA_MKWRITE;
	if (m->ro_shared) vf |= VMA_NOWRITE;
	if (m->noexec) vf |= VMA_NOEXEC;
	vma_replace(p, va, len, vf);
	int fr;
	if ((m->flags & MAP_SHARED) && !m->ro_shared && S_ISREG(f->inode->mode) && f->inode->fops->write &&
	    (fr = filecopy_add(p->vm, va, len, f, m->off)) != 0) {
		vm_unmap_region(p, va, len);
		return fr;
	}
	return (long)va;
}

/* mremap without MREMAP_MAYMOVE of a copied shared mapping (a file with no page
 * cache: filecopy): the file's next pages copied in right after it, a mapping
 * and a write-back entry of their own, as a grow of an anonymous one adds a
 * VMA (LTP mmap16 on ext4 with 1 KiB blocks). The range is free: the caller
 * looked. */
static long mremap_grow_copy(process_t *p, uint64_t old_addr, size_t old_size, size_t new_size, uint32_t vf)
{
	uint64_t off;
	vfs_file_t *f = filecopy_file_at(p->vm, old_addr + old_size - PAGE_SIZE, &off);
	if (!f) return -ENOMEM;
	long r = -ENOMEM;
	if (!mmap_over_rlimit(p, new_size - old_size)) {
		int prot = (vf & VMA_READ ? PROT_READ : 0) | (vf & VMA_WRITE ? PROT_WRITE : 0) |
		           (vf & VMA_EXEC ? PROT_EXEC : 0);
		uint32_t vmflags = VM_USER | (prot & PROT_READ ? VM_READ : 0) | (prot & PROT_WRITE ? VM_WRITE : 0) |
		                   (prot & PROT_EXEC ? VM_EXEC : 0);
		mmap_file_t m = { .p = p, .f = f, .va = old_addr + old_size, .off = off + PAGE_SIZE,
		                  .len = new_size - old_size, .prot = prot, .flags = MAP_SHARED,
		                  .ro_shared = (vf & VMA_NOWRITE) != 0, .vmflags = vmflags,
		                  .noexec = (vf & VMA_NOEXEC) != 0 };
		r = mmap_file_copy(&m);
	}
	fput(f);
	return r < 0 ? r : (long)old_addr;
}

/* File-backed mmap at va: checks the open mode, then maps by the file's kind. */
static long mmap_file(process_t *p, uint64_t va, size_t len, int prot, int flags, int fd, uint64_t off, uint32_t vmflags)
{
	vfs_file_t *f = fget(p->fds, fd);   /* pin across the blocking map loop */
	if (!f) return -EBADF;
	long r;

	/* Linux do_mmap: EPERM here, and EACCES from a later mprotect (VMA_NOEXEC) */
	if ((prot & PROT_EXEC) && (f->mnt_flags & MS_NOEXEC)) { r = -EPERM; goto out; }
	/* a mapping reads the file; O_WRONLY may have been all the opener could get */
	if (f->path[0] == '/' && (f->flags & 3) == O_WRONLY) { r = -EACCES; goto out; }

	/* stores through a shared mapping land in the file; files with no path, like
	 * the io_uring rings, carry no access mode */
	int ro_shared = (flags & MAP_SHARED) && f->path[0] == '/' && (f->flags & 3) == O_RDONLY;
	if (ro_shared && (prot & PROT_WRITE)) { r = -EACCES; goto out; }
	/* a memfd sealed against writes: no writable shared mapping (Linux EPERM) */
	if ((flags & MAP_SHARED) && (prot & PROT_WRITE) && (f->inode->seals & 0x18 /* WRITE, FUTURE_WRITE */)) {
		r = -EPERM; goto out;
	}
	/* and a read-only one cannot be made writable later (Linux clears
	 * VM_MAYWRITE: mprotect is refused; LTP memfd_create01) */
	if ((flags & MAP_SHARED) && (f->inode->seals & 0x18)) ro_shared = 1;
	/* an active swap area: stores through the mapping would reach its blocks */
	if (f->inode->swapfile && (flags & MAP_SHARED) && (prot & PROT_WRITE)) { r = -ETXTBSY; goto out; }

	mmap_file_t m = { .p = p, .f = f, .va = va, .off = off, .len = len, .prot = prot,
	                  .flags = flags, .ro_shared = ro_shared, .vmflags = vmflags,
	                  .noexec = (f->mnt_flags & MS_NOEXEC) != 0 };
	const vfs_fops_t *ops = f->inode->fops;
	if (ops && ops->mmap_check) {
		if ((r = ops->mmap_check(f, off, len, prot & PROT_READ, prot & PROT_WRITE)) < 0) goto out;
		if (r == VFS_MAP_NOWRITE) {
			m.ro_shared = 1;
			m.prot &= ~PROT_WRITE;
			m.vmflags &= ~(uint32_t)VM_WRITE;
		}
	}
	if (ops && ops->mmap_extend && (prot & PROT_WRITE) && (r = ops->mmap_extend(f, off + len)) < 0) goto out;
	if (ops && ops->mmap_page)
		r = mmap_file_pages(&m);
	else if (ops && (ops->mmap || ops->mmap_pa) && (!ops->mmap_cacheable || (flags & MAP_SHARED)))
		r = mmap_file_fop(&m);
	else
		r = mmap_file_copy(&m);
out:
	fput(f);
	return r;
}

/* the mmap flags Linux knows: SHARED/PRIVATE, FIXED, ANONYMOUS, 32BIT, GROWSDOWN,
 * DENYWRITE, EXECUTABLE, LOCKED, NORESERVE, POPULATE, NONBLOCK, STACK, HUGETLB,
 * SYNC, FIXED_NOREPLACE, UNINITIALIZED and the huge page size bits */
#define MAP_KNOWN_FLAGS 0xFC1FF973u

/* mmap with flags in the generic numbering: what the kernel's own callers use
 * (mremap), map_lock held. sys_mmap takes the ABI's: mremap passing 0x22 (generic ANONYMOUS|
 * PRIVATE) through it read, on mips, as a file mapping of fd -1: EBADF. */
static long mmap_generic(uint64_t addr, size_t len, int prot, int flags, int fd, uint64_t off);
static long mmap_place(process_t *p, uint64_t addr, size_t len, int prot, int flags, int fd,
                       uint64_t off, uint64_t align, uint32_t vmflags);
int vm_max_map_count = 65530;   /* /proc/sys/vm/max_map_count: Linux's default */
static void mm_prefault(process_t *p, uint64_t addr, size_t len);
static void mm_set_locked(process_t *p, uint64_t addr, size_t len, int on);
static void mm_set_vflag(process_t *p, uint64_t addr, size_t len, uint32_t flag, int on);

static long sys_mmap(uint64_t addr, size_t len, int prot, int flags, int fd, uint64_t off)
{
	vm_space_t *vs = task_current()->vm;
	if (mutex_lock_killable(&vs->map_lock)) return -EINTR;
	long r = mmap_generic(addr, len, prot, arch_mmap_flags(flags), fd, off);   /* the ABI's numbering to the generic one */
	mutex_unlock(&vs->map_lock);
	return r;
}

/* remap_file_pages(2), as Linux has emulated it since 4.0: the part of a shared
 * file mapping at start is mapped again, MAP_FIXED, to the file's page pgoff,
 * with the mapping's protection. prot must be 0 and flags MAP_NONBLOCK at most;
 * the range must lie in one shared file mapping (EINVAL). Ranix had no such
 * call (LTP remap_file_pages01/02: ENOSYS). The file goes through a moment's
 * fd so the mapping takes mmap's own path and checks. */
static long remap_file_pages_locked(uint64_t start, size_t size, int prot, uint64_t pgoff, int flags)
{
	if (prot || (flags & ~0x10000 /* MAP_NONBLOCK */)) return -EINVAL;
	start &= ~(uint64_t)(PAGE_SIZE - 1);
	size &= ~(size_t)(PAGE_SIZE - 1);
	if (!size || start + size <= start || pgoff > (~(uint64_t)0 >> 12) - (size >> 12)) return -EINVAL;
	process_t *p = task_current();
	vfs_file_t *f = NULL;
	int vprot = 0;
	uint64_t cf = spin_lock_irq(&p->vm->fault_lock);
	for (vma_t *v = p->vm->vmas; v; v = v->next) {
		if (start < v->vaddr || start >= v->vaddr + v->size) continue;
		if (v->file && (v->flags & VMA_SHARED) && start + size <= v->vaddr + v->size) {
			f = v->file;
			atomic_fetch_add32((volatile uint32_t *)&f->refcount, 1);
			vprot = ((v->flags & VMA_READ) ? PROT_READ : 0) | ((v->flags & VMA_WRITE) ? PROT_WRITE : 0) |
			        ((v->flags & VMA_EXEC) ? PROT_EXEC : 0);
		}
		break;
	}
	spin_unlock_irq(&p->vm->fault_lock, cf);
	if (!f) return -EINVAL;
	/* a SysV segment IPC_RMID removed maps no more, as Linux's shm_mmap: EIDRM
	 * (LTP shmctl05 remaps until that comes; it went on for ever) */
	/* removed, or marked SHM_DEST and kept for its attachments: no new mapping (Linux EIDRM) */
	if (f->inode && f->inode->sysv_shm >= 2) { fput(f); return -EIDRM; }
	int fd = fd_alloc(p->fds, f);
	fput(f);
	if (fd < 0) return fd == -1 ? -ENOMEM : fd;
	long r = mmap_generic(start, size, vprot, MAP_SHARED | MAP_FIXED, fd, pgoff << 12);
	vfs_close(fd);
	return r < 0 ? r : 0;
}

static long sys_remap_file_pages(uint64_t start, size_t size, int prot, uint64_t pgoff, int flags)
{
	vm_space_t *vs = task_current()->vm;
	if (mutex_lock_killable(&vs->map_lock)) return -EINTR;
	long r = remap_file_pages_locked(start, size, prot, pgoff, flags);
	mutex_unlock(&vs->map_lock);
	return r;
}

static long mmap_generic(uint64_t addr, size_t len, int prot, int flags, int fd, uint64_t off)
{
	if ((off & (PAGE_SIZE - 1)) || (int64_t)off < 0) return -EINVAL;
	/* Linux looks the file up before any other check (ksys_mmap_pgoff) */
	uint64_t align = 0;
	int secret = 0;
	if (!(flags & MAP_ANONYMOUS)) {
		vfs_file_t *f = fget(task_current()->fds, fd);
		if (!f) return -EBADF;
		if (f->inode->fops) align = f->inode->fops->mmap_align;
		secret = f->inode->secretmem;
		fput(f);
	} else if (mmap_wants_huge(prot, flags)) align = mmap_huge_size(flags);
	if (len == 0 || off + len < off) return -EINVAL;
	if (!(flags & (MAP_SHARED | MAP_PRIVATE))) return -EINVAL;
	/* memfd_secret's file, as Linux's secretmem_mmap: shared only, and locked
	 * (the memlock limit is checked below, as for MAP_LOCKED) */
	if (secret && !(flags & MAP_SHARED)) return -EINVAL;
	if (secret) flags |= MAP_LOCKED;
	/* MAP_SHARED_VALIDATE is MAP_SHARED that refuses a flag it does not know */
	if ((flags & (MAP_SHARED | MAP_PRIVATE)) == (MAP_SHARED | MAP_PRIVATE)) {
		if ((unsigned)flags & ~MAP_KNOWN_FLAGS) return -EOPNOTSUPP;
		flags &= ~MAP_PRIVATE;
	}
	if ((flags & MAP_FIXED) && (addr & (PAGE_SIZE - 1))) return -EINVAL;
	if (len >= USER_SPAN) return -ENOMEM;   /* more than all of user space; rounding must not wrap */
	/* mapped in larger units (hugetlbfs, MAP_HUGETLB): checked before anything is
	 * unmapped, so a refused MAP_FIXED leaves the old mapping (LTP hugemmap19),
	 * and one that is taken replaces nothing outside its range */
	if (align > PAGE_SIZE) {
		int here = flags & (MAP_FIXED | MAP_FIXED_NOREPLACE);
		if ((off & (align - 1)) || (here && (addr & (align - 1)))) return -EINVAL;
		len = (len + align - 1) & ~(align - 1);
	}
	process_t *p = task_current();
	long no = map_allowed(p, addr, len, prot, flags);
	if (no) return no;
	if ((flags & MAP_FIXED_NOREPLACE) && addr) flags |= MAP_FIXED;

	uint32_t vmflags = VM_USER;
	if (prot & PROT_READ)  vmflags |= VM_READ;
	if (prot & PROT_WRITE) vmflags |= VM_WRITE;
	if (prot & PROT_EXEC)  vmflags |= VM_EXEC;

	if (overcommit_refuses(len, prot, flags)) return -ENOMEM;
	if ((flags & MAP_ANONYMOUS) && mmap_wants_huge(prot, flags))
		return align == HUGE_1G_SIZE ? mmap_huge_1g(p, addr, len, prot, flags, vmflags)
		                             : mmap_huge_2m(p, addr, len, prot, flags, vmflags);

	len = (len + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
	long r = mmap_place(p, addr, len, prot, flags, fd, off, align, vmflags);
	if (r >= 0 && secret) mm_set_vflag(p, (uint64_t)r, len, VMA_SECRET | VMA_DONTDUMP, 1);
	return r;
}

/* mmap_generic's placing and mapping, past its checks */
static long mmap_place(process_t *p, uint64_t addr, size_t len, int prot, int flags, int fd,
                       uint64_t off, uint64_t align, uint32_t vmflags)
{
	uint64_t va;
	long pr = mmap_pick_va(p, addr, len, flags, off, align, &va);
	if (pr) return pr;
	/* a page left under the new one would be lost to its owner and to the allocator */
	if (flags & MAP_FIXED) vm_unmap_region(p, va, len);

	long r;
	if ((flags & MAP_ANONYMOUS) && !(flags & MAP_SHARED))
		r = mmap_anon(p, va, len, prot, flags, vmflags);
	else if (flags & MAP_ANONYMOUS)
		r = mmap_shared_anon(p, va, len, prot, flags, vmflags);
	else
		r = mmap_file(p, va, len, prot, flags, fd, off, vmflags);
	if (r >= 0 && (flags & MAP_ANONYMOUS) && (flags & MAP_POPULATE_) && !(flags & MAP_LOCKED) && !p->mlock_future)
		mm_prefault(p, va, len);
	/* MAP_LOCKED (or mlockall's MCL_FUTURE) on a file is mlock's work, as
	 * Linux: locked, then every page in (the limit was checked above). Only
	 * anonymous memory was ever locked: a locked file mapping could be
	 * reclaimed, and msync's MS_INVALIDATE could not refuse it (EBUSY). */
	if (r >= 0 && ((flags & MAP_LOCKED) || p->mlock_future)) {
		mm_set_locked(p, va, len, 1);
		mm_prefault(p, va, len);
	}
	return r;
}

/* Unmap a range and drop any VMA fully contained in it. */
/* [addr, addr+len) lies strictly inside one region: unmapping it splits that one */
static int munmap_splits(process_t *p, uint64_t addr, size_t len)
{
	int r = 0;
	uint64_t f = spin_lock_irq(&p->vm->fault_lock);
	for (vma_t *v = p->vm->vmas; v; v = v->next)
		if (v->vaddr < addr && addr + len < v->vaddr + v->size) { r = 1; break; }
	spin_unlock_irq(&p->vm->fault_lock, f);
	return r;
}

static long munmap_locked(process_t *p, uint64_t addr, size_t len)
{
	if (!len || (addr & (PAGE_SIZE - 1))) return -EINVAL;
	if (len >= USER_SPAN) return -EINVAL;
	len           = (len + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
	if (!access_ok((void *)addr, len)) return -EINVAL;   /* user range only */
	if (vma_range_sealed(p->vm, addr, addr + len)) return -EPERM;   /* mseal */
	/* a hole punched in the middle of one region makes two of it: at the
	 * vm.max_map_count limit that is ENOMEM and nothing is unmapped (Linux
	 * do_vmi_align_munmap; LTP munmap04) */
	if (p->vm && p->vm->map_count >= (uint32_t)vm_max_map_count && munmap_splits(p, addr, len)) return -ENOMEM;
	/* Drop the VMA coverage for exactly [addr, addr+len): trims VMAs the range
	 * partially overlaps and splits one it punches a hole in, not just the fully
	 * covered ones. A stale VMA left over a now-unmapped slice would otherwise
	 * win the fault lookup with the old region's permissions — glibc's malloc and
	 * ld.so unmap sub-ranges of larger reservations constantly. */
	vm_unmap_region(p, addr, len);
	return 0;
}

static long sys_munmap(uint64_t addr, size_t len)
{
	process_t *p = task_current();
	if (mutex_lock_killable(&p->vm->map_lock)) return -EINTR;
	long r = munmap_locked(p, addr, len);
	mutex_unlock(&p->vm->map_lock);
	return r;
}

/* One page of mprotect, decided and written under fault_lock: reclaim may turn
 * any present entry into a swap entry (kernel/mm/reclaim.c), and a page read
 * without the lock and mapped back after that would be mapped while freed.
 * 0: remapped, or out on swap; 1: nothing there. A page others hold (fork,
 * the file cache) stays read-only in a private mapping: the write fault copies. */
static int mprotect_pte(process_t *p, uint64_t va, uint32_t fl)
{
	int empty = 0;
	swap_test_race(p->vm, va);   /* test kernels: reclaim strikes here (PR_RANIX_TEST_HOOK) */
	uint64_t lf = spin_lock_irq(&p->vm->fault_lock);
	uint64_t pa = arch_vm_get_paddr(p->vm->root, va);
	if (pa) {
		page_t *pg = (fl & VM_WRITE) ? paddr_to_page(pa) : NULL;
		if (pg && pg->refcount > 1) {
			vma_t *m = vma_find_locked(p->vm, va);   /* fault_lock held */
			if (m && !(m->flags & VMA_SHARED)) fl &= ~(uint32_t)VM_WRITE;
		}
		if (fl & VM_WRITE) {   /* a shared copy's page goes writable through its first store */
			vma_t *m = vma_find_locked(p->vm, va);
			if (m && (m->flags & VMA_MKWRITE)) fl &= ~(uint32_t)VM_WRITE;
			/* the kernel's own page (vDSO) is never made writable in place */
			if (!(m && (m->flags & VMA_SHARED)) && vm_leaf_kernel_shared(p->vm, va))
				fl &= ~(uint32_t)VM_WRITE;
		}
		vm_map(p->vm, va, pa, fl);
	} else {
		uint64_t *pte = arch_pte_find(p->vm, va);
		empty = !(pte && swp_pte_is(*pte));
	}
	spin_unlock_irq(&p->vm->fault_lock, lf);
	return empty;
}

/* Map the fresh page pg at va if the entry is still empty. 0: something got
 * there first; the caller frees pg. */
static int mprotect_fill(process_t *p, uint64_t va, uint64_t pg, uint32_t fl)
{
	uint64_t lf = spin_lock_irq(&p->vm->fault_lock);
	uint64_t *pte = arch_pte_find(p->vm, va);
	int ok = !arch_vm_get_paddr(p->vm->root, va) && !(pte && swp_pte_is(*pte));
	if (ok) vm_map(p->vm, va, pg, fl);
	spin_unlock_irq(&p->vm->fault_lock, lf);
	return ok;
}

/* Change a range's protection. The PTEs are remapped and the covering VMAs'
 * flags are updated so the fault handler enforces the new protection (a write
 * to a now read-only page must fault). */
/* mprotect's refusals, decided before anything changes (fault_lock held):
 * what a mapping was refused at mmap time it cannot gain (EACCES), and a region
 * the range only partly covers is split, not at vm.max_map_count (ENOMEM,
 * Linux split_vma) */
static long mprotect_refused_locked(process_t *p, uint64_t addr, size_t len, int prot)
{
	uint32_t never = ((prot & PROT_WRITE) ? VMA_NOWRITE : 0) | ((prot & PROT_EXEC) ? VMA_NOEXEC : 0);
	int full = p->vm->map_count >= (uint32_t)vm_max_map_count;
	for (vma_t *v = vma_first_after_locked(p->vm, addr); v && v->vaddr < addr + len; v = v->next)
		if (v->flags & VMA_SEALED) return -EPERM;   /* mseal, before anything else (Linux) */
	for (vma_t *v = vma_first_after_locked(p->vm, addr); v && v->vaddr < addr + len; v = v->next) {
		if (v->flags & never) return -EACCES;
		if (full && (v->vaddr < addr || v->vaddr + v->size > addr + len)) return -ENOMEM;
	}
	return 0;
}

static long sys_mprotect(uint64_t addr, size_t len, int prot)
{
	if (addr & (PAGE_SIZE - 1)) return -EINVAL;
	if (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC | 0x03000000 /* GROWSDOWN/UP */)) return -EINVAL;
	if (len == 0) return 0;
	process_t *p = task_current();
	if (len >= USER_SPAN) return -ENOMEM;
	len  = (len + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
	if (!access_ok((void *)addr, len)) return -EINVAL;   /* user range only */

	/* JITs (V8, the JVM, LuaJIT) need W+X by default, as on Linux. A process
	 * that wants W^X opts in with prctl(PR_SET_MDWE) and keeps it across exec. */
	if (task_current()->mdwe && (prot & PROT_WRITE) && (prot & PROT_EXEC))
		return -EACCES;

	uint32_t vmflags = VM_USER;
	if (prot & PROT_READ)  vmflags |= VM_READ;
	if (prot & PROT_WRITE) vmflags |= VM_WRITE;
	if (prot & PROT_EXEC)  vmflags |= VM_EXEC;

	/* Update VMA permissions BEFORE touching the PTEs, under the space's
	 * fault_lock. With the VMA list shared across threads, a sibling faulting
	 * mid-mprotect must observe the new protection — if it saw the old (still
	 * readable) flags after the page was unmapped, the fault handler would
	 * demand-fault a fresh zero page into a region being made PROT_NONE. Doing
	 * the flag update first means a racing fault either reads the still-mapped
	 * page (benign, about to change) or sees the new prot and is denied. Split
	 * any VMA the range only partially covers so the new prot applies to exactly
	 * [addr, addr+len) — applying it to the whole VMA would e.g. strip write from
	 * a binary's data segment when ld.so makes its small RELRO sub-region RO. */
	uint32_t vmaflags = VMA_USER;
	if (prot & PROT_READ)  vmaflags |= VMA_READ;
	if (prot & PROT_WRITE) vmaflags |= VMA_WRITE;
	if (prot & PROT_EXEC)  vmaflags |= VMA_EXEC;
	uint64_t vf = spin_lock_irq(&p->vm->fault_lock);
	long refuse = mprotect_refused_locked(p, addr, len, prot);
	if (refuse) { spin_unlock_irq(&p->vm->fault_lock, vf); return refuse; }
	/* the VMAs in the range, in address order from the first ending past addr
	 * (a split's right piece starts at the range's end and stops the walk) */
	for (vma_t *v = vma_first_after_locked(p->vm, addr); v && v->vaddr < addr + len; v = v->next) {
		uint64_t vstart = v->vaddr, vend = v->vaddr + v->size;
		uint64_t lo = addr > vstart ? addr : vstart;
		uint64_t hi = (addr + len) < vend ? (addr + len) : vend;
		/* only the protection changes: mlock, MADV_DONTFORK/WIPEONFORK/DONTDUMP
		 * and the rest stay (they were dropped, so an mlocked range was
		 * unlocked by an mprotect) */
		uint32_t newf = vmaflags | (v->flags & ~(uint32_t)(VMA_READ | VMA_WRITE | VMA_EXEC));
		if (vstart == lo && vend == hi) v->flags = newf;      /* whole VMA */
		else vma_split_locked(p->vm, v, lo, hi, newf);        /* carve out the middle */
	}
	vma_merge_locked(p->vm, addr, addr + len);   /* back to alike neighbours: one again */
	spin_unlock_irq(&p->vm->fault_lock, vf);

	/* PTEs are updated after the VMA flags are already published, one page at
	 * a time under fault_lock (mprotect_pte; vm_unmap takes it itself).
	 * A sibling faulting in the gap sees the new VMA prot: if the page is still
	 * mapped a read just succeeds, and once it is unmapped the PROT_NONE VMA
	 * denies the refault — never a fresh zero page into a protected region. */
	for (uint64_t va = addr; va < addr + len; va += PAGE_SIZE) {
		if (prot == 0 && arch_vm_get_paddr(p->vm->root, va)) { vm_unmap(p->vm, va); continue; }
		if (prot == 0 ? swap_pte_at(p->vm, va) : mprotect_pte(p, va, vmflags) == 0)
			continue;   /* remapped, or out on swap: it comes back with the VMA's new protection */
		{
			/* An untouched anonymous page faults in with the VMA's new
			 * protection, so skip the rest of that VMA instead of filling it. */
			/* the VMA here, found in the tree under fault_lock and copied out (the
			 * list was walked from its head, unlocked: a sibling's munmap could
			 * free what it read, and 20000 mappings made each call 0.1 ms) */
			uint64_t mf = spin_lock_irq(&p->vm->fault_lock);
			vma_t *mv = vma_find_locked(p->vm, va);
			uint64_t m_end = mv ? mv->vaddr + mv->size : 0;
			spin_unlock_irq(&p->vm->fault_lock, mf);
			/* nothing there: refuse, or this fills all of an address range with pages */
			if (!mv) { arch_tlb_flush_range(p->vm, addr, addr + len); return -ENOMEM; }
			if (prot == 0) continue;
			/* An absent page is never filled here: it faults in later with
			 * the new protection, from the file for a file's page (a zero
			 * page there hid the file's data: LTP mremap06 read 0 from a page
			 * mprotect had made read-only), a zero page for anonymous memory,
			 * charged to whoever touches it. Filling the range committed all
			 * of a PROT_NONE reservation the moment it was opened up. The rest
			 * of the region may still hold pages to reprotect, file or not. */
			uint64_t end = m_end < addr + len ? m_end : addr + len;
			for (uint64_t x = va + PAGE_SIZE; x < end; x += PAGE_SIZE) {
				if ((end - x) > (1UL << 30)) break;   /* huge reservation: assume untouched */
				mprotect_pte(p, x, vmflags);
			}
			va = end - PAGE_SIZE;
		}
	}

	/* vm_map only flushed the local TLB; a sibling thread on another CPU keeps a
	 * stale (e.g. still-writable) entry for the reprotected range. Shoot them
	 * down so the new protection takes effect everywhere. */
	arch_tlb_flush_range(p->vm, addr, addr + len);

	return 0;
}

#define MADV_NORMAL     0
#define MADV_RANDOM     1
#define MADV_SEQUENTIAL 2
#define MADV_WILLNEED   3
#define MADV_DONTNEED   4
#define MADV_FREE       8
#define MADV_HUGEPAGE   14
#define MADV_COLD       20
#define MADV_PAGEOUT    21
#define MADV_NOHUGEPAGE 15
#define MADV_REMOVE     9
#define MADV_DONTFORK   10
#define MADV_DOFORK     11
#define MADV_MERGEABLE  12
#define MADV_UNMERGEABLE 13
#define MADV_DONTDUMP   16
#define MADV_DODUMP     17
#define MADV_WIPEONFORK 18
#define MADV_KEEPONFORK 19
#define MADV_POPULATE_READ  22
#define MADV_POPULATE_WRITE 23
#define MADV_DONTNEED_LOCKED 24
#define MADV_COLLAPSE   25

/* Transparent hugepages: collapse a 2 MB-aligned span of sole-owned, fully
 * present anonymous 4K pages into one 2 MB block, preserving contents. Shared
 * (post-fork) or partly-unmapped spans are skipped. Reuses the 2 MB block
 * machinery, so the result COW-splits/unmaps/frees like any hugepage. */
/* The span [va, va + 2 MB) lies in one private, writable, anonymous mapping:
 * the vm_map flags of its pages, else 0. fault_lock held: the mapping and its
 * protection are as they are now. */
static uint32_t thp_span_locked(process_t *p, uint64_t va)
{
	vma_t *v = vma_find_locked(p->vm, va);
	if (!v || va + HUGE_PAGE_SIZE > v->vaddr + v->size ||
	    !(v->flags & VMA_ANON) || !(v->flags & VMA_WRITE) || (v->flags & VMA_SHARED)) return 0;
	return VM_USER | VM_READ | VM_WRITE | (v->flags & VMA_EXEC ? VM_EXEC : 0);
}

/* First half of a collapse: every page of the span read-only, with the entry
 * each got in pte[]. A thread that writes to one meanwhile faults and makes its
 * entry writable again, which the second half sees. Returns how many it did: it
 * stops at one that is absent, out on swap or shared (the ones before it go
 * writable at the next write). */
static int thp_freeze(process_t *p, uint64_t va, uint64_t *pte)
{
	uint64_t lf = spin_lock_irq(&p->vm->fault_lock);
	uint32_t flags = thp_span_locked(p, va);
	int n = 0;
	for (; flags && n < 512; n++) {
		uint64_t v = va + (uint64_t)n * PAGE_SIZE, pa = arch_vm_get_paddr(p->vm->root, v);
		page_t *pg = pa ? paddr_to_page(pa) : NULL;
		if (!pg || pg->refcount != 1 || vm_map(p->vm, v, pa, flags & ~VM_WRITE) != 0) break;
		pte[n] = *arch_pte_find(p->vm, v);
	}
	spin_unlock_irq(&p->vm->fault_lock, lf);
	return n;
}

static void thp_collapse(process_t *p, uint64_t va)
{
	uint64_t *pte = kmalloc(2 * 512 * sizeof(uint64_t));
	if (!pte) return;
	uint64_t *old = pte + 512;
	/* The pages are copied only when no CPU can write to them any more: the
	 * other threads of the process keep running, and a store through a stale
	 * translation, made after its page was copied, was lost. */
	int frozen = thp_freeze(p, va, pte);
	if (frozen) arch_tlb_flush_range(p->vm, va, va + HUGE_PAGE_SIZE);
	if (frozen < 512 || cgroup_charge_mem(p->vm, p->cgroup, HUGE_PAGE_SIZE) != 0) { kfree(pte); return; }
	void *blk = buddy_alloc(9);   /* 2 MB */
	int ok = blk != NULL;
	swap_test_race(p->vm, va);   /* test kernels: reclaim strikes here (PR_RANIX_TEST_HOOK) */
	/* Check, copy and replace under fault_lock: what is no longer as it was
	 * frozen has been written, unmapped, shared or swapped out since. The old
	 * pages go once the TLBs are flushed. */
	uint64_t lf = spin_lock_irq(&p->vm->fault_lock);
	uint32_t flags = thp_span_locked(p, va);
	ok = ok && flags;
	for (int j = 0; ok && j < 512; j++) {
		uint64_t *e = arch_pte_find(p->vm, va + (uint64_t)j * PAGE_SIZE);
		old[j] = arch_vm_get_paddr(p->vm->root, va + (uint64_t)j * PAGE_SIZE);
		page_t *pg = e && *e == pte[j] && old[j] ? paddr_to_page(old[j]) : NULL;
		ok = pg && pg->refcount == 1;
		if (ok)
			memcpy((void *)PHYS_TO_VIRT((uint64_t)blk + (uint64_t)j * PAGE_SIZE),
			       (void *)PHYS_TO_VIRT(old[j]), PAGE_SIZE);
	}
	/* empty the leaf entries (each drops from this CPU's TLB), then the 2 MB
	 * entry replaces their table, which vm_map_huge frees */
	for (int j = 0; ok && j < 512; j++) {
		uint64_t v = va + (uint64_t)j * PAGE_SIZE;
		arch_pte_set(p->vm, v, arch_pte_find(p->vm, v), 0);
	}
	if (ok && vm_map_huge(p->vm, va, (uint64_t)blk, flags) != 0) {
		for (int j = 0; j < 512; j++)            /* no 2 MB entry: the pages go back */
			vm_map(p->vm, va + (uint64_t)j * PAGE_SIZE, old[j], flags);
		ok = 0;
	}
	spin_unlock_irq(&p->vm->fault_lock, lf);
	if (!ok) {
		if (blk) buddy_free((uint64_t)blk, 9);
		cgroup_uncharge_mem(p->vm, HUGE_PAGE_SIZE);
		kfree(pte);
		return;
	}
	arch_tlb_flush_range(p->vm, va, va + HUGE_PAGE_SIZE);
	for (int j = 0; j < 512; j++)
		user_page_unmapped(p->vm, old[j]);
	kfree(pte);
}

/* Locate the anonymous VMA covering [va, va+PAGE_SIZE). Huge VMAs are excluded:
 * they are eagerly populated and never carry a 4K demand-fault path, so the
 * per-page prefault/drop helpers must leave them alone. *end (if asked) is where
 * the VMA holding va ends, anonymous or not. */
static uint32_t anon_vma_at(process_t *p, uint64_t va, uint64_t *end)
{
	uint32_t r = 0;
	uint64_t cf = spin_lock_irq(&p->vm->fault_lock);   /* siblings unmap concurrently */
	for (vma_t *v = p->vm->vmas; v; v = v->next) {
		if (va < v->vaddr || va >= v->vaddr + v->size) continue;
		if ((v->flags & VMA_ANON) && !(v->flags & (VMA_HUGE | VMA_HUGE_1G))) r = v->flags;
		if (end) *end = v->vaddr + v->size;
		break;
	}
	spin_unlock_irq(&p->vm->fault_lock, cf);
	return r;
}

/* Is va in a file-backed mapping (not PROT_NONE)? mlock faults those pages in
 * through the ordinary fault path: mapped lazily since c1057, a locked file
 * range was never read, and mincore said its pages were not in memory (LTP
 * mincore02, which passed before). */
static int file_vma_at(process_t *p, uint64_t va)
{
	int r = 0;
	uint64_t cf = spin_lock_irq(&p->vm->fault_lock);
	for (vma_t *v = p->vm->vmas; v; v = v->next) {
		if (va < v->vaddr || va >= v->vaddr + v->size) continue;
		r = v->file && !(v->flags & VMA_ANON) && (v->flags & (VMA_READ | VMA_WRITE | VMA_EXEC));
		break;
	}
	spin_unlock_irq(&p->vm->fault_lock, cf);
	return r;
}

/* Last page before the next VMA above va, for a caller's va += PAGE_SIZE: a range
 * of empty address space must not be walked page by page. No VMA above: stops
 * the caller by landing past every user address. */
static uint64_t vma_next_after(process_t *p, uint64_t va)
{
	uint64_t next = (uint64_t)-1 & ~(uint64_t)(PAGE_SIZE - 1);
	uint64_t cf = spin_lock_irq(&p->vm->fault_lock);
	for (vma_t *v = p->vm->vmas; v; v = v->next) {
		if (v->vaddr > va && v->vaddr < next) next = v->vaddr;
		else if (v->vaddr <= va && v->vaddr + v->size > va && v->vaddr + v->size < next)
			next = v->vaddr + v->size;
	}
	spin_unlock_irq(&p->vm->fault_lock, cf);
	return next - PAGE_SIZE;
}

/* Prefault every absent page of an anonymous range with a zero page carrying
 * the VMA's permissions — the work mlock and MAP_POPULATE want done up front so
 * a later touch never faults. Best-effort: a dry buddy just stops early. Each
 * page is charged as it comes, so the task's resident size is what the OOM
 * killer weighs while this runs, and a fatal signal (that killer's) ends it. */
static void mm_fill(process_t *p, uint64_t addr, size_t len, int zero_fill);
static void mm_prefault(process_t *p, uint64_t addr, size_t len) { mm_fill(p, addr, len, 1); }

/* MADV_WILLNEED, as Linux's madvise_willneed: what is on swap or in a file is
 * read in, but an anonymous page never touched stays a promise; a hint is not
 * a request for memory */
static void mm_willneed(process_t *p, uint64_t addr, size_t len) { mm_fill(p, addr, len, 0); }

static void mm_fill(process_t *p, uint64_t addr, size_t len, int zero_fill)
{
	uint64_t start = addr & ~(uint64_t)(PAGE_SIZE - 1);
	uint64_t end   = (addr + len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
	for (uint64_t va = start; va < end; va += PAGE_SIZE) {
		if (((va - start) >> PAGE_SHIFT & 511) == 511) {
			cond_resched();
			if (fatal_signal_pending(p)) return;
		}
		uint32_t vfl = anon_vma_at(p, va, NULL);
		if (!vfl && file_vma_at(p, va)) {   /* a file's page: the fault path reads it */
			if (!arch_vm_get_paddr(p->vm->root, va)) vm_handle_fault_irq(va, 0, 1);
			continue;
		}
		if (!vfl) { va = vma_next_after(p, va); continue; }
		if (!(vfl & (VMA_READ | VMA_WRITE | VMA_EXEC))) continue;   /* PROT_NONE; write implies read */
		if (arch_vm_get_paddr(p->vm->root, va)) continue;
		if (swap_fault_at(p->vm, va, 0) != 0) continue;   /* was out on swap: read back in */
		if (!zero_fill) continue;
		if (cgroup_charge_mem(p->vm, p->cgroup, PAGE_SIZE) != 0) return;
		void *pg = mm_alloc_page_oom(va);
		if (!pg) { cgroup_uncharge_mem(p->vm, PAGE_SIZE); return; }
		memset((void *)PHYS_TO_VIRT(pg), 0, PAGE_SIZE);
		if (!(vfl & VMA_SHARED)) anon_page_mark((uint64_t)pg);
		uint32_t mf = VM_USER | VM_READ;
		if (vfl & VMA_WRITE) mf |= VM_WRITE;
		if (vfl & VMA_EXEC)  mf |= VM_EXEC;
		if (!mprotect_fill(p, va, (uint64_t)pg, mf)) { buddy_free((uint64_t)pg, 0); cgroup_uncharge_mem(p->vm, PAGE_SIZE); }   /* a sibling filled it */
	}
}

/* Drop the present pages of a private anonymous range (MADV_DONTNEED / MADV_FREE).
 * The pages are freed, which reverses the charge; the next access demand-faults a
 * fresh zero page (vm_handle_fault). Shared anon is left intact — its pages back
 * other mappings — matching MADV_DONTNEED's no-op on MAP_SHARED. Reclaim only
 * swaps, it does not throw clean pages away, so MADV_FREE drops eagerly rather
 * than lazily; a re-read still reads as zero, a permitted MADV_FREE outcome.
 * Pages out on swap are dropped too (vm_unmap frees their slots). */
static void mm_drop(process_t *p, uint64_t addr, size_t len)
{
	uint64_t start = addr & ~(uint64_t)(PAGE_SIZE - 1);
	uint64_t end   = (addr + len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
	/* a VMA at a time, and only its populated page tables (unmap_span): V8
	 * drops gigabytes of mostly empty reservation in one call */
	for (uint64_t va = start; va < end; ) {
		uint64_t vend = 0;
		uint32_t vfl = anon_vma_at(p, va, &vend);
		if (!vfl) { va = vma_next_after(p, va) + PAGE_SIZE; continue; }
		uint64_t hi = vend < end ? vend : end;
		if (!(vfl & VMA_SHARED)) unmap_span(p, va, hi);
		va = hi;
	}
}

/* One memory node: any policy places pages where they would go anyway, so setting
 * one only needs validating. libnuma reads the node mask through these. */
#define MPOL_MAX 7
static long sys_mbind(int mode)
{
	return (mode < 0 || (mode & 0xFFFF) >= MPOL_MAX) ? -22 : 0;
}

static long sys_set_mempolicy(int mode)
{
	return (mode < 0 || (mode & 0xFFFF) >= MPOL_MAX) ? -22 : 0;
}

#define MPOL_F_NODE          1
#define MPOL_F_ADDR          2
#define MPOL_F_MEMS_ALLOWED  4
static long sys_get_mempolicy(int *mode, unsigned long *nmask, unsigned long maxnode, unsigned long flags)
{
	if (flags & ~(unsigned long)(MPOL_F_NODE | MPOL_F_ADDR | MPOL_F_MEMS_ALLOWED)) return -EINVAL;
	if (nmask && maxnode == 0) return -EINVAL;
	if (mode) {
		int m = 0;
		if (copy_to_user(mode, &m, sizeof(m)) != 0) return -EFAULT;
	}
	if (nmask) {
		unsigned long words = (maxnode - 1) / (8 * sizeof(unsigned long)) + 1;
		if (words > 128) words = 128;
		for (unsigned long i = 0; i < words; i++) {
			unsigned long v = (i == 0 && (flags & MPOL_F_MEMS_ALLOWED)) ? 1 : 0;
			if (copy_to_user(nmask + i, &v, sizeof(v)) != 0) return -EFAULT;
		}
	}
	return 0;
}

/* MADV_COLD/MADV_PAGEOUT act on reclaimable memory: a locked or huge-page
 * VMA in the range is EINVAL, as Linux (can_madv_lru_vma). */
static long mm_lru_check(vm_space_t *vs, uint64_t addr, size_t len)
{
	long r = vs->locked_all ? -EINVAL : 0;
	uint64_t cf = spin_lock_irq(&vs->fault_lock);
	for (vma_t *v = vs->vmas; v; v = v->next)
		if (v->vaddr < addr + len && v->vaddr + v->size > addr &&
		    (v->flags & (VMA_LOCKED | VMA_HUGE | VMA_HUGE_1G)))
			r = -EINVAL;
	spin_unlock_irq(&vs->fault_lock, cf);
	return r;
}

static void mm_set_vflag(process_t *p, uint64_t addr, size_t len, uint32_t flag, int on);

/* What Linux's madvise checks on each VMA of the range before acting
 * (madvise_dontneed_free_valid_vma, madvise_remove): DONTNEED and FREE skip
 * nothing locked (EINVAL), FREE takes private anonymous memory only, REMOVE
 * needs a shared mapping of a file it may write (EINVAL locked or no file,
 * EACCES else), WIPEONFORK takes private anonymous memory only. Ranix dropped
 * the pages of a locked range and took FREE on a file (LTP madvise02). */
static long madv_vma_check(process_t *p, uint64_t addr, uint64_t end, int advice)
{
	/* after mlockall the heap and stack, which have no VMA, are locked too */
	long r = p->vm->locked_all && (advice == MADV_DONTNEED || advice == MADV_FREE || advice == MADV_REMOVE)
	         ? -EINVAL : 0;
	uint64_t cf = spin_lock_irq(&p->vm->fault_lock);
	for (vma_t *v = p->vm->vmas; v && !r; v = v->next) {
		if (v->vaddr >= end || v->vaddr + v->size <= addr) continue;
		uint32_t fl = v->flags;
		if ((advice == MADV_DONTNEED || advice == MADV_FREE || advice == MADV_REMOVE) && (fl & VMA_LOCKED))
			r = -EINVAL;
		else if (advice == MADV_FREE && (!(fl & VMA_ANON) || (fl & VMA_SHARED)))
			r = -EINVAL;
		else if (advice == MADV_REMOVE && (fl & VMA_ANON) && !(fl & VMA_SHARED))
			r = -EINVAL;   /* no file behind it */
		else if (advice == MADV_REMOVE && (!(fl & VMA_SHARED) || (fl & VMA_NOWRITE)))
			r = -EACCES;
		else if (advice == MADV_WIPEONFORK && (!(fl & VMA_ANON) || (fl & VMA_SHARED)))
			r = -EINVAL;
	}
	spin_unlock_irq(&p->vm->fault_lock, cf);
	return r;
}

/* MADV_REMOVE: punch the range out of the file behind each VMA (as fallocate
 * PUNCH_HOLE|KEEP_SIZE), so it reads zeros through every mapping and the file;
 * a filesystem that cannot punch holes says EOPNOTSUPP, as do Ranix's shared
 * anonymous and eagerly copied mappings, which have no file to punch here. */
static long madv_remove(process_t *p, uint64_t addr, uint64_t end)
{
	for (uint64_t cur = addr; cur < end; ) {
		vfs_file_t *f = NULL;
		uint64_t off = 0, stop = end;
		int in_vma = 0;
		uint64_t cf = spin_lock_irq(&p->vm->fault_lock);
		for (vma_t *v = p->vm->vmas; v; v = v->next) {
			if (v->vaddr > cur && v->vaddr < stop) stop = v->vaddr;
			if (cur < v->vaddr || cur >= v->vaddr + v->size) continue;
			in_vma = 1;
			if (v->file && v->file->inode) {
				f = v->file;   /* held past the lock: the punch can sleep */
				atomic_fetch_add32((volatile uint32_t *)&f->refcount, 1);
				off = v->pgoff + (cur - v->vaddr);
			}
			if (v->vaddr + v->size < stop) stop = v->vaddr + v->size;
			break;
		}
		spin_unlock_irq(&p->vm->fault_lock, cf);
		if (!in_vma) {
			if (range_mapped(p->vm, cur, cur + PAGE_SIZE)) return -EINVAL;   /* the heap or stack (no VMA): anonymous, no file */
			cur = stop;   /* a hole: sys_madvise says so at the end */
			continue;
		}
		if (!f) return -EOPNOTSUPP;
		vfs_inode_t *in = f->inode;
		long r = in->fops && in->fops->punch_hole ? in->fops->punch_hole(in, off, stop - cur) : -EOPNOTSUPP;
		fput(f);
		if (r) return r;
		cur = stop;
	}
	return 0;
}

/* mseal(2), Linux 6.10: seal [addr, addr + len) so that its mappings can no
 * longer be unmapped, moved, resized, reprotected or replaced (munmap,
 * mremap, mprotect, pkey_mprotect, mmap MAP_FIXED: EPERM), nor their read-only
 * private contents discarded by madvise. A seal lasts as long as the mapping,
 * is kept across fork and goes with exec. flags is reserved (EINVAL); addr must
 * be page-aligned (EINVAL) and the whole range mapped, without gaps (ENOMEM);
 * nothing is sealed then. Sealing what is sealed already is no error. The heap
 * (brk) is no mapping of its own in Ranix and cannot be sealed: ENOMEM. */
#ifdef SYS_ARCH_MSEAL   /* 64-bit only, as Linux: a 32-bit task has no mseal */
static long sys_mseal(uint64_t addr, size_t len, unsigned long flags)
{
	if (flags || (addr & (PAGE_SIZE - 1))) return -EINVAL;
	uint64_t span = ((uint64_t)len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
	if (len && !span) return -EINVAL;
	if (addr + span < addr) return -EINVAL;
	if (!span) return 0;
	if (!access_ok((void *)addr, span)) return -ENOMEM;
	process_t *p = task_current();
	uint64_t end = addr + span;
	uint64_t f = spin_lock_irq(&p->vm->fault_lock);
	/* covered from addr to end without a gap; a piece split off at either end
	 * counts against vm.max_map_count */
	uint64_t at = addr;
	int splits = 0;
	for (vma_t *v = vma_first_after_locked(p->vm, addr); v && v->vaddr < end && at < end; v = v->next) {
		if (v->vaddr > at) break;
		if (!(v->flags & VMA_SEALED)) splits += (v->vaddr < addr) + (v->vaddr + v->size > end);
		at = v->vaddr + v->size;
	}
	long r = at < end ? -ENOMEM :
	         p->vm->map_count + (uint32_t)splits > (uint32_t)vm_max_map_count ? -ENOMEM : 0;
	for (vma_t *v = vma_first_after_locked(p->vm, addr); !r && v && v->vaddr < end; v = v->next) {
		if (v->flags & VMA_SEALED) continue;
		uint64_t lo = addr > v->vaddr ? addr : v->vaddr;
		uint64_t hi = end < v->vaddr + v->size ? end : v->vaddr + v->size;
		if (lo == v->vaddr && hi == v->vaddr + v->size) v->flags |= VMA_SEALED;
		else vma_split_locked(p->vm, v, lo, hi, v->flags | VMA_SEALED);
	}
	if (!r) vma_merge_locked(p->vm, addr, end);
	spin_unlock_irq(&p->vm->fault_lock, f);
	return r;
}
#endif

/* An advice that throws away the contents of sealed read-only private memory
 * (a sealed read-only anonymous page would come back zero) is EPERM, as Linux
 * 6.12's can_modify_vma_madv: writable or shared memory may still be
 * discarded, since a store could change it anyway. */
static int madv_sealed_discard(vm_space_t *vs, uint64_t lo, uint64_t hi, int advice)
{
	switch (advice) {
	case MADV_DONTNEED: case MADV_FREE: case MADV_DONTNEED_LOCKED: case MADV_REMOVE:
	case MADV_DONTFORK: case MADV_WIPEONFORK:
		break;
	default:
		return 0;
	}
	int refuse = 0;
	uint64_t f = spin_lock_irq(&vs->fault_lock);
	for (vma_t *v = vma_first_after_locked(vs, lo); v && v->vaddr < hi && !refuse; v = v->next)
		refuse = (v->flags & VMA_SEALED) && !(v->flags & (VMA_WRITE | VMA_SHARED));
	spin_unlock_irq(&vs->fault_lock, f);
	return refuse;
}

static long madvise_mapped(process_t *p, uint64_t addr, size_t len, int advice);

static long sys_madvise(uint64_t addr, size_t len, int advice)
{
	process_t *p = task_current();
	if (addr & (PAGE_SIZE - 1)) return -EINVAL;
	if (len >= USER_SPAN || !access_ok((void *)addr, len)) return -ENOMEM;
	switch (advice) {   /* Linux's madvise_behavior_valid, without KSM */
	case MADV_NORMAL: case MADV_RANDOM: case MADV_SEQUENTIAL: case MADV_WILLNEED:
	case MADV_DONTNEED: case MADV_FREE: case MADV_REMOVE: case MADV_DONTFORK: case MADV_DOFORK:
	case MADV_WIPEONFORK: case MADV_KEEPONFORK: case MADV_HUGEPAGE: case MADV_NOHUGEPAGE:
	case MADV_DONTDUMP: case MADV_DODUMP: case MADV_COLD: case MADV_PAGEOUT: case MADV_POPULATE_READ:
	case MADV_POPULATE_WRITE: case MADV_DONTNEED_LOCKED: case MADV_COLLAPSE:
		break;
	default:
		return -EINVAL;   /* MERGEABLE/UNMERGEABLE (no KSM), or unknown */
	}
	uint64_t end = addr + ((len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1));
	if (end == addr) return 0;
	/* what is mapped in the range is judged and advised; a hole in it makes the
	 * answer ENOMEM only then (Linux's madvise_walk_vmas) */
	int hole = !range_mapped(p->vm, addr, end);
	if (madv_sealed_discard(p->vm, addr, end, advice)) return -EPERM;
	long r = madv_vma_check(p, addr, end, advice);
	if (!r) r = madvise_mapped(p, addr, len, advice);
	return !r && hole ? -ENOMEM : r;
}

static long madvise_mapped(process_t *p, uint64_t addr, size_t len, int advice)
{
	uint64_t end = addr + ((len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1));
	switch (advice) {
	case MADV_HUGEPAGE: {
		uint64_t start = (addr + HUGE_PAGE_SIZE - 1) & HUGE_PAGE_MASK;
		uint64_t end   = (addr + len) & HUGE_PAGE_MASK;
		for (uint64_t va = start; va < end; va += HUGE_PAGE_SIZE)
			thp_collapse(p, va);
		return 0;
	}
	case MADV_WILLNEED:        mm_willneed(p, addr, len); return 0;
	case MADV_COLD:            return mm_lru_check(p->vm, addr, len);   /* no LRU lists: a hint */
	case MADV_PAGEOUT: {
		long r = mm_lru_check(p->vm, addr, len);
		if (r == 0) swap_pageout(p->vm, addr, addr + ((len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1)));
		return r;
	}
	case MADV_DONTNEED:
	case MADV_FREE:            mm_drop(p, addr, len);     return 0;
	case MADV_DONTNEED_LOCKED: mm_drop(p, addr, len);     return 0;   /* locked too, by request */
	case MADV_REMOVE:          return madv_remove(p, addr, end);
	case MADV_DONTFORK:
	case MADV_DOFORK:
	case MADV_WIPEONFORK:
	case MADV_KEEPONFORK: {
		int wipe = advice == MADV_WIPEONFORK || advice == MADV_KEEPONFORK;
		uint64_t span = (len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
		mm_set_vflag(p, addr, span, wipe ? VMA_WIPEONFORK : VMA_DONTFORK,
		             advice == MADV_DONTFORK || advice == MADV_WIPEONFORK);
		return 0;
	}
	case MADV_DONTDUMP:
	case MADV_DODUMP:   /* the core dump leaves the range out, or takes it back */
		mm_set_vflag(p, addr, (len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1), VMA_DONTDUMP,
		             advice == MADV_DONTDUMP);
		return 0;
	case MADV_NORMAL: case MADV_RANDOM: case MADV_SEQUENTIAL: case MADV_NOHUGEPAGE:
	case MADV_POPULATE_READ: case MADV_POPULATE_WRITE:
	case MADV_COLLAPSE:
		return 0;   /* advisory here, or not modelled: no effect */
	default:
		return -EINVAL;   /* as Linux: advice it does not know */
	}
}

/* ── process_madvise(pidfd, iovec, vlen, advice, flags) ──────────────────────
 * Linux's madvise over a list of ranges, on the process a pidfd names: a
 * memory manager (Android's lmkd, systemd-oomd helpers) tells another
 * process's idle memory to go cold or out to swap. Linux's checks, in its
 * order: flags EINVAL; the iovec array as import_iovec (EINVAL, EFAULT); the
 * pidfd (EBADF, ESRCH once the process is gone); ptrace read access to the
 * target (EACCES, mm_access's answer). Then, only when the target is another
 * address space: just the advice that cannot harm it (COLD, PAGEOUT,
 * WILLNEED, COLLAPSE), else EINVAL, and CAP_SYS_NICE, else EPERM. On the
 * caller's own address space any madvise advice is taken. Returns the bytes
 * advised before the first range that failed, or that range's error. */
static int madv_remote_ok(int advice)
{
	return advice == MADV_COLD || advice == MADV_PAGEOUT || advice == MADV_WILLNEED ||
	       advice == MADV_COLLAPSE;
}

/* One range of another process: what sys_madvise does for these four. Its
 * WILLNEED reads back what is out on swap (Linux's swapin readahead); faulting
 * fresh pages in belongs to the target's own faults. */
static long madv_remote(vm_space_t *vs, uint64_t addr, size_t len, int advice)
{
	if (addr & (PAGE_SIZE - 1)) return -EINVAL;
	if (len >= USER_SPAN || addr >= USER_SPAN - len) return -ENOMEM;
	uint64_t end = addr + ((len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1));
	if (end == addr) return 0;
	if (!range_mapped(vs, addr, end)) return -ENOMEM;
	long r = 0;
	switch (advice) {
	case MADV_COLD:     r = mm_lru_check(vs, addr, len); break;
	case MADV_PAGEOUT:  r = mm_lru_check(vs, addr, len); if (!r) swap_pageout(vs, addr, end); break;
	case MADV_WILLNEED:
		for (uint64_t va = addr; va < end; va += PAGE_SIZE) swap_fault_at(vs, va, 0);
		break;
	default:            break;   /* COLLAPSE: not modelled, as for the caller's own */
	}
	return r;
}

/* The process a pidfd names, held (proc_put); -EBADF for no pidfd, -ESRCH
 * once it has exited or its pid names a later process */
static process_t *pidfd_task(int pidfd, long *err)
{
	vfs_file_t *f = fget(task_current()->fds, pidfd);
	if (!f) { *err = -EBADF; return NULL; }
	process_t *t = NULL;
	if (!f->inode || f->inode->fops != &pidfd_fops || !f->inode->priv) *err = -EBADF;
	else {
		t = proc_get((pid_t)(uint64_t)f->inode->priv);
		if (t && (t->start_tick > f->inode->ino || t->state == PROC_ZOMBIE || t->state == PROC_DEAD)) {
			proc_put(t);
			t = NULL;
		}
		if (!t) *err = -ESRCH;
	}
	fput(f);
	return t;
}

static long sys_process_madvise(int pidfd, const iovec_t *vec, unsigned long vlen, int advice, unsigned int flags)
{
	if (flags) return -EINVAL;
	long err = pvm_check(vec, vlen);
	if (err) return err;
	process_t *t = pidfd_task(pidfd, &err);
	if (!t) return err;
	int may = ptrace_may_access(t);
	vm_space_t *vs = may ? proc_get_vm((pid_t)t->pid) : NULL;
	if (!vs) err = may ? -ESRCH : -EACCES;
	proc_put(t);
	if (!vs) return err;
	int self = vs == task_current()->vm;
	if (!self && !madv_remote_ok(advice)) err = -EINVAL;
	else if (!self && !capable_task(task_current(), CAP_SYS_NICE)) err = -EPERM;
	long done = 0;
	for (unsigned long i = 0; i < vlen && !err; i++) {
		iovec_t v;
		if (pvm_iov(vec, i, &v)) { err = -EFAULT; break; }
		err = self ? sys_madvise((uint64_t)v.iov_base, v.iov_len, advice)
		           : madv_remote(vs, (uint64_t)v.iov_base, v.iov_len, advice);
		if (!err) done += (long)v.iov_len;
	}
	vm_destroy(vs);
	return done ? done : err;
}

/* Set or clear a VMA flag across [addr, addr+len), splitting any VMA the range
 * only partly covers so the flag lands on exactly the requested span (same
 * carve as mprotect). VMA_LOCKED: reclaim (kernel/mm/reclaim.c) never swaps a
 * page of a locked VMA; VMA_DONTFORK, VMA_WIPEONFORK: what fork gives the child. */
static void mm_set_vflag(process_t *p, uint64_t addr, size_t len, uint32_t flag, int on)
{
	/* whole pages: mlock(addr, 2 pages + 1) locks 3. The unrounded end split a
	 * VMA mid-page, and VmLck, summing VMA sizes, showed 2 (LTP mlock201) */
	uint64_t end = (addr + len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
	addr &= ~(uint64_t)(PAGE_SIZE - 1);
	uint64_t cf = spin_lock_irq(&p->vm->fault_lock);
	for (vma_t *v = vma_first_after_locked(p->vm, addr); v && v->vaddr < end; v = v->next) {
		uint64_t vstart = v->vaddr, vend = v->vaddr + v->size;
		uint64_t lo = addr > vstart ? addr : vstart;
		uint64_t hi = end < vend ? end : vend;
		uint32_t newf = on ? (v->flags | flag) : (v->flags & ~flag);
		if (newf == v->flags) continue;
		if (vstart == lo && vend == hi) v->flags = newf;
		else vma_split_locked(p->vm, v, lo, hi, newf);
	}
	vma_merge_locked(p->vm, addr, end);
	spin_unlock_irq(&p->vm->fault_lock, cf);
}

static void mm_set_locked(process_t *p, uint64_t addr, size_t len, int on)
{
	mm_set_vflag(p, addr, len, VMA_LOCKED, on);
}

/* Linux do_mlock: the range must be mapped, and the space's locked bytes after
 * the call (what is already locked inside the range counts once) must fit
 * RLIMIT_MEMLOCK. */
static long mlock_check(process_t *p, uint64_t start, size_t len)
{
	uint64_t end = start + ((len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1));
	if (!range_mapped(p->vm, start, end)) return -ENOMEM;
	uint64_t lim = memlock_limit(p);
	if (lim == RLIM_INFINITY) return 0;
	if (lim == 0) return -EPERM;
	uint64_t inside;
	uint64_t total = locked_bytes(p, start, end, &inside);
	return total - inside + (end - start) > lim ? -ENOMEM : 0;
}

static long sys_mlock(uint64_t addr, size_t len)
{
	if (len == 0) return 0;
	process_t *p = task_current();
	uint64_t start = addr & ~(uint64_t)(PAGE_SIZE - 1);
	len = (addr - start) + len;
	if (!access_ok((void *)start, len)) return -ENOMEM;   /* range outside user space */
	long r = mlock_check(p, start, len);
	if (r) return r;
	mm_set_locked(p, start, len, 1);   /* first, so reclaim leaves the range alone */
	mm_prefault(p, start, len);        /* then every page in, from swap too */
	return 0;
}

static long sys_munlock(uint64_t addr, size_t len)
{
	if (len == 0) return 0;
	process_t *p = task_current();
	uint64_t start = addr & ~(uint64_t)(PAGE_SIZE - 1);
	len = (addr - start) + len;
	if (!access_ok((void *)start, len)) return -ENOMEM;
	if (!range_mapped(p->vm, start, start + ((len + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1))))
		return -ENOMEM;
	mm_set_locked(p, start, len, 0);
	return 0;
}

#define MLOCK_ONFAULT 0x01

static long sys_mlock2(uint64_t addr, size_t len, int flags)
{
	if (flags & ~MLOCK_ONFAULT) return -EINVAL;
	if (flags & MLOCK_ONFAULT) {   /* lock present pages now, lock the rest as they fault */
		if (len == 0) return 0;
		process_t *p = task_current();
		uint64_t start = addr & ~(uint64_t)(PAGE_SIZE - 1);
		len = (addr - start) + len;
		if (!access_ok((void *)start, len)) return -ENOMEM;
		long r = mlock_check(p, start, len);
		if (r) return r;
		mm_set_locked(p, start, len, 1);
		return 0;
	}
	return sys_mlock(addr, len);
}

#define MCL_CURRENT 1
#define MCL_FUTURE  2
#define MCL_ONFAULT 4

/* Lock all current mappings (MCL_CURRENT) and/or arrange for future ones to be
 * locked as they are created (MCL_FUTURE). mmap already populates anonymous
 * regions, so the future effect is the VMA_LOCKED flag carried forward. */
static long sys_mlockall(int flags)
{
	if (!(flags & (MCL_CURRENT | MCL_FUTURE)) || (flags & ~(MCL_CURRENT | MCL_FUTURE | MCL_ONFAULT)))
		return -EINVAL;
	process_t *p = task_current();
	/* Linux: EPERM at limit 0; MCL_CURRENT needs everything mapped to fit */
	uint64_t lim = memlock_limit(p);
	if (lim == 0) return -EPERM;
	if ((flags & MCL_CURRENT) && lim != RLIM_INFINITY && mapped_bytes(p) > lim) return -ENOMEM;
	p->mlock_future = (flags & MCL_FUTURE) ? 1 : 0;
	p->vm->locked_all = 1;   /* reclaim leaves the whole space alone, heap and stack included */
	if (flags & MCL_CURRENT) {
		mm_set_locked(p, 0, USER_SPAN, 1);
		if (!(flags & MCL_ONFAULT)) { mm_prefault(p, 0, USER_SPAN); swap_in_all(p->vm); }
	}
	return 0;
}

/* swapon(2)/swapoff(2): the work is in kernel/mm/swapon.c */
static long sys_swapon(const char *path, int flags)
{
	PATHBUF(kpath);
	if (!kpath) return -ENOMEM;
	int r = resolve_path(kpath, AT_FDCWD, path);
	return r ? r : swap_on(kpath, flags);
}

static long sys_swapoff(const char *path)
{
	PATHBUF(kpath);
	if (!kpath) return -ENOMEM;
	int r = resolve_path(kpath, AT_FDCWD, path);
	return r ? r : swap_off(kpath);
}

static long sys_munlockall(void)
{
	process_t *p = task_current();
	p->mlock_future = 0;
	p->vm->locked_all = 0;
	mm_set_locked(p, 0, USER_SPAN, 0);
	return 0;
}

#define MS_ASYNC      1
#define MS_INVALIDATE 2
#define MS_SYNC       4

/* As Linux, a mapping at a time: a gap is ENOMEM once the rest is done, and
 * MS_INVALIDATE on a locked mapping EBUSY (its pages may not be dropped: LTP
 * msync03). MS_SYNC is an fsync of each file mapped shared here, so an error of
 * that file or its disk is the caller's to hear, and no other disk's is. */
static long msync_range(process_t *p, uint64_t addr, uint64_t end, int flags)
{
	long gap = 0;
	for (uint64_t va = addr, next; va < end; va = next) {
		vfs_file_t *f = NULL;
		uint64_t off;
		next = end;
		uint64_t cf = spin_lock_irq(&p->vm->fault_lock);
		vma_t *v = p->vm->vmas;
		for (; v && !(va >= v->vaddr && va < v->vaddr + v->size); v = v->next)
			if (v->vaddr > va && v->vaddr < next) next = v->vaddr;
		int vf = v ? v->flags : 0;
		if (v) {
			next = v->vaddr + v->size;
			f = v->file;
			if (f) atomic_fetch_add32((volatile uint32_t *)&f->refcount, 1);   /* held past the lock: fsync sleeps */
		}
		spin_unlock_irq(&p->vm->fault_lock, cf);
		long r = 0;
		if (!v) gap = -ENOMEM;
		else if ((flags & MS_INVALIDATE) && (vf & VMA_LOCKED)) r = -EBUSY;
		else if ((flags & MS_SYNC) && (vf & VMA_SHARED)) {
			if (!f) f = filecopy_file_at(p->vm, va, &off);
			if (f && f->inode && (S_ISREG(f->inode->mode) || S_ISBLK(f->inode->mode))) r = vfs_fsync_inode(f->inode);
		}
		if (f) fput(f);
		if (r) return r;
	}
	return gap;
}

static long sys_msync(uint64_t addr, size_t len, int flags)
{
	if (flags & ~(MS_ASYNC | MS_INVALIDATE | MS_SYNC)) return -EINVAL;
	if ((flags & MS_ASYNC) && (flags & MS_SYNC)) return -EINVAL;
	if (addr & 0xFFF) return -EINVAL;   /* must be page-aligned */
	process_t *p = task_current();
	uint64_t end = addr + ((len + 0xFFF) & ~0xFFFULL);
	if (end < addr) return -ENOMEM;     /* wraps: past every mapping */
	if (flags & (MS_ASYNC | MS_SYNC)) filecopy_sync(p->vm, addr, end - addr);
	return msync_range(p, addr, end, flags);
}
