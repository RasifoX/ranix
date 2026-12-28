/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef PMM_H
#define PMM_H

#include <uapi/types.h>
#include <kernel/mm/mmu.h>

#ifndef PAGE_SIZE
#define PAGE_SIZE 4096
#endif

/* One of these for every page of physical memory, so its size is a tax on all of
 * it: 16 bytes, 4 MB per GB (0.4%; Linux's struct page is 64). It was 24 with the
 * free blocks' orders and a bitmap in arrays of their own, 6.6 MB per GB. */
typedef struct page {
	uint32_t refcount;
	uint32_t flags;           /* PG_* below */
	union {
		struct { uint32_t free_next, free_prev; };   /* free-list links, page numbers: the buddy's while the page
		                                              * is free, else its owner's (a slab page's list) */
		struct { uint32_t table_rss, table_used; };   /* a user leaf page table: its entries that count in the
		                                               * resident size, and all that are not zero */
		uint64_t swap;        /* PG_SWAPCACHE: the swap entry of its slot (kernel/mm/swap.c) */
	};
} page_t;
_Static_assert(sizeof(page_t) == 16, "page_t is paid for every page of memory");

/* flags: bits 0-15 the page's state, 16-23 free, 24-31 its owner's own (the heap: a slab's class) */
#define PG_MANAGED  (1 << 0)
#define PG_CACHED   (1 << 1)   /* order-0 page parked in a per-CPU buddy magazine */
#define PG_ANON       (1 << 2)   /* private anonymous page: may be swapped (kernel/mm/swap.c) */
#define PG_SWAPCACHE  (1 << 3)   /* in the swap cache; .swap names its slot */
#define PG_SWAPREAD   (1 << 4)   /* being read from swap: wait on swap_wait */
#define PG_SWAPWRITE  (1 << 5)   /* being written to swap: stays in the cache meanwhile */
#define PG_UNSTAMPED  (1 << 6)   /* free since boot, never touched: no poison stamp to check (kernel/mm/buddy.c) */
#define PG_FREE       (1 << 7)   /* first page of a block on the buddy's free lists, of the order in PG_ORDER */
#define PG_ORDER_SHIFT 8
#define PG_ORDER      (15 << PG_ORDER_SHIFT)
#define PG_SWAPLEAVE  (1 << 13)  /* its PTE is a swap entry, but a CPU may still have the old translation: wait on swap_wait */
#define PG_SOLE       (1 << 12)  /* a private page one address space alone maps, though its count says more: a device
                                  * holds it too (vm_pin_user_page). Off when it is shared, or goes to swap */

extern page_t *mem_map;
extern uint64_t mem_map_pages;

uint64_t pmm_map_size(uint64_t mem_limit);   /* of mem_map, whole pages */
void pmm_init(uint64_t map, uint64_t mem_limit);
void pmm_free_region(uint64_t addr, uint64_t size);
void *pmm_alloc(void);
int  pmm_free(void *page);   /* 1 if that was the last reference */
void pmm_hold(void *page);
/* A hold for a device that reaches the page by its physical address (KVM's EPT):
 * one reference plus PMM_PIN_BIAS, as Linux's FOLL_PIN, so the page is seen to
 * be pinned (pmm_maybe_pinned) without a field of its own. Fork then copies it
 * for the child rather than sharing it copy-on-write, which would leave the
 * device on a page its owner no longer has. pmm_unpin takes the bias back and
 * leaves the plain reference for the caller to drop. */
#define PMM_PIN_BIAS 1024u
void pmm_pin(void *page);
void pmm_unpin(void *page);
int  pmm_maybe_pinned(uint64_t paddr);
/* Would a write to this private page be seen by somebody else's program? Then it
 * goes to a copy. A device is not somebody else: it has the page its owner has. */
static inline int pmm_shared(const page_t *pg) { return pg->refcount > 1 && !(pg->flags & PG_SOLE); }
/* A page is about to be shared with a child, or to go to swap (its space's fault_lock
 * held). 1: it stays as it is, a device holds it. 0: go on; PG_SOLE is off. */
int  pmm_must_stay(uint64_t paddr);
long pmm_free_block(uint64_t phys, int order);

page_t *paddr_to_page(uint64_t paddr);

/* For the loops of fork and exit, which count every page a task has: paddr_to_page,
 * pmm_hold and pmm_free without a call for each. */
static inline page_t *pmm_page(uint64_t pa)
{
	uint64_t i = pa >> PAGE_SHIFT;
	return i < mem_map_pages ? &mem_map[i] : NULL;
}
static inline void pmm_page_hold(page_t *pg)
{
	if (pg && (pg->flags & PG_MANAGED)) __atomic_add_fetch(&pg->refcount, 1, __ATOMIC_RELAXED);
}
static inline int pmm_page_free(page_t *pg, uint64_t pa)
{
	if (!pg || !(pg->flags & PG_MANAGED)) return 0;
	uint32_t v = __atomic_load_n(&pg->refcount, __ATOMIC_RELAXED);
	while (v > 1)
		if (__atomic_compare_exchange_n(&pg->refcount, &v, v - 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
			return 0;
	return pmm_free((void *)(uintptr_t)pa);   /* the last one, or one too many */
}
uint64_t page_to_paddr(page_t *page);

uint64_t pmm_free_pages(void);

/* Cache colours. Where the data cache is indexed by virtual address and a way
 * spans more than a page (the BMIPS4350: 16 KB ways over 4 KB pages), a page
 * sits in the cache by the low bits of the page number it is reached through:
 * its colour. Two views of one page at different colours are two copies that
 * do not see each other's stores. The kernel reaches every page at its
 * physical colour, so a page a task maps at an address of the same colour is
 * seen alike by both; a file page takes the colour of its index, and mmap
 * places shared and file mappings so every task maps it there too.
 *
 * pmm_colours: how many (arch_cache_colours; 1 where caches do not alias, and
 * the rest is a plain allocation). pmm_alloc_colour: an order-0 page of the
 * colour of key, a page number (PMM_KEY_VA(va), or a file page index); another
 * colour only when none is free, counted in pmm_colour_miss (/proc/vmstat
 * colour_alloc_miss). pmm_colour_map_miss counts user mappings made at a
 * colour other than the page's (colour_map_miss), which the arch has to keep
 * coherent the slow way. */
uint32_t arch_cache_colours(void);
uint32_t pmm_colours(void);
void    *pmm_alloc_colour(uint64_t key);
#define  PMM_KEY_VA(va) ((uint64_t)(va) >> PAGE_SHIFT)
static inline int pmm_colour_same(uint64_t a, uint64_t b)
{
	return ((a ^ b) & (pmm_colours() - 1)) == 0;   /* two page numbers */
}
extern volatile uint64_t pmm_colour_miss, pmm_colour_map_miss;

/* Code just written to the page at pa through the kernel's view, for a task
 * that runs it at uva: made visible to instruction fetch there. Knowing uva,
 * an arch whose caches are indexed by virtual address maintains one page's
 * lines rather than the whole cache. Default: arch_sync_icache on the kernel's
 * view (kernel/optional.c). */
void arch_sync_icache_page(uint64_t pa, uint64_t uva);

#endif
