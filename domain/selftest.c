/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The self-test's image: a few operations that behave and one for each rule
 * that can be broken. userspace/test_domain.c asks for them one by one through
 * PR_RANIX_DOMAIN_TEST and looks at what is left standing. */
#include "rt.h"
#include <asm/arch.h>
#include <asm/domain.h>

static const dom_boot_t *boot;
static volatile uint64_t asked;                /* operations this instance has seen */
/* pages the image's file has no byte of: zero in every instance, and written to */
static volatile uint8_t zeros[3 * 4096];
/* in writable memory, never to be run (0xc3: x86's return) */
static volatile uint8_t data_code[16] __attribute__((section(".data"))) = { 0xc3 };

/* Deeper with each call: the volatile array keeps every frame in memory */
static __attribute__((noinline)) long recurse(uint64_t n)
{
	volatile uint64_t pad[64];
	pad[n % 64] = n;
	return n + 1 ? recurse(n + 1) + (long)pad[(n + 1) % 64] : 0;
}

static long shared_sum(void)
{
	const dom_grant_t *g = dom_grant(boot, 0);
	if (!g) return -1;
	volatile uint64_t *w = (volatile uint64_t *)(uintptr_t)g->va;
	uint64_t last = g->len / sizeof *w - 1, sum = 0;
	for (uint64_t i = 0; i < last; i++) sum += w[i];
	w[last] = sum;
	return (long)sum;
}

/* arg microseconds by the CPU's own counter, whose rate the kernel gave as
 * counts per microsecond in the upper half of arg */
static long spin(uint64_t arg)
{
	uint64_t t0 = arch_counter(), n = (arg & 0xffffffffu) * (arg >> 32);
	while (arch_counter() - t0 < n) cpu_relax();
	return (long)(arg & 0xffffffffu);
}

static long break_rule(uint32_t op, uint64_t arg)
{
	const dom_grant_t *ro = dom_grant(boot, 1);
	volatile uint64_t zero = 0;
	switch (op) {
	case DOMT_READ_NULL:  return *(volatile uint8_t *)(uintptr_t)zero;
	case DOMT_READ:       return *(volatile uint8_t *)(uintptr_t)arg;
	case DOMT_WRITE:      *(volatile uint8_t *)(uintptr_t)arg = 1; break;
	case DOMT_WRITE_CODE: *(volatile uint8_t *)(uintptr_t)dom_main = 0; break;
	case DOMT_WRITE_RO:   if (ro) *(volatile uint8_t *)(uintptr_t)ro->va = 1; break;
	case DOMT_RUN_DATA:   ((void (*)(void))(uintptr_t)data_code)(); break;
	case DOMT_UNDEFINED:  arch_trap_undefined(); break;
	case DOMT_PRIVILEGED: arch_dom_privileged(); break;
	case DOMT_PORT_IO:    arch_dom_port_io(); break;
	case DOMT_VECTOR:     arch_dom_vector(); break;
	case DOMT_DIVIDE:     { volatile int a = 1, b = 0; a = a / b; (void)a; break; }
	case DOMT_LOOP:       for (;;) cpu_relax();
	case DOMT_RECURSE:    return recurse(1);
	case DOMT_BAD_CALL:   return arch_dom_syscall(77, 0, 0);
	}
	return -2;   /* still here: the rule did not hold */
}

long dom_main(uint32_t op, uint64_t arg)
{
	asked++;
	switch (op) {
	case DOM_OP_INIT:
		boot = (const dom_boot_t *)(uintptr_t)arg;
		asked = 0;
		for (unsigned i = 0; i < sizeof zeros; i += 512) {
			if (zeros[i]) return -2;
			zeros[i] = 1;
		}
		return boot->abi == DOM_ABI ? 0 : -1;
	case DOMT_PING:   return (long)(arg + 1);
	case DOMT_SPIN:   return spin(arg);
	case DOMT_SHARED: return shared_sum();
	case DOMT_COUNT:  return (long)asked;
	case DOMT_LOG:    return dom_log("self-test says hello");
	case DOMT_SEGMENTS: arch_dom_segments(); return (long)arg + 1;
	}
	return break_rule(op, arg);
}
