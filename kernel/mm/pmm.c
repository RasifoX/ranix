/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/export.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/buddy.h>
#include <kernel/sync.h>
#include <kernel/kprintf.h>

uint64_t pmm_map_size(uint64_t limit) { return buddy_map_size(limit); }
void     pmm_init(uint64_t map, uint64_t limit) { buddy_init(map, limit); }
void     pmm_free_region(uint64_t addr, uint64_t size) { buddy_add_region(addr, size); }
void    *pmm_alloc(void)   { return buddy_alloc(0); }

volatile uint64_t pmm_colour_miss, pmm_colour_map_miss;
/* asked each time: the arch learns its caches during boot, after the first
 * pages are handed out */
uint32_t pmm_colours(void)
{
	uint32_t n = arch_cache_colours();
	return (n && !(n & (n - 1))) ? n : 1;   /* a power of two, else none */
}

void *pmm_alloc_colour(uint64_t key)
{
	uint32_t n = pmm_colours();
	if (n == 1) return buddy_alloc(0);
	void *p = buddy_alloc_colour((uint32_t)(key & (n - 1)), n - 1);
	if (p) return p;
	p = buddy_alloc(0);
	if (p) atomic_fetch_add64(&pmm_colour_miss, 1);
	return p;
}

/* A page's references change by atomic operations, not under a lock: a
 * holder already owns a reference, so only the drop to zero needs care, and
 * the one that makes it frees the page. A file page is held and dropped once
 * per mapping, and under one global lock four CPUs mapping a library's pages
 * spent more time waiting on it than in the program (Casper, 12-20). The
 * allocator's own stores (1 on allocation, 0 on free) are on pages nobody else
 * holds. */
void pmm_hold(void *p)
{
	page_t *pg = paddr_to_page((uint64_t)p);
	if (!pg || !(pg->flags & PG_MANAGED)) return;
	__atomic_add_fetch(&pg->refcount, 1, __ATOMIC_RELAXED);
}
EXPORT(pmm_hold);

void pmm_pin(void *p)
{
	page_t *pg = paddr_to_page((uint64_t)p);
	if (!pg || !(pg->flags & PG_MANAGED)) return;
	__atomic_add_fetch(&pg->refcount, 1 + PMM_PIN_BIAS, __ATOMIC_RELAXED);
}

void pmm_unpin(void *p)
{
	page_t *pg = paddr_to_page((uint64_t)p);
	if (!pg || !(pg->flags & PG_MANAGED)) return;
	uint32_t v = __atomic_load_n(&pg->refcount, __ATOMIC_RELAXED);
	do {
		if (v <= PMM_PIN_BIAS) {
			kprintf(KERN_ERR "mm: pmm_unpin of a page not pinned phys=%p\n", p);
			return;
		}
	} while (!__atomic_compare_exchange_n(&pg->refcount, &v, v - PMM_PIN_BIAS, 0,
	                                      __ATOMIC_RELAXED, __ATOMIC_RELAXED));
}

int pmm_maybe_pinned(uint64_t pa)
{
	page_t *pg = paddr_to_page(pa);
	return pg && (pg->flags & PG_MANAGED) && __atomic_load_n(&pg->refcount, __ATOMIC_RELAXED) >= PMM_PIN_BIAS;
}

/* The mark is asked first: past 1023 processes that share it any page has the
 * count of a pinned one, and none of those is one space's alone. */
int pmm_must_stay(uint64_t pa)
{
	page_t *pg = paddr_to_page(pa);
	if (!pg || !(pg->flags & PG_SOLE)) return 0;
	if (pmm_maybe_pinned(pa)) return 1;
	atomic_and32(&pg->flags, ~(uint32_t)PG_SOLE);
	return 0;
}

int pmm_free(void *p)
{
	page_t *pg = paddr_to_page((uint64_t)p);
	if (!pg || !(pg->flags & PG_MANAGED)) return 0;

	/* release: this holder's stores to the page come before whoever frees it */
	uint32_t v = __atomic_load_n(&pg->refcount, __ATOMIC_RELAXED);
	do {
		if (v == 0) {
			kprintf(KERN_ERR "mm: pmm_free double free phys=%p\n", p);
			return 0;
		}
	} while (!__atomic_compare_exchange_n(&pg->refcount, &v, v - 1, 0,
	                                      __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
	if (v != 1) return 0;
	buddy_free((uint64_t)p, 0);
	return 1;
}

/* Release a buddy block; returns the pages actually freed. With a page still
 * mapped it goes page by page, so that page stays until the mapping lets go of it;
 * otherwise whole, which keeps it out of the per-CPU caches, where its pages would
 * stop the block from merging. */
long pmm_free_block(uint64_t phys, int order)
{
	/* the caller holds a reference to each page: at 1 each it is the only
	 * holder, and no one can take a new one without having one already */
	uint64_t n = 1ULL << order;
	int sole = 1;
	for (uint64_t i = 0; i < n && sole; i++)
		sole = __atomic_load_n(&paddr_to_page(phys + i * PAGE_SIZE)->refcount, __ATOMIC_ACQUIRE) == 1;
	if (sole) { buddy_free(phys, order); return (long)n; }
	long freed = 0;
	for (uint64_t i = 0; i < n; i++)
		freed += pmm_free((void *)(phys + i * PAGE_SIZE));
	return freed;
}
EXPORT(pmm_free_block);

uint64_t pmm_free_pages(void) { return buddy_free_pages(); }
