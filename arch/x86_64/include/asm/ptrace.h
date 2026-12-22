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
	uint64_t r15, r14, r13, r12, rbp, rbx;
	uint64_t r11, r10, r9, r8;
	uint64_t rax, rcx, rdx, rsi, rdi, orig_rax;
	uint64_t rip, cs, eflags, rsp, ss;
	uint64_t fs_base, gs_base, ds, es, fs, gs;
} ptrace_regs_t;

/* x86_64 keeps the user-area requests (PEEKUSER, POKEUSER, GETFPREGS) */
#define ARCH_PTRACE_USER_AREA  1
/* struct user's u_debugreg[8], as PEEKUSER/POKEUSER address it */
#define ARCH_PTRACE_DEBUGREG_OFF 848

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
/* u_debugreg[n] read (write 0) or written (1), as Linux ptrace_get/set_debugreg */
long  arch_ptrace_debugreg(struct process *t, unsigned n, uint64_t *val, int write);


#endif
