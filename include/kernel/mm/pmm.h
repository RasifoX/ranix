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

typedef struct page {
	uint32_t refcount;
	uint32_t flags;
	union {
		uint64_t free_next;   /* buddy free-list link (page index; valid only while free) */
		uint64_t swap;        /* PG_SWAPCACHE: the swap entry of its slot (kernel/mm/swap.c) */
	};
	uint64_t free_prev;
} page_t;

#define PG_MANAGED  (1 << 0)
#define PG_CACHED   (1 << 1)   /* order-0 page parked in a per-CPU buddy magazine */
#define PG_ANON       (1 << 2)   /* private anonymous page: may be swapped (kernel/mm/swap.c) */
#define PG_SWAPCACHE  (1 << 3)   /* in the swap cache; .swap names its slot */
#define PG_SWAPREAD   (1 << 4)   /* being read from swap: wait on swap_wait */
#define PG_SWAPWRITE  (1 << 5)   /* being written to swap: stays in the cache meanwhile */

extern page_t *mem_map;

uint64_t pmm_init(uint64_t mem_start, uint64_t mem_limit);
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
long pmm_free_block(uint64_t phys, int order);

page_t *paddr_to_page(uint64_t paddr);
uint64_t page_to_paddr(page_t *page);

uint64_t pmm_free_pages(void);

#endif
