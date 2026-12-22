/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_SIGFRAME_H
#define KERNEL_SIGFRAME_H

/* The signal frame on the user stack: built and taken down by the arch
 * (arch/<arch>/signal.c), in the layout its ABI's libc and debuggers expect;
 * the delivery logic around it is kernel/signal.c's. */

#include <kernel/proc.h>

/* Push the handler frame for sig below the interrupted context and point tf at
 * the handler: 0. -1 when the frame cannot be written, and then tf is as it was. */
int  arch_sig_setup_frame(arch_context_t *tf, process_t *p, int sig, void (*handler)(int),
                          const sigaction_t *sa, const sigqueue_t *si, uint64_t old_mask);
/* rt_sigreturn: restore the context and mask the frame at the user sp holds,
 * sanitized so it cannot reach kernel mode or mask IRQs */
void arch_rt_sigreturn(arch_context_t *ctx, process_t *p);
/* the most stack a frame takes, alignment included: AT_MINSIGSTKSZ */
unsigned long arch_sigframe_max(void);
/* 0 when the CPU cannot return to this user pc/sp */
int  arch_user_frame_ok(const arch_context_t *tf);

/* kernel/signal.c's helpers the frames are built with */
uint64_t sig_frame_sp(process_t *p, unsigned long sa_flags, uint64_t sp);
long     sig_altstack_set(process_t *p, const stack_t *ss, uint64_t usp);
void     sig_put_siginfo(uint8_t *info, const sigqueue_t *si);   /* the ABI's siginfo_t, 128 bytes */
void     sig_get_siginfo(sigqueue_t *si, const uint8_t *info);

#endif
