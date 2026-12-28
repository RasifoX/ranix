/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kernel/mm/vmap.c: areas never touch each other, a page is given back only after
 * every CPU has forgotten where it was mapped, nothing is lost when memory or the
 * window runs out, and a pointer that is not an area's is refused. */
#include <stdio.h>
#include <stdlib.h>
#include <vmap_stub.h>
#include <kernel/mm/vmap.h>

#define PAGES 600
static int fails, complaints, locked, no_kmalloc, no_map_after = -1;
#define T(cond, what) do { if (!(cond)) { printf("FAIL: %s (line %d)\n", what, __LINE__); fails++; } } while (0)

uint8_t *ram;
static vm_space_t space;
vm_space_t *kernel_vm_space = &space;
static uint64_t pt[1024];             /* what the tables say */
static uint64_t tlb[1024];            /* what another CPU may still believe */
static uint8_t used[PAGES];
static int nused;

uint64_t spin_lock_irq(spinlock_t *l) { T(!l->held, "a lock taken twice"); l->held = 1; locked++; return 0; }
void spin_unlock_irq(spinlock_t *l, uint64_t f) { (void)f; l->held = 0; locked--; }
void *kmalloc(size_t n) { return no_kmalloc && n > 64 ? NULL : calloc(1, n); }
void kfree(void *p) { free(p); }
void kprintf(const char *fmt, ...) { (void)fmt; complaints++; }

static size_t idx(uint64_t va) { return (va - ARCH_VMAP_BASE) / PAGE_SIZE; }
uint64_t *arch_pte_make(vm_space_t *vs, uint64_t va) { (void)vs; return &pt[idx(va)]; }
uint64_t *arch_pte_find(vm_space_t *vs, uint64_t va) { (void)vs; return pt[idx(va)] ? &pt[idx(va)] : NULL; }
int arch_pte_own(vm_space_t *vs, uint64_t va, uint64_t **w) { *w = arch_pte_find(vs, va); return 0; }   /* never shared here */
uint64_t arch_vm_get_paddr(uint64_t *root, uint64_t va) { (void)root; return pt[idx(va)]; }
void arch_pte_drop(vm_space_t *vs, uint64_t va, uint64_t *pte) { (void)vs; (void)va; *pte = 0; }
int vm_map_one(vm_space_t *vs, uint64_t va, uint64_t pa, uint32_t flags)
{
	(void)vs;
	T(flags & VM_NOFREE, "the tables must not own the pages");
	T(!pt[idx(va)] && !tlb[idx(va)], "mapped over an address still in use");
	if (!no_map_after) return -1;
	if (no_map_after > 0) no_map_after--;
	pt[idx(va)] = tlb[idx(va)] = pa;
	return 0;
}
void arch_tlb_flush_local(vm_space_t *vs, uint64_t lo, uint64_t hi) { (void)vs; (void)lo; (void)hi; }
void arch_tlb_flush_range(vm_space_t *vs, uint64_t lo, uint64_t hi)
{
	(void)vs;
	T(!locked, "flushed with a lock held");
	for (uint64_t v = lo; v < hi; v += PAGE_SIZE) tlb[idx(v)] = pt[idx(v)];
}
void *pmm_alloc(void)
{
	for (int i = 0; i < PAGES; i++)
		if (!used[i]) { used[i] = 1; nused++; return (void *)(RAM_BASE + (uint64_t)i * PAGE_SIZE); }
	return NULL;
}
int pmm_free(void *page)
{
	uint64_t pa = (uint64_t)page;
	int i = (int)((pa - RAM_BASE) / PAGE_SIZE);
	T(used[i], "a page freed twice");
	for (int k = 0; k < 1024; k++) T(tlb[k] != pa, "a page freed while a CPU may reach it");
	used[i] = 0;
	nused--;
	return 1;
}
uint64_t pmm_free_pages(void) { return (uint64_t)(PAGES - nused); }

static int empty(void)
{
	for (int i = 0; i < 1024; i++) if (pt[i]) return 0;
	return !nused && !vmap_mapped_bytes();
}

