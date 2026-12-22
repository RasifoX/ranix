/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_WORK_H
#define KERNEL_WORK_H

#include <uapi/types.h>
#include <kernel/list.h>
#include <kernel/sync.h>

/*
 * Work for later, in task context: an interrupt or a timer hands a function to a
 * queue's threads, now or after a while. One work_t is queued once however often
 * it is asked for, and never runs on two threads at a time, so its function needs
 * no lock against itself. It runs once for each call that said it was queued, so
 * a queued work may carry a reference its function gives back, and the function
 * may free the work. kernel/work.c.
 */
struct workq;

typedef struct work {
	list_node_t   node;
	void        (*fn)(struct work *w);
	struct workq *q;           /* where it was last queued */
	uint64_t      due;         /* CLOCK_MONOTONIC ns while it waits for its time */
	uint8_t       state;       /* idle, ready, timed */
} work_t;

typedef struct workq {
	spinlock_t    lock;
	list_node_t   ready, timed;     /* timed: soonest first */
	list_node_t   running;          /* what its threads have in hand */
	wait_queue_t  wait;             /* its threads */
	wait_queue_t  done;             /* who waits for a work to finish */
	int           started;
} workq_t;

#define WORKQ_INIT(q) { SPINLOCK_INIT, LIST_INIT((q).ready), LIST_INIT((q).timed), LIST_INIT((q).running), WAIT_QUEUE_INIT, WAIT_QUEUE_INIT, 0 }

static inline void work_init(work_t *w, void (*fn)(work_t *w))
{
	list_init(&w->node);
	w->fn = fn;
	w->q = NULL;
	w->due = 0;
	w->state = 0;
}

void workq_init(workq_t *q);
void workq_start(workq_t *q, const char *name, int threads);

/* From any context. 1: queued now (or its time moved), 0: it was queued already. */
int  work_queue(workq_t *q, work_t *w);
/* after ns; a work already waiting for a time gets the new one */
int  work_queue_after(workq_t *q, work_t *w, uint64_t ns);
/* not run any more unless queued again; it may be running. The runs that will not come */
int  work_cancel(work_t *w);
/* the same, and not running when this returns. Task context, not from the work. */
int  work_cancel_sync(work_t *w);

/* a kernel thread with an argument; it ends when fn returns */
int  kthread_run(const char *name, void (*fn)(void *arg), void *arg);

/* the caller may sleep: a task, interrupts on, no spinlock held */
int  may_sleep(void);
/* sleep ms in a task; spin before the scheduler runs */
void ksleep_ms(unsigned ms);

#endif
