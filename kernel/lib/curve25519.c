/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* X25519, written from RFC 7748: the Montgomery ladder of section 5 over
 * numbers modulo 2^255 - 19. Every step does the same work for every scalar;
 * a secret bit only makes a mask.
 *
 * A number is a row of limbs: 5 of 51 bits when the compiler has 128-bit
 * integers, else 10, of 26 and 25 bits in turn, so that limb i begins at bit
 * 25.5 i, rounded up. add and sub take products and do not carry; products take
 * what add and sub make, and carry. */
#include <kernel/errno.h>
#include <kernel/lib/ct.h>
#include <kernel/lib/curve25519.h>

#ifdef __SIZEOF_INT128__
/* A product's limbs are below 2^51 + 2^13, those of a sum or a difference below
 * 2^53. ZERO: twice the prime, added so that no limb goes below zero. */
typedef unsigned __int128 u128;
typedef uint64_t limb_t;
#define LIMBS   5
#define BITS(i) 51
#define ZERO(i) ((i) ? 0xffffffffffffeull : 0xfffffffffffdaull)
#else
/* Limbs have a sign. Those of a product are within 2^25 (the odd ones 2^24) and
 * a little more, those of a sum, a difference or a loaded number within twice
 * that: 19 times such a limb fits in 32 bits, and what fe_mul adds up in 64. */
typedef int32_t limb_t;
#define LIMBS   10
#define BITS(i) (26 - ((i) & 1))
#define ZERO(i) 0
#endif
#define MASK(i) (((limb_t)1 << BITS(i)) - 1)
typedef struct { limb_t v[LIMBS]; } fe_t;

static void fe_load(fe_t *o, const uint8_t in[32])
{
	uint64_t acc = 0;
	for (int i = 0, bits = 0; i < LIMBS; i++) {
		for (; bits < BITS(i); bits += 8) acc |= (uint64_t)*in++ << bits;
		o->v[i] = (limb_t)acc & MASK(i);     /* the top bit is ignored, as the RFC says */
		acc >>= BITS(i);
		bits -= BITS(i);
	}
}

static void fe_store(uint8_t out[32], const fe_t *in)
{
	fe_t h = *in;
	limb_t c = 0;
	for (int round = 0; round < 2; round++) {
		for (int i = 0; i < LIMBS; i++) { h.v[i] += c; c = h.v[i] >> BITS(i); h.v[i] &= MASK(i); }
		c *= 19;
	}
	h.v[0] += c;                            /* now from 0 to 2^255; one prime may be left */
	c = 19;
	for (int i = 0; i < LIMBS; i++) c = (h.v[i] + c) >> BITS(i);
	c *= 19;                                /* 19 when h >= prime: h + 19 - 2^255 */
	for (int i = 0; i < LIMBS; i++) { h.v[i] += c; c = h.v[i] >> BITS(i); h.v[i] &= MASK(i); }
	uint64_t acc = 0;
	for (int i = 0, bits = 0; i < LIMBS; i++) {
		acc |= (uint64_t)h.v[i] << bits;
		for (bits += BITS(i); bits >= 8; bits -= 8) { *out++ = (uint8_t)acc; acc >>= 8; }
	}
	*out = (uint8_t)acc;
}

static inline void fe_add(fe_t *o, const fe_t *a, const fe_t *b)
{
	for (int i = 0; i < LIMBS; i++) o->v[i] = a->v[i] + b->v[i];
}

static inline void fe_sub(fe_t *o, const fe_t *a, const fe_t *b)
{
	for (int i = 0; i < LIMBS; i++) o->v[i] = a->v[i] + ZERO(i) - b->v[i];
}

static inline void fe_swap(uint32_t bit, fe_t *a, fe_t *b)
{
	limb_t mask = (limb_t)ct_mask64(bit);
	for (int i = 0; i < LIMBS; i++) {
		limb_t x = mask & (a->v[i] ^ b->v[i]);
		a->v[i] ^= x; b->v[i] ^= x;
	}
}

#ifdef __SIZEOF_INT128__

static inline void fe_carry(fe_t *o, u128 t0, u128 t1, u128 t2, u128 t3, u128 t4)
{
	t1 += (uint64_t)(t0 >> 51);
	t2 += (uint64_t)(t1 >> 51);
	t3 += (uint64_t)(t2 >> 51);
	t4 += (uint64_t)(t3 >> 51);
	uint64_t r0 = ((uint64_t)t0 & MASK(0)) + (uint64_t)(t4 >> 51) * 19;
	o->v[0] = r0 & MASK(0);
	o->v[1] = ((uint64_t)t1 & MASK(0)) + (r0 >> 51);
	o->v[2] = (uint64_t)t2 & MASK(0);
	o->v[3] = (uint64_t)t3 & MASK(0);
	o->v[4] = (uint64_t)t4 & MASK(0);
}

