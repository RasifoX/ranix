/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef CT_H
#define CT_H

/* Helpers for code that handles secrets: no branch and no memory index may
 * depend on one, and what a function keeps of one (a key, a state, a key stream, a
 * table of powers) it clears before it returns. Not cleared are the operands of a
 * single multiplication, which the next one overwrites, and the copies a compiler
 * makes in registers and spill slots, which C cannot reach. */
#ifdef HOST_TEST
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#else
#include <uapi/types.h>
#include <kernel/lib/string.h>
#endif

/* Clears a secret. The compiler may drop a memset of memory nobody reads
 * again; the asm says that somebody might. */
static inline void ct_wipe(void *p, size_t n)
{
	memset(p, 0, n);
	__asm__ volatile("" : : "r"(p) : "memory");
}

/* Gives x back, in a way that keeps the compiler from knowing anything about
 * it: it cannot turn a mask made from a secret bit into a branch. */
static inline uint32_t ct_hide(uint32_t x)
{
	__asm__("" : "+r"(x));
	return x;
}

/* All ones when bit is 1, zero when it is 0. */
static inline uint32_t ct_mask32(uint32_t bit) { return 0 - ct_hide(bit); }
static inline uint64_t ct_mask64(uint32_t bit) { return 0 - (uint64_t)ct_hide(bit); }

/* 0 when a and b hold the same n bytes, else nonzero. The time depends on n
 * only, never on where they differ. */
static inline int ct_differs(const void *a, const void *b, size_t n)
{
	const volatile uint8_t *x = a, *y = b;
	uint8_t d = 0;
	for (size_t i = 0; i < n; i++) d |= x[i] ^ y[i];
	return d;
}

/* 1 when all n bytes are zero, else 0, in a time that depends on n only. */
static inline int ct_is_zero(const void *p, size_t n)
{
	const volatile uint8_t *x = p;
	uint32_t d = 0;
	for (size_t i = 0; i < n; i++) d |= x[i];
	return (int)((d - 1) >> 31);
}

/* Little-endian loads and stores at any alignment. */
static inline uint32_t le32_load(const void *p)
{
	const uint8_t *b = p;
	return b[0] | (uint32_t)b[1] << 8 | (uint32_t)b[2] << 16 | (uint32_t)b[3] << 24;
}

static inline uint64_t le64_load(const void *p)
{
	return le32_load(p) | (uint64_t)le32_load((const uint8_t *)p + 4) << 32;
}

static inline void le32_store(void *p, uint32_t v)
{
	uint8_t *b = p;
	b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); b[2] = (uint8_t)(v >> 16); b[3] = (uint8_t)(v >> 24);
}

static inline void le64_store(void *p, uint64_t v)
{
	le32_store(p, (uint32_t)v);
	le32_store((uint8_t *)p + 4, (uint32_t)(v >> 32));
}

#endif
