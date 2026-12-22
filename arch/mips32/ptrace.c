/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ptrace(2)'s view of a MIPS32 thread: the o32 elf_gregset_t layout */
#include <kernel/proc.h>
#include <asm/ptrace.h>
#include <asm/cp0.h>
#include <kernel/errno.h>
#include <kernel/lib/string.h>

void arch_ptrace_get_regs(const process_t *t, const arch_context_t *c, ptrace_regs_t *ur)
{
	(void)t;
	for (int i = 0; i < 32; i++) ur->regs[i] = c->regs[i];
	ur->lo = c->lo; ur->hi = c->hi;
	ur->epc = c->epc; ur->badvaddr = c->badvaddr; ur->status = c->status; ur->cause = c->cause;
}

int arch_ptrace_set_regs(process_t *t, arch_context_t *c, const ptrace_regs_t *ur)
{
	for (int i = 1; i < 32; i++) if (i != 26 && i != 27) c->regs[i] = ur->regs[i];
	if (t->in_syscall) t->last_syscall = (int)c->regs[2];   /* v0 is the call about to run */
	c->lo = ur->lo; c->hi = ur->hi; c->epc = ur->epc;
	c->status = ST_IM | ST_IE | ST_EXL | ST_KSU_U;   /* never kernel mode */
	return 0;
}

/* no hardware single step on these cores: TODO (Linux breaks at the next pc) */
void arch_ptrace_single_step(arch_context_t *c, int on) { (void)c; (void)on; }

void *arch_ptrace_fpregs(process_t *t, arch_context_t *c, size_t *len) { (void)t; (void)c; *len = 0; return 0; }
void  arch_ptrace_fpregs_written(process_t *t, arch_context_t *c) { (void)t; (void)c; }

/* struct user_pt_regs (Linux arch/mips uapi): regs[32], lo, hi, cp0_epc,
 * cp0_badvaddr, cp0_status, cp0_cause, each a __u64 that a 32-bit kernel
 * fills sign-extended. gdb and strace on o32 read registers this way; the
 * elf_gregset layout handed out before put the pc where they read pad. */
void arch_ptrace_pt_regs_out(const ptrace_regs_t *ur, uint64_t pt[38])
{
	for (int i = 0; i < 32; i++) pt[i] = (uint64_t)(int64_t)(int32_t)ur->regs[i];
	pt[32] = (uint64_t)(int64_t)(int32_t)ur->lo;
	pt[33] = (uint64_t)(int64_t)(int32_t)ur->hi;
	pt[34] = (uint64_t)(int64_t)(int32_t)ur->epc;
	pt[35] = (uint64_t)(int64_t)(int32_t)ur->badvaddr;
	pt[36] = (uint64_t)(int64_t)(int32_t)ur->status;
	pt[37] = (uint64_t)(int64_t)(int32_t)ur->cause;
}

void arch_ptrace_pt_regs_in(ptrace_regs_t *ur, const uint64_t pt[38])
{
	for (int i = 0; i < 32; i++) ur->regs[i] = (uint32_t)pt[i];
	ur->lo = (uint32_t)pt[32];
	ur->hi = (uint32_t)pt[33];
	ur->epc = (uint32_t)pt[34];   /* status, cause, badvaddr: not the tracer's to set */
}

/* PEEKUSR/POKEUSR's register numbers (Linux arch/mips ptrace.h): 0-31 the
 * GPRs, 64 PC, 65 CAUSE, 66 BADVADDR, 67 MMHI, 68 MMLO; the FP ones (32-63,
 * 69, 70) read as 0, as without an FPU context. -EIO for any other. */
enum { MIPS_PC = 64, MIPS_CAUSE = 65, MIPS_BADVADDR = 66, MIPS_MMHI = 67, MIPS_MMLO = 68, MIPS_FPC_EIR = 70 };

long arch_ptrace_peekusr(const process_t *t, const arch_context_t *c, uint64_t regno, uint32_t *out)
{
	ptrace_regs_t ur;
	memset(&ur, 0, sizeof ur);
	arch_ptrace_get_regs(t, c, &ur);
	if (regno < 32) *out = ur.regs[regno];
	else if (regno < 64 || regno == 69 || regno == MIPS_FPC_EIR) *out = 0;
	else if (regno == MIPS_PC) *out = ur.epc;
	else if (regno == MIPS_CAUSE) *out = ur.cause;
	else if (regno == MIPS_BADVADDR) *out = ur.badvaddr;
	else if (regno == MIPS_MMHI) *out = ur.hi;
	else if (regno == MIPS_MMLO) *out = ur.lo;
	else return -EIO;
	return 0;
}

long arch_ptrace_pokeusr(process_t *t, arch_context_t *c, uint64_t regno, uint32_t val)
{
	ptrace_regs_t ur;
	memset(&ur, 0, sizeof ur);
	arch_ptrace_get_regs(t, c, &ur);
	if (regno < 32) ur.regs[regno] = val;
	else if (regno == MIPS_PC) ur.epc = val;
	else if (regno == MIPS_MMHI) ur.hi = val;
	else if (regno == MIPS_MMLO) ur.lo = val;
	else if (regno < 64 || regno == 69) return 0;   /* FP: no context to write */
	else return -EIO;
	return arch_ptrace_set_regs(t, c, &ur);
}
