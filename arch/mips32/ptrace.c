/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ptrace(2)'s view of a MIPS32 thread: the o32 elf_gregset_t layout */
#include <kernel/proc.h>
#include <asm/ptrace.h>
#include <asm/cp0.h>

void arch_ptrace_get_regs(const process_t *t, const arch_context_t *c, ptrace_regs_t *ur)
{
	(void)t;
	for (int i = 0; i < 32; i++) ur->regs[i] = c->regs[i];
	ur->lo = c->lo; ur->hi = c->hi;
	ur->epc = c->epc; ur->badvaddr = c->badvaddr; ur->status = c->status; ur->cause = c->cause;
}

void arch_ptrace_set_regs(arch_context_t *c, const ptrace_regs_t *ur)
{
	for (int i = 1; i < 32; i++) if (i != 26 && i != 27) c->regs[i] = ur->regs[i];
	c->lo = ur->lo; c->hi = ur->hi; c->epc = ur->epc;
	c->status = ST_IM | ST_IE | ST_EXL | ST_KSU_U;   /* never kernel mode */
}

/* no hardware single step on these cores: TODO (Linux breaks at the next pc) */
void arch_ptrace_single_step(arch_context_t *c, int on) { (void)c; (void)on; }

void *arch_ptrace_fpregs(arch_context_t *c, size_t *len) { (void)c; *len = 0; return 0; }
void  arch_ptrace_fpregs_written(arch_context_t *c) { (void)c; }
