/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* XXH64 with seed 0 (kernel/lib/xxh64.c): zstd's checksum. */
#ifndef XXH64_H
#define XXH64_H

#include <uapi/types.h>

typedef struct xxh64 {
	uint64_t acc[4], total;
	uint8_t  held[32];          /* total % 32 bytes that make no stripe yet */
} xxh64_t;

void     xxh64_init(xxh64_t *x);
void     xxh64_update(xxh64_t *x, const uint8_t *data, size_t n);
uint64_t xxh64_final(const xxh64_t *x);

#endif
