/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef SYSCALL_H
#define SYSCALL_H

#include <asm/context.h>

void syscall_handle(arch_context_t *ctx);
/* The EINTR this syscall is about to return goes to userspace as it is, even
 * when no signal handler runs: the caller asked to be stopped (KVM_RUN with
 * immediate_exit), so running the call again would never return. */
void syscall_eintr_final(void);

/* When a call that returned EINTR is entered again (process_t.sys_intr) */
#define SYSINTR_FINAL  0   /* never: the caller sees EINTR */
#define SYSINTR_SA     1   /* no handler ran, or one with SA_RESTART (Linux ERESTARTSYS) */
#define SYSINTR_ALWAYS 2   /* whatever ran (ERESTARTNOINTR) */
#define SYSINTR_NOHAND 3   /* only when no handler ran (ERESTARTNOHAND, ERESTART_RESTARTBLOCK) */
uint64_t wait_end_resume(uint64_t end);
/* the proc_stack_fn (kernel/proc.h) that gives a program what execve does */
struct process;
struct elf_info;
long exec_first_stack(struct process *p, const char *execfn, const char *const *argv,
                      const struct elf_info *ei, uint64_t at_base, uint64_t *sp);

/* slow-syscall tracer (syscall.c) */
extern int slowsys_on;
uint64_t slowsys_ns(void);

#endif
