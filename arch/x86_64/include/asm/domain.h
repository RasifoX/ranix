/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_DOMAIN_H
#define ASM_DOMAIN_H

/* Domains on x86_64 (kernel/domain.c). For the kernel: its trap code's part.
 * For the code inside a domain (domain/): the instructions C has no word for. */

#include <uapi/types.h>
#include <asm/context.h>
#include <asm/gdt.h>

/* a trap taken inside a domain; returns only when the domain may go on */
void x86_domain_trap(arch_context_t *ctx, const char *name);
/* on: a use of the vector registers traps (CR0.TS) */
void x86_vector_lock(int on);

/* a call from a domain to the kernel */
static inline long arch_dom_syscall(long n, long a, long b)
{
	long r;
	__asm__ volatile("syscall" : "=a"(r) : "a"(n), "D"(a), "S"(b) : "rcx", "r11", "memory");
	return r;
}

/* The self-test image's (domain/selftest.c): it may do this, and the caller must not notice */
static inline void arch_dom_segments(void)
{
	__asm__ volatile("mov %0, %%ds\n\tmov %0, %%es\n\tmov %1, %%fs\n\tmov %1, %%gs" :: "r"(GDT_USER_DS), "r"(0));
}
/* and this it is stopped for */
static inline void arch_dom_privileged(void) { __asm__ volatile("cli"); }
static inline void arch_dom_port_io(void)    { __asm__ volatile("outb %%al, $0x80" :: "a"(0)); }
static inline void arch_dom_vector(void)     { __asm__ volatile("pxor %%xmm0, %%xmm0" ::: "memory"); }

#endif
