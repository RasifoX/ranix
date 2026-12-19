/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_RSEQ_H
#define KERNEL_RSEQ_H

/* Restartable sequences, rseq(2) (kernel/rseq.c). */

#include <kernel/proc.h>
#include <asm/context.h>
#include <kernel/hal.h>

long sys_rseq(void *rseq, uint32_t rseq_len, int flags, uint32_t sig);
/* On the way back to user mode: restart an interrupted critical section and
 * refresh the area's cpu ids. Cheap when nothing happened since the last time. */
/* 1 when the area is bad: a SIGSEGV is then pending (Linux force_sig), and the
 * caller delivers it before user mode. */
int  rseq_user_return(arch_context_t *tf, process_t *p);
/* A signal handler is about to run on tf: restart first, so the frame saves abort_ip.
 * -1 when the area or its critical section descriptor is bad. */
int  rseq_signal_deliver(arch_context_t *tf, process_t *p);
/* fork keeps the parent's registration (the copied memory has the area at the
 * same address); a thread or a CLONE_VM child registers its own */
void rseq_fork(process_t *child, const process_t *parent, uint64_t clone_flags);
void rseq_exec(process_t *p);

/* a context switch away from p (sched_lock held): p gives its concurrency id
 * back, and gets one again on its way to user mode */
static inline void rseq_switch_out(process_t *p)
{
	if (p->rseq) {
		p->rseq_event = 1; p->rseq_resume = 1;
		__atomic_store_n(&arch_get_cpu_ctx()->cid_vm, NULL, __ATOMIC_RELEASE);
	}
}

#endif
