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
	uint32_t pad0[6];          /* o32 elf_gregset_t: EF_R0 starts at 6 */
	uint32_t regs[32];
	uint32_t lo, hi;
	uint32_t epc, badvaddr, status, cause;
	uint32_t pad1;
} ptrace_regs_t;

/* o32 has PEEKUSER/POKEUSER, not wired yet */
#define ARCH_PTRACE_USER_AREA  0

struct process;
/* the tracee's saved user context read into / written from user_regs_struct;
 * a write is sanitized as rt_sigreturn is, so it can never reach kernel mode */
void arch_ptrace_get_regs(const struct process *t, const arch_context_t *c, ptrace_regs_t *ur);
void arch_ptrace_set_regs(arch_context_t *c, const ptrace_regs_t *ur);
/* single-step on the next return to user mode (or not) */
void arch_ptrace_single_step(arch_context_t *c, int on);
/* the FP register image a tracer sees, and its size; NULL when there is none */
void *arch_ptrace_fpregs(arch_context_t *c, size_t *len);
void  arch_ptrace_fpregs_written(arch_context_t *c);   /* after a tracer wrote it */

#endif
