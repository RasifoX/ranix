/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What a 32-bit CPU leaves to a library: 64-bit division (the compiler calls
 * __udivdi3 and kin, libgcc's names) and 64-bit atomics (__atomic_*_8). The
 * kernel links no libgcc, so here they are. One CPU: an atomic is a stretch
 * with interrupts off. */
#include <uapi/types.h>
#include <kernel/irq.h>

static uint64_t udivmod(uint64_t n, uint64_t d, uint64_t *rem)
{
	if (d == 0) { if (rem) *rem = n; return ~0ULL; }   /* as the hardware would trap; never 0-divide */
	uint64_t q = 0, r = 0;
	if ((n >> 32) == 0 && (d >> 32) == 0) {
		uint32_t n32 = (uint32_t)n, d32 = (uint32_t)d;
		if (rem) *rem = n32 % d32;
		return n32 / d32;
	}
	for (int i = 63; i >= 0; i--) {
		r = (r << 1) | ((n >> i) & 1);
		if (r >= d) { r -= d; q |= 1ULL << i; }
	}
	if (rem) *rem = r;
	return q;
}

uint64_t __udivdi3(uint64_t n, uint64_t d) { return udivmod(n, d, 0); }
uint64_t __umoddi3(uint64_t n, uint64_t d) { uint64_t r; udivmod(n, d, &r); return r; }

int64_t __divdi3(int64_t n, int64_t d)
{
	int neg = (n < 0) ^ (d < 0);
	uint64_t q = udivmod(n < 0 ? -(uint64_t)n : (uint64_t)n, d < 0 ? -(uint64_t)d : (uint64_t)d, 0);
	return neg ? -(int64_t)q : (int64_t)q;
}

int64_t __moddi3(int64_t n, int64_t d)
{
	uint64_t r;
	udivmod(n < 0 ? -(uint64_t)n : (uint64_t)n, d < 0 ? -(uint64_t)d : (uint64_t)d, &r);
	return n < 0 ? -(int64_t)r : (int64_t)r;
}

uint64_t __atomic_load_8(const volatile void *p, int m)
{
	(void)m;
	uint64_t f = irq_save();
	uint64_t v = *(const volatile uint64_t *)p;
	irq_restore(f);
	return v;
}

void __atomic_store_8(volatile void *p, uint64_t v, int m)
{
	(void)m;
	uint64_t f = irq_save();
	*(volatile uint64_t *)p = v;
	irq_restore(f);
}

uint64_t __atomic_fetch_add_8(volatile void *p, uint64_t v, int m)
{
	(void)m;
	uint64_t f = irq_save();
	uint64_t o = *(volatile uint64_t *)p;
	*(volatile uint64_t *)p = o + v;
	irq_restore(f);
	return o;
}

uint64_t __atomic_fetch_sub_8(volatile void *p, uint64_t v, int m)
{
	(void)m;
	uint64_t f = irq_save();
	uint64_t o = *(volatile uint64_t *)p;
	*(volatile uint64_t *)p = o - v;
	irq_restore(f);
	return o;
}

_Bool __atomic_compare_exchange_8(volatile void *p, void *expected, uint64_t desired, _Bool weak, int sm, int fm)
{
	(void)weak; (void)sm; (void)fm;
	uint64_t f = irq_save();
	uint64_t cur = *(volatile uint64_t *)p;
	_Bool ok = cur == *(uint64_t *)expected;
	if (ok) *(volatile uint64_t *)p = desired;
	else    *(uint64_t *)expected = cur;
	irq_restore(f);
	return ok;
}
