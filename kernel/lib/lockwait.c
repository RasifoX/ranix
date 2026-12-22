/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/lib/lockwait.h>

/* The CPU the lock belongs to right now: its recorded owner, else the CPU whose
 * ticket is being served (it has not noticed yet, or is not running). -2: a
 * CPU in the ticket window (*in, else -1) may hold the served ticket, or one that
 * waits without a ticket can still take the lock. -1: nobody. */
static int lock_holder(const void *lock, const struct lockwait_ops *ops, int *in)
{
	*in = -1;
	int o = ops->owner(lock);
	if (o >= 0 && o < ops->ncpus) return o;
	uint32_t head = ops->head(lock);
	int unknown = 0;
	for (int c = 0; c < ops->ncpus; c++) {
		struct lockwait_cpu s;
		ops->cpu(c, &s);
		if (s.wait != lock) continue;
		if (s.ticket_known == LOCKWAIT_TAKING) { unknown = 1; *in = c; }
		else if (s.ticket_known == LOCKWAIT_NO_TICKET) unknown |= (int32_t)(ops->tail(lock) - head) >= 0;   /* tail after head: it only grows */
		else if (s.ticket == head) return c;
	}
	return unknown ? -2 : -1;
}

enum lockwait_verdict lockwait_judge(const void *lock, int self,
                                     const struct lockwait_ops *ops, int *who)
{
	*who = -1;
	if (self >= 0 && self < ops->ncpus) {
		/* our own ticket came up after the caller looked: that is progress */
		struct lockwait_cpu me;
		ops->cpu(self, &me);
		if (me.wait == lock && me.ticket_known == LOCKWAIT_TICKET && me.ticket == ops->head(lock) &&
		    ops->owner(lock) < 0)
			return LOCKWAIT_BUSY;
	}
	const void *cur = lock;
	/* each step moves to another CPU's lock; more steps than CPUs is a loop */
	for (int step = 0; step <= ops->ncpus; step++) {
		int in, h = lock_holder(cur, ops, &in);
		if (h == -1) return LOCKWAIT_LOST;
		if (h == -2) { *who = in; return LOCKWAIT_BUSY; }   /* still inside a lock call */
		if (h == self) return LOCKWAIT_CYCLE;        /* back to the waiter */
		struct lockwait_cpu s;
		ops->cpu(h, &s);
		/* the served CPU queued on this very lock only has to look: it is not
		 * running (a stalled vCPU), not blocked */
		if (!s.wait || s.wait == cur) { *who = h; return LOCKWAIT_BUSY; }
		cur = s.wait;
	}
	return LOCKWAIT_CYCLE;   /* a loop among other CPUs: we wait behind it for good */
}
