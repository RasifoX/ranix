/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Mapped memory changes its address (mremap): the page-table entries move, the
 * pages stay where they are. An entry goes as it is, so whatever it says still
 * holds at the new address: a page of its own or one shared since a fork, its
 * rights, its cache type, closed (PROT_NONE), or out on swap. No page is touched,
 * no reference is taken and nothing is charged but new tables.
 *
 * Where both addresses are the same modulo 2 MB (or 1 GB) and the range covers
 * such a unit, the entry above it moves instead, with the table or the large page
 * under it: 512 (or 262144) pages for one store. mremap picks its new addresses so.
 *
 * What other CPUs still hold is the caller's to drop after fault_lock (an
 * interrupt to a CPU that spins for that lock is not answered): vs->tlb_moved.
 *
 * Written from the Intel SDM, volume 3A, 4.10 (what a TLB and the paging-structure
 * caches may keep, and what an INVLPG or a load of CR3 drops), and mremap(2). */
#include <kernel/mm/vm.h>
#include <kernel/mm/mmu.h>

/* No unit larger than a page is moved whole; also right for an arch without
 * large pages. */
__attribute__((weak)) long arch_move_whole(vm_space_t *vs, uint64_t from, uint64_t to, uint64_t len, int go)
{
	(void)vs; (void)from; (void)to; (void)len; (void)go;
	return 0;
}

__attribute__((weak)) void arch_pte_move(vm_space_t *vs, uint64_t from, uint64_t *src, uint64_t to, uint64_t *dst)
{
	uint64_t e = *src;
	arch_pte_drop(vs, from, src);
	arch_pte_set(vs, to, dst, e);
}

/* The entries of one leaf table, [v, stop), to v + off. */
static int move_leaf(vm_space_t *vs, uint64_t v, uint64_t stop, uint64_t off, int go)
{
	uint64_t *src, *dst = NULL;
	if (!arch_pte_next(vs, &v, stop)) return 0;
	if (arch_pte_own(vs, v, &src)) return -1;
	for (; v < stop; v += PAGE_SIZE, src++) {
		uint64_t to = v + off;
		if (!(to & (HUGE_PAGE_SIZE - 1))) dst = NULL;          /* the next table there */
		if (!*src) { if (dst) dst++; continue; }
		if (!dst && !(dst = arch_pte_make(vs, to))) return -1;
		if (go) {
			arch_pte_move(vs, v, src, to, dst);
		} else {
			/* its table is there: on to the first entry that goes to another */
			uint64_t next = v + (HUGE_PAGE_SIZE - (to & (HUGE_PAGE_SIZE - 1)));
			if (next >= stop) return 0;
			src += (next - v) / PAGE_SIZE - 1;
			v = next - PAGE_SIZE;
		}
		dst++;
	}
	return 0;
}

int vm_move_range(vm_space_t *vs, uint64_t from, uint64_t to, uint64_t len, int go)
{
	const uint64_t end = from + len, off = to - from;
	for (uint64_t v = from; v < end; ) {
		long whole = arch_move_whole(vs, v, v + off, end - v, go);
		if (whole < 0) return -1;
		if (whole) { v += (uint64_t)whole; continue; }
		uint64_t stop = (v | (HUGE_PAGE_SIZE - 1)) + 1;        /* a leaf table spans 2 MB on every arch */
		if (stop > end) stop = end;
		if (move_leaf(vs, v, stop, off, go)) return -1;
		v = stop;
	}
	return 0;
}
