/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Kernel mappings that are given back (vmap.h). */
#include <kernel/export.h>
#include <kernel/kprintf.h>
#include <kernel/lib/avl.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/vm.h>
#include <kernel/mm/vmap.h>
#include <kernel/sync.h>
#include <asm/arch.h>
#include <asm/mmu.h>

#ifdef ARCH_VMAP_BASE

typedef struct {
	struct avl_node node;
	uint64_t va;
	size_t   pages;      /* mapped; the page after them stays empty */
	int      owned;      /* the pages are the area's: vmap_alloc */
} area_t;

typedef struct {
	uint64_t base, size, cursor;
	struct avl_root areas;
} window_t;
static window_t windows[] = {
	{ .base = ARCH_VMAP_BASE, .size = ARCH_VMAP_SIZE, .cursor = ARCH_VMAP_BASE },
#ifdef ARCH_MODULE_BASE
	/* code of modules, near enough to the kernel for its calls */
	{ .base = ARCH_MODULE_BASE, .size = ARCH_MODULE_SIZE, .cursor = ARCH_MODULE_BASE },
#endif
};
static spinlock_t area_lock = SPINLOCK_INIT;
static uint64_t mapped_pages;

static window_t *window_of(uint64_t va)
{
	for (size_t i = 0; i < sizeof(windows) / sizeof(windows[0]); i++)
		if (va - windows[i].base < windows[i].size) return &windows[i];
	return NULL;
}

/* the area at or below va, or the first above it when after is set */
static area_t *area_find(const window_t *w, uint64_t va, int after)
{
	struct avl_node *n = w->areas.node;
	area_t *best = NULL;
	while (n) {
		area_t *a = avl_entry(n, area_t, node);
		if (after ? a->va > va : a->va <= va) {
			best = a;
			n = after ? n->left : n->right;
		} else {
			n = after ? n->right : n->left;
		}
	}
	return best;
}

static void area_insert(window_t *w, area_t *a)
{
	struct avl_node *n = w->areas.node, *parent = NULL;
	int dir = 0;
	while (n) {
		parent = n;
		dir = a->va > avl_entry(n, area_t, node)->va;
		n = dir ? n->right : n->left;
	}
	avl_link(&w->areas, &a->node, parent, dir, NULL);
}

/* The next hole from where the last one was found, so an address comes back as
 * late as the window allows: a use after vunmap faults instead of reading
 * somebody else's memory. */
static int area_place(window_t *w, area_t *a)
{
	if (a->pages >= w->size / PAGE_SIZE) return -1;
	uint64_t need = (a->pages + 1) * PAGE_SIZE;
	uint64_t at = w->cursor;
	for (int wrapped = 0; ; ) {
		area_t *lo = area_find(w, at, 0);
		if (lo && lo->va + (lo->pages + 1) * PAGE_SIZE > at) at = lo->va + (lo->pages + 1) * PAGE_SIZE;
		if (at + need > w->base + w->size) {
			if (wrapped++) return -1;
			at = w->base;
			continue;
		}
		area_t *hi = area_find(w, at - 1, 1);      /* one that begins right at at, too */
		if (!hi || at + need <= hi->va) break;
		at = hi->va;
	}
	a->va = at;
	w->cursor = at + need;
	area_insert(w, a);
	mapped_pages += a->pages;
	return 0;
}

static area_t *area_new(window_t *w, size_t pages, int owned)
{
	area_t *a = pages ? kmalloc(sizeof(*a)) : NULL;
	if (!a) return NULL;
	a->pages = pages;
	a->owned = owned;
	uint64_t f = spin_lock_irq(&area_lock);
	int r = area_place(w, a);
	spin_unlock_irq(&area_lock, f);
	if (r) { kfree(a); return NULL; }
	return a;
}

/* the first n pages out of the tables and every CPU's TLB, then the area */
static void area_drop(area_t *a, size_t n)
{
	vm_space_t *vs = kernel_vm_space;
	uint64_t end = a->va + n * PAGE_SIZE;
	uint64_t *held = a->owned && n ? kmalloc(n * sizeof(*held)) : NULL;
	for (size_t i = 0; i < n; i++) {
		uint64_t va = a->va + i * PAGE_SIZE;
		uint64_t f = spin_lock_irq(&vs->fault_lock);
		uint64_t *pte;
		arch_pte_own(vs, va, &pte);   /* the kernel's tables are never shared: cannot fail */
		uint64_t pa = pte ? arch_vm_get_paddr(vs->root, va) & PAGE_MASK : 0;
		if (pte) arch_pte_drop(vs, va, pte);
		spin_unlock_irq(&vs->fault_lock, f);
		if (!a->owned) continue;
		if (held) { held[i] = pa; continue; }
		/* no room for the list: a flush for each page, slow but right */
		arch_tlb_flush_local(vs, va, va + PAGE_SIZE);
		arch_tlb_flush_range(vs, va, va + PAGE_SIZE);
		if (pa) pmm_free((void *)pa);
	}
	if (n) {
		arch_tlb_flush_local(vs, a->va, end);
		arch_tlb_flush_range(vs, a->va, end);
	}
	for (size_t i = 0; held && i < n; i++)
		if (held[i]) pmm_free((void *)held[i]);
	kfree(held);
	uint64_t f = spin_lock_irq(&area_lock);
	avl_erase(&window_of(a->va)->areas, &a->node, NULL);
	mapped_pages -= a->pages;
	spin_unlock_irq(&area_lock, f);
	kfree(a);
}

