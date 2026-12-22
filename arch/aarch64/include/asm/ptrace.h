/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_PTRACE_H
#define ASM_PTRACE_H

#include <uapi/types.h>
#include <asm/context.h>

/* user_regs_struct, as PTRACE_GETREGS and NT_PRSTATUS hand it out */
typedef struct {
	uint64_t regs[31];
	uint64_t sp, pc, pstate;
} ptrace_regs_t;

/* arm64 has only the regsets and GETREGS */
#define ARCH_PTRACE_USER_AREA  0

struct process;
/* the tracee's saved user context read into / written from user_regs_struct;
 * a write is sanitized as rt_sigreturn is, so it can never reach kernel mode */
void arch_ptrace_get_regs(const struct process *t, const arch_context_t *c, ptrace_regs_t *ur);
int  arch_ptrace_set_regs(struct process *t, arch_context_t *c, const ptrace_regs_t *ur);   /* or -EIO */
/* single-step on the next return to user mode (or not) */
void arch_ptrace_single_step(arch_context_t *c, int step);
/* the FP register image a tracer sees, and its size; NULL when there is none */
void *arch_ptrace_fpregs(struct process *t, arch_context_t *c, size_t *len);
void  arch_ptrace_fpregs_written(struct process *t, arch_context_t *c);   /* after a tracer wrote it */

#endif
