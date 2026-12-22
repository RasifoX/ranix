/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* BLAKE2s, written from RFC 7693, and HMAC over it (RFC 2104). */
#include <kernel/lib/blake2s.h>
#include <kernel/lib/ct.h>

static const uint32_t IV[8] = {
	0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
	0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
};

static const uint8_t SIGMA[10][16] = {
	{ 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 },
	{ 14, 10, 4, 8, 9, 15, 13, 6, 1, 12, 0, 2, 11, 7, 5, 3 },
	{ 11, 8, 12, 0, 5, 2, 15, 13, 10, 14, 3, 6, 7, 1, 9, 4 },
	{ 7, 9, 3, 1, 13, 12, 11, 14, 2, 6, 5, 10, 4, 0, 15, 8 },
	{ 9, 0, 5, 7, 2, 4, 10, 15, 14, 1, 11, 12, 6, 8, 3, 13 },
	{ 2, 12, 6, 10, 0, 11, 8, 3, 4, 13, 7, 5, 15, 14, 1, 9 },
	{ 12, 5, 1, 15, 14, 13, 4, 10, 0, 7, 6, 3, 9, 2, 8, 11 },
	{ 13, 11, 7, 14, 12, 1, 3, 9, 5, 0, 15, 4, 8, 6, 2, 10 },
	{ 6, 15, 14, 9, 11, 3, 0, 8, 12, 2, 13, 7, 1, 4, 10, 5 },
	{ 10, 2, 8, 4, 7, 6, 1, 5, 15, 11, 9, 14, 3, 12, 13, 0 },
};

static inline uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static inline void mix(uint32_t v[16], int a, int b, int c, int d, uint32_t x, uint32_t y)
{
	v[a] += v[b] + x; v[d] = rotr(v[d] ^ v[a], 16);
	v[c] += v[d];     v[b] = rotr(v[b] ^ v[c], 12);
	v[a] += v[b] + y; v[d] = rotr(v[d] ^ v[a], 8);
	v[c] += v[d];     v[b] = rotr(v[b] ^ v[c], 7);
}

/* One block. s->total already counts it; last is all ones for the final one. */
static void compress(blake2s_t *s, const uint8_t *p, uint32_t last)
{
	uint32_t v[16], m[16];
	for (int i = 0; i < 16; i++) m[i] = le32_load(p + 4 * i);
	for (int i = 0; i < 8; i++) { v[i] = s->h[i]; v[i + 8] = IV[i]; }
	v[12] ^= (uint32_t)s->total;
	v[13] ^= (uint32_t)(s->total >> 32);
	v[14] ^= last;
	for (int r = 0; r < 10; r++) {
		const uint8_t *o = SIGMA[r];
		mix(v, 0, 4, 8,  12, m[o[0]],  m[o[1]]);
		mix(v, 1, 5, 9,  13, m[o[2]],  m[o[3]]);
		mix(v, 2, 6, 10, 14, m[o[4]],  m[o[5]]);
		mix(v, 3, 7, 11, 15, m[o[6]],  m[o[7]]);
		mix(v, 0, 5, 10, 15, m[o[8]],  m[o[9]]);
		mix(v, 1, 6, 11, 12, m[o[10]], m[o[11]]);
		mix(v, 2, 7, 8,  13, m[o[12]], m[o[13]]);
		mix(v, 3, 4, 9,  14, m[o[14]], m[o[15]]);
	}
	for (int i = 0; i < 8; i++) s->h[i] ^= v[i] ^ v[i + 8];
	ct_wipe(m, sizeof(m));          /* a key, when the block was one */
	ct_wipe(v, sizeof(v));
}

void blake2s_init(blake2s_t *s, size_t outlen, const void *key, size_t keylen)
{
	for (int i = 0; i < 8; i++) s->h[i] = IV[i];
	s->h[0] ^= 0x01010000u ^ (uint32_t)(keylen << 8) ^ (uint32_t)outlen;
	s->total = 0;
	s->fill = 0;
	s->outlen = (uint32_t)outlen;
	if (keylen) {
		memset(s->block, 0, sizeof(s->block));
		memcpy(s->block, key, keylen);
		s->fill = BLAKE2S_BLOCK_SIZE;
	}
}

/* The last block is compressed with a flag, so a full block waits here until
 * more data shows that it is not the last. */
void blake2s_update(blake2s_t *s, const void *data, size_t len)
{
	const uint8_t *p = data;
	if (!len) return;
	size_t room = BLAKE2S_BLOCK_SIZE - s->fill;
	if (len > room) {
		memcpy(s->block + s->fill, p, room);
		s->total += BLAKE2S_BLOCK_SIZE;
		compress(s, s->block, 0);
		s->fill = 0;
		p += room; len -= room;
		while (len > BLAKE2S_BLOCK_SIZE) {
			s->total += BLAKE2S_BLOCK_SIZE;
			compress(s, p, 0);
			p += BLAKE2S_BLOCK_SIZE; len -= BLAKE2S_BLOCK_SIZE;
		}
	}
	memcpy(s->block + s->fill, p, len);
	s->fill += (uint32_t)len;
}

void blake2s_final(blake2s_t *s, uint8_t *out)
{
	uint8_t full[BLAKE2S_HASH_SIZE];
	s->total += s->fill;
	memset(s->block + s->fill, 0, BLAKE2S_BLOCK_SIZE - s->fill);
	compress(s, s->block, ~0u);
	for (int i = 0; i < 8; i++) le32_store(full + 4 * i, s->h[i]);
	memcpy(out, full, s->outlen);
	ct_wipe(full, sizeof(full));
	ct_wipe(s, sizeof(*s));
}

void blake2s(uint8_t *out, size_t outlen, const void *data, size_t len, const void *key, size_t keylen)
{
	blake2s_t s;
	blake2s_init(&s, outlen, key, keylen);
	blake2s_update(&s, data, len);
	blake2s_final(&s, out);
}

void blake2s_hmac(uint8_t out[BLAKE2S_HASH_SIZE], const void *data, size_t len, const void *key, size_t keylen)
{
	uint8_t pad[BLAKE2S_BLOCK_SIZE] = {0}, inner[BLAKE2S_HASH_SIZE];
	blake2s_t s;
	if (keylen > BLAKE2S_BLOCK_SIZE) blake2s(pad, BLAKE2S_HASH_SIZE, key, keylen, NULL, 0);
	else memcpy(pad, key, keylen);

	for (int i = 0; i < BLAKE2S_BLOCK_SIZE; i++) pad[i] ^= 0x36;
	blake2s_init(&s, BLAKE2S_HASH_SIZE, NULL, 0);
	blake2s_update(&s, pad, sizeof(pad));
	blake2s_update(&s, data, len);
	blake2s_final(&s, inner);

	for (int i = 0; i < BLAKE2S_BLOCK_SIZE; i++) pad[i] ^= 0x36 ^ 0x5c;
	blake2s_init(&s, BLAKE2S_HASH_SIZE, NULL, 0);
	blake2s_update(&s, pad, sizeof(pad));
	blake2s_update(&s, inner, sizeof(inner));
	blake2s_final(&s, out);
	ct_wipe(pad, sizeof(pad));
	ct_wipe(inner, sizeof(inner));
}
