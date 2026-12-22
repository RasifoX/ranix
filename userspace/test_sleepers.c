/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The timer tick costs the same after a long run as at boot, and with an alarm
 * set as without. Many sleeping processes make any walk over all of them
 * visible; the tick's cost is what a spinning thread on CPU 0 loses to it.
 *   1. 20000 waits with an hour's timeout, each woken early: what they leave
 *      behind may not make every later tick dearer.
 *   2. alarm(1000) in one process: the tick may not visit every process for it.
 *   3. threads in short timed waits, half of them woken early: none may sleep
 *      past its end (a deadline armed while the tick clears the last one).
 *   4. ITIMER_REAL still counts: 20 periods of 10 ms take 200 ms.
 * Prints the numbers, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SLEEPERS 1500
#define EARLY    20000
#define STORM    48

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000000ull + t.tv_nsec;
}

static long futex(int *w, int op, int v, const struct timespec *to)
{
	return syscall(SYS_futex, w, op, v, to, NULL, 0);
}

/* ns lost per ms on this CPU: the gaps between clock reads longer than 1.5 us,
 * the least of 250 windows of 2 ms. Other work only ever adds to one; windows
 * this short still fit between two turns of others on a host with many guests. */
static long lost_per_ms(void)
{
	long best = -1;
	for (int w = 0; w < 250; w++) {
		uint64_t t0 = now_ns(), t = t0, n, lost = 0;
		while ((n = now_ns()) - t0 < 2000000) {
			if (n - t > 1500) lost += n - t;
			t = n;
		}
		if (n - t0 > 4000000) continue;   /* away in the middle of it */
		long per = (long)(lost / 2);
		if (best < 0 || per < best) best = per;
	}
	return best;
}

static int word, turn;
static void *waker(void *a)
{
	(void)a;
	for (int i = 0; i < EARLY; i++) {
		while (__atomic_load_n(&turn, __ATOMIC_ACQUIRE) != i + 1) sched_yield();
		__atomic_store_n(&word, i + 1, __ATOMIC_RELEASE);
		while (futex(&word, FUTEX_WAKE_PRIVATE, 1, NULL) == 0 &&
		       __atomic_load_n(&turn, __ATOMIC_ACQUIRE) == i + 1) sched_yield();
	}
	return NULL;
}

static void early_wakes(void)
{
	pthread_t t;
	struct timespec hour = { 3600, 0 };
	pthread_create(&t, NULL, waker, NULL);
	for (int i = 0; i < EARLY; i++) {
		__atomic_store_n(&turn, i + 1, __ATOMIC_RELEASE);
		while (__atomic_load_n(&word, __ATOMIC_ACQUIRE) == i) futex(&word, FUTEX_WAIT_PRIVATE, i, &hour);
	}
	__atomic_store_n(&turn, EARLY + 1, __ATOMIC_RELEASE);
	pthread_join(t, NULL);
}

static int sw[STORM], stop;
static long worst[STORM];
static void *storm(void *a)
{
	int me = (int)(intptr_t)a;
	unsigned r = 12345u * (unsigned)(me + 1);
	while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
		r = r * 1103515245u + 12345u;
		long ms = 1 + (r >> 16) % 20;
		struct timespec to = { 0, ms * 1000000 };
		uint64_t t0 = now_ns();
		futex(&sw[me], FUTEX_WAIT_PRIVATE, 0, &to);
		long late = (long)((now_ns() - t0) / 1000000) - ms;
		if (late > worst[me]) worst[me] = late;
	}
	return NULL;
}

static volatile int ticks;
static void on_alrm(int s) { (void)s; ticks++; }

