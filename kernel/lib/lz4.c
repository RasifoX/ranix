/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* LZ4 block format, written from the format description (lz4_Block_format.md):
 * a block is a run of sequences, each a token (high nibble: literal count, low
 * nibble: match length - 4; 15 means more bytes follow, each adding up to 255),
 * the literals, a 2-byte little-endian offset back into the output and the
 * match's extra length bytes. The last sequence is literals only, the last 5
 * bytes are always literals and no match starts in the last 12. Greedy matching
 * through a hash of the next four bytes, as lzr.c does; the table holds 16-bit
 * positions, so one call takes at most 64 KB. zram offers it as "lz4" so that
 * Debian's zramswap and zramctl, which ask for it by name, get what they ask. */
#include <kernel/lib/lz4.h>

#define MINMATCH   4
#define LASTLIT    5
#define MFLIMIT    12

static uint32_t read32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint32_t hash4(const uint8_t *p)
{
	return (read32(p) * 2654435761u) >> (32 - LZ4_HASH_BITS);
}

/* a length past the token's 15: bytes of 255, then the rest; the new out or -1 */
static long put_len(uint8_t *out, size_t cap, long o, size_t len)
{
	while (len >= 255) {
		if ((size_t)o >= cap) return -1;
		out[o++] = 255;
		len -= 255;
	}
	if ((size_t)o >= cap) return -1;
	out[o++] = (uint8_t)len;
	return o;
}

/* one sequence: lits literal bytes from lit, then (if mlen) a match at off */
static long put_seq(uint8_t *out, size_t cap, long o, const uint8_t *lit, size_t lits,
                    size_t off, size_t mlen)
{
	if ((size_t)o >= cap) return -1;
	long tok = o++;
	size_t ml = mlen ? mlen - MINMATCH : 0;
	out[tok] = (uint8_t)((lits >= 15 ? 15 : lits) << 4 | (ml >= 15 ? 15 : ml));
	if (lits >= 15 && (o = put_len(out, cap, o, lits - 15)) < 0) return -1;
	if ((size_t)o + lits > cap) return -1;
	for (size_t i = 0; i < lits; i++) out[o + (long)i] = lit[i];
	o += (long)lits;
	if (!mlen) return o;
	if ((size_t)o + 2 > cap) return -1;
	out[o++] = (uint8_t)off;
	out[o++] = (uint8_t)(off >> 8);
	if (ml >= 15 && (o = put_len(out, cap, o, ml - 15)) < 0) return -1;
	return o;
}

long lz4_compress(const uint8_t *in, size_t n, uint8_t *out, size_t cap, uint16_t *table)
{
	if (n > LZ4_MAX_IN) return -1;
	long o = 0;
	size_t anchor = 0, i = 0;
	if (n >= MFLIMIT + 1) {
		for (size_t k = 0; k < LZ4_TABLE_SIZE; k++) table[k] = 0xFFFF;
		size_t limit = n - MFLIMIT;              /* a match starts before here */
		while (i < limit) {
			uint32_t h = hash4(in + i);
			size_t cand = table[h];
			table[h] = (uint16_t)i;
			if (cand == 0xFFFF || cand >= i || i - cand > 65535 || read32(in + cand) != read32(in + i)) {
				i++;
				continue;
			}
			size_t m = MINMATCH, end = n - LASTLIT;   /* a match ends before the last literals */
			while (i + m < end && in[cand + m] == in[i + m]) m++;
			if ((o = put_seq(out, cap, o, in + anchor, i - anchor, i - cand, m)) < 0) return -1;
			i += m;
			anchor = i;
		}
	}
	return put_seq(out, cap, o, in + anchor, n - anchor, 0, 0);
}

/* a length's extra bytes; the new position in, or -1 past the end */
static long get_len(const uint8_t *in, size_t n, long p, size_t *len)
{
	uint8_t b;
	do {
		if ((size_t)p >= n) return -1;
		b = in[p++];
		*len += b;
	} while (b == 255);
	return p;
}

long lz4_decompress(const uint8_t *in, size_t n, uint8_t *out, size_t cap)
{
	long p = 0;
	size_t o = 0;
	while ((size_t)p < n) {
		uint8_t tok = in[p++];
		size_t lits = tok >> 4;
		if (lits == 15 && (p = get_len(in, n, p, &lits)) < 0) return -1;
		if ((size_t)p + lits > n || o + lits > cap) return -1;
		for (size_t k = 0; k < lits; k++) out[o + k] = in[p + (long)k];
		p += (long)lits;
		o += lits;
		if ((size_t)p == n) return (long)o;     /* the last sequence has no match */
		if ((size_t)p + 2 > n) return -1;
		size_t off = (size_t)in[p] | (size_t)in[p + 1] << 8;
		p += 2;
		size_t mlen = (tok & 15);
		if (mlen == 15 && (p = get_len(in, n, p, &mlen)) < 0) return -1;
		mlen += MINMATCH;
		if (!off || off > o || o + mlen > cap) return -1;
		for (size_t k = 0; k < mlen; k++) out[o + k] = out[o - off + k];   /* may overlap: byte by byte */
		o += mlen;
	}
	return -1;   /* ended right after a match: not a block */
}
