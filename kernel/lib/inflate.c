/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* gzip members (RFC 1952) and the deflate data in them (RFC 1951), from the two
 * documents. */
#include <kernel/lib/window.h>
#include <kernel/lib/crc32.h>
#include <kernel/mm/heap.h>

#define REACH     32768
#define CODE_MAX  15          /* bits of the longest code */
#define FAST_BITS 10
#define LIT_MAX   286
#define DIST_MAX  30

typedef struct {
	uint16_t fast[1 << FAST_BITS];     /* by the next bits: symbol << 4 | length; 0: a longer code, or none */
	uint16_t count[CODE_MAX + 1];      /* codes of each length */
	uint16_t sym[288];                 /* the symbols in the order of their codes */
} huff_t;

typedef struct {
	unpack_in_t *in;
	const char  *why;
	uint64_t     hold;                 /* bits read ahead, the next one lowest */
	int          n;                    /* how many */
	int          made_up;              /* of these, zeros added past the end of the input */
	window_t     w;
	uint32_t     crc;
	huff_t       lit, dist;
	uint8_t      len[LIT_MAX + 2 + DIST_MAX + 2];
} inflate_t;

static int bad(inflate_t *z, const char *why) { z->why = why; return -EINVAL; }
static int cut(inflate_t *z) { return bad(z, "ends too early"); }

/* 56 bits or more in hold. Whole words are only read while they all lie in this
 * piece of the input, so what is left over at the end can be given back. */
static inline void fill(inflate_t *z)
{
	if (z->in->end - z->in->at >= 8) {
		z->hold |= le64(z->in->at) << z->n;
		z->in->at += (63 - z->n) >> 3;
		z->n |= 56;
	}
}
/* need bits (32 at most), one byte at a time near the end of a piece */
static inline void want(inflate_t *z, int need)
{
	if (z->n >= need) return;
	fill(z);
	while (z->n < need) {
		int c = in_byte(z->in);
		if (c < 0) { c = 0; z->made_up += 8; }
		z->hold |= (uint64_t)c << z->n;
		z->n += 8;
	}
}
static inline uint32_t take(inflate_t *z, int k)
{
	uint32_t v = (uint32_t)(z->hold & ((1ull << k) - 1));
	z->hold >>= k;
	z->n -= k;
	return v;
}
static inline uint32_t bits(inflate_t *z, int k) { want(z, k); return take(z, k); }
static inline int past_end(const inflate_t *z) { return z->n < z->made_up; }

/* The canonical codes of RFC 1951 3.2.2 from their lengths; -1 when they are too
 * many or too few. A code with one symbol, or none, may be incomplete. */
static int huff_make(huff_t *h, const uint8_t *len, int n)
{
	uint16_t at[CODE_MAX + 2], code[CODE_MAX + 2];
	memset(h, 0, sizeof *h);
	for (int i = 0; i < n; i++) h->count[len[i]]++;
	int used = n - h->count[0], left = 1;
	h->count[0] = 0;
	at[1] = code[1] = 0;
	for (int l = 1; l <= CODE_MAX; l++) {
		left = left * 2 - h->count[l];
		if (left < 0) return -1;
		at[l + 1] = (uint16_t)(at[l] + h->count[l]);
		code[l + 1] = (uint16_t)((code[l] + h->count[l]) << 1);
	}
	if (left && !(used == 0 || (used == 1 && h->count[1]))) return -1;
	for (int i = 0; i < n; i++) {
		int l = len[i];
		if (!l) continue;
		h->sym[at[l]++] = (uint16_t)i;
		uint32_t c = code[l]++, turned = 0;
		if (l > FAST_BITS) continue;
		for (int b = 0; b < l; b++) turned |= (c >> b & 1) << (l - 1 - b);   /* a code comes highest bit first */
		for (; turned < 1u << FAST_BITS; turned += 1u << l) h->fast[turned] = (uint16_t)(i << 4 | l);
	}
	return 0;
}

