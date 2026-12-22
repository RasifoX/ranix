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
	/* keep only NZCV; force EL0t + IRQs-enabled so SETREGS can't make the
	 * tracee eret into EL1 (local root). Same sanitize as rt_sigreturn. */
	c->spsr = ur->pstate & 0xF0000000UL;
	return 0;
}

/* software step (MDSCR_EL1.SS) is not wired yet: TODO */
void arch_ptrace_single_step(arch_context_t *c, int on) { (void)c; (void)on; }

/* the Q registers are not handed to a tracer yet */
void *arch_ptrace_fpregs(process_t *t, arch_context_t *c, size_t *len) { (void)t; (void)c; *len = 0; return 0; }
void  arch_ptrace_fpregs_written(process_t *t, arch_context_t *c) { (void)t; (void)c; }
