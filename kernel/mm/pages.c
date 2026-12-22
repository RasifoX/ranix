/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/mm/pages.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/mmu.h>
#include <kernel/lib/string.h>

/* Give back pages first..end (page numbers) in the largest aligned blocks. */
static void run_free(uint64_t first, uint64_t end)
{
	while (first < end) {
		int o = 0;
		while (o + 1 < BUDDY_MAX_ORDER && !(first & ((2ULL << o) - 1)) && first + (2ULL << o) <= end) o++;
		buddy_free(first << PAGE_SHIFT, o);
		first += 1ULL << o;
	}
}

uint64_t ram_share(uint32_t part, uint64_t min, uint64_t max)
{
	uint64_t want = buddy_total_pages() * PAGE_SIZE / part, n = min;
	while (n < max && n * 2 <= want) n *= 2;
	return n;
}

void *pages_zalloc(size_t bytes)
{
	uint64_t n = ((uint64_t)bytes + PAGE_SIZE - 1) >> PAGE_SHIFT;
	int o = 0;
	while ((1ULL << o) < n) o++;
	if (!n || o >= BUDDY_MAX_ORDER) return NULL;
	uint64_t pa = (uint64_t)(uintptr_t)buddy_alloc(o);
	if (!pa) return NULL;
	run_free((pa >> PAGE_SHIFT) + n, (pa >> PAGE_SHIFT) + (1ULL << o));
	void *va = (void *)PHYS_TO_VIRT(pa);
	memset(va, 0, (size_t)n << PAGE_SHIFT);
	return va;
}

void pages_free(void *va, size_t bytes)
{
	if (!va) return;
	uint64_t p = VIRT_TO_PHYS((uint64_t)(uintptr_t)va) >> PAGE_SHIFT;
	run_free(p, p + (((uint64_t)bytes + PAGE_SIZE - 1) >> PAGE_SHIFT));
}
