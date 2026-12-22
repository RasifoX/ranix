/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/lib/csum.h>

/* a + b + *c, and what that carries. When the first of a chain has no carry to
 * take, a carry never comes with a result of all ones: it can be added at the end. */
static inline unsigned long add_carry(unsigned long a, unsigned long b, unsigned long *c)
{
#if __has_builtin(__builtin_addcl)
	return __builtin_addcl(a, b, *c, c);
#else
	unsigned long s, over = __builtin_add_overflow(a, b, &s);
	*c = over | __builtin_add_overflow(s, *c, &s);
	return s;
#endif
}

/* Whole registers with their carries: 2^16 is 1 modulo 2^16 - 1, so each of their
 * 16-bit parts counts the same. len is cut to what is left; below 2^18. */
static uint32_t add_long(const uint8_t **data, size_t *len)
{
	enum { STEP = 8 };
	const uint8_t *p = *data;
	unsigned long s = 0, c, w;
	size_t n = *len;
	for (; n >= STEP * sizeof(w); n -= STEP * sizeof(w)) {
		c = 0;
		for (int i = 0; i < STEP; i++, p += sizeof(w)) {
			__builtin_memcpy(&w, p, sizeof(w));
			s = add_carry(s, w, &c);
		}
		s += c;
	}
	for (c = 0; n >= sizeof(w); n -= sizeof(w), p += sizeof(w)) {
		__builtin_memcpy(&w, p, sizeof(w));
		s = add_carry(s, w, &c);
	}
	s += c;
	*data = p;
	*len = n;
	uint64_t all = s;
	return (uint32_t)((all & 0xffff) + (all >> 16 & 0xffff) + (all >> 32 & 0xffff) + (all >> 48));
}

/* A last odd byte is the first byte of a word whose second byte is zero: it is
 * copied into a zeroed word, not added as a number, which put it in the low half
 * on a big-endian CPU (MIPS: every odd-length TCP segment and UDP datagram left
 * with a wrong checksum, and the peer dropped it). */
uint32_t inet_csum_add(uint32_t sum, const void *data, size_t len)
{
	const uint8_t *p = data;
	uint16_t w;
	if (len >= 64) {
		sum = (sum & 0xffff) + (sum >> 16);
		sum += add_long(&p, &len);
	}
	for (; len > 1; len -= 2, p += 2) {
		__builtin_memcpy(&w, p, 2);
		sum += w;
	}
	if (len) {
		w = 0;
		__builtin_memcpy(&w, p, 1);
		sum += w;
	}
	return sum;
}

uint16_t inet_csum_fold(uint32_t sum)
{
	while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
	return (uint16_t)~sum;
}

uint16_t inet_cksum(const void *data, size_t len)
{
	return inet_csum_fold(inet_csum_add(0, data, len));
}

uint16_t inet_cksum_buf(uint16_t seed, const void *data, size_t len)
{
	return inet_csum_fold(inet_csum_add((uint16_t)~seed, data, len));
}
