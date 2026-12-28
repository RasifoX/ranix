/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Threads write while two others fork: a child's memory stands still from its first look
 * on, whatever it then unmaps or protects, and no store of the parent's threads is lost. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define TABLES  8
#define WRITERS 3
#define PAGES   (TABLES * 512UL)
#define SECONDS 10
static uint64_t *mem;
static volatile int stop, bad;
static uint64_t *page(size_t i) { return mem + i * 512; }

/* each writer has two words of its own in every page, always the same number */
static void *writer(void *a)
{
	static uint64_t last[WRITERS][PAGES];
	long id = (long)a;
	unsigned s = id * 77 + 1;
	for (uint64_t n = 1; !stop; n++) {
		for (int k = 0; k < 400; k++) {
			s = s * 1103515245 + 12345;
			size_t i = (s >> 8) % PAGES;
			uint64_t *p = page(i) + id * 8;
			if (p[0] != last[id][i] || p[1] != last[id][i]) {
				printf("FAIL: page %zu lost a store of thread %ld\n", i, id);
				bad = stop = 1;
				return NULL;
			}
			__atomic_store_n(p, n, __ATOMIC_SEQ_CST);
			__atomic_store_n(p + 1, n, __ATOMIC_SEQ_CST);
			last[id][i] = n;
		}
	}
	return NULL;
}

static int child(unsigned r)
{
	static uint64_t seen[PAGES][WRITERS][2];
	size_t lo = r % TABLES * 512, hi = lo + 512;
	int what = r % 5, gone = what == 1 || what == 3;
	if (what == 1) munmap(page(lo), 512 * 4096);
	if (what == 2) mprotect(page(lo + 100), 200 * 4096, PROT_READ);
	if (what == 3) madvise(page(lo), 300 * 4096, MADV_DONTNEED);
	if (what == 4) for (size_t i = lo; i < hi; i++) page(i)[500] = r;
	for (int look = 0; look < 3; look++)
		for (size_t i = 0; i < PAGES; i++) {
			if (gone && i >= lo && i < hi) continue;
			for (int w = 0; w < WRITERS; w++)
				for (int k = 0; k < 2; k++) {
					uint64_t v = page(i)[w * 8 + k];
					if (!look) seen[i][w][k] = v;
					else if (seen[i][w][k] != v) return 2;
				}
		}
	return 0;
}

static void *forker(void *a)
{
	for (unsigned r = (long)a; !stop; r += 2) {
		int st;
		pid_t c = fork();
		if (!c) _exit(child(r));
		if (c > 0 && waitpid(c, &st, 0) == c && st) {
			printf("FAIL: child %u: status %x\n", r, st);
			bad = stop = 1;
		}
	}
	return NULL;
}

int main(void)
{
	pthread_t t[WRITERS + 2];
	char *r = mmap(NULL, (TABLES + 1) * (2UL << 20), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (r == MAP_FAILED) { printf("FAIL: mmap\n"); return 1; }
	mem = (void *)(((uintptr_t)r + (2UL << 20) - 1) & ~((2UL << 20) - 1));
	madvise(mem, TABLES * (2UL << 20), MADV_NOHUGEPAGE);
	for (size_t i = 0; i < PAGES; i++) page(i)[511] = i;
	for (long i = 0; i < WRITERS; i++) pthread_create(&t[i], NULL, writer, (void *)i);
	for (long i = 0; i < 2; i++) pthread_create(&t[WRITERS + i], NULL, forker, (void *)i);
	for (int i = 0; i < SECONDS && !stop; i++) sleep(1);
	stop = 1;
	for (int i = 0; i < WRITERS + 2; i++) pthread_join(t[i], NULL);
	if (!bad) printf("OK\n");
	return bad;
}
