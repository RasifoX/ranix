/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Priority-inheritance futexes, with the raw calls: the word's values and the
 * errors Linux gives, mutual exclusion under contention, timeouts on both clocks,
 * a dead owner, waiters served by priority, inheritance (also through a chain)
 * against a real-time CPU hog, deadlock, signals, requeue, a shared mapping. */
#define _GNU_SOURCE
#include "new_sysnr.h"
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { WAKE = 1, LOCK = 6, UNLOCK = 7, TRYLOCK = 8, WAIT_RQ = 11, CMP_RQ = 12, LOCK2 = 13, PRIV = 128, RT_CLOCK = 256 };
#define WAITERS 0x80000000u
#define DIED    0x40000000u
#define TIDMASK 0x3fffffffu

static int bad;
#define OK(c, ...) do { if (!(c)) { printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf(" (errno %d)\n", errno); bad = 1; } } while (0)

static long fx(uint32_t *u, int op, uint32_t v, const void *t, uint32_t *u2, uint32_t v3)
{
	return syscall(SYS_futex, u, op, v, t, u2, v3);
}
static uint32_t tid(void) { return (uint32_t)syscall(SYS_gettid); }
static void ms(int n) { struct timespec t = { n / 1000, n % 1000 * 1000000L }; while (nanosleep(&t, &t)) ; }
static long now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000L + t.tv_nsec / 1000000; }
static struct timespec in_ms(clockid_t c, int n)
{
	struct timespec t;
	clock_gettime(c, &t);
	t.tv_nsec += n * 1000000L;
	t.tv_sec += t.tv_nsec / 1000000000L; t.tv_nsec %= 1000000000L;
	return t;
}
static long lock(uint32_t *u)
{
	uint32_t z = 0;
	if (__atomic_compare_exchange_n(u, &z, tid(), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return 0;
	return fx(u, LOCK | PRIV, 0, NULL, NULL, 0);
}
static long unlock(uint32_t *u)
{
	uint32_t t = tid();
	if (__atomic_compare_exchange_n(u, &t, 0, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return 0;
	return fx(u, UNLOCK | PRIV, 0, NULL, NULL, 0);
}
static void waiters_on(uint32_t *u) { for (int i = 0; i < 2000 && !(__atomic_load_n(u, __ATOMIC_SEQ_CST) & WAITERS); i++) ms(1); }
static void rt(int prio) { struct sched_param p = { prio }; if (syscall(SYS_sched_setscheduler, 0, prio ? SCHED_FIFO : SCHED_OTHER, &p)) OK(0, "setscheduler"); }
static void cpu0(void) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(0, &s); sched_setaffinity(0, sizeof s, &s); }

static uint32_t w, w2;
static volatile int go, stage;
static long counter;

static void basics(void)
{
	w = 0;
	OK(fx(&w, LOCK | PRIV, 0, 0, 0, 0) == 0 && w == tid(), "lock: %08x", w);
	OK(fx(&w, LOCK | PRIV, 0, 0, 0, 0) == -1 && errno == EDEADLK, "relock");
	OK(fx(&w, UNLOCK | PRIV, 0, 0, 0, 0) == 0 && w == 0, "unlock: %08x", w);
	OK(fx(&w, UNLOCK | PRIV, 0, 0, 0, 0) == -1 && errno == EPERM, "unlock not held");
	OK(fx(&w, TRYLOCK | PRIV, 0, 0, 0, 0) == 0 && w == tid(), "trylock");
	w = 0x3ffffff0;
	OK(fx(&w, LOCK | PRIV, 0, 0, 0, 0) == -1 && errno == ESRCH, "no such owner");
	w = DIED;
	OK(fx(&w, LOCK | PRIV, 0, 0, 0, 0) == 0 && w == (tid() | DIED), "died, free: %08x", w);
	OK(fx(&w, LOCK | PRIV | RT_CLOCK, 0, 0, 0, 0) == -1 && errno == ENOSYS, "LOCK_PI with a clock");
	OK(fx((uint32_t *)8, LOCK | PRIV, 0, 0, 0, 0) == -1 && errno == EFAULT, "bad address");
	OK(fx((uint32_t *)((char *)&w + 1), LOCK | PRIV, 0, 0, 0, 0) == -1 && errno == EINVAL, "unaligned");
	void *ro = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	OK(fx(ro, LOCK | PRIV, 0, 0, 0, 0) == -1 && errno == EFAULT, "read-only word");
	munmap(ro, 4096);
	w = 0;
}

static void *adder(void *a)
{
	(void)a;
	for (int i = 0; i < 3000; i++) {
		if (lock(&w)) { OK(0, "lock under contention"); break; }
		long c = counter;
		if (i % 64 == 0) sched_yield();
		counter = c + 1;
		if (unlock(&w)) { OK(0, "unlock under contention"); break; }
	}
	return NULL;
}
static void contention(void)
{
	pthread_t t[6];
	counter = 0;
	for (int i = 0; i < 6; i++) pthread_create(&t[i], NULL, adder, NULL);
	for (int i = 0; i < 6; i++) pthread_join(t[i], NULL);
	OK(counter == 18000 && w == 0, "counter %ld, word %08x", counter, w);
}

/* hold w until told */
static void *holder(void *a)
{
	(void)a;
	OK(lock(&w) == 0, "holder");
	stage = 1;
	while (!go) ms(1);
	OK(unlock(&w) == 0, "holder unlock");
	return NULL;
}
static void on_usr1(int s) { (void)s; stage++; }
static void timeouts(void)
{
	pthread_t t;
	go = stage = 0;
	pthread_create(&t, NULL, holder, NULL);
	while (!stage) ms(1);
	OK(fx(&w, TRYLOCK | PRIV, 0, 0, 0, 0) == -1 && errno == EAGAIN, "trylock, held");
	long s = now_ms();
	struct timespec e = in_ms(CLOCK_REALTIME, 60);
	OK(fx(&w, LOCK | PRIV, 0, &e, 0, 0) == -1 && errno == ETIMEDOUT, "LOCK_PI timeout");
	e = in_ms(CLOCK_MONOTONIC, 60);
	OK(fx(&w, LOCK2 | PRIV, 0, &e, 0, 0) == -1 && errno == ETIMEDOUT, "LOCK_PI2 timeout");
	long took = now_ms() - s;
	OK(took >= 118 && took < 1500, "two timeouts of 60 ms took %ld", took);
	go = 1;
	pthread_join(t, NULL);
	OK((w & TIDMASK) == 0, "after: %08x", w);
	w = 0;
}

static void *sig_waiter(void *a)
{
	*(uint32_t *)a = tid();
	long r = fx(&w, LOCK | PRIV, 0, 0, 0, 0);
	OK(r == 0 && (w & TIDMASK) == tid(), "lock through a signal: %ld %08x", r, w);
	unlock(&w);
	return NULL;
}
static void signals(void)
{
	struct sigaction sa = { .sa_handler = on_usr1 };   /* no SA_RESTART */
	sigaction(SIGUSR1, &sa, NULL);
	pthread_t t;
	uint32_t who = 0;
	lock(&w);
	pthread_create(&t, NULL, sig_waiter, &who);
	waiters_on(&w);
	ms(20);
	OK(fx(&w, WAKE | PRIV, 1, 0, 0, 0) == -1 && errno == EINVAL, "FUTEX_WAKE at a PI waiter");
	stage = 0;
	pthread_kill(t, SIGUSR1);
	ms(40);
	OK(stage == 1, "handler ran %d", stage);
	unlock(&w);
	pthread_join(t, NULL);
	OK(w == 0, "after signals: %08x", w);
}

static void *dier(void *a) { (void)a; lock(&w); stage = 1; waiters_on(&w); ms(20); syscall(SYS_exit, 0); return NULL; }
static void dead_owner(void)
{
	pthread_t t;
	stage = 0;
	pthread_create(&t, NULL, dier, NULL);
	pthread_detach(t);
	while (!stage) ms(1);
	OK(fx(&w, LOCK | PRIV, 0, 0, 0, 0) == 0 && (w & ~WAITERS) == (tid() | DIED), "dead owner's lock: %08x", w);
	OK(fx(&w, UNLOCK | PRIV, 0, 0, 0, 0) == 0 && w == 0, "unlock it: %08x", w);
}

static int order[4], norder;
static void *prio_waiter(void *a)
{
	int p = (int)(intptr_t)a;
	rt(p);
	OK(lock(&w) == 0, "waiter %d", p);
	order[norder++] = p;
	unlock(&w);
	return NULL;
}
static void by_priority(void)
{
	static const int in[4] = { 0, 10, 30, 20 }, want[4] = { 30, 20, 10, 0 };
	pthread_t t[4];
	norder = 0;
	lock(&w);
	for (int i = 0; i < 4; i++) { pthread_create(&t[i], NULL, prio_waiter, (void *)(intptr_t)in[i]); ms(30); }
	unlock(&w);
	for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
	for (int i = 0; i < 4; i++) OK(order[i] == want[i], "turn %d: priority %d, want %d", i, order[i], want[i]);
}

/* On one CPU: a normal task holds w; another normal task holds w2 and waits for
 * w; a FIFO 50 task waits for w2; a FIFO 20 task burns the CPU for a second. Only
 * inheritance along the chain lets the first one run and release. */
static volatile long got_at, hog_end;
static void *low(void *a)
{
	(void)a; cpu0();
	lock(&w); stage = 1;
	waiters_on(&w);
	while (!go) ms(1);          /* asleep: it runs at 50 by now, and the hog has to start */
	for (volatile long i = 0; i < 200000; i++) ;
	unlock(&w);
	return NULL;
}
static void *middle(void *a) { (void)a; cpu0(); lock(&w2); stage = 2; lock(&w); unlock(&w); unlock(&w2); return NULL; }
static void *high(void *a) { (void)a; cpu0(); rt(50); lock(&w2); got_at = now_ms(); unlock(&w2); return NULL; }
static void *hog(void *a)
{
	(void)a; cpu0(); rt(20);
	long end = now_ms() + 1000;
	go = 1;
	while (now_ms() < end) ;
	hog_end = now_ms();
	return NULL;
}
static void inheritance(void)
{
	pthread_t l, m, h, b;
	go = stage = 0; got_at = hog_end = 0;
	pthread_create(&l, NULL, low, NULL);    while (stage < 1) ms(1);
	pthread_create(&m, NULL, middle, NULL); while (stage < 2) ms(1);
	waiters_on(&w);
	pthread_create(&h, NULL, high, NULL);   waiters_on(&w2);
	pthread_create(&b, NULL, hog, NULL);
	pthread_join(h, NULL); pthread_join(b, NULL); pthread_join(m, NULL); pthread_join(l, NULL);
	OK(got_at && got_at < hog_end - 500, "high got the lock %ld ms before the hog ended", hog_end - got_at);
	OK(w == 0 && w2 == 0, "after: %08x %08x", w, w2);
}

static void *ba(void *a) { (void)a; lock(&w2); stage = 1; long r = lock(&w); if (!r) unlock(&w); unlock(&w2); return NULL; }
static void deadlock(void)
{
	pthread_t t;
	stage = 0;
	lock(&w);
	pthread_create(&t, NULL, ba, NULL);
	waiters_on(&w);
	ms(10);
	OK(fx(&w2, LOCK | PRIV, 0, 0, 0, 0) == -1 && errno == EDEADLK, "AB-BA");
	unlock(&w);
	pthread_join(t, NULL);
	w = w2 = 0;
}

static uint32_t cond;
static volatile int woke;
static void *cond_waiter(void *a)
{
	(void)a;
	__atomic_add_fetch(&stage, 1, __ATOMIC_SEQ_CST);
	long r = fx(&cond, WAIT_RQ | PRIV, 0, 0, &w, 0);
	OK(r == 0 && (w & TIDMASK) == tid(), "wait_requeue_pi: %ld %08x", r, w);
	woke++;                     /* under w */
	OK(unlock(&w) == 0, "unlock after requeue");
	return NULL;
}
static void requeue(void)
{
	pthread_t t[4];
	stage = woke = 0; cond = 0;
	struct timespec e = in_ms(CLOCK_MONOTONIC, 40);
	OK(fx(&cond, WAIT_RQ | PRIV, 0, &e, &w, 0) == -1 && errno == ETIMEDOUT, "wait_requeue_pi timeout");
	OK(fx(&cond, WAIT_RQ | PRIV, 7, 0, &w, 0) == -1 && errno == EAGAIN, "wait_requeue_pi value");
	OK(fx(&cond, WAIT_RQ | PRIV, 0, 0, &cond, 0) == -1 && errno == EINVAL, "onto itself");
	for (int i = 0; i < 4; i++) pthread_create(&t[i], NULL, cond_waiter, NULL);
	while (stage < 4) ms(1);
	ms(60);
	lock(&w);
	OK(fx(&cond, CMP_RQ | PRIV, 1, (void *)(long)100, &w, 5) == -1 && errno == EAGAIN, "cmp");
	OK(fx(&cond, CMP_RQ | PRIV, 2, (void *)(long)100, &w, 0) == -1 && errno == EINVAL, "wake two");
	long n = fx(&cond, CMP_RQ | PRIV, 1, (void *)(long)100, &w, 0);
	OK(n == 4, "requeued %ld of 4", n);
	ms(20);
	OK(woke == 0, "%d ran before the unlock", woke);
	unlock(&w);
	for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
	OK(woke == 4 && w == 0, "woke %d, word %08x", woke, w);
}

static void shared(void)
{
	uint32_t *s = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	OK(fx(s, LOCK, 0, 0, 0, 0) == 0, "shared lock");
	pid_t c = fork();
	if (!c) {
		long r = fx(s, LOCK, 0, 0, 0, 0);
		_exit(r == 0 && (*s & TIDMASK) == tid() ? 0 : 1);   /* and dies holding it */
	}
	waiters_on(s);
	ms(20);
	OK(fx(s, UNLOCK, 0, 0, 0, 0) == 0, "shared unlock");
	int st;
	waitpid(c, &st, 0);
	OK(st == 0, "child %x", st);
	munmap(s, 4096);
}

int main(void)
{
	static const struct { const char *name; void (*run)(void); } t[] = {
		{ "basics", basics }, { "contention", contention }, { "timeouts", timeouts }, { "signals", signals },
		{ "dead owner", dead_owner }, { "by priority", by_priority }, { "inheritance", inheritance },
		{ "deadlock", deadlock }, { "requeue", requeue }, { "shared", shared } };
	for (unsigned i = 0; i < sizeof t / sizeof *t; i++) { fprintf(stderr, "%s\n", t[i].name); t[i].run(); }
	puts(bad ? "FAILED" : "OK");
	return bad;
}
