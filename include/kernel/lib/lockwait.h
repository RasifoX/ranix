/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_LIB_LOCKWAIT_H
#define KERNEL_LIB_LOCKWAIT_H

#ifdef HOST_TEST
#include <stddef.h>
#include <stdint.h>
#else
#include <uapi/types.h>
#endif

/*
 * Why is a ticket-lock waiter still waiting? Time alone cannot say: under a
 * hypervisor the holder's vCPU can be off the host CPU for seconds while the
 * waiter's keeps running (12-20: two "spinlock deadlock" panics in a loaded
 * TCG boot, each with a holder inside a microsecond buddy section that then
 * released the lock). Only the wait-for graph proves a deadlock: follow the
 * holder of each lock to the lock it waits for in turn.
 *
 *   LOCKWAIT_CYCLE  the chain of holders closes on itself: nobody can move
 *   LOCKWAIT_LOST   no CPU holds the lock and the served ticket is nobody's:
 *                   an unlock without a lock (or a lost ticket) broke it
 *   LOCKWAIT_BUSY   the chain ends at a CPU that is not waiting on a lock: it
 *                   is running (a long hold) or not running at all (a stalled
 *                   vCPU); either way it can still release
 *
 * A CPU's slot names the lock it is queued on (NULL when none) and its ticket;
 * ticket_known is 0 in the window between taking a ticket and writing it down,
 * so such a CPU may hold any ticket of that lock. The state is read through
 * ops (live in the kernel, so the caller confirms a verdict by asking again);
 * no locking, no allocation, nothing on the stack per CPU (tests/host_lockwait.c).
 */
enum lockwait_verdict { LOCKWAIT_BUSY, LOCKWAIT_CYCLE, LOCKWAIT_LOST };

struct lockwait_cpu {
	const void *wait;          /* lock queued on, NULL if none */
	uint32_t    ticket;
	int         ticket_known;
};

struct lockwait_ops {
	int      (*owner)(const void *lock);   /* holder's cpu, -1 if none recorded */
	uint32_t (*head)(const void *lock);    /* ticket now served */
	void     (*cpu)(int cpu, struct lockwait_cpu *out);
	int      ncpus;
};

/* *who: the CPU the chain ended at (BUSY), or -1. */
enum lockwait_verdict lockwait_judge(const void *lock, int self,
                                     const struct lockwait_ops *ops, int *who);

#endif
