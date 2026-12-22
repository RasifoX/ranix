/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_KTIMER_H
#define KERNEL_KTIMER_H

/* Timers that call a function: protocols' timeouts and cyclic sending. fn(t)
 * runs once, at a CLOCK_MONOTONIC instant in nanoseconds, in the timer thread,
 * which goes before every normal task. It may start any timer again, its own
 * too, and take spinlocks; it must not sleep, since every other timer waits
 * for it. The structure is part of the caller's own: starting a timer cannot
 * fail. */

#include <kernel/lib/timeq.h>   /* the integer types too, also for the host test */

typedef struct ktimer {
	struct timeq_node node;   /* first: its place among the armed; of two for one instant the first set runs first */
	void (*fn)(struct ktimer *t);
	uint8_t armed;            /* node.queued, for a look without the timers' lock */
} ktimer_t;

/* before the first use of t, and never while it is armed; process context (the
 * first one starts the thread) */
void ktimer_setup(ktimer_t *t, void (*fn)(ktimer_t *));
/* Arms t, or moves it when it is armed. From any context, interrupts too. */
void ktimer_start(ktimer_t *t, uint64_t at_ns);
/* t runs no more unless started again: 1 if it was armed. fn may be running
 * right now, on another CPU. */
int  ktimer_stop(ktimer_t *t);
/* The same, and fn has returned: what it uses may be freed. Sleeps; not from a
 * timer function, and with no lock that fn takes. */
void ktimer_stop_sync(ktimer_t *t);
/* Whether it is going to run. fn asks this first, under the lock t is started
 * under: if so, t was started anew after this call of fn was decided and before
 * fn got the lock. What the call was for is past, and fn comes again. */
static inline int ktimer_armed(const ktimer_t *t) { return __atomic_load_n(&t->armed, __ATOMIC_RELAXED); }
/* ns until it runs, 0 when it is due or not armed */
uint64_t ktimer_left(const ktimer_t *t);

#endif
