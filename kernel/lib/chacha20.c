/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The ChaCha20 stream cipher (RFC 8439 section 2.3 and 2.4) and HChaCha20
 * (draft-irtf-cfrg-xchacha-03 section 2.2). Only additions, XORs and rotations
 * by constants: the time does not depend on the key or the data. */
#include <kernel/lib/chacha20poly1305.h>
#include <kernel/lib/ct.h>

static inline uint32_t rotl(uint32_t x, int n) { return (x << n) | (x >> (32 - n)); }

static inline void quarter(uint32_t x[16], int a, int b, int c, int d)
{
	x[a] += x[b]; x[d] = rotl(x[d] ^ x[a], 16);
	x[c] += x[d]; x[b] = rotl(x[b] ^ x[c], 12);
	x[a] += x[b]; x[d] = rotl(x[d] ^ x[a], 8);
	x[c] += x[d]; x[b] = rotl(x[b] ^ x[c], 7);
}

static void rounds(uint32_t x[16])
{
	for (int i = 0; i < 10; i++) {
		quarter(x, 0, 4, 8, 12);
		quarter(x, 1, 5, 9, 13);
		quarter(x, 2, 6, 10, 14);
		quarter(x, 3, 7, 11, 15);
		quarter(x, 0, 5, 10, 15);
		quarter(x, 1, 6, 11, 12);
		quarter(x, 2, 7, 8, 13);
		quarter(x, 3, 4, 9, 14);
	}
}

static void set_key(uint32_t w[16], const uint8_t key[CHACHA20_KEY_SIZE])
{
	w[0] = 0x61707865; w[1] = 0x3320646e; w[2] = 0x79622d32; w[3] = 0x6b206574;   /* "expand 32-byte k" */
	for (int i = 0; i < 8; i++) w[4 + i] = le32_load(key + 4 * i);
}

void chacha20_init(chacha20_t *c, const uint8_t key[CHACHA20_KEY_SIZE], const uint8_t nonce[12], uint32_t counter)
{
	set_key(c->w, key);
	c->w[12] = counter;
	for (int i = 0; i < 3; i++) c->w[13 + i] = le32_load(nonce + 4 * i);
}

void chacha20_xor(chacha20_t *c, uint8_t *dst, const uint8_t *src, size_t len)
{
	uint32_t x[16];
	while (len) {
		for (int i = 0; i < 16; i++) x[i] = c->w[i];
		rounds(x);
		for (int i = 0; i < 16; i++) x[i] += c->w[i];
		c->w[12]++;
		if (len < CHACHA20_BLOCK_SIZE) {
			uint8_t ks[CHACHA20_BLOCK_SIZE];
			for (int i = 0; i < 16; i++) le32_store(ks + 4 * i, x[i]);
			for (size_t i = 0; i < len; i++) dst[i] = src[i] ^ ks[i];
			ct_wipe(ks, sizeof(ks));
			break;
		}
		for (int i = 0; i < 16; i++) le32_store(dst + 4 * i, le32_load(src + 4 * i) ^ x[i]);
		dst += CHACHA20_BLOCK_SIZE; src += CHACHA20_BLOCK_SIZE; len -= CHACHA20_BLOCK_SIZE;
	}
	ct_wipe(x, sizeof(x));
}

void chacha20_stream(chacha20_t *c, uint8_t *dst, size_t len)
{
	memset(dst, 0, len);
	chacha20_xor(c, dst, dst, len);
}

void hchacha20(uint8_t out[CHACHA20_KEY_SIZE], const uint8_t key[CHACHA20_KEY_SIZE], const uint8_t nonce[16])
{
	uint32_t x[16];
	set_key(x, key);
	for (int i = 0; i < 4; i++) x[12 + i] = le32_load(nonce + 4 * i);
	rounds(x);
	for (int i = 0; i < 4; i++) {
		le32_store(out + 4 * i, x[i]);
		le32_store(out + 16 + 4 * i, x[12 + i]);
	}
	ct_wipe(x, sizeof(x));
}
