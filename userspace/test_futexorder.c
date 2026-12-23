// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* futex waiters are woken in the order they came, as on Linux, also after a
 * requeue onto another word, and a real-time task before the ones without a
 * priority however late it came. Ranix woke the newest first, so that of many
 * threads taking turns at a lock some never got theirs. OK. */
#define _GNU_SOURCE
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

#define N 6
static int word, word2;
static volatile int order[N + 1], woken, tids[N + 1];

static long fx(int *a, int op, int v, long v2, int *b, int v3) { return syscall(SYS_futex, a, op, v, v2, b, v3); }

static void *waiter(void *u)
{
	int me = (int)(long)u;
	tids[me] = (int)syscall(SYS_gettid);
	fx(&word, FUTEX_WAIT_PRIVATE, 0, 0, NULL, 0);
	order[__atomic_fetch_add(&woken, 1, __ATOMIC_SEQ_CST)] = me;
	return NULL;
}

/* until thread me sleeps */
static void asleep(int me)
{
	char p[64], b[256];
	for (int i = 0; i < 5000; i++) {
		if (tids[me]) {
			snprintf(p, sizeof p, "/proc/self/task/%d/stat", tids[me]);
			FILE *f = fopen(p, "r");
			int c = 0;
			if (f) { if (fgets(b, sizeof b, f)) { char *q = b; while (*q && *q != ')') q++; if (*q) c = q[2]; } fclose(f); }
			if (c == 'S') { usleep(2000); return; }
		}
		usleep(1000);
	}
}

static int start(pthread_t *t, int me, int prio)
{
	pthread_attr_t a;
	pthread_attr_init(&a);
	if (prio) {
		struct sched_param sp = { .sched_priority = prio };
		pthread_attr_setinheritsched(&a, PTHREAD_EXPLICIT_SCHED);
		pthread_attr_setschedpolicy(&a, SCHED_FIFO);
		pthread_attr_setschedparam(&a, &sp);
	}
	tids[me] = 0;
	int r = pthread_create(t, &a, waiter, (void *)(long)me);
	if (!r) asleep(me);
	return r;
}

/* wake one at a time on w; 0 when they came out as in want */
static int check(const char *what, int *w, const int *want, int n)
{
	woken = 0;
	for (int i = 0; i < n; i++) {
		if (fx(w, FUTEX_WAKE_PRIVATE, 1, 0, NULL, 0) != 1) { printf("FAIL %s: wake %d found nobody\n", what, i); return 1; }
		for (int k = 0; woken <= i && k < 5000; k++) usleep(1000);
	}
	int bad = 0;
	for (int i = 0; i < n; i++) bad |= order[i] != want[i];
	if (bad) {
		printf("FAIL %s: woken in the order", what);
		for (int i = 0; i < n; i++) printf(" %d", order[i]);
		printf(", want");
		for (int i = 0; i < n; i++) printf(" %d", want[i]);
		putchar('\n');
	}
	return bad;
}

int main(void)
{
	pthread_t t[N + 1];
	const int fifo[N] = { 0, 1, 2, 3, 4, 5 }, rt[N] = { 5, 0, 1, 2, 3, 4 };
	int bad = 0;
	for (int i = 0; i < N; i++) start(&t[i], i, 0);
	bad |= check("wake", &word, fifo, N);
	for (int i = 0; i < N; i++) pthread_join(t[i], NULL);

	for (int i = 0; i < N; i++) start(&t[i], i, 0);
	if (fx(&word, FUTEX_REQUEUE_PRIVATE, 0, N, &word2, 0) != N) { puts("FAIL requeue did not move all"); return 1; }
	bad |= check("requeue", &word2, fifo, N);
	for (int i = 0; i < N; i++) pthread_join(t[i], NULL);

	for (int i = 0; i < N - 1; i++) start(&t[i], i, 0);
	if (start(&t[N - 1], N - 1, 10)) puts("no real-time priority here: skipped");
	else { bad |= check("real-time", &word, rt, N); pthread_join(t[N - 1], NULL); }
	fx(&word, FUTEX_WAKE_PRIVATE, N, 0, NULL, 0);
	for (int i = 0; i < N - 1; i++) pthread_join(t[i], NULL);
	if (!bad) puts("OK");
	return bad;
}
