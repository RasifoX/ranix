/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_PTRACE_H
#define KERNEL_PTRACE_H

/* Hooks the rest of the kernel calls into ptrace (kernel/sys/syscall_ptrace.c). */

#include <kernel/proc.h>
#include <asm/ptrace.h>   /* arch_ptrace_single_step */

/* process_t.single_step */
#define STEP_NONE  0
#define STEP_BEGUN 1      /* it went to user mode for it: the instruction may be done */
#define STEP_NEW   2      /* the tracer asked after that */

int  ptrace_trap(int si_code);
void ptrace_apply_singlestep(arch_context_t *ctx);
int  ptrace_signal_stop(arch_context_t *ctx, int sig, sigqueue_t *q);
void ptrace_group_stop(int sig);
void ptrace_follow_fork(process_t *parent, process_t *child);
void ptrace_follow_clone(process_t *parent, process_t *child);
void ptrace_exec_done(process_t *p);
void ptrace_event_stop(process_t *p);       /* report what ptrace_follow_* or ptrace_exec_done left */
void ptrace_vfork_done(process_t *p);
void ptrace_exit_stop(process_t *p);        /* PTRACE_O_TRACEEXIT: first thing in task_exit */
#define PTRACE_O_EXITKILL (1 << 20)         /* the tracer gone, its tracees are killed */
#define PTRACE_O_SUSPEND_SECCOMP (1 << 21)  /* the tracee's filters do not run */

#endif
