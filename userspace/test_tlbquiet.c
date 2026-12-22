/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A change to page protections interrupts only the CPUs that run a thread of
 * the same process. Counted in /proc/interrupts' TLB row:
 *  - fork and mprotect in a process with one thread: nobody to interrupt;
 *  - mprotect while the other threads sleep: likewise;
 * and with threads that do run, the interrupts still do their work: once
 * mprotect(PROT_READ) has returned, no thread's store reaches the page, and
 * after fork the parent's threads no longer write the page the child reads.
 * Linux passes. Where the CPU's TLB instructions reach every CPU by themselves
 * (arm64) there is no TLB row and nothing to count; an x86 kernel must have one.
 * Each part does its rounds or stops after PART_SECS: in a guest whose host is
 * short of CPUs every interrupt waits until the other CPU is run. */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ROUNDS 200
#define WINDOW 20       /* rounds counted at a time */
#define TRIES 60
#define WRITERS 3
#define PART_SECS 3
#define LEAST 5         /* rounds a part does however long they take */
#define FAIL(...) do { printf("FAIL: " __VA_ARGS__); putchar('\n'); exit(1); } while (0)

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

/* round r of n: is there time for it? */
static double part_from;
static int go_on(int r, int n)
{
	if (!r) part_from = now();
	return r < n && (r < LEAST || now() - part_from < PART_SECS);
}

/* the TLB row's sum over the CPUs, -1 without one */
static long shootdowns(void)
{
	static char line[16384];
	long sum = -1;
	FILE *f = fopen("/proc/interrupts", "r");
	if (!f) return -1;
	while (fgets(line, sizeof line, f)) {
		char *p = strstr(line, "TLB:");
		if (!p) continue;
		sum = 0;
		for (p += 4;;) {
			char *e;
			long v = strtol(p, &e, 10);
			if (e == p) break;
			sum += v; p = e;
		}
	}
	fclose(f);
	return sum;
}

static char *page;

static void flip(void)
{
	for (int i = 0; i < WINDOW; i++) {
		page[0] = (char)i;
		if (mprotect(page, 4096, PROT_READ) || mprotect(page, 4096, PROT_READ | PROT_WRITE)) FAIL("mprotect");
	}
}

static void forks(void)
{
	for (int i = 0; i < WINDOW; i++) {
		pid_t p = fork();
		int st;
		if (p < 0) FAIL("fork");
		if (!p) _exit(0);
		if (waitpid(p, &st, 0) != p || st) FAIL("child");
	}
}

/* The row counts everybody's interrupts, so it is read over a few rounds at a time: a
 * moment when nobody else has any comes soon, and ours would be in each of them. */
static void quiet(const char *what, void (*f)(void))
{
	long least = -1;
	for (int i = 0; i < TRIES; i++) {
		long a = shootdowns();
		if (a < 0) return;
		f();
		long d = shootdowns() - a;
		if (d <= WINDOW / 2) return;
		if (least < 0 || d < least) least = d;
	}
	FAIL("%s: never under %ld shootdown interrupts in %d rounds", what, least, WINDOW);
}

static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static void *sleeper(void *a) { pthread_mutex_lock(&gate); pthread_mutex_unlock(&gate); return a; }

static volatile uint64_t *cell;        /* a word a writer, in one page */
static volatile int stop, ready;
static __thread sigjmp_buf back;
static __thread volatile int faulted;
static void on_segv(int s) { (void)s; faulted = 1; siglongjmp(back, 1); }

static void *writer(void *a)
{
	long id = (long)a;
	volatile uint64_t n = 0;
	__atomic_add_fetch(&ready, 1, __ATOMIC_SEQ_CST);
	while (!stop) {
		if (sigsetjmp(back, 1)) sched_yield();   /* read-only now: try again */
		n = n + 1;
		cell[id * 8] = n;
	}
	return NULL;
}

/* With the page read-only, two looks at every word must agree. */
static void writers_stop(void)
{
	for (int r = 0; go_on(r, ROUNDS); r++) {
		if (mprotect((void *)cell, 4096, PROT_READ)) FAIL("mprotect");
		uint64_t was[WRITERS];
		for (int i = 0; i < WRITERS; i++) was[i] = cell[i * 8];
		for (volatile int d = 0; d < 2000; d++) ;
		for (int i = 0; i < WRITERS; i++)
			if (cell[i * 8] != was[i]) FAIL("round %d: a thread wrote a page mprotect had made read-only", r);
		if (mprotect((void *)cell, 4096, PROT_READ | PROT_WRITE)) FAIL("mprotect");
		sched_yield();
	}
}

/* The child's copy is of one moment: it stays as it is while the parent's
 * threads go on writing theirs. */
static void child_sees_one_moment(void)
{
	for (int r = 0; go_on(r, ROUNDS / 4); r++) {
		pid_t p = fork();
		int st;
		if (p < 0) FAIL("fork");
		if (!p) {
			uint64_t was[WRITERS];
			for (int i = 0; i < WRITERS; i++) was[i] = cell[i * 8];
			for (volatile int d = 0; d < 20000; d++) ;
			for (int i = 0; i < WRITERS; i++) if (cell[i * 8] != was[i]) _exit(1);
			_exit(0);
		}
		if (waitpid(p, &st, 0) != p) FAIL("waitpid");
		if (st) FAIL("fork %d: the parent's threads wrote the child's page", r);
	}
}

int main(void)
{
	page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	cell = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (page == MAP_FAILED || cell == MAP_FAILED) FAIL("mmap");
	if (shootdowns() < 0) {
#if defined(__x86_64__) || defined(__i386__)
		FAIL("no TLB row in /proc/interrupts");
#else
		puts("no TLB row: nothing to count");
#endif
	}
	quiet("mprotect, one thread", flip);
	quiet("fork, one thread", forks);

	pthread_t t[WRITERS];
	pthread_mutex_lock(&gate);
	for (long i = 0; i < WRITERS; i++) if (pthread_create(&t[i], NULL, sleeper, NULL)) FAIL("pthread_create");
	usleep(100000);
	quiet("mprotect, the other threads asleep", flip);
	pthread_mutex_unlock(&gate);
	for (int i = 0; i < WRITERS; i++) pthread_join(t[i], NULL);

	struct sigaction sa = { .sa_handler = on_segv, .sa_flags = SA_NODEFER };
	sigaction(SIGSEGV, &sa, NULL);
	for (long i = 0; i < WRITERS; i++) if (pthread_create(&t[i], NULL, writer, (void *)i)) FAIL("pthread_create");
	while (ready < WRITERS) usleep(1000);
	writers_stop();
	child_sees_one_moment();
	stop = 1;
	for (int i = 0; i < WRITERS; i++) pthread_join(t[i], NULL);
	puts("OK");
	return 0;
}
