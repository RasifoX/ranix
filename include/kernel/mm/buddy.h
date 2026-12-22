/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef BUDDY_H
#define BUDDY_H

#include <uapi/types.h>

#define BUDDY_MAX_ORDER  14   /* 2^13 pages = 32 MB max single alloc */

/* The page map of memory that ends at limit: its size in whole pages, and the
 * allocator's start with the map at base (memory comes with buddy_add_region). */
uint64_t buddy_map_size(uint64_t limit);
void     buddy_init(uint64_t base, uint64_t limit);
/* Allocate the per-CPU order-0 magazine caches (sized to ncpus) and enable the
 * lock-free fast path. Call once after the heap and CPU count are known. */
void     buddy_init_percpu(int ncpus);
void     buddy_add_region(uint64_t addr, uint64_t size);
void    *buddy_alloc(int order);
void    *buddy_alloc_colour(uint32_t colour, uint32_t mask);   /* see pmm_alloc_colour */
void     buddy_free(uint64_t addr, int order);
uint64_t buddy_free_pages(void);
uint64_t buddy_total_pages(void);

extern volatile uint64_t buddy_direct_reclaims;
extern volatile int mm_reclaim_ready;
/* clean caches given back for a failed allocation (kernel/mm/reclaim.c); pages */
uint64_t mm_direct_reclaim(uint64_t want);
uint64_t mm_reclaim_cache(uint64_t want);   /* the same, refused where a reclaim must not start */
#endif
