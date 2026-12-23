// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* No futex wake may get lost while waiters come, are woken, moved between words,
 * time out and wait on many words at once, all on several CPUs. Pairs of threads
 * hand a turn to and fro without a timeout, so one lost wake stops them for good;
 * beside them a crowd waits on a few words that others wake, requeue and change,
 * and some threads wait with futex_waitv on words others pick at random. The number
 * of words is larger than one: they lie in different hash buckets and some of the
 * moves cross each other. OK, or FAIL with who is stuck. */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_futex_waitv
#define SYS_futex_waitv 449
#endif
#define PAIRS 3
#define VPAIRS 3
#define TURNS 15000
#define ENDING (PAIRS * 2 + VPAIRS)      /* the threads that do a fixed number of turns */
#define CROWD 6
#define WORDS 5
#define MANY  8
struct wv { uint64_t val, uaddr; uint32_t flags, rsv; };

static int turn[PAIRS][16];
static int w[WORDS][16];                 /* the crowd's */
static uint32_t many[VPAIRS][MANY][16];
static volatile int stop, ended;
static volatile long turns[PAIRS * 2], waits, moved, vwaits[VPAIRS], vposts[VPAIRS], bad;

static long fx(void *a, int op, int v, const void *t, void *b, int v3)
{
	return syscall(SYS_futex, a, op | FUTEX_PRIVATE_FLAG, v, t, b, v3);
}

static void *pair(void *u)
{
	int me = (int)(long)u, *t = turn[me / 2], mine = me & 1;
	for (long i = 0; i < TURNS; i++) {
		int v;
		while (((v = __atomic_load_n(t, __ATOMIC_ACQUIRE)) & 1) != mine) fx(t, FUTEX_WAIT, v, NULL, NULL, 0);
		__atomic_store_n(t, v + 1, __ATOMIC_RELEASE);
		fx(t, FUTEX_WAKE, 1, NULL, NULL, 0);
		turns[me] = i + 1;
	}
	__atomic_add_fetch(&ended, 1, __ATOMIC_SEQ_CST);
	return NULL;
}

static void *crowd(void *u)
{
	unsigned r = (unsigned)(long)u * 7919 + 1;
	while (!stop) {
		int i = rand_r(&r) % WORDS, v = __atomic_load_n(&w[i][0], __ATOMIC_ACQUIRE);
		struct timespec ts = { 0, 1000 * (rand_r(&r) % 3000) };
		fx(&w[i][0], FUTEX_WAIT, v, rand_r(&r) % 2 ? &ts : NULL, NULL, 0);
		__atomic_add_fetch(&waits, 1, __ATOMIC_RELAXED);
	}
	__atomic_add_fetch(&ended, 1, __ATOMIC_SEQ_CST);
	return NULL;
}

static void *mover(void *u)
{
	unsigned r = (unsigned)(long)u * 104729 + 1;
	while (!stop) {
		int i = rand_r(&r) % WORDS, j = rand_r(&r) % WORDS;
		int v = __atomic_add_fetch(&w[i][0], 1, __ATOMIC_SEQ_CST);
		switch (rand_r(&r) % 4) {
		case 0: fx(&w[i][0], FUTEX_WAKE, 1, NULL, NULL, 0); break;
		case 1: fx(&w[i][0], FUTEX_WAKE, 1000, NULL, NULL, 0); break;
		case 2: {
			long n = fx(&w[i][0], FUTEX_CMP_REQUEUE, 1, (void *)1000L, &w[j][0], v);
			if (n > 0) __atomic_add_fetch(&moved, n, __ATOMIC_RELAXED);
			break;
		}
		default: fx(&w[i][0], FUTEX_WAKE_OP, 1, (void *)1L, &w[j][0], FUTEX_OP(FUTEX_OP_ADD, 1, FUTEX_OP_CMP_GE, 0)); break;
		}
	}
	return NULL;
}

