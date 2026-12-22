/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* LZ4 block format, written from the format description (lz4_Block_format.md):
 * a block is a run of sequences, each a token (high nibble: literal count, low
 * nibble: match length - 4; 15 means more bytes follow, each adding up to 255),
 * the literals, a 2-byte little-endian offset back into the output and the
 * match's extra length bytes. The last sequence is literals only, the last 5
 * bytes are always literals and no match starts in the last 12. zram offers it
 * as "lz4" so that Debian's zramswap and zramctl, which ask for it by name, get
 * what they ask; the compressed store (kernel/mm/zstore.c) keeps pages in it.
 *
 * Matches are found through a hash of the next four bytes, which holds the last
 * place each was seen (16-bit positions, so one call takes at most 64 KB). A
 * match is stretched both ways. Where nothing matches the search takes longer
 * and longer steps, so data that does not compress is given up on early. Copies
 * go eight bytes at a time while both sides have room for it. */
#include <kernel/lib/lz4.h>

#define MINMATCH   4
#define LASTLIT    5
#define MFLIMIT    12
#define SKIP_SHIFT 6       /* the step grows by one every 64 misses */

static inline uint32_t load32(const uint8_t *p) { uint32_t v; __builtin_memcpy(&v, p, 4); return v; }
static inline uint64_t load64(const uint8_t *p) { uint64_t v; __builtin_memcpy(&v, p, 8); return v; }
static inline void     copy8(uint8_t *d, const uint8_t *s) { uint64_t v = load64(s); __builtin_memcpy(d, &v, 8); }
static inline uint32_t hash4(uint32_t v) { return (v * 2654435761u) >> (32 - LZ4_HASH_BITS); }

/* How many of the first bytes of two different words are the same, as they lie
 * in memory. */
static inline size_t same_bytes(uint64_t diff)
{
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
	return (size_t)__builtin_ctzll(diff) >> 3;
#else
	return (size_t)__builtin_clzll(diff) >> 3;
#endif
}

/* The length a and b agree for, b below end. */
static inline size_t match_len(const uint8_t *a, const uint8_t *b, const uint8_t *end)
{
	const uint8_t *from = b;
	while (b + 8 <= end) {
		uint64_t d = load64(a) ^ load64(b);
		if (d) return (size_t)(b - from) + same_bytes(d);
		a += 8;
		b += 8;
	}
	while (b < end && *a == *b) { a++; b++; }
	return (size_t)(b - from);
}

/* A length past the token's 15: bytes of 255, then the rest. The room for it
 * was checked. */
static inline uint8_t *put_len(uint8_t *o, size_t len)
{
	for (; len >= 255; len -= 255) *o++ = 255;
	*o++ = (uint8_t)len;
	return o;
}

/* One sequence: lits literal bytes from lit, then (if mlen) a match at off. The
 * new end of the output, or NULL when it does not fit. */
static uint8_t *put_seq(uint8_t *o, const uint8_t *oend, const uint8_t *lit, size_t lits, size_t off, size_t mlen)
{
	size_t ml = mlen ? mlen - MINMATCH : 0;
	/* the most it can take: token, lengths, literals, offset */
	if ((size_t)(oend - o) < 1 + lits / 255 + 1 + lits + (mlen ? 2 + ml / 255 + 1 : 0)) {
		/* exact: a length byte only where the nibble is full */
		size_t need = 1 + (lits >= 15 ? (lits - 15) / 255 + 1 : 0) + lits + (mlen ? 2 + (ml >= 15 ? (ml - 15) / 255 + 1 : 0) : 0);
		if ((size_t)(oend - o) < need) return NULL;
	}
	*o++ = (uint8_t)((lits >= 15 ? 15 : lits) << 4 | (ml >= 15 ? 15 : ml));
	if (lits >= 15) o = put_len(o, lits - 15);
	if ((size_t)(oend - o) >= lits + 8 && mlen) {
		/* a match follows, so lit has at least MFLIMIT bytes after it */
		size_t i = 0;
		do { copy8(o + i, lit + i); i += 8; } while (i < lits);
	} else {
		for (size_t i = 0; i < lits; i++) o[i] = lit[i];
	}
	o += lits;
	if (!mlen) return o;
	*o++ = (uint8_t)off;
	*o++ = (uint8_t)(off >> 8);
	if (ml >= 15) o = put_len(o, ml - 15);
	return o;
}

