/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef BLAKE2S_H
#define BLAKE2S_H

#ifdef HOST_TEST
#include <stddef.h>
#include <stdint.h>
#else
#include <uapi/types.h>
#endif

#define BLAKE2S_HASH_SIZE  32
#define BLAKE2S_KEY_SIZE   32
#define BLAKE2S_BLOCK_SIZE 64

typedef struct {
	uint32_t h[8];
	uint64_t total;                   /* bytes compressed so far */
	uint8_t  block[BLAKE2S_BLOCK_SIZE];
	uint32_t fill;                    /* bytes waiting in block */
	uint32_t outlen;
} blake2s_t;

/* outlen is 1..32; keylen is 0 (plain hash) or up to 32 (the keyed mode). */
void blake2s_init(blake2s_t *s, size_t outlen, const void *key, size_t keylen);
void blake2s_update(blake2s_t *s, const void *data, size_t len);
void blake2s_final(blake2s_t *s, uint8_t *out);
void blake2s(uint8_t *out, size_t outlen, const void *data, size_t len, const void *key, size_t keylen);

/* HMAC (RFC 2104) over BLAKE2s-256. */
void blake2s_hmac(uint8_t out[BLAKE2S_HASH_SIZE], const void *data, size_t len, const void *key, size_t keylen);

#endif
