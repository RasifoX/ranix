/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Threads that touch new memory at the same moment: a page is new once. Every
 * thread adds one to each page of a region, so a page two faults both made would
 * lose a count; then the same while another thread drops the pages, where a page
 * may start again but only from zero; then a fork in the middle. What was not
 * needed must be given back: the resident size ends where it began.
 * Written from mmap(2), madvise(2), pthreads(7), proc(5). */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define PG 4096UL
#define PAGES 2048UL
#define THREADS 6

static int fails;
static pthread_barrier_t gate;
static char *volatile region;
static atomic_int dropping;
static int rounds;

static void fail(const char *what, long a, long b)
{
	if (fails++ < 10) { printf("FAIL %s: %ld, not %ld\n", what, a, b); fflush(stdout); }
}

static long rss_kb(void)
{
	char l[200];
	long kb = -1;
	FILE *f = fopen("/proc/self/status", "r");
	while (f && fgets(l, sizeof l, f)) if (sscanf(l, "VmRSS: %ld", &kb) == 1) break;
	if (f) fclose(f);
	return kb;
}

static char *fresh(void)
{
	char *p = mmap(NULL, PAGES * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED) { puts("FAIL mmap"); exit(1); }
	madvise(p, PAGES * PG, MADV_NOHUGEPAGE);
	return p;
}

/* odd threads come from the other end, every third one reads first */
static void add_all(int me)
{
	for (unsigned long i = 0; i < PAGES; i++) {
		unsigned long at = me & 1 ? PAGES - 1 - i : i;
		atomic_int *w = (atomic_int *)(region + at * PG + 64);
		if (me % 3 == 2) (void)atomic_load(w);
		atomic_fetch_add(w, 1);
	}
}

static void *together(void *arg)
{
	for (int r = 0; r < rounds; r++) {
		pthread_barrier_wait(&gate);
		add_all((int)(intptr_t)arg);
		pthread_barrier_wait(&gate);
	}
	return NULL;
}

static void *beside_drops(void *arg)
{
	int me = (int)(intptr_t)arg;
	while (dropping) {
		for (unsigned long i = 0; i < PAGES; i += 1 + (unsigned)me) {
			_Atomic uint64_t *w = (_Atomic uint64_t *)(region + i * PG + 128);
			uint64_t v = atomic_load(w);
			if (v && v != i + 1) fail("a page after a drop", (long)v, (long)i + 1);
			atomic_store(w, i + 1);
			for (int k = 0; k < 4; k++)
				if (((volatile uint64_t *)(region + i * PG))[300 + k]) fail("a new page", 1, 0);
		}
	}
	return NULL;
}

int main(int argc, char **argv)
{
	pthread_t t[THREADS];
	rounds = argc > 2 ? atoi(argv[2]) : 60;
	pthread_barrier_init(&gate, NULL, THREADS + 1);
	region = fresh();
	for (int i = 0; i < THREADS; i++) pthread_create(&t[i], NULL, together, (void *)(intptr_t)i);
	long before = 0;
	for (int r = 0; r < rounds; r++) {
		if (r == 5) before = rss_kb();
		pthread_barrier_wait(&gate);
		pid_t c = r % 8 == 7 ? fork() : -1;      /* every new page must be whole in the child, too */
		if (c == 0) {
			int bad = 0;
			for (unsigned long i = 0; i < PAGES; i++) {
				int v = *(int *)(region + i * PG + 64);
				if (v < 0 || v > THREADS || *(int *)(region + i * PG + 2048)) bad = 1;
				*(int *)(region + i * PG + 64) = -5;
			}
			_exit(bad);
		}
		pthread_barrier_wait(&gate);
		int s = 0;
		if (c > 0 && (waitpid(c, &s, 0) != c || s)) fail("a child's view", s, 0);
		for (unsigned long i = 0; i < PAGES; i++)
			if (*(int *)(region + i * PG + 64) != THREADS) fail("a page all threads added to", *(int *)(region + i * PG + 64), THREADS);
		munmap(region, PAGES * PG);
		region = fresh();
	}
	for (int i = 0; i < THREADS; i++) pthread_join(t[i], NULL);
	long after = rss_kb();
	if (rounds > 6 && after > before + 1024) fail("kB resident after all of it", after, before);

	dropping = 1;
	for (int i = 0; i < THREADS; i++) pthread_create(&t[i], NULL, beside_drops, (void *)(intptr_t)i);
	for (int r = 0; r < rounds * 50; r++) madvise(region + (unsigned long)(r % 4) * (PAGES / 4) * PG, PAGES / 4 * PG, MADV_DONTNEED);
	dropping = 0;
	for (int i = 0; i < THREADS; i++) pthread_join(t[i], NULL);
	munmap(region, PAGES * PG);
	long end = rss_kb();
	if (rounds > 6 && end > before + 1024) fail("kB resident at the end", end, before);
	printf("resident: %ld kB, %ld, %ld\n", before, after, end);
	puts(fails ? "FAILED" : "OK");
	return fails != 0;
}
