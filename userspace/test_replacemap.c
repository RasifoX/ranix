/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Threads read and write a mapping that another thread replaces all the time, with
 * mmap(MAP_FIXED) and mremap(MREMAP_FIXED): there is always one or the other, never
 * nothing, so no signal comes. Where nothing is mapped, or the mapping forbids the
 * access, SIGSEGV comes as before, with the right code, and also while the layout
 * changes elsewhere. Written from mmap(2), mremap(2), sigaction(2). */
#define _GNU_SOURCE
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define PG 4096UL
#define N  8UL

static char *area, *hole, *shut;
static atomic_int stop, fails;
static atomic_ulong looks, refused;
static __thread sigjmp_buf back;
static __thread volatile sig_atomic_t awaited, code;

static void on_segv(int s, siginfo_t *si, void *u)
{
	(void)s; (void)u;
	if (awaited) { code = si->si_code; siglongjmp(back, 1); }
	if (atomic_fetch_add(&fails, 1) < 5) { static const char m[] = "FAIL a signal in a mapping that is replaced\n"; (void)!write(1, m, sizeof(m) - 1); }
	usleep(1000);      /* and the access runs again */
}

static void *user(void *arg)
{
	unsigned long i = (unsigned long)(uintptr_t)arg;
	while (!stop) {
		volatile char *p = area + (i++ % N) * PG;
		if (i & 1) (void)*p; else p[8] = 1;
		looks++;
	}
	return NULL;
}

static void *segv(void *arg)
{
	(void)arg;
	while (!stop) {
		for (int k = 0; k < 2; k++) {
			volatile int got = 0;
			awaited = 1;
			if (sigsetjmp(back, 1) == 0) { *(volatile char *)(k ? shut : hole) = 1; got = 1; }
			awaited = 0;
			if (got || code != (k ? SEGV_ACCERR : SEGV_MAPERR)) { fails++; printf("FAIL %s: %s, code %d\n", k ? "a read-only page" : "nothing mapped", got ? "a store went through" : "refused", (int)code); return NULL; }
		}
		refused++;
	}
	return NULL;
}

int main(void)
{
	struct sigaction sa = { .sa_sigaction = on_segv, .sa_flags = SA_SIGINFO | SA_NODEFER };
	sigaction(SIGSEGV, &sa, NULL);
	area = mmap(NULL, N * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	shut = mmap(NULL, PG, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	hole = (char *)(32 * PG);      /* far below where anything is placed */
	mmap(hole, PG, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	munmap(hole, PG);
	pthread_t t[3];
	pthread_create(&t[0], NULL, user, (void *)0);
	pthread_create(&t[1], NULL, user, (void *)3);
	pthread_create(&t[2], NULL, segv, NULL);
	struct timespec a, b;
	unsigned long n = 0;
	clock_gettime(CLOCK_MONOTONIC, &a);
	do {
		if (mmap(area, N * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != area) { puts("FAIL mmap"); fails++; break; }
		if (n++ % 4 == 0) {
			char *q = mmap(NULL, N * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			q[0] = 2;
			if (mremap(q, N * PG, N * PG, MREMAP_MAYMOVE | MREMAP_FIXED, area) != area) { puts("FAIL mremap"); fails++; break; }
		}
		clock_gettime(CLOCK_MONOTONIC, &b);
	} while (b.tv_sec - a.tv_sec < 5);
	stop = 1;
	for (int i = 0; i < 3; i++) pthread_join(t[i], NULL);
	printf("%s (%lu replaced, %lu accesses, %lu refused)\n", fails ? "FAILED" : "OK", n, (unsigned long)looks, (unsigned long)refused);
	return fails != 0;
}
