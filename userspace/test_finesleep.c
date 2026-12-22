/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Short sleeps stay exact and timed waits cheap beside many long sleepers.
 *   1. the overshoot of a 200 us nanosleep, alone and with 300 threads on the
 *      same CPU asleep for minutes (Ranix kept 64 ends a CPU: with more, a short
 *      sleep ended on the tick, 1 to 2 ms late).
 *   2. two threads wake each other through a futex, both waits with a 5 ms
 *      timeout that never comes; what the timeout adds to a round, alone and with
 *      the 300 beside them.
 * All on CPU 0, all bounds against the same thing alone, in turns, the least of
 * the turns: other load on the host only ever adds. */
#define _GNU_SOURCE
#include <limits.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SLEEPERS 300
#define ROUNDS   8000
#define BATCH    100
#define TURNS    3

static long long now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000000ll + t.tv_nsec;
}

static int by_size(const void *a, const void *b)
{
	long x = *(const long *)a, y = *(const long *)b;
	return x < y ? -1 : x > y;
}

/* median overshoot of 60 sleeps of 200 us, in us */
static long late(void)
{
	long v[60];
	struct timespec d = { 0, 200000 };
	for (int i = 0; i < 60; i++) {
		long long t = now_ns();
		nanosleep(&d, NULL);
		v[i] = (long)((now_ns() - t - 200000) / 1000);
	}
	qsort(v, 60, sizeof v[0], by_size);
	return v[30];
}

static int word;
static const struct timespec *limit;

/* ROUNDS turns; ns a round of the fastest BATCH: short enough to fit between two
 * turns of others on the host */
static long turn(int me)
{
	long best = LONG_MAX;
	long long from = now_ns();
	for (int i = 1; i <= ROUNDS; i++) {
		int v;
		while ((v = __atomic_load_n(&word, __ATOMIC_ACQUIRE)) % 2 != me)
			syscall(SYS_futex, &word, FUTEX_WAIT_PRIVATE, v, limit, NULL, 0);
		__atomic_store_n(&word, v + 1, __ATOMIC_RELEASE);
		syscall(SYS_futex, &word, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
		if (i % BATCH) continue;
		long long t = now_ns();
		if ((t - from) / BATCH < best) best = (long)((t - from) / BATCH);
		from = t;
	}
	return best;
}

static void *other(void *a) { turn(1); return a; }

/* ns a round of two wakes and two waits takes */
static long round_ns(const struct timespec *to)
{
	pthread_t t;
	limit = to;
	word = 0;
	pthread_create(&t, NULL, other, NULL);
	long best = turn(0);
	pthread_join(t, NULL);
	return best;
}

static void *sleeper(void *a)
{
	struct timespec d = { 1000, (long)(intptr_t)a * 1000 };
	for (;;) nanosleep(&d, NULL);
	return a;
}

static pid_t crowd(void)
{
	int p[2];
	char c = 0;
	if (pipe(p)) return -1;
	pid_t kid = fork();
	if (kid) {
		close(p[1]);
		if (kid > 0 && read(p[0], &c, 1) != 1) c = 0;
		close(p[0]);
		usleep(50000);
		return c ? kid : -1;
	}
	pthread_attr_t at;
	pthread_t t;
	prctl(PR_SET_PDEATHSIG, SIGKILL);
	pthread_attr_init(&at);
	pthread_attr_setstacksize(&at, 16384);
	for (long i = 0; i < SLEEPERS; i++)
		if (pthread_create(&t, &at, sleeper, (void *)(intptr_t)i)) _exit(1);
	if (write(p[1], "+", 1) != 1) _exit(1);
	for (;;) pause();
}

static void least(long *v, long x) { if (x < *v) *v = x; }

int main(void)
{
	struct timespec ms5 = { 0, 5000000 };
	long sleep_alone = LONG_MAX, sleep_with = LONG_MAX, plain = LONG_MAX, timed_alone = LONG_MAX, timed_with = LONG_MAX;
	int bad = 0;
	cpu_set_t c;
	CPU_ZERO(&c); CPU_SET(0, &c);
	sched_setaffinity(0, sizeof c, &c);
	for (int i = 0; i < TURNS; i++) {
		least(&sleep_alone, late());
		least(&plain, round_ns(NULL));
		least(&timed_alone, round_ns(&ms5));
		pid_t kid = crowd();
		if (kid < 0) { puts("FAIL: no sleepers"); return 1; }
		least(&sleep_with, late());
		least(&timed_with, round_ns(&ms5));
		kill(kid, SIGKILL);
		waitpid(kid, NULL, 0);
	}
	printf("200 us sleep: %ld us late alone, %ld beside %d sleepers\n", sleep_alone, sleep_with, SLEEPERS);
	printf("futex round: %ld ns, with timeouts %ld, beside %d sleepers %ld\n", plain, timed_alone, SLEEPERS, timed_with);
	if (sleep_with > 2 * sleep_alone + 300) { puts("FAIL: long sleepers make short sleeps end late"); bad = 1; }
	if (timed_with > timed_alone + timed_alone / 2) { puts("FAIL: long sleepers make timed waits dear"); bad = 1; }
	puts(bad ? "FAIL" : "OK");
	return bad;
}
