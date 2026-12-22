/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ptrace(2)'s view of an aarch64 thread: user_pt_regs. */
#include <kernel/hal.h>
#include <kernel/proc.h>
#include <kernel/ptrace.h>
#include <asm/fpsimd.h>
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

/* Software step: with MDSCR_EL1.SS on, an eret to EL0 with PSTATE.SS set runs one
 * instruction and traps, and with it clear traps before it runs any. The CPU
 * clears the bit when the instruction is done, a system call too, and saves it
 * with the rest of PSTATE. So it is set once for each step asked for and then
 * left alone: set again after an interrupt or a system call, a second
 * instruction would run. The register is this CPU's, so each return to user mode
 * (all of them pass here) sets it for the task that returns. */
#define MDSCR_SS 1UL
void arch_ptrace_single_step(arch_context_t *c, int step)
{
	uint64_t m, want;
	__asm__ volatile("mrs %0, mdscr_el1" : "=r"(m));
	want = step != STEP_NONE ? m | MDSCR_SS : m & ~MDSCR_SS;
	if (want != m) __asm__ volatile("msr mdscr_el1, %0; isb" :: "r"(want));
	if (step == STEP_NEW) c->spsr |= PSTATE_SS;
	else if (step == STEP_NONE) c->spsr &= ~PSTATE_SS;
}

/* user_fpsimd_state. A task that stopped a moment ago may still be on its way off its
 * CPU, with the registers there: the switch puts them into its memory. */
#define LEAVING_SPINS 100000
void *arch_ptrace_fpregs(process_t *t, arch_context_t *c, size_t *len)
{
	(void)c;
	for (int n = 0; n < LEAVING_SPINS && __atomic_load_n(&t->on_cpu, __ATOMIC_ACQUIRE); n++) cpu_relax();
	*len = sizeof(fpsimd_state_t);
	return &task_fpsimd(t)->st;
}

void arch_ptrace_fpregs_written(process_t *t, arch_context_t *c)
{
	(void)c;
	task_fpsimd_changed(t);
}
