/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef BOOTMAP_H
#define BOOTMAP_H

#ifdef HOST_TEST
#include <stdint.h>
#else
#include <uapi/types.h>
#endif

#define BOOT_NOFIT ((uint64_t)-1)

/* Where `size` bytes fit before there is an allocator: the lowest page-aligned
 * address from lo up, inside the RAM range of s bytes at b, with no part of
 * exc[0..n-1] ([start, end) pairs sorted by start, which may overlap) under it;
 * BOOT_NOFIT when there is none. Pure, tests/host_bootmap.c runs it. */
static inline uint64_t boot_fit(uint64_t b, uint64_t s, uint64_t lo, uint64_t size,
                                uint64_t exc[][2], int n)
{
	uint64_t at = b > lo ? b : lo;
	at = (at + 4095) & ~4095ULL;
	for (int i = 0; i < n; i++)
		if (exc[i][0] < at + size && exc[i][1] > at)
			at = (exc[i][1] + 4095) & ~4095ULL;
	return at + size <= b + s ? at : BOOT_NOFIT;
}

#endif
