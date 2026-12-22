/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The Poly1305 one-time authenticator, written from RFC 8439 section 2.5: the
 * message as numbers of 17 bytes, a polynomial in r modulo 2^130 - 5, plus s.
 * Two versions of the arithmetic, picked by whether the compiler has 128-bit
 * integers: limbs of 64 bits, or of 26 bits. Neither branches on a secret. */
#include <kernel/lib/chacha20poly1305.h>
#include <kernel/lib/ct.h>

#ifdef __SIZEOF_INT128__
typedef unsigned __int128 u128;

static void set_r(poly1305_t *p, const uint8_t k[16])
{
	p->r[0] = le64_load(k)     & 0x0ffffffc0fffffffull;
	p->r[1] = le64_load(k + 8) & 0x0ffffffc0ffffffcull;
	p->h[0] = p->h[1] = p->h[2] = 0;
}

/* h = (h + block) * r for each whole block. top is the 2^128 bit of a full
 * block (1), or 0 for a short last one that carries its own.
 * Bounds: r0, r1 < 2^60 and h2 <= 4 between blocks, so h2 <= 6 after the
 * addition and no sum below leaves its type. r1 is a multiple of 4, therefore
 * r1 * 2^128 = (r1 / 4) * 2^130 = (r1 / 4) * 5 = r1 + r1 / 4 modulo the prime. */
static void blocks(poly1305_t *p, const uint8_t *m, size_t n, uint32_t top)
{
	const uint64_t r0 = p->r[0], r1 = p->r[1], s1 = r1 + (r1 >> 2);
	uint64_t h0 = p->h[0], h1 = p->h[1], h2 = p->h[2];
	for (; n; n--, m += POLY1305_BLOCK_SIZE) {
		u128 d = (u128)h0 + le64_load(m);
		h0 = (uint64_t)d;
		d = (u128)h1 + le64_load(m + 8) + (uint64_t)(d >> 64);
		h1 = (uint64_t)d;
		h2 += (uint64_t)(d >> 64) + top;

		u128 d0 = (u128)h0 * r0 + (u128)h1 * s1;
		u128 d1 = (u128)h0 * r1 + (u128)h1 * r0 + h2 * s1;
		uint64_t d2 = h2 * r0;
		d1 += (uint64_t)(d0 >> 64);
		d2 += (uint64_t)(d1 >> 64);

		/* what is above 2^130 comes back times 5 */
		h2 = d2 & 3;
		d = (u128)(uint64_t)d0 + (d2 & ~3ull) + (d2 >> 2);
		h0 = (uint64_t)d;
		d = (u128)(uint64_t)d1 + (uint64_t)(d >> 64);
		h1 = (uint64_t)d;
		h2 += (uint64_t)(d >> 64);
	}
	p->h[0] = h0; p->h[1] = h1; p->h[2] = h2;
}

/* h reduced below the prime, as four words */
static void reduce(poly1305_t *p, uint32_t out[4])
{
	uint64_t h0 = p->h[0], h1 = p->h[1], h2 = p->h[2];
	u128 d = (u128)h0 + 5;             /* h + 5 reaches 2^130 when h >= prime */
	uint64_t g0 = (uint64_t)d;
	d = (u128)h1 + (uint64_t)(d >> 64);
	uint64_t g1 = (uint64_t)d;
	uint64_t mask = ct_mask64((uint32_t)((h2 + (uint64_t)(d >> 64)) >> 2 & 1));
	h0 = (h0 & ~mask) | (g0 & mask);
	h1 = (h1 & ~mask) | (g1 & mask);
	out[0] = (uint32_t)h0; out[1] = (uint32_t)(h0 >> 32);
	out[2] = (uint32_t)h1; out[3] = (uint32_t)(h1 >> 32);
}

#else

#define LIMB 0x3ffffffu

static void set_r(poly1305_t *p, const uint8_t k[16])
{
	p->r[0] = le32_load(k)           & 0x3ffffff;
	p->r[1] = (le32_load(k + 3) >> 2)  & 0x3ffff03;
	p->r[2] = (le32_load(k + 6) >> 4)  & 0x3ffc0ff;
	p->r[3] = (le32_load(k + 9) >> 6)  & 0x3f03fff;
	p->r[4] = (le32_load(k + 12) >> 8) & 0x00fffff;
	memset(p->h, 0, sizeof(p->h));
}

