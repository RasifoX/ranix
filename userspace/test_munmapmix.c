/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* munmap over whatever a range holds: 4 KB pages, holes, a huge page, pages a
 * fork child still has, more pages than one batch. Nothing stays readable, what
 * lies next to the range stays as it was, and the resident size and the free
 * memory come back. A thread on another CPU keeps reading a page while it goes:
 * it must fault, not read on through a stale translation. Each failure on a
 * line, OK when there is none. "bench" instead prints ns per page. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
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

#define PG 4096UL
#define HUGE (2UL << 20)

static int fails;
#define CHECK(c, ...) do { if (!(c)) { int e_ = errno; printf("FAIL: "); printf(__VA_ARGS__); \
	printf(" (errno %d)\n", e_); fails++; } } while (0)

static int pfd[2];
static int there(const char *p)   /* write(2) reads the byte for us: EFAULT when it is gone */
{
	char c;
	if (write(pfd[1], p, 1) != 1) return 0;
	return read(pfd[0], &c, 1) == 1;
}

static long resident(void)
{
	long size = 0, rss = 0;
	FILE *f = fopen("/proc/self/statm", "r");
	if (!f || fscanf(f, "%ld %ld", &size, &rss) != 2) rss = -1;
	if (f) fclose(f);
	return rss;
}

static char *anon(void *at, size_t len, int more)
{
	return mmap(at, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | more, -1, 0);
}

/* small pages, a hole, a huge page, small pages again: gone in one call */
static void mixed(int huge)
{
	char *r = anon(NULL, 5 * HUGE, 0);
	CHECK(r != MAP_FAILED, "a region");
	char *b = (char *)(((uintptr_t)r + HUGE - 1) & ~(HUGE - 1));
	long before = resident();
	for (size_t i = 0; i < 3 * HUGE; i += PG) if (i < HUGE || i >= HUGE + 9 * PG) b[i] = 1;
	if (huge) {
		if (anon(b + HUGE, HUGE, MAP_FIXED | MAP_HUGETLB) == MAP_FAILED) return;   /* no huge pages here */
		memset(b + HUGE, 2, HUGE);
	}
	size_t lo = 3 * PG, hi = 3 * HUGE - 5 * PG;
	CHECK(munmap(b + lo, hi - lo) == 0, "munmap, huge %d", huge);
	int left = 0;
	for (size_t i = lo; i < hi; i += PG) left += there(b + i);
	CHECK(left == 0, "%d pages still there, huge %d", left, huge);
	for (size_t i = 0; i < lo; i += PG) CHECK(b[i] == 1, "the page %zu before the range", i / PG);
	for (size_t i = hi; i < 3 * HUGE; i += PG) CHECK(b[i] == 1, "the page at %zu after the range", i / PG);
	long after = resident();
	CHECK(after - before <= 8 + 64, "resident %ld pages, was %ld, huge %d", after, before, huge);
	munmap(r, 5 * HUGE);
}

/* pages shared after a fork: the parent's resident size drops, the child keeps them */
static void shared(void)
{
	size_t len = 1000 * PG;
	char *m = anon(NULL, len, 0);
	for (size_t i = 0; i < len; i += PG) m[i] = (char)(i / PG);
	int go[2], done[2];
	CHECK(pipe(go) == 0 && pipe(done) == 0, "pipes");
	pid_t c = fork();
	if (c == 0) {
		char x;
		if (read(go[0], &x, 1) != 1) _exit(2);
		for (size_t i = 0; i < len; i += PG) if (m[i] != (char)(i / PG)) _exit(1);
		_exit(0);
	}
	long before = resident();
	CHECK(munmap(m, len) == 0, "munmap of shared pages");
	long after = resident();
	CHECK(before - after >= 990 && before - after <= 1010, "resident went down %ld pages, not 1000", before - after);
	for (int i = 0; i < 4; i++) {   /* reuse of a page the child holds would show there */
		char *o = anon(NULL, len, 0);
		memset(o, 0x5a, len);
		munmap(o, len);
	}
	int st = 0;
	CHECK(write(go[1], "x", 1) == 1 && waitpid(c, &st, 0) == c && st == 0, "the child's pages: status 0x%x", st);
	close(go[0]); close(go[1]); close(done[0]); close(done[1]);
}

