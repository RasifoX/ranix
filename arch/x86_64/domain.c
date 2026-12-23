/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* x86_64's part of domains (kernel/domain.c): what a trap inside one means, and
 * whose vector registers they are. The way in and out is domain_entry.S. */
#include <kernel/domain.h>
#include <asm/cpu.h>
#include <asm/domain.h>

_Static_assert(__builtin_offsetof(dom_port_t, ksp) == 0 && __builtin_offsetof(dom_port_t, pc) == 8 &&
               __builtin_offsetof(dom_port_t, sp) == 16, "domain_entry.S knows these offsets");

#define VEC_DEBUG 1
#define VEC_NMI   2
#define VEC_PF    14
#define RFLAGS_TF (1UL << 8)
#define RFLAGS_RF (1UL << 16)

long x86_domain_run(dom_port_t *pt, uint64_t op, uint64_t arg);   /* domain_entry.S */

void x86_vector_lock(int on)
{
	uint64_t cr0;
	if (!on) { __asm__ volatile("clts"); return; }
	__asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
	__asm__ volatile("mov %0, %%cr0" :: "r"(cr0 | (1UL << 3)));
}

/* The kernel does not use the vector registers and so leaves the calling task's
 * values in them; locked, the domain can neither read nor change them. The data
 * segment registers it can change, so the task's are loaded again afterwards. */
long arch_domain_enter(dom_port_t *pt, uint64_t op, uint64_t arg)
{
	process_t *p = task_current();
	seg_lend(p);
	x86_vector_lock(1);
	long r = x86_domain_run(pt, op, arg);
	x86_vector_lock(0);
	seg_take_back(p);
	return r;
}

void x86_domain_trap(arch_context_t *ctx, const char *name)
{
	uint64_t addr = 0;
	switch (ctx->vector) {
	case VEC_DEBUG:
		/* a watchpoint a debugger set for the calling task's own addresses,
		 * which mean something else in here: RF takes this instruction past it.
		 * Nobody single-steps a domain: a trap flag it set itself goes. */
		__asm__ volatile("mov %0, %%dr6" :: "r"(0UL));
		ctx->rflags = (ctx->rflags & ~RFLAGS_TF) | RFLAGS_RF;
		return;
	case VEC_NMI:   /* one nobody claimed: not the domain's doing */
		return;
	case VEC_PF:
		__asm__ volatile("mov %%cr2, %0" : "=r"(addr));
		break;
	}
	domain_fault(name, ctx->rip, addr);
}
