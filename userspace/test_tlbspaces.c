/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A CPU that keeps the translations of several address spaces must never use one
 * that is not true any more, or not its own:
 *  - two processes with their own page at one address, for more processes than a
 *    CPU has tags to tell address spaces apart (256 on aarch64);
 *  - a process that leaves a CPU, unmaps, write-protects or forks on another and
 *    comes back;
 *  - a file cut short under another process that is running on another CPU;
 *  - a page copied after fork while a sibling thread reads it: once the writer
 *    has told of its write, the reader may not see the old page.
 * Linux passes. Each part says how long it took: a stale translation can also show
 * as a program that never gets on. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PG        4096
#define SPACES    600       /* every tag comes round twice */
#define TURNS     1
#define WANDERS   60
#define CUTS      40
#define COPIES    100
#define FAIL(...) do { printf("FAIL: " __VA_ARGS__); putchar('\n'); exit(1); } while (0)

static int ncpu, cpus[1024];

static void pin(int k)
{
	cpu_set_t c;
	CPU_ZERO(&c);
	CPU_SET(cpus[k % ncpu], &c);
	if (sched_setaffinity(0, sizeof c, &c)) FAIL("sched_setaffinity: %s", strerror(errno));
}

static void *map(int prot, int flags, int fd)
{
	void *p = mmap(NULL, PG, prot, flags, fd, 0);
	if (p == MAP_FAILED) FAIL("mmap: %s", strerror(errno));
	return p;
}

static void reap(pid_t p, const char *what)
{
	int st;
	if (waitpid(p, &st, 0) != p) FAIL("waitpid");
	if (st) FAIL("%s (status %x)", what, st);
}

/* Parent and child take turns on one CPU, each looking at its own page: one of
 * these children has the parent's tag, and the two run one right after the other. */
static void many_spaces(void)
{
	volatile int *mine = map(PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1);
	pin(0);
	*mine = -1;
	for (int i = 0; i < SPACES; i++) {
		int a[2], b[2];
		char c = 0;
		if (pipe(a) || pipe(b)) FAIL("pipe");
		pid_t p = fork();
		if (p < 0) FAIL("fork");
		if (!p) {
			*mine = i;
			for (int t = 0; t < TURNS; t++) {
				if (write(b[1], &c, 1) != 1 || read(a[0], &c, 1) != 1) _exit(2);
				if (*mine != i) _exit(1);
			}
			_exit(0);
		}
		for (int t = 0; t < TURNS; t++) {
			if (read(b[0], &c, 1) != 1) FAIL("space %d: the child saw a page that is not its own", i);
			if (*mine != -1) FAIL("space %d: the parent saw the child's page", i);
			if (write(a[1], &c, 1) != 1) FAIL("write");
		}
		reap(p, "a child saw a page that is not its own");
		close(a[0]); close(a[1]); close(b[0]); close(b[1]);
	}
}

static sigjmp_buf back;
static void on_fault(int s) { (void)s; siglongjmp(back, 1); }

