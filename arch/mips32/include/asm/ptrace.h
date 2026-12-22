/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_PTRACE_H
#define ASM_PTRACE_H

#include <uapi/types.h>
#include <asm/context.h>

/* elf_gregset_t, as NT_PRSTATUS (and GETREGSET) hands it out */
typedef struct {
	uint32_t pad0[6];          /* o32 elf_gregset_t: EF_R0 starts at 6 */
	uint32_t regs[32];
	uint32_t lo, hi;
	uint32_t epc, badvaddr, status, cause;
	uint32_t pad1;
} ptrace_regs_t;

/* PEEKUSER/POKEUSER go by register number on mips, not by offset in a user
 * area (ARCH_PTRACE_USER_AREA is the x86_64 kind); PTRACE_GETREGS/SETREGS
 * take struct user_pt_regs: 38 64-bit words. Both in arch/mips32/ptrace.c. */
#define ARCH_PTRACE_USER_AREA  0
#define ARCH_PTRACE_REGNO_USER 1
#define ARCH_PTRACE_PT_REGS64  1
struct process;
long arch_ptrace_peekusr(const struct process *t, const arch_context_t *c, uint64_t regno, uint32_t *out);
long arch_ptrace_pokeusr(struct process *t, arch_context_t *c, uint64_t regno, uint32_t val);
void arch_ptrace_pt_regs_out(const ptrace_regs_t *ur, uint64_t pt[38]);
void arch_ptrace_pt_regs_in(ptrace_regs_t *ur, const uint64_t pt[38]);

struct process;
/* the tracee's saved user context read into / written from user_regs_struct;
 * a write is sanitized as rt_sigreturn is, so it can never reach kernel mode */
void arch_ptrace_get_regs(const struct process *t, const arch_context_t *c, ptrace_regs_t *ur);
int  arch_ptrace_set_regs(struct process *t, arch_context_t *c, const ptrace_regs_t *ur);   /* or -EIO */
/* single-step on the next return to user mode (or not) */
void arch_ptrace_single_step(arch_context_t *c, int on);
/* the FP register image a tracer sees, and its size; NULL when there is none */
void *arch_ptrace_fpregs(struct process *t, arch_context_t *c, size_t *len);
void  arch_ptrace_fpregs_written(struct process *t, arch_context_t *c);   /* after a tracer wrote it */

#endif