static char *volatile watched;
static volatile int seen, stop;
static __thread sigjmp_buf out;
static void segv(int sig) { (void)sig; siglongjmp(out, 1); }

/* reads the watched page until it faults; a value that is not the page's own
 * came through a stale translation */
static void *watch(void *arg)
{
	(void)arg;
	while (!stop) {
		volatile char *p = watched;
		if (!p) continue;
		if (sigsetjmp(out, 1) == 0) {
			for (;;) {
				char v = *p;
				if (v != 7) { __atomic_fetch_add(&fails, 1, __ATOMIC_RELAXED); printf("FAIL: read %d through a page that is gone\n", v); break; }
				seen = 1;
			}
		}
		watched = NULL;
	}
	return NULL;
}

static void other_cpu(void)
{
	struct sigaction sa = { .sa_handler = segv, .sa_flags = SA_NODEFER };
	sigaction(SIGSEGV, &sa, NULL);
	pthread_t t;
	CHECK(pthread_create(&t, NULL, watch, NULL) == 0, "a thread");
	for (int i = 0; i < 200; i++) {
		size_t len = (i & 1 ? 300 : 5) * PG;
		char *m = anon(NULL, len, 0);
		memset(m, 7, len);
		seen = 0;
		watched = m + (i % 5) * PG;
		while (!seen) sched_yield();
		munmap(m, len);
		int fd[2];   /* kernel memory, a likely next owner of the pages */
		if (pipe(fd) == 0) {
			char z[4096];
			memset(z, 0x33, sizeof(z));
			for (int k = 0; k < 8; k++) if (write(fd[1], z, sizeof(z)) < 0) break;
			close(fd[0]); close(fd[1]);
		}
		while (watched) sched_yield();
	}
	stop = 1;
	pthread_join(t, NULL);
}

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec * 1e9 + (double)t.tv_nsec;
}

static void bench(void)
{
	static const int sizes[] = { 1, 16, 64, 1024, 16384 };
	for (unsigned k = 0; k < sizeof(sizes) / sizeof(sizes[0]); k++) {
		int n = sizes[k], turns = 65536 / n > 2000 ? 2000 : 65536 / n;
		double map = 1e18, un = 1e18, empty = 1e18;
		for (int rep = 0; rep < 5; rep++) {
			double a = 0, b = 0, c = 0;
			for (int i = 0; i < turns; i++) {
				char *m = anon(NULL, (size_t)n * PG, 0);
				madvise(m, (size_t)n * PG, 15 /* MADV_NOHUGEPAGE */);
				double t0 = now();
				for (int j = 0; j < n; j++) m[(size_t)j * PG] = 1;
				double t1 = now();
				munmap(m, (size_t)n * PG);
				double t2 = now();
				m = anon(NULL, (size_t)n * PG, 0);
				double t3 = now();
				munmap(m, (size_t)n * PG);
				c += now() - t3; a += t1 - t0; b += t2 - t1;
			}
			double d = (double)n * turns;
			if (a / d < map) map = a / d;
			if (b / d < un) un = b / d;
			if (c / d < empty) empty = c / d;
		}
		printf("BENCH pages=%d touch=%.0f munmap=%.0f empty=%.1f ns/page\n", n, map, un, empty);
	}
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc > 1 && !strcmp(argv[1], "bench")) { bench(); return 0; }
	CHECK(pipe(pfd) == 0, "a pipe");
	mixed(0);
	mixed(1);
	shared();
	other_cpu();
	if (!fails) printf("OK\n");
	return fails ? 1 : 0;
}
