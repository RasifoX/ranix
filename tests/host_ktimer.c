/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kernel/ktimer.c itself over threads, each a CPU of its own; -fsanitize=thread
 * works on it. No timer runs early, twice or out of order; every start ends in
 * one run or in one stop that says so; after ktimer_stop_sync the function has
 * returned, so its data may be freed (ASan would tell). */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

/* what ktimer.c takes from the kernel's headers */
#define PROC_H
#define SCHED_H
#define SYNC_H
#define KERNEL_TIME_H
#include <kernel/ktimer.h>

typedef pthread_mutex_t spinlock_t;
typedef struct { pthread_cond_t cv; int tasks; } wait_queue_t;
typedef struct { int sched_policy, rt_priority; } process_t;
#define SPINLOCK_INIT   PTHREAD_MUTEX_INITIALIZER
#define WAIT_QUEUE_INIT { PTHREAD_COND_INITIALIZER, 0 }
#define SCHED_NORMAL    0
#define SCHED_FIFO      1
#define SEC             1000000000ULL

static __thread process_t task;
static process_t *task_current(void) { return &task; }
static void cond_resched(void) { }
static uint64_t mono_ns(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * SEC + (uint64_t)t.tv_nsec; }
static uint64_t spin_lock_irq(spinlock_t *l) { pthread_mutex_lock(l); return 0; }
static void spin_unlock_irq(spinlock_t *l, uint64_t f) { (void)f; pthread_mutex_unlock(l); }
static void wake_up(wait_queue_t *q) { pthread_cond_broadcast(&q->cv); }
static void wq_wake(wait_queue_t *q) { if (q->tasks) wake_up(q); }
/* sleeps with the lock let go in one step, and comes back without it */
static void sleep_on_locked_until_ns(wait_queue_t *q, spinlock_t *l, uint64_t f, uint64_t end)
{
	struct timespec t = { (time_t)(end / SEC), (long)(end % SEC) };
	(void)f;
	q->tasks++;
	pthread_cond_clockwait(&q->cv, l, CLOCK_MONOTONIC, &t);
	q->tasks--;
	pthread_mutex_unlock(l);
}
static void sleep_on_locked(wait_queue_t *q, spinlock_t *l, uint64_t f) { sleep_on_locked_until_ns(q, l, f, mono_ns() + 3600 * SEC); }
static void *thread_main(void *fn) { ((void (*)(void))fn)(); return NULL; }
static void proc_create(const char *name, void (*fn)(void)) { pthread_t t; (void)name; pthread_create(&t, NULL, thread_main, (void *)fn); }

#include "../kernel/ktimer.c"

#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); exit(1); } } while (0)
static void nap(uint64_t ns) { struct timespec t = { (time_t)(ns / SEC), (long)(ns % SEC) }; nanosleep(&t, NULL); }
static uint32_t rnd(uint32_t *s) { *s = *s * 1103515245u + 12345u; return *s >> 8; }

/* ── many timers: none early, none out of order ────────────────────────── */

#define MANY 2000
struct one { ktimer_t t; uint64_t at; };
static struct one many[MANY];
static uint64_t last_at, late_sum;
static int ran;

static void many_fn(ktimer_t *t)
{
	struct one *o = (struct one *)t;
	uint64_t now = mono_ns();
	CHECK(now >= o->at, "a timer ran early");
	CHECK(o->at >= last_at, "timers ran out of order");
	last_at = o->at;
	late_sum += now - o->at;
	__atomic_fetch_add(&ran, 1, __ATOMIC_RELEASE);
}

static void test_many(void)
{
	uint32_t seed = 7;
	uint64_t base = mono_ns() + SEC / 2;   /* all are armed before the first is due, on a slow machine too */
	for (int i = 0; i < MANY; i++) {
		ktimer_setup(&many[i].t, many_fn);
		many[i].at = base + rnd(&seed) % (SEC / 5);
		ktimer_start(&many[i].t, many[i].at);
	}
	uint64_t left = ktimer_left(&many[0].t);
	CHECK(mono_ns() < base, "this machine is too slow for the test");
	CHECK(ktimer_armed(&many[0].t) && left && left <= SEC / 2 + SEC / 5, "ktimer_left");
	for (int i = 0; i < 300 && __atomic_load_n(&ran, __ATOMIC_ACQUIRE) < MANY; i++) nap(SEC / 100);
	CHECK(ran == MANY, "%d of %d timers ran", ran, MANY);
	CHECK(!ktimer_armed(&many[0].t) && !ktimer_left(&many[0].t), "a timer that ran is still armed");
}