static void fe_mul(fe_t *o, const fe_t *a, const fe_t *b)
{
	const uint64_t a0 = a->v[0], a1 = a->v[1], a2 = a->v[2], a3 = a->v[3], a4 = a->v[4];
	const uint64_t b0 = b->v[0], b1 = b->v[1], b2 = b->v[2], b3 = b->v[3], b4 = b->v[4];
	const uint64_t c1 = 19 * b1, c2 = 19 * b2, c3 = 19 * b3, c4 = 19 * b4;
	fe_carry(o,
	         (u128)a0 * b0 + (u128)a1 * c4 + (u128)a2 * c3 + (u128)a3 * c2 + (u128)a4 * c1,
	         (u128)a0 * b1 + (u128)a1 * b0 + (u128)a2 * c4 + (u128)a3 * c3 + (u128)a4 * c2,
	         (u128)a0 * b2 + (u128)a1 * b1 + (u128)a2 * b0 + (u128)a3 * c4 + (u128)a4 * c3,
	         (u128)a0 * b3 + (u128)a1 * b2 + (u128)a2 * b1 + (u128)a3 * b0 + (u128)a4 * c4,
	         (u128)a0 * b4 + (u128)a1 * b3 + (u128)a2 * b2 + (u128)a3 * b1 + (u128)a4 * b0);
}

static void fe_sqr(fe_t *o, const fe_t *a)
{
	const uint64_t a0 = a->v[0], a1 = a->v[1], a2 = a->v[2], a3 = a->v[3], a4 = a->v[4];
	const uint64_t d0 = 2 * a0, d1 = 2 * a1, c3 = 19 * a3, c4 = 19 * a4;
	fe_carry(o,
	         (u128)a0 * a0 + (u128)d1 * c4 + (u128)(2 * a2) * c3,
	         (u128)d0 * a1 + (u128)(2 * a2) * c4 + (u128)a3 * c3,
	         (u128)d0 * a2 + (u128)a1 * a1 + (u128)(2 * a3) * c4,
	         (u128)d0 * a3 + (u128)d1 * a2 + (u128)a4 * c4,
	         (u128)d0 * a4 + (u128)d1 * a3 + (u128)a2 * a2);
}

static void fe_mul_small(fe_t *o, const fe_t *a, uint32_t k)
{
	fe_carry(o, (u128)a->v[0] * k, (u128)a->v[1] * k, (u128)a->v[2] * k, (u128)a->v[3] * k, (u128)a->v[4] * k);
}

#else

/* Each limb to its bits, around zero; what leaves the top counts 2^255 = 19. */
static void fe_carry(fe_t *o, const int64_t t[LIMBS])
{
	int64_t c = 0;
	for (int i = 0; i < LIMBS; i++) {
		int32_t half = 1 << (BITS(i) - 1);
		c += t[i] + half;
		o->v[i] = (int32_t)(c & MASK(i)) - half;
		c >>= BITS(i);
	}
	c = 19 * c + o->v[0] + (1 << 25);
	o->v[0] = (int32_t)(c & MASK(0)) - (1 << 25);
	o->v[1] += (int32_t)(c >> 26);
}

/* An odd limb begins half a bit above 25.5 i, so the product of two odd ones
 * counts twice. y is b, and before it b times 2^255. */
static void fe_mul(fe_t *o, const fe_t *a, const fe_t *b)
{
	int32_t x[2][LIMBS], y[2 * LIMBS];
	int64_t t[LIMBS];
	for (int i = 0; i < LIMBS; i++) {
		x[0][i] = a->v[i] * (1 + (i & 1));
		x[1][i] = a->v[i];
		y[i] = 19 * b->v[i];
		y[LIMBS + i] = b->v[i];
	}
	for (int k = 0; k < LIMBS; k++) {
		t[k] = 0;
		for (int i = 0; i < LIMBS; i++) t[k] += (int64_t)x[k & 1][i] * y[LIMBS + k - i];
	}
	fe_carry(o, t);
}

static void fe_sqr(fe_t *o, const fe_t *a) { fe_mul(o, a, a); }

static void fe_mul_small(fe_t *o, const fe_t *a, uint32_t k)
{
	int64_t t[LIMBS];
	for (int i = 0; i < LIMBS; i++) t[i] = (int64_t)a->v[i] * (int32_t)k;
	fe_carry(o, t);
}
#endif

