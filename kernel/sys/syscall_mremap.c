/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── mremap ──────────────────────────────────────────────────────────────────
 * A mapping grows where it is when the addresses after it are free. Else, with
 * MREMAP_MAYMOVE, it gets a new address: its region and its page-table entries
 * move (kernel/mm/move.c), the pages themselves stay. Before, every growing
 * move copied the contents into fresh memory: 40 MB cost 10240 pages, faults and
 * copies, and what the mapping was (locked, a file's, kept from a fork) was lost.
 *
 * Under fault_lock the region and all of its entries change place in one step, so
 * a thread that touches the range, a fork, reclaim and swap-in each find it wholly
 * at the old address or wholly at the new one. The page tables the new address
 * needs are there before anything moves: with no memory for them, nothing has.
 *
 * Compiled as part of syscall.c (textual include), after syscall_mm.c.
 * Written from mremap(2), mmap(2), setrlimit(2), and what Linux answers.
 * ───────────────────────────────────────────────────────────────────────── */

/* The mapping that holds all of [lo, hi), or NULL. fault_lock held. */
static vma_t *vma_whole_locked(vm_space_t *vs, uint64_t lo, uint64_t hi)
{
	vma_t *v = vma_find_locked(vs, lo);
	return v && hi <= v->vaddr + v->size ? v : NULL;
}

/* Pages put in at mmap time and shared: a copy of a file (filecopy), or a device's */
static int vma_shared_copy(uint32_t vfl, int file) { return !file && (vfl & VMA_SHARED) && !(vfl & VMA_ANON); }

/* The size of the pages v is made of, when they are huge (MAP_HUGETLB, hugetlbfs):
 * such a mapping starts, ends and moves in whole ones. Else 0. */
static uint64_t vma_huge_unit(const vma_t *v)
{
	if (v->flags & VMA_HUGE_1G) return HUGE_1G_SIZE;
	if (v->flags & VMA_HUGE) return HUGE_PAGE_SIZE;
	const vfs_fops_t *ops = v->file && v->file->inode ? v->file->inode->fops : NULL;
	return ops && ops->mmap_align > PAGE_SIZE ? ops->mmap_align : 0;
}

/* May the mapping whose last page is at last have more pages after it? A copy of a
 * file read in at mmap time (private) goes on as anonymous memory, zeros; a
 * device's memory ends where it ends (Linux VM_DONTEXPAND: EFAULT). fault_lock held. */
static long vma_grows_locked(vm_space_t *vs, const vma_t *v, uint64_t last)
{
	if (v->flags & VMA_VDSO) return -EFAULT;
	if (v->file || (v->flags & (VMA_ANON | VMA_SHARED))) return 0;
	uint64_t pa = arch_vm_get_paddr(vs->root, last);
	const uint64_t *pte = arch_pte_find(vs, last);
	page_t *pg = pa ? paddr_to_page(pa) : NULL;
	return (pg && (pg->flags & PG_ANON)) || (pte && swp_pte_is(*pte)) ? 0 : -EFAULT;
}

/* The limits on more bytes for a mapping with flags vfl, as mmap's for new ones. */
static long mremap_over_limit(process_t *p, uint32_t vfl, size_t more)
{
	uint64_t lim = (vfl & VMA_LOCKED) ? memlock_limit(p) : RLIM_INFINITY;
	if (lim != RLIM_INFINITY && locked_bytes(p, 0, 0, NULL) + more > lim) return -EAGAIN;
	if (mmap_over_rlimit(p, more)) return -ENOMEM;
	return overcommit_refuses(more, (vfl & VMA_WRITE) ? PROT_WRITE : 0,
	                          (vfl & VMA_SHARED) ? MAP_SHARED : MAP_PRIVATE) ? -ENOMEM : 0;
}

/* A copied shared mapping (a file with no page cache: filecopy) goes on: the
 * file's pages after the one at last, copied in at to. */
static long mremap_copy_more(process_t *p, uint64_t last, uint64_t to, size_t more, uint32_t vf)
{
	uint64_t off;
	vfs_file_t *f = filecopy_file_at(p->vm, last, &off);
	if (!f) return -EFAULT;   /* a device's memory, or a fork's view of its parent's copy */
	int prot = (vf & VMA_READ ? PROT_READ : 0) | (vf & VMA_WRITE ? PROT_WRITE : 0) |
	           (vf & VMA_EXEC ? PROT_EXEC : 0);
	uint32_t vmflags = VM_USER | (prot & PROT_READ ? VM_READ : 0) | (prot & PROT_WRITE ? VM_WRITE : 0) |
	                   (prot & PROT_EXEC ? VM_EXEC : 0);
	mmap_file_t m = { .p = p, .f = f, .va = to, .off = off + PAGE_SIZE, .len = more, .prot = prot,
	                  .flags = MAP_SHARED, .ro_shared = (vf & VMA_NOWRITE) != 0, .vmflags = vmflags,
	                  .noexec = (vf & VMA_NOEXEC) != 0 };
	long r = mmap_file_copy(&m);
	fput(f);
	return r < 0 ? r : 0;
}

/* The two parts of a grown shared copy, which meet at at, are one mapping, as the
 * program sees it. fault_lock held. */
static void vma_join_copy_locked(vm_space_t *vs, uint64_t at)
{
	vma_t *a = vma_find_locked(vs, at - 1), *b = vma_find_locked(vs, at);
	if (!a || !b || a == b || a->file || b->file) return;
	a->flags |= b->flags & VMA_MKWRITE;
	b->flags = a->flags;
	uint64_t more = b->size;
	vma_unlink_locked(vs, b);
	vs->map_count--;
	kfree(b);
	a->size += more;
	vs->mapped += more;
}

/* Is [lo, hi), right after region v, free? Nothing mapped there, no page left there,
 * and a stack that may grow down to it keeps its guard gap. fault_lock held. */
static int room_after_locked(vm_space_t *vs, const vma_t *v, uint64_t lo, uint64_t hi)
{
	const vma_t *nx = v->next;
	if (hi > ARCH_USER_VA_END || hi < lo) return 0;
	if (nx && nx->vaddr < hi + ((nx->flags & VMA_GROWSDOWN) ? STACK_GUARD_GAP : 0)) return 0;
	const uint64_t *pte;
	for (uint64_t a = lo; (pte = arch_pte_next(vs, &a, hi)); a += PAGE_SIZE)
		if (*pte) return 0;
	return vm_next_huge(vs, lo, hi) >= hi;
}

/* More bytes for the mapping that ends at end, where it is. 0, an error, or 1:
 * no room there. */
static long mremap_in_place(process_t *p, uint64_t end, size_t more)
{
	vm_space_t *vs = p->vm;
	uint64_t f = spin_lock_irq(&vs->fault_lock);
	vma_t *v = vma_find_locked(vs, end - 1);
	uint32_t vfl = v ? v->flags : 0;
	long r = v && v->vaddr + v->size == end && room_after_locked(vs, v, end, end + more) ? 0 : 1;
	int copied = v && vma_shared_copy(vfl, v->file != NULL);
	if (!r && !copied) {
		if (!v->file) v->flags |= VMA_ANON;      /* zeros from here on (vma_grows_locked) */
		v->size += more;
		vs->mapped += more;
		vma_merge_locked(vs, end, end + more);
	}
	spin_unlock_irq(&vs->fault_lock, f);
	if (r) return r;
	if (copied) {
		if ((r = mremap_copy_more(p, end - PAGE_SIZE, end, more, vfl))) return r;
		f = spin_lock_irq(&vs->fault_lock);
		vma_join_copy_locked(vs, end);
		spin_unlock_irq(&vs->fault_lock, f);
	}
	if (vfl & VMA_LOCKED) mm_prefault(p, end, more);
	return 0;
}

/* [lo, lo + len), which lies in v, out of the space's regions, as a VMA of its own
 * that is not linked: v itself, or one of the spares when v goes on before or after
 * it (the other for a second piece). fault_lock held. */
static vma_t *vma_take_locked(vm_space_t *vs, vma_t *v, uint64_t lo, uint64_t len, vma_t *spare[2])
{
	uint64_t before = lo - v->vaddr, after = v->vaddr + v->size - (lo + len);
	if (!before && !after) { vma_unlink_locked(vs, v); return v; }
	vma_t *n = spare[0], *rest = before && after ? spare[1] : NULL;
	spare[0] = NULL;
	*n = *v;
	n->file = NULL;
	n->size = len;
	n->pgoff += before;
	if (v->file) vma_file_attach(n, v->file);
	if (rest) {
		spare[1] = NULL;
		*rest = *v;
		rest->file = NULL;
		rest->vaddr = lo + len;
		rest->size = after;
		rest->pgoff += before + len;
		if (v->file) vma_file_attach(rest, v->file);
		vs->map_count++;
	}
	/* v keeps one side: its start moves only within what it held, so the order stays */
	vs->mapped -= v->size - (before ? before : after);
	if (!before) { v->vaddr += len; v->pgoff += len; }
	v->size = before ? before : after;
	if (rest) vma_link_locked(vs, rest);
	vs->map_count++;
	return n;
}

/* Where to: a free place the kernel picks, the same as old modulo 2 MB when that
 * much moves, so that whole page tables go along; and always the same cache colour. */
static long mremap_pick_locked(process_t *p, uint64_t old, size_t old_size, size_t new_size, uint64_t *to)
{
	uint64_t colour = (uint64_t)(pmm_colours() - 1) << PAGE_SHIFT;
	uint64_t unit = HUGE_PAGE_SIZE - PAGE_SIZE;
	if (old_size >= HUGE_PAGE_SIZE && !vm_pick_area_locked(p, new_size, colour | unit, old, to)) return 0;
	return vm_pick_area_locked(p, new_size, colour, old, to);
}

typedef struct {
	uint64_t old, to;      /* to: 0 until a place is picked */
	size_t   old_size, new_size;
	int      fixed;        /* to is the caller's */
	int      copied;       /* a shared copy: what it grows by is mapped already, after to + old_size */
	vma_t   *spare[2];
} mremap_t;

enum { MOVE_NO_TABLES = 1, MOVE_TAKEN = 2, MOVE_LATER = 3 };

/* One try at the move, all of it or nothing. fault_lock held. 0 or an error;
 * MOVE_NO_TABLES: no memory for page tables; MOVE_TAKEN: the place asked for is
 * not free any more (a stack grew into it); MOVE_LATER: a walk is taking pages of
 * files away here (space_unmap_file), and would miss one that went where it has been. */
static long mremap_move_locked(process_t *p, mremap_t *m)
{
	vm_space_t *vs = p->vm;
	const uint64_t old = m->old, end = old + m->old_size;
	vma_t *v = vma_whole_locked(vs, old, end);
	if (!v) return -EFAULT;
	if (v->flags & VMA_SEALED) return -EPERM;
	if (v->file && vs->walkers) return MOVE_LATER;
	uint32_t pieces = (v->vaddr < old) + (end < v->vaddr + v->size);
	if (pieces && vs->map_count + pieces > (uint32_t)vm_max_map_count) return -ENOMEM;
	uint64_t span = m->copied ? m->old_size : m->new_size;
	if (m->to && vma_overlaps_locked(vs, m->to, m->to + span)) {
		if (m->fixed || m->copied) return MOVE_TAKEN;
		m->to = 0;
	}
	if (!m->to && mremap_pick_locked(p, old, m->old_size, m->new_size, &m->to)) return -ENOMEM;
	if (vm_move_range(vs, old, m->to, m->old_size, 0)) return MOVE_NO_TABLES;

	/* from here on nothing fails */
	vma_t *n = vma_take_locked(vs, v, old, m->old_size, m->spare);
	n->vaddr = m->to;
	n->size = span;
	if (!n->file && !m->copied && m->new_size > m->old_size) n->flags |= VMA_ANON;   /* zeros past the copy */
	vma_link_locked(vs, n);
	vm_move_range(vs, old, m->to, m->old_size, 1);
	arch_tlb_flush_local(vs, old, end);
	if ((n->flags & VMA_VDSO) && vs->vdso >= old && vs->vdso < end) vs->vdso += m->to - old;   /* the image */
	if (m->copied) filecopy_moved(vs, old, m->old_size, m->to);
	if (m->copied && m->new_size > m->old_size) vma_join_copy_locked(vs, m->to + m->old_size);
	vma_merge_locked(vs, m->to, m->to + m->new_size);
	return 0;
}

static long mremap_move(process_t *p, mremap_t *m, uint32_t vfl)
{
	vm_space_t *vs = p->vm;
	size_t more = m->new_size > m->old_size ? m->new_size - m->old_size : 0;
	const uint64_t end = m->old + m->old_size;
	long r = 0;
	if (m->fixed && (r = munmap_locked(p, m->to, m->new_size))) return r;
	m->spare[0] = kmalloc(sizeof(vma_t));
	m->spare[1] = kmalloc(sizeof(vma_t));
	if (!m->spare[0] || !m->spare[1]) { r = -ENOMEM; goto out; }
	if (m->copied && more) {      /* the part that can fail for reasons of its own comes first */
		uint64_t f = spin_lock_irq(&vs->fault_lock);
		if (!m->to) r = mremap_pick_locked(p, m->old, m->old_size, m->new_size, &m->to);
		spin_unlock_irq(&vs->fault_lock, f);
		if (r || (r = mremap_copy_more(p, end - PAGE_SIZE, m->to + m->old_size, more, vfl))) goto out;
	}
	int others = 0;
	for (;;) {
		if (m->copied && (r = filecopy_move_begin(vs, m->old, m->old_size))) break;
		uint64_t f = spin_lock_irq(&vs->fault_lock);
		others = vm_tlb_elsewhere(vs);               /* on the CPU that does it: nothing sleeps up to the flush */
		r = mremap_move_locked(p, m);
		/* until the other CPUs have let go of the old addresses, whoever takes a
		 * page away at the new ones flushes everything (arch_tlb_flush_range) */
		if (!r && others) vs->tlb_moved++;
		spin_unlock_irq(&vs->fault_lock, f);
		if (m->copied) filecopy_move_end();
		if (r == MOVE_LATER) {
			/* killed: the walk may be waiting for the memory that this gives back */
			if (fatal_signal_pending(p)) { r = -EINTR; break; }
			ksleep_ms(1);
			continue;
		}
		if (r == MOVE_TAKEN && !(r = munmap_locked(p, m->to, m->old_size))) continue;
		if (r != MOVE_NO_TABLES) break;
		vm_tables_settle(vs);
		/* make room as a fault does: swap, then the OOM killer. The tables made so
		 * far stay, so each round gets further. */
		void *pg = fatal_signal_pending(p) ? NULL : mm_alloc_page_oom(0);
		r = -ENOMEM;
		if (!pg) break;
		buddy_free((uint64_t)pg, 0);
	}
	if (!r && others) {
		arch_tlb_flush_range(vs, m->old, end);
		atomic_sub_fetch32(&vs->tlb_moved, 1);
	}
	vm_tables_settle(vs);
	if (!r) vm_tables_loosened(vs, m->old, end);
	if (r && m->copied && more) munmap_locked(p, m->to + m->old_size, more);
	if (!r && more && (vfl & VMA_LOCKED)) mm_prefault(p, m->to + m->old_size, more);
out:
	kfree(m->spare[0]);
	kfree(m->spare[1]);
	return r ? r : (long)m->to;
}

/* What mremap says to MREMAP_FIXED's address (Linux: EINVAL without MAYMOVE,
 * unaligned, past user space, or over the old range). */
static long mremap_fixed_refused(process_t *p, uint64_t old_addr, size_t old_size, size_t new_size,
                                 int flags, uint64_t new_addr)
{
	if (new_addr < MMAP_MIN_ADDR && !capable_task(p, CAP_SYS_RAWIO)) return -EPERM;
	if (!(flags & 1) || (new_addr & (PAGE_SIZE - 1))) return -EINVAL;
	if (!access_ok((void *)new_addr, new_size)) return -EINVAL;
	if (new_addr < old_addr + old_size && old_addr < new_addr + new_size) return -EINVAL;
	return vma_range_sealed(p->vm, new_addr, new_addr + new_size) ? -EPERM : 0;
}

static long mremap_locked(uint64_t old_addr, size_t old_size, size_t new_size,
                          int flags, uint64_t new_addr)
{
	process_t *p = task_current();
	vm_space_t *vs = p->vm;
	/* As Linux's mremap: the flags it knows and an aligned old_addr; then both
	 * sizes page-rounded before anything is judged by them, so a size that
	 * wraps to 0 is EINVAL (as a zero one: Linux's shared-memory duplicate is
	 * not done here), as is an old range past the user range (Linux's munmap
	 * of it); a new size past it is EINVAL for a fixed move and ENOMEM
	 * otherwise (no room) */
	if ((flags & ~3) || (old_addr & (PAGE_SIZE - 1))) return -EINVAL;
	old_size = (old_size + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
	new_size = (new_size + PAGE_SIZE - 1) & ~(size_t)(PAGE_SIZE - 1);
	if (!new_size || !old_size || !access_ok((void *)old_addr, old_size)) return -EINVAL;
	if (new_size > ARCH_USER_VA_END) return (flags & 2) ? -EINVAL : -ENOMEM;

	/* What is there, read under fault_lock and kept from changing its kind by
	 * map_lock. Nothing mapped at old_addr, or an old range running past its
	 * mapping, is EFAULT on every path (LTP mremap03). Two mappings that touch
	 * are fine for a size that shrinks or grows at the end; a move takes one. */
	uint64_t lf = spin_lock_irq(&vs->fault_lock);
	vma_t *v = vma_find_locked(vs, old_addr), *last = v;
	while (last && last->vaddr + last->size < old_addr + old_size) {
		uint64_t at = last->vaddr + last->size;
		last = last->next && last->next->vaddr == at ? last->next : NULL;
	}
	uint32_t vfl = last ? last->flags : 0;
	uint64_t unit = last ? vma_huge_unit(v) : 0;
	int copied = last && vma_shared_copy(vfl, last->file != NULL);
	long grows = last && !unit && new_size > old_size
	             ? vma_grows_locked(vs, last, old_addr + old_size - PAGE_SIZE) : 0;
	spin_unlock_irq(&vs->fault_lock, lf);
	if (!last || grows) return -EFAULT;
	if (unit) {   /* whole huge pages, which do not grow (Linux) */
		old_size = (old_size + unit - 1) & ~(size_t)(unit - 1);
		new_size = (new_size + unit - 1) & ~(size_t)(unit - 1);
		if ((old_addr & (unit - 1)) || ((flags & 2) && (new_addr & (unit - 1))) || new_size > old_size) return -EINVAL;
	}
	/* a sealed mapping (mseal) neither moves, shrinks nor grows, and a move
	 * cannot land on one */
	if (vma_range_sealed(vs, old_addr, old_addr + old_size)) return -EPERM;
	long r = (flags & 2) ? mremap_fixed_refused(p, old_addr, old_size, new_size, flags, new_addr) : 0;
	if (r) return r;
	if (new_size == old_size && !(flags & 2)) return (long)old_addr;
	if (new_size > old_size) {
		if ((r = mremap_over_limit(p, vfl, new_size - old_size))) return r;
		/* Without MREMAP_MAYMOVE the mapping stays where it is. musl walks down the
		 * main stack this way, reading ENOMEM as "mapped" and EFAULT as "the end". */
		if (!(flags & 2)) r = mremap_in_place(p, old_addr + old_size, new_size - old_size);
		if (!(flags & 2) && r != 1) return r ? r : (long)old_addr;
		if (!(flags & 1)) return -ENOMEM;
	}
	if (new_size < old_size) {
		if ((r = munmap_locked(p, old_addr + new_size, old_size - new_size)) || !(flags & 2))
			return r ? r : (long)old_addr;
		old_size = new_size;
	}
	mremap_t m = { .old = old_addr, .to = (flags & 2) ? new_addr : 0, .old_size = old_size,
	               .new_size = new_size, .fixed = (flags & 2) != 0, .copied = copied };
	return mremap_move(p, &m, vfl);
}

static long sys_mremap(uint64_t old_addr, size_t old_size, size_t new_size,
                       int flags, uint64_t new_addr)
{
	vm_space_t *vs = task_current()->vm;
	if (mutex_lock_killable(&vs->map_lock)) return -EINTR;
	long r = mremap_locked(old_addr, old_size, new_size, flags, new_addr);
	mutex_unlock(&vs->map_lock);
	return r;
}
