/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Threads mapping and unmapping at once never share or lose memory: 8 threads
 * each map a region (1 to 64 pages, some kept, some unmapped at once), write
 * their tag over it, and check every kept region still holds their tag before
 * unmapping it. Two threads handed the same range, or a munmap reaching past
 * its own region, shows as a foreign tag or a SIGSEGV (LTP mallocstress01:
 * a thread's malloc block was unmapped under it). Then the same through
 * malloc/free, as mallocstress, with large blocks musl maps itself. Last,
 * all again with the mmap window filled first (terabyte reservations until
 * ENOMEM, then unmapped), as mallocstress fills it: every mapping is then
 * placed in a hole, which two threads got at once (the pick was not held to
 * the mapping) and which was searched a page at a time, fault_lock held, for
 * seconds (the other CPUs' deadlock report). Each round must also be quick.
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define THREADS 8
#define KEEP 16
static volatile int bad;
static long ps;

static void segv(int s) { (void)s; static const char m[] = "FAIL SIGSEGV: memory a thread still held was unmapped\nFAIL\n"; if (write(1, m, sizeof m - 1) < 0) _exit(2); _exit(1); }

static unsigned rnd(unsigned *s) { *s = *s * 1103515245u + 12345u; return *s >> 8; }

static void fill(uint64_t *p, size_t len, uint64_t tag) { for (size_t i = 0; i < len / 8; i += ps / 8) p[i] = tag; }
static int check(uint64_t *p, size_t len, uint64_t tag) { for (size_t i = 0; i < len / 8; i += ps / 8) if (p[i] != tag) return 0; return 1; }

static void *mapper(void *arg)
{
	uint64_t tag = (uintptr_t)arg;
	unsigned s = (unsigned)tag * 7919u;
	uint64_t *keep[KEEP] = {0}; size_t klen[KEEP] = {0};
	for (int r = 0; r < 4000 && !bad; r++) {
		int k = (int)(rnd(&s) % KEEP);
		if (keep[k]) {
			if (!check(keep[k], klen[k], tag << 32 | (unsigned)k)) __atomic_store_n(&bad, 1, __ATOMIC_RELAXED);
			munmap(keep[k], klen[k]);
			keep[k] = NULL;
		}
		size_t len = (size_t)(1 + rnd(&s) % 64) * (size_t)ps;
		uint64_t *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (p == MAP_FAILED) continue;
		fill(p, len, tag << 32 | (unsigned)k);
		if (rnd(&s) & 1) { keep[k] = p; klen[k] = len; }
		else { if (!check(p, len, tag << 32 | (unsigned)k)) __atomic_store_n(&bad, 1, __ATOMIC_RELAXED); munmap(p, len); }
	}
	for (int k = 0; k < KEEP; k++) if (keep[k]) { if (!check(keep[k], klen[k], tag << 32 | (unsigned)k)) __atomic_store_n(&bad, 1, __ATOMIC_RELAXED); munmap(keep[k], klen[k]); }
	return NULL;
}

static void *mallocer(void *arg)
{
	uint64_t tag = (uintptr_t)arg;
	unsigned s = (unsigned)tag * 104729u;
	for (int r = 0; r < 300 && !bad; r++) {
		size_t n = 1 + rnd(&s) % 64;
		uint64_t **v = calloc(n, sizeof *v);
		if (!v) continue;
		for (size_t i = 0; i < n; i++) {
			size_t sz = (size_t)(8 + rnd(&s) % (1u << (4 + rnd(&s) % 16)));
			v[i] = malloc(sz);
			if (v[i]) v[i][0] = tag << 32 | i;
		}
		for (size_t i = 0; i < n; i++) if (v[i]) {
			if (v[i][0] != (tag << 32 | i)) __atomic_store_n(&bad, 1, __ATOMIC_RELAXED);
			free(v[i]);
		}
		free(v);
	}
	return NULL;
}

/* Fill the window with reservations, then give them back: the cursor stays at
 * its end, so what follows lands in holes */
static int exhaust(void)
{
	enum { MAX = 4096 };
	static void *r[MAX];
	static size_t rs[MAX];
	int n = 0;
	for (size_t sz = (size_t)1 << 40; sz >= (size_t)1 << 30 && n < MAX; ) {
		void *p = mmap(NULL, sz, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (p == MAP_FAILED) { sz >>= 1; continue; }
		r[n] = p; rs[n++] = sz;
	}
	for (int i = 0; i < n; i++) munmap(r[i], rs[i]);   /* exactly what each was: past one may be the stack */
	return n;
}

static long now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000 + t.tv_nsec / 1000000; }

static int rounds(const char *when)
{
	long t0 = now_ms();
	pthread_t t[THREADS];
	for (int i = 0; i < THREADS; i++) pthread_create(&t[i], NULL, mapper, (void *)(uintptr_t)(i + 1));
	for (int i = 0; i < THREADS; i++) pthread_join(t[i], NULL);
	if (bad) { printf("FAIL %s: a thread's mapping held another's tag\n", when); return 1; }
	pthread_t m[60];
	for (int i = 0; i < 60; i++) pthread_create(&m[i], NULL, mallocer, (void *)(uintptr_t)(i + 1));
	for (int i = 0; i < 60; i++) pthread_join(m[i], NULL);
	if (bad) { printf("FAIL %s: a thread's malloc block held another's tag\n", when); return 1; }
	long ms = now_ms() - t0;
	if (ms > 30000) { printf("FAIL %s: the rounds took %ld ms\n", when, ms); return 1; }
	return 0;
}

int main(void)
{
	ps = sysconf(_SC_PAGESIZE);
	signal(SIGSEGV, segv);
	if (rounds("cursor free")) { puts("FAIL"); return 1; }
	int n = exhaust();
	if (n < 2) { printf("FAIL the window took %d terabyte reservations\n", n); puts("FAIL"); return 1; }
	if (rounds("window filled")) { puts("FAIL"); return 1; }
	puts("OK");
	return 0;
}