/* waits on all the words at once: each post is seen as an index or as a changed word */
static void *vwaiter(void *u)
{
	long me = (long)u;
	uint32_t seen[MANY] = { 0 };
	long got = 0;
	while (got < TURNS) {
		struct wv v[MANY];
		for (int i = 0; i < MANY; i++) v[i] = (struct wv){ seen[i], (uintptr_t)&many[me][i][0], 0x82, 0 };
		long r = syscall(SYS_futex_waitv, v, MANY, 0, NULL, 0);
		if (r < 0 && errno == ENOSYS) break;
		if (r < 0 && errno != EAGAIN && errno != EINTR) bad++;
		if (r >= MANY) bad++;
		for (int i = 0; i < MANY; i++) { uint32_t n = __atomic_load_n(&many[me][i][0], __ATOMIC_ACQUIRE); got += n - seen[i]; seen[i] = n; }
		vwaits[me] = got;
	}
	vwaits[me] = TURNS;
	__atomic_add_fetch(&ended, 1, __ATOMIC_SEQ_CST);
	return NULL;
}

static void *vposter(void *u)
{
	long me = (long)u;
	unsigned r = 5 + (unsigned)me;
	for (long i = 0; i < TURNS; i++) {
		while (i - vwaits[me] > me) sched_yield();   /* the waiter gets to sleep now and then */
		int k = rand_r(&r) % MANY;
		__atomic_add_fetch(&many[me][k][0], 1, __ATOMIC_SEQ_CST);
		fx(&many[me][k][0], FUTEX_WAKE, 1, NULL, NULL, 0);
		vposts[me] = i + 1;
	}
	return NULL;
}

int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	pthread_t t;
	for (long i = 0; i < PAIRS * 2; i++) pthread_create(&t, NULL, pair, (void *)i);
	for (long i = 0; i < CROWD; i++) pthread_create(&t, NULL, crowd, (void *)i);
	for (long i = 0; i < 2; i++) pthread_create(&t, NULL, mover, (void *)i);
	for (long i = 0; i < VPAIRS; i++) pthread_create(&t, NULL, vwaiter, (void *)i);
	for (long i = 0; i < VPAIRS; i++) pthread_create(&t, NULL, vposter, (void *)i);
	/* a stuck pair or waiter does not move any more: give up after 10 s without progress */
	long last = -1;
	for (int idle = 0; ended < ENDING && idle < 1000; idle++) {
		long now = 0;
		for (int i = 0; i < VPAIRS; i++) now += vwaits[i];
		for (int i = 0; i < PAIRS * 2; i++) now += turns[i];
		if (now != last) { last = now; idle = 0; }
		usleep(10000);
	}
	int stuck = ENDING - ended;
	if (stuck) {
		printf("FAIL %d stuck: turns", stuck);
		for (int i = 0; i < PAIRS * 2; i++) printf(" %ld", turns[i]);
		printf(" of %d; waitv saw", TURNS);
		for (int i = 0; i < VPAIRS; i++) printf(" %ld/%ld", vwaits[i], vposts[i]);
		puts(" posts");
		return 1;
	}
	/* the crowd ends once every word has changed and everyone on it is woken */
	stop = 1;
	for (int k = 0; ended < ENDING + CROWD && k < 500; k++) {
		for (int i = 0; i < WORDS; i++) { __atomic_add_fetch(&w[i][0], 1, __ATOMIC_SEQ_CST); fx(&w[i][0], FUTEX_WAKE, 1000, NULL, NULL, 0); }
		usleep(10000);
	}
	if (ended < ENDING + CROWD) { printf("FAIL %d of the crowd still asleep\n", ENDING + CROWD - ended); return 1; }
	if (bad) { printf("FAIL futex_waitv answered wrongly %ld times\n", bad); return 1; }
	printf("%ld waits in the crowd, %ld woken or moved by requeue\n", waits, moved);
	puts("OK");
	return 0;
}