static void wander(void)
{
	volatile char *p = map(PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1);
	for (int i = 0; i < WANDERS; i++) {
		pin(0);
		p[0] = 1;
		pin(1);
		if (mmap((void *)p, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != p) FAIL("mmap");
		p[1] = 2;
		pin(0);
		if (p[0] != 0 || p[1] != 2) FAIL("round %d: back on a CPU, the page unmapped meanwhile is still there", i);

		p[2] = 1;
		pin(1);
		if (mprotect((void *)p, PG, PROT_READ)) FAIL("mprotect");
		pin(0);
		if (!sigsetjmp(back, 1)) {
			p[2] = 3;
			FAIL("round %d: back on a CPU, a page made read-only meanwhile can be written", i);
		}
		if (mprotect((void *)p, PG, PROT_READ | PROT_WRITE)) FAIL("mprotect");

		p[3] = 4;
		pin(1);
		int go[2];
		char c;
		if (pipe(go)) FAIL("pipe");
		pid_t k = fork();
		if (k < 0) FAIL("fork");
		if (!k) _exit(read(go[0], &c, 1) == 1 && p[3] == 4 ? 0 : 1);
		pin(0);
		p[3] = 5;
		if (write(go[1], "x", 1) != 1) FAIL("write");
		reap(k, "back on a CPU, a write after fork reached the child's page");
		close(go[0]); close(go[1]);
	}
}

/* The reader is another process, alone in its address space, and runs while the
 * file is cut: once ftruncate has returned, the mapping has nothing to read. */
static void cut_file(void)
{
	volatile int *cut = map(PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1);
	int fd = memfd_create("cut", 0);
	if (fd < 0) FAIL("memfd_create");
	for (int i = 0; i < CUTS; i++) {
		cut[0] = cut[1] = 0;
		if (ftruncate(fd, PG)) FAIL("ftruncate");
		volatile char *p = map(PROT_READ, MAP_SHARED, fd);
		pid_t k = fork();
		if (k < 0) FAIL("fork");
		if (!k) {
			pin(1);
			if (sigsetjmp(back, 1)) _exit(0);
			for (;;) {
				int was = __atomic_load_n(&cut[0], __ATOMIC_ACQUIRE);
				(void)p[0];
				if (was) _exit(1);
				__atomic_store_n(&cut[1], 1, __ATOMIC_RELEASE);
			}
		}
		pin(0);
		while (!__atomic_load_n(&cut[1], __ATOMIC_ACQUIRE)) sched_yield();
		if (ftruncate(fd, 0)) FAIL("ftruncate");
		__atomic_store_n(&cut[0], 1, __ATOMIC_RELEASE);
		reap(k, "a process read a page of a file that had been cut short");
		munmap((void *)p, PG);
	}
	close(fd);
}

static volatile int *word, *told;     /* told is on a page of its own, shared, so never copied */

static void *reader(void *a)
{
	pin(1);
	for (int n = 1; n <= COPIES; n++) {
		int saw = 0;
		while (__atomic_load_n(told, __ATOMIC_ACQUIRE) < n) saw = *word;      /* keeps the old translation in use */
		if (*word < n) {
			printf("FAIL: copy %d: told of the write, the other thread still reads %d (before: %d)\n", n, *word, saw);
			exit(1);
		}
		__atomic_store_n(told + 1, n, __ATOMIC_RELEASE);
	}
	return a;
}

static void copied_under_reader(void)
{
	pthread_t t;
	word = map(PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1);
	told = map(PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1);
	*word = 0;
	pin(0);
	if (pthread_create(&t, NULL, reader, NULL)) FAIL("pthread_create");
	for (int n = 1; n <= COPIES; n++) {
		int go[2];
		if (pipe(go)) FAIL("pipe");
		pid_t k = fork();
		if (k < 0) FAIL("fork");
		if (!k) { char c; close(go[1]); _exit(read(go[0], &c, 1) == 0 && *word == n - 1 ? 0 : 1); }
		*word = n;                                  /* the page is copied here */
		__atomic_store_n(told, n, __ATOMIC_RELEASE);
		while (__atomic_load_n(told + 1, __ATOMIC_ACQUIRE) < n) sched_yield();
		close(go[1]);
		close(go[0]);
		reap(k, "the child of a fork saw a later write of its parent");
	}
	pthread_join(t, NULL);
}

static void part(const char *name, void (*f)(void))
{
	struct timespec a, b;
	clock_gettime(CLOCK_MONOTONIC, &a);
	f();
	clock_gettime(CLOCK_MONOTONIC, &b);
	printf("%s: %.2f s\n", name, (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) / 1e9);
}

int main(void)
{
	cpu_set_t all;
	struct sigaction sa = { .sa_handler = on_fault };
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (sched_getaffinity(0, sizeof all, &all)) FAIL("sched_getaffinity");
	for (int i = 0; i < CPU_SETSIZE; i++) if (CPU_ISSET(i, &all)) cpus[ncpu++] = i;
	part("many spaces", many_spaces);
	part("wandering", wander);
	part("cut files", cut_file);
	part("copied under a reader", copied_under_reader);
	puts("OK");
	return 0;
}
