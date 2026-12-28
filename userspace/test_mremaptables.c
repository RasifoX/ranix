/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* One address space in which mappings move (mremap) while others leave page
 * tables empty behind them (munmap) and the space forks. Every page says whose it
 * is; it must say so after each move, in every child, and a new mapping must be
 * zero. test_mremaptables [seconds]. Written from mremap(2), mmap(2), fork(2). */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PG 4096UL
#define MB2 (2UL << 20)
#define MOVERS 3
#define PAGES 1536UL                      /* 6 MB: whole tables and parts of one */

static atomic_int stop, bad;
static atomic_long moves, spans, children;
static struct { pthread_mutex_t lock; char *at; } held[MOVERS];

static void wrong(const char *what, unsigned long a, unsigned long b)
{
	if (atomic_fetch_add(&bad, 1) < 10) { printf("FAIL %s: %lx, not %lx\n", what, a, b); fflush(stdout); }
}

static uint64_t mark(int who, unsigned long i) { return ((uint64_t)(who + 1) << 32) | (i + 1); }

/* every third page was never written: a hole */
static int block_check(int who, const char *at)
{
	int n = 0;
	for (unsigned long i = 0; i < PAGES; i++) {
		uint64_t have = *(const volatile uint64_t *)(at + i * PG), want = i % 3 == 2 ? 0 : mark(who, i);
		if (have != want) { n++; wrong("a moved page", have, want); }
	}
	return n;
}

static void *mover(void *arg)
{
	int who = (int)(intptr_t)arg;
	unsigned seed = (unsigned)who + 7;
	while (!stop && !bad) {
		/* a place of our own, at any page: the entries go one by one or by tables */
		size_t room = PAGES * PG + 2 * MB2;
		char *r = mmap(NULL, room, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (r == MAP_FAILED) { wrong("mmap", 0, 0); break; }
		pthread_mutex_lock(&held[who].lock);
		char *old = held[who].at;
		char *to = (char *)(((uintptr_t)r + MB2 - 1) & ~(MB2 - 1));
		to += rand_r(&seed) & 1 ? ((uintptr_t)old & (MB2 - 1)) : (rand_r(&seed) % 512) * PG;
		if (to + PAGES * PG > r + room) to = r;
		char *n = mremap(old, PAGES * PG, PAGES * PG, MREMAP_MAYMOVE | MREMAP_FIXED, to);
		if (n != to) wrong("mremap", (unsigned long)n, (unsigned long)to);
		else held[who].at = n;
		pthread_mutex_unlock(&held[who].lock);
		if (n != to) break;
		block_check(who, n);
		if (to > r) munmap(r, (size_t)(to - r));
		if (r + room > to + PAGES * PG) munmap(to + PAGES * PG, (size_t)(r + room - to) - PAGES * PG);
		moves++;
	}
	return NULL;
}

/* one page in each of 64 spans of 2 MB, then all of it given back */
static void *spanner(void *arg)
{
	(void)arg;
	while (!stop && !bad) {
		char *m = mmap(NULL, 64 * MB2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (m == MAP_FAILED) { wrong("mmap of spans", 0, 0); break; }
		for (int i = 0; i < 64; i++) {
			volatile uint64_t *w = (void *)(m + (unsigned long)i * MB2);
			if (*w) wrong("a new page", *w, 0);
			*w = (uintptr_t)w;
		}
		for (int i = 0; i < 64; i++) {
			volatile uint64_t *w = (void *)(m + (unsigned long)i * MB2);
			if (*w != (uintptr_t)w) wrong("a page of a span", *w, (uintptr_t)w);
		}
		munmap(m, 64 * MB2);
		spans++;
	}
	return NULL;
}

static void *forker(void *arg)
{
	(void)arg;
	char buf[4096];
	while (!stop && !bad) {
		for (int i = 0; i < MOVERS; i++) pthread_mutex_lock(&held[i].lock);
		pid_t c = fork();
		if (c == 0) {
			int n = 0;
			for (int i = 0; i < MOVERS; i++) {
				n += block_check(i, held[i].at);
				char *q = mremap(held[i].at, PAGES * PG, PAGES * PG + MB2, MREMAP_MAYMOVE);
				if (q == MAP_FAILED || block_check(i, q)) n++;
			}
			fflush(stdout);
			_exit(n != 0);
		}
		for (int i = MOVERS - 1; i >= 0; i--) pthread_mutex_unlock(&held[i].lock);
		int s = 0;
		if (c < 0 || waitpid(c, &s, 0) != c || s) wrong("a child", (unsigned long)s, 0);
		children++;
		int f = open("/proc/self/smaps", O_RDONLY);
		if (f >= 0) { while (read(f, buf, sizeof buf) > 0) { } close(f); }
	}
	return NULL;
}

int main(int argc, char **argv)
{
	int secs = argc > 1 ? atoi(argv[1]) : 5;
	pthread_t t[MOVERS + 3];
	int n = 0;
	if (secs < 1) secs = 5;
	for (int i = 0; i < MOVERS; i++) {
		pthread_mutex_init(&held[i].lock, NULL);
		held[i].at = mmap(NULL, PAGES * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (held[i].at == MAP_FAILED) { puts("FAIL mmap"); return 1; }
		for (unsigned long k = 0; k < PAGES; k++)
			if (k % 3 != 2) *(uint64_t *)(held[i].at + k * PG) = mark(i, k);
	}
	for (int i = 0; i < MOVERS; i++) pthread_create(&t[n++], NULL, mover, (void *)(intptr_t)i);
	pthread_create(&t[n++], NULL, spanner, NULL);
	pthread_create(&t[n++], NULL, spanner, NULL);
	pthread_create(&t[n++], NULL, forker, NULL);
	for (time_t end = time(NULL) + secs; time(NULL) < end && !bad; ) usleep(100000);
	stop = 1;
	for (int i = 0; i < n; i++) pthread_join(t[i], NULL);
	printf("%ld moves, %ld spans given back, %ld children\n", (long)moves, (long)spans, (long)children);
	if (!moves || !spans || !children) wrong("a part that never ran", 0, 1);
	puts(bad ? "FAILED" : "OK");
	return bad != 0;
}