/* o = a^(2^n) * b */
static void fe_sqr_mul(fe_t *o, const fe_t *a, int n, const fe_t *b)
{
	fe_t t = *a;
	while (n--) fe_sqr(&t, &t);
	fe_mul(o, &t, b);
}

/* 1 / z = z^(p - 2), p - 2 = (2^250 - 1) 2^5 + 11. xN stands for z^(2^N - 1). */
static void fe_invert(fe_t *o, const fe_t *z)
{
	struct { fe_t z2, z9, z11, x5, x10, x20, x40, x50, x100, x200, x250; } p;
	fe_sqr(&p.z2, z);
	fe_sqr_mul(&p.z9, &p.z2, 2, z);
	fe_mul(&p.z11, &p.z9, &p.z2);
	fe_sqr_mul(&p.x5, &p.z11, 1, &p.z9);
	fe_sqr_mul(&p.x10, &p.x5, 5, &p.x5);
	fe_sqr_mul(&p.x20, &p.x10, 10, &p.x10);
	fe_sqr_mul(&p.x40, &p.x20, 20, &p.x20);
	fe_sqr_mul(&p.x50, &p.x40, 10, &p.x10);
	fe_sqr_mul(&p.x100, &p.x50, 50, &p.x50);
	fe_sqr_mul(&p.x200, &p.x100, 100, &p.x100);
	fe_sqr_mul(&p.x250, &p.x200, 50, &p.x50);
	fe_sqr_mul(o, &p.x250, 5, &p.z11);
	ct_wipe(&p, sizeof(p));
}

typedef struct { fe_t x1, x2, z2, x3, z3, a, b, c, d, e; } ladder_t;

/* One step of the ladder, with the letters of the RFC. */
static void step(ladder_t *s)
{
	fe_add(&s->a, &s->x2, &s->z2);
	fe_sub(&s->b, &s->x2, &s->z2);
	fe_add(&s->c, &s->x3, &s->z3);
	fe_sub(&s->d, &s->x3, &s->z3);
	fe_mul(&s->d, &s->d, &s->a);            /* DA */
	fe_mul(&s->c, &s->c, &s->b);            /* CB */
	fe_sqr(&s->a, &s->a);                   /* AA */
	fe_sqr(&s->b, &s->b);                   /* BB */
	fe_add(&s->x3, &s->d, &s->c);
	fe_sqr(&s->x3, &s->x3);
	fe_sub(&s->z3, &s->d, &s->c);
	fe_sqr(&s->z3, &s->z3);
	fe_mul(&s->z3, &s->z3, &s->x1);
	fe_mul(&s->x2, &s->a, &s->b);
	fe_sub(&s->e, &s->a, &s->b);            /* E */
	fe_mul_small(&s->z2, &s->e, 121665);
	fe_add(&s->z2, &s->z2, &s->a);
	fe_mul(&s->z2, &s->z2, &s->e);
}

static const uint8_t ONE[32] = { 1 };

int curve25519(uint8_t out[CURVE25519_KEY_SIZE], const uint8_t scalar[CURVE25519_KEY_SIZE],
               const uint8_t point[CURVE25519_KEY_SIZE])
{
	uint8_t k[32];
	ladder_t s;
	uint32_t swap = 0;
	memcpy(k, scalar, 32);
	curve25519_clamp(k);
	fe_load(&s.x1, point);
	s.x3 = s.x1;
	fe_load(&s.x2, ONE);
	s.z3 = s.x2;
	memset(&s.z2, 0, sizeof(s.z2));
	for (int t = 254; t >= 0; t--) {
		uint32_t bit = k[t / 8] >> (t % 8) & 1;
		swap ^= bit;
		fe_swap(swap, &s.x2, &s.x3);
		fe_swap(swap, &s.z2, &s.z3);
		swap = bit;
		step(&s);
	}
	fe_swap(swap, &s.x2, &s.x3);
	fe_swap(swap, &s.z2, &s.z3);
	fe_invert(&s.a, &s.z2);
	fe_mul(&s.a, &s.a, &s.x2);
	fe_store(out, &s.a);
	ct_wipe(k, sizeof(k));
	ct_wipe(&s, sizeof(s));
	return ct_is_zero(out, 32) ? -EINVAL : 0;
}

void curve25519_public(uint8_t out[CURVE25519_KEY_SIZE], const uint8_t scalar[CURVE25519_KEY_SIZE])
{
	static const uint8_t base[32] = { 9 };
	curve25519(out, scalar, base);
}
