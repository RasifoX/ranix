/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A page that moves takes every store with it. The kernel gives a mapping new pages
 * while other threads of the process go on using it:
 *   collapse  madvise(MADV_HUGEPAGE, MADV_COLLAPSE) copies 4K pages into a 2 MB one;
 *             threads store counters all over them, and none may ever go back
 *   fork      a write to a page shared with a child copies it; a store made to the
 *             copy by one thread is seen by another that saw a later store
 *   protect   the same, while one more thread gives the page the rights it has
 *             (mprotect), which must not open the copy early
 * Needs 3 CPUs for the second, 4 for the third. Prints OK, or FAIL with what was lost. */
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef MADV_COLLAPSE
#define MADV_COLLAPSE 25
#endif
#define BIG (2UL << 20)
#define PG  4096UL
#define PAGES 512
#define WRITERS 3

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static char *area(size_t len)
{
	char *p = mmap(NULL, len + BIG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED) { perror("mmap"); exit(2); }
	char *a = (char *)(((uintptr_t)p + BIG - 1) & ~(BIG - 1));
	if (a > p) munmap(p, a - p);
	if (p + len + BIG > a + len) munmap(a + len, p + BIG - a);
	return a;
}

/* ── collapse ── */
static char *volatile span;
static volatile int stop;
static volatile long lost, stores;

static void *writer(void *arg)
{
	long me = (long)arg, n = 0;
	char *s = span;
	while (!stop) {
		for (int i = 0; i < PAGES; i++) {
			volatile long *w = (volatile long *)(s + i * PG) + me;
			if (*w != n) { __sync_fetch_and_add(&lost, 1); }
			*w = n + 1;
		}
		n++;
	}
	__sync_fetch_and_add(&stores, n * PAGES);
	return NULL;
}

static int collapse(double secs)
{
	int rounds = 0;
	double end = now() + secs;
	while (now() < end && !lost) {
		pthread_t t[WRITERS];
		span = area(BIG);
		for (int i = 0; i < PAGES; i++) span[i * PG + 2048] = 1;
		stop = 0;
		for (long i = 0; i < WRITERS; i++) pthread_create(&t[i], NULL, writer, (void *)i);
		usleep(300);
		madvise(span, BIG, MADV_HUGEPAGE);
		madvise(span, BIG, MADV_COLLAPSE);
		usleep(300);
		stop = 1;
		for (int i = 0; i < WRITERS; i++) pthread_join(t[i], NULL);
		munmap(span, BIG);
		rounds++;
	}
	printf("collapse: %d rounds, %ld stores, %ld lost\n", rounds, stores, lost);
	return lost != 0;
}

/* ── fork ── */
static char *shared;                    /* its pages are the child's too */
static volatile long turn, ready, went; /* the page in play, what it held before, the last one stored to */
static volatile long stale;

static void *toucher(void *a)           /* its write makes the copy */
{
	(void)a;
	for (long i = 0; i < PAGES; i++) {
		while (turn < i + 1) ;
		((volatile long *)(shared + i * PG))[0] = 1;
	}
	return NULL;
}

static void *storer(void *a)            /* stores to the copy, then says so */
{
	(void)a;
	for (long i = 0; i < PAGES; i++) {
		while (turn < i + 1) ;
		for (volatile int k = 0; k < (i & 63) * 8; k++) ;
		((volatile long *)(shared + i * PG))[1] = 1;
		__atomic_store_n(&went, i + 1, __ATOMIC_SEQ_CST);
	}
	return NULL;
}

static void *protector(void *a)         /* its mprotect meets the copy being made */
{
	(void)a;
	for (long i = 0; i < PAGES; i++) {
		while (turn < i + 1) ;
		for (volatile int k = 0; k < (i & 31) * 8; k++) ;
		mprotect(shared + i * PG, PG, PROT_READ | PROT_WRITE);
	}
	return NULL;
}

static int forked(double secs, int protect)
{
	int rounds = 0;
	double end = now() + secs;
	while (now() < end && !stale) {
		pthread_t t[3];
		int hold[2];
		char c;
		shared = area(BIG);
		for (int i = 0; i < PAGES; i++) shared[i * PG + 2048] = 1;
		if (pipe(hold)) return 2;
		pid_t kid = fork();
		if (!kid) { close(hold[1]); _exit((int)read(hold[0], &c, 1)); }
		turn = went = 0; stop = 0;
		pthread_create(&t[0], NULL, toucher, NULL);
		pthread_create(&t[1], NULL, storer, NULL);
		if (protect) pthread_create(&t[2], NULL, protector, NULL);
		for (long i = 0; i < PAGES; i++) {
			volatile long *w = (volatile long *)(shared + i * PG);
			ready = w[1];   /* the old page, in this CPU's TLB */
			__atomic_store_n(&turn, i + 1, __ATOMIC_SEQ_CST);
			while (__atomic_load_n(&went, __ATOMIC_SEQ_CST) != i + 1) ;
			if (w[1] != 1) stale++;
		}
		for (int i = 0; i < 2 + protect; i++) pthread_join(t[i], NULL);
		close(hold[0]); close(hold[1]);
		waitpid(kid, NULL, 0);
		munmap(shared, BIG);
		rounds++;
	}
	printf("%s: %d rounds of %d pages, %ld stores not seen\n", protect ? "protect" : "fork", rounds, PAGES, stale);
	return stale != 0;
}

int main(void)
{
	int bad = collapse(5);
	long cpus = sysconf(_SC_NPROCESSORS_ONLN);
	if (cpus >= 3) bad |= forked(5, 0);
	if (cpus >= 4) bad |= forked(5, 1);
	puts(bad ? "FAIL" : "OK");
	return bad;
}
