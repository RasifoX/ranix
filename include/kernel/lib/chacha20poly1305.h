/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef CHACHA20POLY1305_H
#define CHACHA20POLY1305_H

#ifdef HOST_TEST
#include <stddef.h>
#include <stdint.h>
#else
#include <uapi/types.h>
#endif

#define CHACHA20_KEY_SIZE   32
#define CHACHA20_BLOCK_SIZE 64
#define POLY1305_KEY_SIZE   32
#define POLY1305_BLOCK_SIZE 16
#define POLY1305_TAG_SIZE   16

#define CHACHA20POLY1305_KEY_SIZE    32
#define CHACHA20POLY1305_NONCE_SIZE  12
#define CHACHA20POLY1305_TAG_SIZE    16
#define XCHACHA20POLY1305_NONCE_SIZE 24

/* ChaCha20 state: 4 constant words, 8 key words, block counter, 3 nonce words. */
typedef struct { uint32_t w[16]; } chacha20_t;

void chacha20_init(chacha20_t *c, const uint8_t key[CHACHA20_KEY_SIZE], const uint8_t nonce[12], uint32_t counter);
/* dst = src ^ key stream (dst may be src). A call with a length that is not a
 * multiple of 64 must be the last one for this state. */
void chacha20_xor(chacha20_t *c, uint8_t *dst, const uint8_t *src, size_t len);
/* The key stream itself, for random numbers: calls of any length, one after the
 * other. What is left of a block is not given out. */
void chacha20_stream(chacha20_t *c, uint8_t *dst, size_t len);
/* HChaCha20: a new key from a key and the first 16 bytes of a 24-byte nonce. */
void hchacha20(uint8_t out[CHACHA20_KEY_SIZE], const uint8_t key[CHACHA20_KEY_SIZE], const uint8_t nonce[16]);

typedef struct {
#ifdef __SIZEOF_INT128__
	uint64_t r[2], h[3];              /* r clamped; h = h[0] + h[1] 2^64 + h[2] 2^128 */
#else
	uint32_t r[5], h[5];              /* the same numbers in limbs of 26 bits */
#endif
	uint32_t s[4];                    /* added at the end */
	uint8_t  block[POLY1305_BLOCK_SIZE];
	uint32_t fill;                    /* bytes waiting in block */
} poly1305_t;

void poly1305_init(poly1305_t *p, const uint8_t key[POLY1305_KEY_SIZE]);
void poly1305_update(poly1305_t *p, const void *data, size_t len);
void poly1305_final(poly1305_t *p, uint8_t tag[POLY1305_TAG_SIZE]);

/* The AEAD of RFC 8439. seal writes len + 16 bytes (the text, then the tag);
 * open takes len including the tag, writes len - 16 bytes and returns 0, or
 * returns -EBADMSG and writes nothing when the tag is wrong. dst may be src. */
void chacha20poly1305_seal(uint8_t *dst, const uint8_t *src, size_t len, const void *ad, size_t adlen,
                           const uint8_t nonce[CHACHA20POLY1305_NONCE_SIZE], const uint8_t key[CHACHA20POLY1305_KEY_SIZE]);
int  chacha20poly1305_open(uint8_t *dst, const uint8_t *src, size_t len, const void *ad, size_t adlen,
                           const uint8_t nonce[CHACHA20POLY1305_NONCE_SIZE], const uint8_t key[CHACHA20POLY1305_KEY_SIZE]);

/* The same with a 24-byte nonce, long enough to be random (XChaCha20-Poly1305,
 * draft-irtf-cfrg-xchacha-03). */
void xchacha20poly1305_seal(uint8_t *dst, const uint8_t *src, size_t len, const void *ad, size_t adlen,
                            const uint8_t nonce[XCHACHA20POLY1305_NONCE_SIZE], const uint8_t key[CHACHA20POLY1305_KEY_SIZE]);
int  xchacha20poly1305_open(uint8_t *dst, const uint8_t *src, size_t len, const void *ad, size_t adlen,
                            const uint8_t nonce[XCHACHA20POLY1305_NONCE_SIZE], const uint8_t key[CHACHA20POLY1305_KEY_SIZE]);

#endif
