/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_LIB_MEMRANGES_H
#define KERNEL_LIB_MEMRANGES_H

#ifdef HOST_TEST
#include <stdint.h>
#else
#include <uapi/types.h>
#endif

/* A set of physical address ranges, whole pages, sorted, none touching the
 * next: the free memory before the page allocator runs (kernel/mm/bootmem.c).
 * No lock and no other kernel code; tests/host_memranges.c runs it on the host.
 * 128 is what the multiboot parser keeps (arch/x86_64/multiboot2.c), the rest is
 * for the holes that memranges_cut makes. */
#define MEMRANGES      (128 + 32)
#define MEMRANGES_PAGE 4096ULL

typedef struct {
	struct { uint64_t lo, hi; } r[MEMRANGES];   /* hi: exclusive */
	int      n;
	uint64_t lost;    /* bytes dropped, the smallest range first, when r was full */
} memranges_t;

/* The whole pages inside base..base+size join the set. */
void     memranges_add(memranges_t *m, uint64_t base, uint64_t size);
/* Every page that base..base+size touches leaves it. */
void     memranges_cut(memranges_t *m, uint64_t base, uint64_t size);
/* bytes, rounded up to pages, contiguous, from the highest place that ends at or
 * below limit; they leave the set. 0: no such place. */
uint64_t memranges_take(memranges_t *m, uint64_t bytes, uint64_t limit);
uint64_t memranges_bytes(const memranges_t *m);

#endif