/* The next symbol, 15 bits being there; -1: no such code. */
static inline int huff_get(inflate_t *z, const huff_t *h)
{
	uint32_t e = h->fast[z->hold & ((1u << FAST_BITS) - 1)];
	if (e) {
		z->hold >>= e & 15;
		z->n -= (int)(e & 15);
		return (int)(e >> 4);
	}
	/* codes of one length follow each other, and come after those of the shorter */
	uint32_t code = 0, first = 0, before = 0;
	for (int l = 1; l <= CODE_MAX; l++) {
		code |= (uint32_t)(z->hold >> (l - 1)) & 1;
		uint32_t c = h->count[l];
		if (code - first < c) {
			take(z, l);
			return h->sym[before + code - first];
		}
		before += c;
		first = (first + c) << 1;
		code <<= 1;
	}
	return -1;
}

static const uint16_t len_base[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const uint8_t  len_more[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const uint16_t dist_base[DIST_MAX] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769,
	1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };

static int coded_block(inflate_t *z)
{
	for (;;) {
		fill(z);
		want(z, 15);
		int s = huff_get(z, &z->lit);
		if (past_end(z)) return cut(z);
		if (s < 0) return bad(z, "a code that stands for nothing");
		if (s < 256) {
			int r = win_byte(&z->w, (uint8_t)s);
			if (r) return r;
			continue;
		}
		if (s == 256) return 0;
		if (s > 285) return bad(z, "a match length that does not exist");
		size_t len = len_base[s - 257] + bits(z, len_more[s - 257]);
		want(z, 15);
		s = huff_get(z, &z->dist);
		if (s < 0 || s >= DIST_MAX) return bad(z, "a distance that does not exist");
		uint32_t dist = dist_base[s] + bits(z, s < 4 ? 0 : s / 2 - 1);
		if (past_end(z)) return cut(z);
		int r = win_match(&z->w, dist, len);
		if (r) return r == -ERANGE ? bad(z, "a match from before the start") : r;
	}
}

static int stored_block(inflate_t *z)
{
	take(z, z->n & 7);
	uint32_t len = bits(z, 16), not_len = bits(z, 16);
	if (past_end(z)) return cut(z);
	if (len != (not_len ^ 0xFFFF)) return bad(z, "a stored block's length is damaged");
	for (; len && z->n; len--) {
		int r = win_byte(&z->w, (uint8_t)take(z, 8));
		if (r) return r;
		if (past_end(z)) return cut(z);
	}
	if (len) z->hold = 0;              /* above n lie bits of the bytes taken from here on */
	while (len) {
		int c = in_byte(z->in);
		if (c < 0) return cut(z);
		z->in->at--;
		size_t k = (size_t)(z->in->end - z->in->at) < len ? (size_t)(z->in->end - z->in->at) : len;
		int r = win_put(&z->w, z->in->at, k);
		if (r) return r;
		z->in->at += k;
		len -= (uint32_t)k;
	}
	return 0;
}

static int fixed_codes(inflate_t *z)
{
	uint8_t *l = z->len;
	memset(l, 8, 144);
	memset(l + 144, 9, 112);
	memset(l + 256, 7, 24);
	memset(l + 280, 8, 8);
	huff_make(&z->lit, l, 288);
	memset(l, 5, 32);
	huff_make(&z->dist, l, 32);
	return 0;
}

static int own_codes(inflate_t *z)
{
	static const uint8_t order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
	int nlit = (int)bits(z, 5) + 257, ndist = (int)bits(z, 5) + 1, nlen = (int)bits(z, 4) + 4;
	if (nlit > LIT_MAX || ndist > DIST_MAX) return bad(z, "more codes than there are symbols");
	memset(z->len, 0, 19);
	for (int i = 0; i < nlen; i++) z->len[order[i]] = (uint8_t)bits(z, 3);
	if (huff_make(&z->lit, z->len, 19)) return bad(z, "a block's code lengths make no code");
	for (int i = 0; i < nlit + ndist; ) {
		want(z, 15);
		int s = huff_get(z, &z->lit), again;
		if (past_end(z)) return cut(z);
		if (s < 0) return bad(z, "a code that stands for nothing");
		if (s < 16) { z->len[i++] = (uint8_t)s; continue; }
		if (s == 16 && !i) return bad(z, "a block's code lengths begin with a repetition");
		again = s == 16 ? 3 + (int)bits(z, 2) : s == 17 ? 3 + (int)bits(z, 3) : 11 + (int)bits(z, 7);
		if (again > nlit + ndist - i) return bad(z, "more code lengths than codes");
		memset(z->len + i, s == 16 ? z->len[i - 1] : 0, (size_t)again);
		i += again;
	}
	if (past_end(z)) return cut(z);
	if (!z->len[256]) return bad(z, "a block without an end");
	if (huff_make(&z->lit, z->len, nlit) || huff_make(&z->dist, z->len + nlit, ndist)) return bad(z, "a block's code lengths make no code");
	return 0;
}

static int inflate(inflate_t *z)
{
	for (int last = 0; !last; ) {
		last = (int)bits(z, 1);
		int kind = (int)bits(z, 2), r;
		if (past_end(z)) return cut(z);
		if (kind == 3) return bad(z, "a block of no known kind");
		if (kind == 0) r = stored_block(z);
		else if (!(r = kind == 1 ? fixed_codes(z) : own_codes(z))) r = coded_block(z);
		if (r) return r;
	}
	return 0;
}

static void sum(void *ctx, const uint8_t *data, size_t n)
{
	inflate_t *z = ctx;
	z->crc = crc32_update(z->crc, data, n);
}

/* A byte of the member's header, which has a checksum of its own. */
static int head(inflate_t *z)
{
	int c = in_byte(z->in);
	uint8_t b = (uint8_t)c;
	if (c >= 0) z->crc = crc32_update(z->crc, &b, 1);
	return c;
}

enum { HAS_CRC = 2, HAS_EXTRA = 4, HAS_NAME = 8, HAS_COMMENT = 16, RESERVED = 0xE0 };

static int member(inflate_t *z, unpack_out_t *out)
{
	uint8_t h[10];
	for (int i = 0; i < 10; i++) {
		int c = head(z);
		if (c < 0) return cut(z);
		h[i] = (uint8_t)c;
	}
	if (h[0] != 0x1F || h[1] != 0x8B) return bad(z, "not a gzip member");
	if (h[2] != 8 || h[3] & RESERVED) { z->why = "a gzip option that is not known"; return -EOPNOTSUPP; }
	int c = 0;
	if (h[3] & HAS_EXTRA) {
		c = head(z);
		for (int left = c | head(z) << 8; left > 0 && c >= 0; left--) c = head(z);
	}
	if (h[3] & HAS_NAME && c >= 0) while ((c = head(z)) > 0) {}
	if (h[3] & HAS_COMMENT && c >= 0) while ((c = head(z)) > 0) {}
	uint32_t crc = z->crc & 0xFFFF;
	if (c < 0) return cut(z);
	if (h[3] & HAS_CRC) {
		int lo = head(z), hi = head(z);
		if (hi < 0) return cut(z);
		if ((uint32_t)(lo | hi << 8) != crc) return bad(z, "the header's checksum is wrong");
	}

	z->crc = 0;
	int r = win_init(&z->w, REACH, out);
	if (r) return r;
	z->w.sum = sum;
	z->w.sum_ctx = z;
	if ((r = inflate(z)) || (r = win_flush(&z->w))) return r;
	take(z, z->n & 7);
	crc = bits(z, 16);
	crc |= bits(z, 16) << 16;
	uint32_t size = bits(z, 16);
	size |= bits(z, 16) << 16;
	if (past_end(z)) return cut(z);
	z->in->at -= z->n / 8;             /* read ahead, not part of this member */
	if (crc != z->crc) return bad(z, "the checksum does not match the data");
	if (size != (uint32_t)win_held(&z->w)) return bad(z, "the length does not match the data");
	return 0;
}

int unpack_gzip(unpack_in_t *in, unpack_out_t *out, const char **why)
{
	inflate_t *z = kmalloc_buf(sizeof *z);
	if (!z) return -ENOMEM;
	memset(z, 0, sizeof *z);
	z->in = in;
	int r = member(z, out);
	if (z->why) *why = z->why;
	win_free(&z->w);
	kfree(z);
	return r;
}