int main(void)
{
	ram = aligned_alloc(PAGE_SIZE, PAGES * PAGE_SIZE);
	memset(ram, 0xAA, PAGES * PAGE_SIZE);
	vmap_init();

	uint64_t pa[3] = { 0x9000, 0x3000, 0x7000 };
	char *a = vmap_pages(pa, 3, VM_READ), *b = vmap_phys(0xFC000123, 0x2000, VM_READ);
	T(a && pt[idx((uint64_t)a)] == 0x9000 && pt[idx((uint64_t)a) + 2] == 0x7000, "pages in the order given");
	T(b && ((uint64_t)b & 0xFFF) == 0x123 && pt[idx((uint64_t)b) + 2] == 0xFC002000, "an unaligned range has its last page");
	T(!pt[idx((uint64_t)a) + 3], "an empty page behind an area");
	T(vmap_is(a) && vmap_is(b) && !vmap_is(ram), "vmap_is");
	vunmap(a + 3 * PAGE_SIZE);
	vmap_free(a);
	vunmap(NULL);
	T(complaints == 2, "a wrong pointer and a wrong kind are named and refused");
	vunmap(b); vunmap(a);
	T(empty(), "all given back");
	vunmap(a);
	T(complaints == 3, "a second vunmap is refused");
	char *c = vmap_phys(0x1000, 1, VM_READ);
	T(c != a, "an address does not come back at once");
	vunmap(c);

	T(!vmap_alloc(0) && !vmap_alloc(~0UL) && !vmap_phys(0x10, ~0UL, 1) && !vmap_pages(pa, 0, 1), "sizes that cannot be");
	T(!vmap_phys(0, ~0UL - PAGE_SIZE + 1, 1), "a size that wraps with its empty page");
	uint8_t *m = vmap_alloc(20 * PAGE_SIZE + 1);
	T(m && nused == 21 && vmap_mapped_bytes() == 21 * PAGE_SIZE, "pages for the last byte too");
	int z = 1;
	for (int i = 0; i < 21; i++)
		for (size_t j = 0; j < PAGE_SIZE; j++) z &= !((uint8_t *)PHYS_TO_VIRT(pt[idx((uint64_t)m) + (size_t)i]))[j];
	T(z, "memory comes zeroed");
	no_kmalloc = 1; vmap_free(m); no_kmalloc = 0;
	T(empty(), "given back without memory for the list");

	T(!vmap_alloc((PAGES + 1) * PAGE_SIZE) && empty(), "more than there is");
	no_map_after = 5;
	T(!vmap_alloc(9 * PAGE_SIZE) && empty(), "no page table in the middle: nothing is lost");
	no_map_after = 2;
	T(!vmap_pages(pa, 3, 1) && empty(), "the same for given pages");
	no_map_after = -1;

	/* the window full, then a hole that fits */
	void *w[600]; int n = 0;
	while (n < 600 && (w[n] = vmap_phys(0x5000, 1, 1))) n++;
	T(n == 512, "one page and its empty one each");
	vunmap(w[100]); vunmap(w[101]);
	void *h = vmap_phys(0x5000, 3 * PAGE_SIZE, 1);
	T(h == w[100], "two freed neighbours are one hole");
	T(!vmap_phys(0x5000, 1, 1), "and then it is full again");
	vunmap(h);
	for (int i = 0; i < n; i++) if (i != 100 && i != 101) vunmap(w[i]);
	T(empty(), "the window empty again");

	/* at random: vm_map_one looks for overlaps, pmm_free for early frees */
	void *p[40] = { 0 };
	int kind[40] = { 0 };
	srand(1);
	for (int i = 0; i < 200000; i++) {
		int k = rand() % 40;
		size_t s = (size_t)(rand() % 20 + 1) * PAGE_SIZE;
		if (p[k]) { if (kind[k]) vmap_free(p[k]); else vunmap(p[k]); p[k] = NULL; }
		else if ((kind[k] = rand() & 1)) p[k] = vmap_alloc(s);
		else p[k] = vmap_phys(0xF0000000, s, 1);
	}
	for (int k = 0; k < 40; k++) if (p[k]) { if (kind[k]) vmap_free(p[k]); else vunmap(p[k]); }
	T(empty() && complaints == 3, "nothing left after 200000 steps");
	printf(fails ? "vmap: %d FAILED\n" : "vmap: ok\n", fails);
	return fails != 0;
}
