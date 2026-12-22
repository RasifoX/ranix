/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef CURVE25519_H
#define CURVE25519_H

#ifdef HOST_TEST
#include <stddef.h>
#include <stdint.h>
#else
#include <uapi/types.h>
#endif

#define CURVE25519_KEY_SIZE 32

/* X25519 (RFC 7748 section 5): out = scalar * point. Returns 0, or -EINVAL
 * when the result is all zero: the point has a small order and the result
 * would be the same for every scalar, so it is no secret. */
int  curve25519(uint8_t out[CURVE25519_KEY_SIZE], const uint8_t scalar[CURVE25519_KEY_SIZE],
                const uint8_t point[CURVE25519_KEY_SIZE]);

/* The public key of a secret one: scalar * 9. */
void curve25519_public(uint8_t out[CURVE25519_KEY_SIZE], const uint8_t scalar[CURVE25519_KEY_SIZE]);

/* The fixed bits of a secret key (decodeScalar25519). curve25519 sets them on
 * its own copy too; this is for a key that is stored and shown. */
static inline void curve25519_clamp(uint8_t k[CURVE25519_KEY_SIZE])
{
	k[0] &= 248;
	k[31] = (k[31] & 127) | 64;
}

#endif
