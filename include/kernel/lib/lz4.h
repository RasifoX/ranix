/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* LZ4 block format (kernel/lib/lz4.c): zram's "lz4" algorithm and the form pages
 * take in the compressed store. */
#ifndef LZ4_H
#define LZ4_H

#include <uapi/types.h>

#define LZ4_MAX_IN     65535
#define LZ4_HASH_BITS  11      /* a table of one page; 12 made real pages 0.2 % smaller */
#define LZ4_TABLE_SIZE (1u << LZ4_HASH_BITS)

/* in[0..n) as one LZ4 block into out; its length, or -1 when it does not fit cap.
 * table: LZ4_TABLE_SIZE entries of scratch. */
long lz4_compress(const uint8_t *in, size_t n, uint8_t *out, size_t cap, uint16_t *table);
/* one LZ4 block into out; the bytes written, or -1 for a malformed block */
long lz4_decompress(const uint8_t *in, size_t n, uint8_t *out, size_t cap);

#endif
