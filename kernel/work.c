/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Work queues, and kernel threads with an argument (include/kernel/work.h). */
#include <kernel/export.h>
#include <kernel/work.h>
#include <kernel/hal.h>
#include <kernel/irq.h>
#include <kernel/proc.h>
#include <kernel/time.h>
#include <kernel/errno.h>
#include <kernel/mm/heap.h>
#include <asm/arch.h>

enum { W_IDLE, W_READY, W_TIMED };

int may_sleep(void)
{
	process_t *t = task_current();
	return t && t->pid && sched_running_now() && irq_enabled() && !in_irq_ctx() && spin_held_count() == 0;
}
EXPORT(may_sleep);

void ksleep_ms(unsigned ms)
{
	uint64_t end = mono_ns() + (uint64_t)ms * 1000000;
	while (mono_ns() < end) {
		if (may_sleep()) task_sleep_until_ns(end);
		else cpu_relax();
	}
}
EXPORT(ksleep_ms);

/* ---- threads ---- */

typedef struct { list_node_t node; void (*fn)(void *); void *arg; } start_t;
static list_node_t starts = LIST_INIT(starts);
static spinlock_t  starts_lock = SPINLOCK_INIT;

/* proc_create takes a function without an argument: every such thread begins
 * here and takes the next waiting start, whichever thread gets there first */
static void thread_main(void)
{
	uint64_t f = spin_lock_irq(&starts_lock);
	list_node_t *n = list_pop(&starts);
	spin_unlock_irq(&starts_lock, f);
	if (n) {
		start_t s = *holder_of(n, start_t, node);
		kfree(holder_of(n, start_t, node));
		s.fn(s.arg);
	}
	task_exit();
}

int kthread_run(const char *name, void (*fn)(void *arg), void *arg)
{
	start_t *s = kmalloc(sizeof(*s));
	if (!s) return -ENOMEM;
	s->fn = fn;
	s->arg = arg;
	uint64_t f = spin_lock_irq(&starts_lock);
	list_add_tail(&starts, &s->node);
	spin_unlock_irq(&starts_lock, f);
	if (proc_create(name, thread_main) >= 0) return 0;
	f = spin_lock_irq(&starts_lock);
	list_del(&s->node);
	spin_unlock_irq(&starts_lock, f);
	kfree(s);
	return -ENOMEM;
}
EXPORT_STAY(kthread_run);

/* ---- queues ---- */

void workq_init(workq_t *q)
{
	q->lock = (spinlock_t)SPINLOCK_INIT;
	list_init(&q->ready);
	list_init(&q->timed);
	list_init(&q->running);
	wait_queue_init(&q->wait);
	wait_queue_init(&q->done);
	q->started = 0;
}
EXPORT(workq_init);

/* what is due moves to ready; the next time, or 0 when nothing waits for one */
static uint64_t due_now(workq_t *q)
{
	for (;;) {
		work_t *w = list_first(&q->timed, work_t, node);
		if (!w) return 0;
		if (w->due > mono_ns()) return w->due;
		list_del(&w->node);
		w->state = W_READY;
		list_add_tail(&q->ready, &w->node);
	}
}

/* A thread's work in hand. It stands on the thread's stack, not in the work: the
 * function may free that. */
typedef struct { list_node_t node; work_t *w; int again; } hand_t;

static hand_t *in_hand(workq_t *q, const work_t *w)
{
	list_for_each(h, &q->running, hand_t, node)
		if (h->w == w) return h;
	return NULL;
}

static void worker(void *arg)
{
	workq_t *q = arg;
	hand_t me;
	uint64_t f = spin_lock_irq(&q->lock);
	for (;;) {
		uint64_t next = due_now(q);
		work_t *w = list_first(&q->ready, work_t, node);
		if (!w) {
			if (next) sleep_on_locked_until_ns(&q->wait, &q->lock, f, next);
			else sleep_on_locked(&q->wait, &q->lock, f);
			f = spin_lock_irq(&q->lock);
			continue;
		}
		list_del(&w->node);
		w->state = W_IDLE;
		hand_t *other = in_hand(q, w);
		if (other) { other->again++; continue; }      /* it runs once more there */
		me.w = w;
		me.again = 0;
		list_add_tail(&q->running, &me.node);
		for (;;) {
			spin_unlock_irq(&q->lock, f);
			w->fn(w);
			f = spin_lock_irq(&q->lock);
			if (!me.again) break;
			me.again--;
		}
		list_del(&me.node);
		wake_up(&q->done);
	}
}

void workq_start(workq_t *q, const char *name, int threads)
{
	if (q->started) return;
	q->started = 1;
	while (threads-- > 0) kthread_run(name, worker, q);
}
EXPORT_STAY(workq_start);

int work_queue(workq_t *q, work_t *w)
{
	uint64_t f = spin_lock_irq(&q->lock);
	int r = w->state != W_READY;
	if (r) {
		if (w->state == W_TIMED) list_del(&w->node);
		w->q = q;
		w->state = W_READY;
		list_add_tail(&q->ready, &w->node);
		wake_up(&q->wait);
	}
	spin_unlock_irq(&q->lock, f);
	return r;
}
EXPORT(work_queue);

int work_queue_after(workq_t *q, work_t *w, uint64_t ns)
{
	if (!ns) return work_queue(q, w);
	uint64_t f = spin_lock_irq(&q->lock);
	int r = w->state != W_READY;
	if (r) {
		if (w->state == W_TIMED) list_del(&w->node);
		w->q = q;
		w->state = W_TIMED;
		w->due = mono_ns() + ns;
		list_node_t *at = q->timed.prev;       /* new ones are mostly the latest */
		while (at != &q->timed && holder_of(at, work_t, node)->due > w->due) at = at->prev;
		list_add_head(at, &w->node);
		if (q->timed.next == &w->node) wake_up(&q->wait);
	}
	spin_unlock_irq(&q->lock, f);
	return r;
}
EXPORT(work_queue_after);

int work_cancel(work_t *w)
{
	workq_t *q = w->q;
	if (!q) return 0;
	uint64_t f = spin_lock_irq(&q->lock);
	int r = w->state != W_IDLE;
	if (r) { list_del(&w->node); w->state = W_IDLE; }
	hand_t *h = in_hand(q, w);
	if (h) { r += h->again; h->again = 0; }
	spin_unlock_irq(&q->lock, f);
	return r;
}

int work_cancel_sync(work_t *w)
{
	workq_t *q = w->q;
	int r = 0;
	if (!q) return 0;
	for (;;) {
		r += work_cancel(w);             /* it may have queued itself again while it ran */
		uint64_t f = spin_lock_irq(&q->lock);
		int busy = in_hand(q, w) != NULL;
		if (!busy) {
			int queued = w->state != W_IDLE;
			spin_unlock_irq(&q->lock, f);
			if (queued) continue;
			return r;
		}
		sleep_on_locked_until(&q->done, &q->lock, f, kernel_ticks + TIMER_HZ);
	}
}
EXPORT(work_cancel_sync);
