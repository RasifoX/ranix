/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ptrace(2)'s view of an aarch64 thread: user_pt_regs. */
#include <kernel/proc.h>
#include <asm/ptrace.h>

void arch_ptrace_get_regs(const process_t *t, const arch_context_t *c, ptrace_regs_t *ur)
{
	(void)t;
	for (int i = 0; i < 31; i++) ur->regs[i] = c->regs[i];
	ur->sp     = c->sp;
	ur->pc     = c->elr;
	ur->pstate = c->spsr;
}

int arch_ptrace_set_regs(process_t *t, arch_context_t *c, const ptrace_regs_t *ur)
{
	(void)t;
	for (int i = 0; i < 31; i++) c->regs[i] = ur->regs[i];
	c->sp   = ur->sp;
	c->elr  = ur->pc;
	/* EL0 with interrupts on, whatever was written: SETREGS must not make the
	 * tracee eret into EL1. The same bits as rt_sigreturn keeps. */
	c->spsr = ur->pstate & PSTATE_USER_BITS;
	return 0;
}

/* Software step: with MDSCR_EL1.SS on, an eret to EL0 with PSTATE.SS set runs
 * one instruction and traps. The register is this CPU's, so each return to user
 * mode (all of them pass here) sets it for the task that returns. */
#define MDSCR_SS 1UL
void arch_ptrace_single_step(arch_context_t *c, int on)
{
	uint64_t m, want;
	__asm__ volatile("mrs %0, mdscr_el1" : "=r"(m));
	want = on ? m | MDSCR_SS : m & ~MDSCR_SS;
	if (want != m) __asm__ volatile("msr mdscr_el1, %0; isb" :: "r"(want));
	if (on) c->spsr |= PSTATE_SS;
	else    c->spsr &= ~PSTATE_SS;
}

/* the Q registers are not handed to a tracer yet */
void *arch_ptrace_fpregs(process_t *t, arch_context_t *c, size_t *len) { (void)t; (void)c; *len = 0; return 0; }
void  arch_ptrace_fpregs_written(process_t *t, arch_context_t *c) { (void)t; (void)c; }