/* The same product, schoolbook over five limbs; a limb of weight 2^130 or more
 * comes back times 5. h stays below 2^27 per limb, so each sum fits 64 bits. */
static void blocks(poly1305_t *p, const uint8_t *m, size_t n, uint32_t top)
{
	uint32_t *h = p->h;
	for (; n; n--, m += POLY1305_BLOCK_SIZE) {
		uint64_t d[5], c = 0;
		h[0] += le32_load(m) & LIMB;
		h[1] += (le32_load(m + 3) >> 2) & LIMB;
		h[2] += (le32_load(m + 6) >> 4) & LIMB;
		h[3] += le32_load(m + 9) >> 6;
		h[4] += (le32_load(m + 12) >> 8) | top << 24;
		for (int i = 0; i < 5; i++) {
			d[i] = 0;
			for (int j = 0; j < 5; j++)
				d[i] += (uint64_t)h[j] * (j <= i ? p->r[i - j] : 5 * p->r[5 + i - j]);
		}
		for (int i = 0; i < 5; i++) {
			d[i] += c;
			h[i] = (uint32_t)d[i] & LIMB;
			c = d[i] >> 26;
		}
		c = h[0] + c * 5;
		h[0] = (uint32_t)c & LIMB;
		h[1] += (uint32_t)(c >> 26);
	}
}

static void reduce(poly1305_t *p, uint32_t out[4])
{
	uint32_t *h = p->h, g[5], c = 0;
	for (int round = 0; round < 2; round++) {   /* every limb below 2^26 */
		for (int i = 0; i < 5; i++) { h[i] += c; c = h[i] >> 26; h[i] &= LIMB; }
		c *= 5;
	}
	h[0] += c;
	c = 5;
	for (int i = 0; i < 5; i++) { g[i] = h[i] + c; c = g[i] >> 26; g[i] &= LIMB; }
	uint32_t mask = ct_mask32(c);                /* c: h + 5 reached 2^130 */
	for (int i = 0; i < 5; i++) h[i] = (h[i] & ~mask) | (g[i] & mask);
	out[0] = h[0]       | h[1] << 26;
	out[1] = h[1] >> 6  | h[2] << 20;
	out[2] = h[2] >> 12 | h[3] << 14;
	out[3] = h[3] >> 18 | h[4] << 8;
}
#endif

void poly1305_init(poly1305_t *p, const uint8_t key[POLY1305_KEY_SIZE])
{
	set_r(p, key);
	for (int i = 0; i < 4; i++) p->s[i] = le32_load(key + 16 + 4 * i);
	p->fill = 0;
}

void poly1305_update(poly1305_t *p, const void *data, size_t len)
{
	const uint8_t *m = data;
	if (p->fill) {
		size_t n = POLY1305_BLOCK_SIZE - p->fill;
		if (n > len) n = len;
		memcpy(p->block + p->fill, m, n);
		p->fill += (uint32_t)n; m += n; len -= n;
		if (p->fill < POLY1305_BLOCK_SIZE) return;
		blocks(p, p->block, 1, 1);
		p->fill = 0;
	}
	blocks(p, m, len / POLY1305_BLOCK_SIZE, 1);
	p->fill = (uint32_t)(len % POLY1305_BLOCK_SIZE);
	memcpy(p->block, m + len - p->fill, p->fill);
}

void poly1305_final(poly1305_t *p, uint8_t tag[POLY1305_TAG_SIZE])
{
	uint32_t h[4];
	uint64_t c = 0;
	if (p->fill) {
		p->block[p->fill++] = 1;
		memset(p->block + p->fill, 0, POLY1305_BLOCK_SIZE - p->fill);
		blocks(p, p->block, 1, 0);
	}
	reduce(p, h);
	for (int i = 0; i < 4; i++) {
		c += (uint64_t)h[i] + p->s[i];
		le32_store(tag + 4 * i, (uint32_t)c);
		c >>= 32;
	}
	ct_wipe(h, sizeof(h));
	ct_wipe(p, sizeof(*p));
}