/* page tables of the window are made once and kept */
static int area_map(area_t *a, size_t i, uint64_t pa, uint32_t flags)
{
	return vm_map_one(kernel_vm_space, a->va + i * PAGE_SIZE, pa, flags | VM_NOFREE);
}

void vmap_init(void)
{
	/* one table for each top entry of the window, now, while no process has a
	 * copy of the kernel's: vm_create and vm_copy take it over from here */
	for (uint64_t va = ARCH_VMAP_BASE; va < ARCH_VMAP_BASE + ARCH_VMAP_SIZE; va += ARCH_VMAP_TOP_SPAN) {
		uint64_t f = spin_lock_irq(&kernel_vm_space->fault_lock);
		uint64_t *pte = arch_pte_make(kernel_vm_space, va);
		spin_unlock_irq(&kernel_vm_space->fault_lock, f);
		if (!pte) kprintf(KERN_ERR "vmap: no memory for the window's page tables\n");
	}
}

void *vmap_pages(const uint64_t *pa, size_t n, uint32_t flags)
{
	area_t *a = area_new(&windows[0], n, 0);
	if (!a) return NULL;
	for (size_t i = 0; i < n; i++)
		if (area_map(a, i, pa[i], flags)) { area_drop(a, i); return NULL; }
	return (void *)a->va;
}
EXPORT(vmap_pages);

void *vmap_phys(uint64_t pa, size_t size, uint32_t flags)
{
	uint64_t off = pa & (PAGE_SIZE - 1);
	if (!size || size + off < size) return NULL;
	size_t n = (size + off + PAGE_SIZE - 1) / PAGE_SIZE;
	area_t *a = area_new(&windows[0], n, 0);
	if (!a) return NULL;
	for (size_t i = 0; i < n; i++)
		if (area_map(a, i, pa - off + i * PAGE_SIZE, flags)) { area_drop(a, i); return NULL; }
	return (void *)(a->va + off);
}
EXPORT(vmap_phys);

static void *alloc_in(window_t *w, size_t size)
{
	size_t n = (size + PAGE_SIZE - 1) / PAGE_SIZE;
	if (!size || n * PAGE_SIZE < size || n > pmm_free_pages()) return NULL;
	area_t *a = area_new(w, n, 1);
	if (!a) return NULL;
	for (size_t i = 0; i < n; i++) {
		void *p = pmm_alloc();
		if (!p) { area_drop(a, i); return NULL; }
		memset((void *)PHYS_TO_VIRT((uint64_t)p), 0, PAGE_SIZE);
		if (area_map(a, i, (uint64_t)p, VM_READ | VM_WRITE)) {
			pmm_free(p);
			area_drop(a, i);
			return NULL;
		}
	}
	return (void *)a->va;
}

void *vmap_alloc(size_t size) { return alloc_in(&windows[0], size); }
EXPORT(vmap_alloc);

#ifdef ARCH_MODULE_BASE
void *vmap_alloc_code(size_t size) { return alloc_in(&windows[1], size); }

int vmap_protect(void *p, size_t size, uint32_t flags)
{
	vm_space_t *vs = kernel_vm_space;
	uint64_t va = (uint64_t)p, end = va + ((size + PAGE_SIZE - 1) & PAGE_MASK);
	int r = 0;
	for (uint64_t v = va; v < end; v += PAGE_SIZE) {
		uint64_t f = spin_lock_irq(&vs->fault_lock);
		uint64_t *pte;
		arch_pte_own(vs, v, &pte);
		uint64_t pa = pte ? arch_vm_get_paddr(vs->root, v) & PAGE_MASK : 0;
		if (pa) arch_pte_rights(vs, v, pte, pa, flags | VM_NOFREE);
		else r = -1;
		spin_unlock_irq(&vs->fault_lock, f);
	}
	arch_tlb_flush_local(vs, va, end);
	arch_tlb_flush_range(vs, va, end);
	return r;
}
#endif

static void unmap(void *p, int owned)
{
	if (!p) return;
	const window_t *w = window_of((uint64_t)p);
	uint64_t f = spin_lock_irq(&area_lock);
	area_t *a = w ? area_find(w, (uint64_t)p, 0) : NULL;
	if (a && ((uint64_t)p - a->va >= PAGE_SIZE || a->owned != owned)) a = NULL;
	spin_unlock_irq(&area_lock, f);
	if (!a) {
		kprintf(KERN_ERR "vmap: %p was not mapped so, from %p\n", p, __builtin_return_address(0));
		return;
	}
	area_drop(a, a->pages);
}

void vunmap(void *va)    { unmap(va, 0); }
EXPORT(vunmap);
void vmap_free(void *va) { unmap(va, 1); }
EXPORT(vmap_free);

int vmap_is(const void *va)
{
	return (uint64_t)va >= ARCH_VMAP_BASE && (uint64_t)va < ARCH_VMAP_BASE + ARCH_VMAP_SIZE;
}
EXPORT(vmap_is);

uint64_t vmap_mapped_bytes(void) { return __atomic_load_n(&mapped_pages, __ATOMIC_RELAXED) * PAGE_SIZE; }

#else
/* an address space without room for the window: nothing uses it there */
void vmap_init(void) {}
#endif
