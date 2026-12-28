/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* XXH64, from the description of the algorithm in xxHash's doc/xxhash_spec.md. */
#include <kernel/lib/xxh64.h>
#include <kernel/lib/window.h>

#define P1 0x9E3779B185EBCA87ULL
#define P2 0xC2B2AE3D27D4EB4FULL
#define P3 0x165667B19E3779F9ULL
#define P4 0x85EBCA77C2B2AE63ULL
#define P5 0x27D4EB2F165667C5ULL

static inline uint64_t rotl(uint64_t v, int n) { return v << n | v >> (64 - n); }
static inline uint64_t turn(uint64_t acc, uint64_t lane) { return rotl(acc + lane * P2, 31) * P1; }

void xxh64_init(xxh64_t *x)
{
	x->acc[0] = P1 + P2;
	x->acc[1] = P2;
	x->acc[2] = 0;
	x->acc[3] = 0 - P1;
	x->total = 0;
}

static const uint8_t *stripes(xxh64_t *x, const uint8_t *p, size_t n)
{
	uint64_t a = x->acc[0], b = x->acc[1], c = x->acc[2], d = x->acc[3];
	for (; n; n--, p += 32) {
		a = turn(a, le64(p));
		b = turn(b, le64(p + 8));
		c = turn(c, le64(p + 16));
		d = turn(d, le64(p + 24));
	}
	x->acc[0] = a;
	x->acc[1] = b;
	x->acc[2] = c;
	x->acc[3] = d;
	return p;
}

void xxh64_update(xxh64_t *x, const uint8_t *data, size_t n)
{
	size_t held = (size_t)(x->total & 31);
	x->total += n;
	if (held) {
		size_t k = 32 - held < n ? 32 - held : n;
		memcpy(x->held + held, data, k);
		if (held + k < 32) return;
		stripes(x, x->held, 1);
		data += k;
		n -= k;
	}
	data = stripes(x, data, n / 32);
	memcpy(x->held, data, n % 32);
}

uint64_t xxh64_final(const xxh64_t *x)
{
	uint64_t h = P5;
	if (x->total >= 32) {
		h = rotl(x->acc[0], 1) + rotl(x->acc[1], 7) + rotl(x->acc[2], 12) + rotl(x->acc[3], 18);
		for (int i = 0; i < 4; i++) h = (h ^ turn(0, x->acc[i])) * P1 + P4;
	}
	h += x->total;
	const uint8_t *p = x->held, *end = p + (x->total & 31);
	for (; end - p >= 8; p += 8) h = rotl(h ^ turn(0, le64(p)), 27) * P1 + P4;
	if (end - p >= 4) {
		h = rotl(h ^ le32(p) * P1, 23) * P2 + P3;
		p += 4;
	}
	for (; p < end; p++) h = rotl(h ^ *p * P5, 11) * P1;
	h = (h ^ h >> 33) * P2;
	h = (h ^ h >> 29) * P3;
	return h ^ h >> 32;
}
