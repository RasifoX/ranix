/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Timers that call a function (include/kernel/ktimer.h). One thread sleeps to
 * the earliest on the one-shot timer. It is a real-time task, so that a busy
 * machine does not make a 1 ms cycle late; when timers are due faster than it
 * can run them, it goes on as a normal task until it has caught up: whoever set
 * them must not own the CPU by it. */
#include <kernel/ktimer.h>
#include <kernel/proc.h>
#include <kernel/sched.h>
#include <kernel/sync.h>
#include <kernel/time.h>

#define KTIMER_RT_PRIO   50
#define KTIMER_BUSY_NS   2000000ULL   /* running this long without a pause: no longer real-time */

static spinlock_t   kt_lock = SPINLOCK_INIT;
static wait_queue_t kt_wq   = WAIT_QUEUE_INIT;   /* the thread: a timer earlier than it sleeps to */
static wait_queue_t kt_done = WAIT_QUEUE_INIT;   /* ktimer_stop_sync: fn has returned */
static struct timeq kt_q;
static ktimer_t    *kt_running;
static uint64_t     kt_sleep_to;                 /* what the thread sleeps to; 0: it is awake */
static int          kt_started;

static void kt_take(ktimer_t *t)
{
	timeq_del(&kt_q, &t->node);
	__atomic_store_n(&t->armed, 0, __ATOMIC_RELAXED);
}

/* ── the thread ────────────────────────────────────────────────────────── */

static void kt_policy(int rt)
{
	process_t *me = task_current();
	me->sched_policy = rt ? SCHED_FIFO : SCHED_NORMAL;
	me->rt_priority = rt ? KTIMER_RT_PRIO : 0;
}

static void ktimer_thread(void)
{
	uint64_t since = mono_ns();   /* it last slept, as far as it knows */
	int rt = 1;
	kt_policy(rt);
	uint64_t f = spin_lock_irq(&kt_lock);
	for (;;) {
		uint64_t now = mono_ns(), next = timeq_next(&kt_q);
		if (next > now) {
			kt_sleep_to = next;
			if (next != ~0ULL) sleep_on_locked_until_ns(&kt_wq, &kt_lock, f, next);
			else               sleep_on_locked(&kt_wq, &kt_lock, f);
			since = mono_ns();
			if (!rt) kt_policy(rt = 1);
			f = spin_lock_irq(&kt_lock);
			kt_sleep_to = 0;
			continue;
		}
		ktimer_t *t = (ktimer_t *)kt_q.first;    /* the node is its first member */
		kt_take(t);
		kt_running = t;
		spin_unlock_irq(&kt_lock, f);
		t->fn(t);
		if (now - since > KTIMER_BUSY_NS) {
			if (rt) kt_policy(rt = 0);
			cond_resched();
		}
		f = spin_lock_irq(&kt_lock);
		kt_running = NULL;
		if (kt_done.tasks) wake_up(&kt_done);
	}
}

/* ── for everybody ─────────────────────────────────────────────────────── */

void ktimer_setup(ktimer_t *t, void (*fn)(ktimer_t *))
{
	*t = (ktimer_t){ .fn = fn };
	if (!__atomic_exchange_n(&kt_started, 1, __ATOMIC_ACQ_REL)) proc_create("ktimer", ktimer_thread);
}

void ktimer_start(ktimer_t *t, uint64_t at_ns)
{
	uint64_t f = spin_lock_irq(&kt_lock);
	timeq_set(&kt_q, &t->node, at_ns);
	__atomic_store_n(&t->armed, 1, __ATOMIC_RELAXED);
	int wake = at_ns < kt_sleep_to;
	spin_unlock_irq(&kt_lock, f);
	if (wake) wake_up(&kt_wq);
}

int ktimer_stop(ktimer_t *t)
{
	uint64_t f = spin_lock_irq(&kt_lock);
	int was = t->armed;
	if (was) kt_take(t);
	spin_unlock_irq(&kt_lock, f);
	return was;
}

void ktimer_stop_sync(ktimer_t *t)
{
	uint64_t f = spin_lock_irq(&kt_lock);
	for (;;) {
		if (t->armed) kt_take(t);   /* fn may have started it again meanwhile */
		if (kt_running != t) break;
		sleep_on_locked(&kt_done, &kt_lock, f);
		f = spin_lock_irq(&kt_lock);
	}
	spin_unlock_irq(&kt_lock, f);
}

uint64_t ktimer_left(const ktimer_t *t)
{
	uint64_t f = spin_lock_irq(&kt_lock);
	uint64_t at = t->armed ? t->node.at : 0;
	spin_unlock_irq(&kt_lock, f);
	uint64_t now = at ? mono_ns() : 0;
	return at > now ? at - now : 0;
}