int main(void)
{
	int fail = 0, made = 0;
	pid_t kids[SLEEPERS];
	cpu_set_t c;
	setvbuf(stdout, NULL, _IONBF, 0);
	for (; made < SLEEPERS; made++) {
		kids[made] = fork();
		if (kids[made] < 0) break;
		if (!kids[made]) {
			prctl(PR_SET_PDEATHSIG, SIGKILL);
			/* a few sleep in short steps, so some deadline is due at every tick */
			for (;;) { if (made < 8) usleep(900); else pause(); }
		}
	}
	CPU_ZERO(&c); CPU_SET(0, &c);
	sched_setaffinity(0, sizeof c, &c);
	usleep(300000);
	long base = lost_per_ms();

	alarm(1000);
	long armed = lost_per_ms();
	alarm(0);

	CPU_ZERO(&c); for (int i = 0; i < CPU_SETSIZE; i++) CPU_SET(i, &c);
	sched_setaffinity(0, sizeof c, &c);
	early_wakes();
	CPU_ZERO(&c); CPU_SET(0, &c);
	sched_setaffinity(0, sizeof c, &c);
	long after = lost_per_ms();
	for (int i = 0; i < made; i++) kill(kids[i], SIGKILL);
	while (wait(NULL) > 0) ;
	printf("%d sleepers: the tick takes %ld ns/ms, with an alarm %ld, after %d early wakes %ld\n", made, base, armed, EARLY, after);
	/* a walk of 1500 tasks is 15000 ns and more; the slack is for a noisy host */
	if (armed > 2 * base + 6000) { printf("FAIL: an armed alarm makes every tick dearer\n"); fail = 1; }
	if (after > 2 * base + 6000) { printf("FAIL: early wakes make every later tick dearer\n"); fail = 1; }

	CPU_ZERO(&c); for (int i = 0; i < CPU_SETSIZE; i++) CPU_SET(i, &c);
	sched_setaffinity(0, sizeof c, &c);
	pthread_t th[STORM];
	for (int i = 0; i < STORM; i++) pthread_create(&th[i], NULL, storm, (void *)(intptr_t)i);
	uint64_t end = now_ns() + 3000000000ull;
	for (unsigned r = 1; now_ns() < end; r = r * 1103515245u + 12345u) {
		futex(&sw[(r >> 16) % STORM], FUTEX_WAKE_PRIVATE, 1, NULL);
		if (!(r & 0x30000)) usleep(20);
	}
	__atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
	uint64_t t0 = now_ns();
	int stuck = 0;
	for (int i = 0; i < STORM; i++) {
		struct timespec by;
		clock_gettime(CLOCK_REALTIME, &by);
		by.tv_sec += 2;
		if (pthread_timedjoin_np(th[i], NULL, &by)) stuck++;
	}
	long w = 0;
	for (int i = 0; i < STORM; i++) if (worst[i] > w) w = worst[i];
	printf("storm: latest end %ld ms past its time, %d threads never came back (%llu ms)\n", w, stuck,
	       (unsigned long long)((now_ns() - t0) / 1000000));
	if (stuck) { printf("FAIL: a timed wait lost its end\n"); fail = 1; }

	struct sigaction sa = { .sa_handler = on_alrm };
	struct itimerval it = { { 0, 10000 }, { 0, 10000 } }, off = { { 0, 0 }, { 0, 0 } }, left;
	sigaction(SIGALRM, &sa, NULL);
	t0 = now_ns();
	setitimer(ITIMER_REAL, &it, NULL);
	while (ticks < 20 && now_ns() - t0 < 5000000000ull) pause();
	long took = (long)((now_ns() - t0) / 1000000);
	getitimer(ITIMER_REAL, &left);
	setitimer(ITIMER_REAL, &off, NULL);
	printf("itimer: %d periods in %ld ms, %ld us left of the next\n", ticks, took, (long)left.it_value.tv_usec);
	if (ticks < 20 || took < 190 || left.it_value.tv_usec < 1 || left.it_value.tv_usec > 10000) { printf("FAIL: ITIMER_REAL\n"); fail = 1; }
	puts(fail ? "FAIL" : "OK");
	return fail;
}