/* ── one that starts itself ────────────────────────────────────────────── */

struct cycle { ktimer_t t; uint64_t at; int left; };
static void cycle_fn(ktimer_t *t)
{
	struct cycle *c = (struct cycle *)t;
	c->at += 50000;
	if (__atomic_sub_fetch(&c->left, 1, __ATOMIC_ACQ_REL)) ktimer_start(t, c->at);
}

static void test_cycle(void)
{
	struct cycle c = { .at = mono_ns(), .left = 1000 };
	ktimer_setup(&c.t, cycle_fn);
	ktimer_start(&c.t, c.at);
	for (int i = 0; i < 200 && __atomic_load_n(&c.left, __ATOMIC_ACQUIRE); i++) nap(SEC / 100);
	ktimer_stop_sync(&c.t);
	CHECK(!c.left && mono_ns() >= c.at - 50000, "a cycle of 1000 has %d left", c.left);
}

/* ── starting and stopping against the thread ──────────────────────────── */

struct own { ktimer_t t; volatile int runs; volatile int inside; int again; };
static void own_fn(ktimer_t *t)
{
	struct own *o = (struct own *)t;
	__atomic_store_n(&o->inside, 1, __ATOMIC_RELEASE);
	for (uint64_t end = mono_ns() + 10000; mono_ns() < end; ) ;   /* long enough to be met half way */
	o->runs++;
	if (o->again) { o->again--; ktimer_start(t, mono_ns()); }
	__atomic_store_n(&o->inside, 0, __ATOMIC_RELEASE);
}

/* t is stopped and its function not running */
static void at_rest(struct own *o)
{
	ktimer_stop_sync(&o->t);
	CHECK(!__atomic_load_n(&o->inside, __ATOMIC_ACQUIRE), "ktimer_stop_sync returned before the function did");
	CHECK(!ktimer_armed(&o->t), "armed after ktimer_stop_sync");
}

static void *racer(void *arg)
{
	uint32_t seed = (uint32_t)(uintptr_t)arg;
	uint64_t end = mono_ns() + SEC / 2;
	while (mono_ns() < end) {
		struct own *o = calloc(1, sizeof *o);   /* its own each time: a late call would touch freed memory */
		int starts, stops = 0;
		ktimer_setup(&o->t, own_fn);
		for (starts = 0; starts < 6; starts++) {
			ktimer_start(&o->t, mono_ns() + rnd(&seed) % 60000);
			nap(rnd(&seed) % 60000);
			stops += ktimer_stop(&o->t);
		}
		at_rest(o);
		CHECK(o->runs + stops == starts, "%d starts, %d runs, %d stops", starts, o->runs, stops);

		o->runs = 0;                            /* an armed one is moved, not doubled */
		uint64_t at = mono_ns() + rnd(&seed) % 60000;
		ktimer_start(&o->t, at);
		ktimer_start(&o->t, at + rnd(&seed) % 60000);
		int stopped = ktimer_stop(&o->t);
		at_rest(o);
		CHECK(o->runs + stopped >= 1 && o->runs + stopped <= 2, "moved: %d runs, %d stops", o->runs, stopped);

		o->again = 3;                           /* wins against a function that starts its timer again */
		ktimer_start(&o->t, mono_ns());
		nap(rnd(&seed) % 40000);
		at_rest(o);
		free(o);
	}
	return NULL;
}

int main(void)
{
	pthread_t t[4];
	test_many();
	test_cycle();
	for (uintptr_t i = 0; i < 4; i++) pthread_create(&t[i], NULL, racer, (void *)(i + 1));
	for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
	printf("ktimer: %d timers, %.0f us late on average, 4 threads starting and stopping, OK\n", MANY, (double)late_sum / MANY / 1000);
	return 0;
}