long lz4_compress(const uint8_t *in, size_t n, uint8_t *out, size_t cap, uint16_t *table)
{
	if (n > LZ4_MAX_IN) return -1;
	const uint8_t *oend = out + cap, *anchor = in, *end = in + n;
	uint8_t *o = out;
	if (n > MFLIMIT) {
		const uint8_t *limit = end - MFLIMIT, *mend = end - LASTLIT;   /* a match starts below limit, ends by mend */
		for (size_t k = 0; k < LZ4_TABLE_SIZE; k++) table[k] = 0;      /* place 0 stands for nothing too: it is compared */
		const uint8_t *p = in + 1;
		uint32_t miss = 1u << SKIP_SHIFT;
		while (p < limit) {
			uint32_t v = load32(p), h = hash4(v);
			const uint8_t *m = in + table[h];
			table[h] = (uint16_t)(p - in);
			if (load32(m) != v) { p += miss++ >> SKIP_SHIFT; continue; }
			while (p > anchor && m > in && p[-1] == m[-1]) { p--; m--; }
			size_t len = MINMATCH + match_len(m + MINMATCH, p + MINMATCH, mend);
			o = put_seq(o, oend, anchor, (size_t)(p - anchor), (size_t)(p - m), len);
			if (!o) return -1;
			p += len;
			anchor = p;
			miss = 1u << SKIP_SHIFT;
			if (p < limit) table[hash4(load32(p - 2))] = (uint16_t)(p - 2 - in);
		}
	}
	o = put_seq(o, oend, anchor, (size_t)(end - anchor), 0, 0);
	return o ? (long)(o - out) : -1;
}

/* A length's extra bytes, added to *len; the new place in the input, or NULL
 * past its end. */
static inline const uint8_t *get_len(const uint8_t *p, const uint8_t *iend, size_t *len)
{
	uint8_t b;
	do {
		if (p >= iend) return NULL;
		b = *p++;
		*len += b;
	} while (b == 255);
	return p;
}

long lz4_decompress(const uint8_t *in, size_t n, uint8_t *out, size_t cap)
{
	const uint8_t *p = in, *iend = in + n;
	uint8_t *o = out, *oend = out + cap;
	while (p < iend) {
		uint8_t tok = *p++;
		size_t lits = tok >> 4;
		/* most sequences are short: with room for more than they can take on both
		 * sides, whole words are copied and the tail is written over next */
		if (lits != 15 && (tok & 15) != 15 && iend - p >= 16 + 2 && oend - o >= 14 + 18 + 8) {
			copy8(o, p);
			copy8(o + 8, p + 8);
			size_t off = (size_t)p[lits] | (size_t)p[lits + 1] << 8;
			uint8_t *d = o + lits;
			if (off >= 8 && off <= (size_t)(d - out)) {
				const uint8_t *m = d - off;
				copy8(d, m);
				copy8(d + 8, m + 8);
				copy8(d + 16, m + 16);
				p += lits + 2;
				o = d + (tok & 15) + MINMATCH;
				continue;
			}
		}
		if (lits == 15 && !(p = get_len(p, iend, &lits))) return -1;
		size_t ileft = (size_t)(iend - p), oleft = (size_t)(oend - o);
		if (lits > ileft || lits > oleft) return -1;
		if (ileft >= lits + 8 && oleft >= lits + 8) {
			for (size_t i = 0; i < lits; i += 8) copy8(o + i, p + i);
		} else {
			for (size_t i = 0; i < lits; i++) o[i] = p[i];
		}
		p += lits;
		o += lits;
		if (p == iend) return (long)(o - out);     /* the last sequence has no match */
		if (iend - p < 2) return -1;
		size_t off = (size_t)p[0] | (size_t)p[1] << 8, len = tok & 15;
		p += 2;
		if (len == 15 && !(p = get_len(p, iend, &len))) return -1;
		len += MINMATCH;
		oleft = (size_t)(oend - o);
		if (!off || off > (size_t)(o - out) || len > oleft) return -1;
		const uint8_t *m = o - off;
		if (oleft >= len + 8) {
			/* nearer than eight bytes, the match repeats what it writes: the first
			 * bytes one by one, until what lies eight back is the pattern again */
			size_t i = 0;
			if (off < 8) {
				for (; i < 8; i++) o[i] = m[i];
				m = o - off * ((off + 7) / off);     /* the nearest multiple of off that is 8 or more */
			}
			for (; i < len; i += 8) copy8(o + i, m + i);
		} else {
			for (size_t i = 0; i < len; i++) o[i] = m[i];
		}
		o += len;
	}
	return -1;                                     /* ended right after a match: not a block */
}
