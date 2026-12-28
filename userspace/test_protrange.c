/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* mprotect over ranges with something in only some places: every page has the
 * range's rights afterwards and keeps what it holds, wherever it lies. Ranges of
 * a few pages, of several page tables, of 3 GB; pages shared since a fork, holes,
 * huge pages, files; a gap in the range; and threads that write meanwhile.
 * Written from mprotect(2), mmap(2), fork(2), POSIX mprotect. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define PG 4096UL
#define MB (1UL << 20)
#define GB (1UL << 30)

static int fails;
static sigjmp_buf back;
static void on_fault(int s) { (void)s; siglongjmp(back, 1); }

static void fail(const char *what, unsigned long at, long a, long b)
{
	if (fails++ < 12) { printf("FAIL %s at page %lu: %ld, not %ld\n", what, at, a, b); fflush(stdout); }
}

/* 0: neither, 1: may be read, 3: may be read and written */
static int rights(volatile char *p)
{
	volatile int r = 0;
	if (sigsetjmp(back, 1) == 0) { (void)*p; r = 1; } else return 0;
	if (sigsetjmp(back, 1) == 0) { char c = *p; *p = c; r = 3; }
	return r;
}

static void look(const char *what, char *p, const unsigned long *at, int n, int want, int hold)
{
	for (int i = 0; i < n; i++) {
		int r = rights(p + at[i] * PG);
		if (r != want) fail(what, at[i], r, want);
		if (hold && r && p[at[i] * PG] != (char)(at[i] % 100 + 1)) fail("what it holds", at[i], p[at[i] * PG], (long)(at[i] % 100 + 1));
	}
}

static void range(const char *what, size_t len, const unsigned long *at, int n, int forked)
{
	char *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	int up[2];
	pid_t c = 0;
	if (p == MAP_FAILED) { fail(what, 0, errno, 0); return; }
	for (int i = 0; i < n; i++) p[at[i] * PG] = (char)(at[i] % 100 + 1);
	if (forked) {
		if (pipe(up)) return;
		if (!(c = fork())) {
			char x;
			close(up[1]);
			(void)!read(up[0], &x, 1);
			for (int i = 0; i < n; i++) if (p[at[i] * PG] != (char)(at[i] % 100 + 1)) _exit(1);
			_exit(0);
		}
		close(up[0]);
	}
	if (mprotect(p, len, PROT_READ)) fail("mprotect", 0, errno, 0);
	look(what, p, at, n, 1, 1);
	if (mprotect(p, len, PROT_NONE)) fail("mprotect", 0, errno, 0);
	look(what, p, at, n, 0, 0);
	if (mprotect(p, len, PROT_READ | PROT_WRITE)) fail("mprotect", 0, errno, 0);
	look(what, p, at, n, 3, 1);
	for (int i = 0; i < n; i++) p[at[i] * PG] = 0;      /* the child's stay */
	if (forked) {
		int s = 0;
		close(up[1]);
		if (waitpid(c, &s, 0) != c || s) fail("the child's pages", 0, s, 0);
	}
	munmap(p, len);
}

static atomic_int stop;
static char *busy;
static void *writer(void *arg)
{
	unsigned long i = (unsigned long)(uintptr_t)arg, n = 0;
	while (!stop) atomic_fetch_add((atomic_ulong *)(busy + (i + 2 * (n++ % 600)) * PG), 1);
	return (void *)n;
}

int main(void)
{
	struct sigaction sa = { .sa_handler = on_fault };
	sigaction(SIGSEGV, &sa, NULL);
	const unsigned long few[] = { 0, 1, 2, 5, 7 }, some[] = { 3, 511, 512, 700, 1023, 1024, 2047 };
	const unsigned long far[] = { 5, 600, 3 * GB / PG / 2, 3 * GB / PG - 1 };
	for (int f = 0; f < 2; f++) {
		range("8 pages", 8 * PG, few, 5, f);
		range("8 MB", 8 * MB, some, 7, f);
		range("3 GB", 3 * GB, far, 4, f);
	}

	/* a huge page, or what stands for one: rights for its middle only */
	char *h = mmap(NULL, 6 * MB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	h = (char *)(((uintptr_t)h + 2 * MB - 1) & ~(2 * MB - 1));
	madvise(h, 2 * MB, MADV_HUGEPAGE);
	for (unsigned long i = 0; i < 512; i++) h[i * PG] = (char)(i % 100 + 1);
	madvise(h, 2 * MB, 25 /* MADV_COLLAPSE */);
	mprotect(h + 100 * PG, 200 * PG, PROT_READ);
	const unsigned long in[] = { 100, 101, 299 }, out[] = { 0, 99, 300, 511 };
	look("inside", h, in, 3, 1, 1);
	look("outside", h, out, 4, 3, 1);
	mprotect(h, 2 * MB, PROT_READ | PROT_WRITE);
	look("whole again", h, in, 3, 3, 1);

	/* a file's page, private and shared */
	int fd = memfd_create("protrange", 0);
	if (ftruncate(fd, 8 * PG)) fail("ftruncate", 0, errno, 0);
	for (int shared = 0; shared < 2; shared++) {
		char *m = mmap(NULL, 8 * PG, PROT_READ | PROT_WRITE, shared ? MAP_SHARED : MAP_PRIVATE, fd, 0);
		for (int i = 0; i < 5; i++) m[few[i] * PG] = (char)(few[i] % 100 + 1);
		mprotect(m, 8 * PG, PROT_READ);
		look("a file's pages", m, few, 5, 1, 1);
		mprotect(m, 8 * PG, PROT_READ | PROT_WRITE);
		look("a file's pages", m, few, 5, 3, 1);
		munmap(m, 8 * PG);
	}

	/* a gap: ENOMEM, and what lies before it has the new rights */
	char *g = mmap(NULL, 8 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	memset(g, 1, 8 * PG);
	munmap(g + 4 * PG, PG);
	errno = 0;
	if (mprotect(g, 8 * PG, PROT_READ) != -1 || errno != ENOMEM) fail("a gap", 4, errno, ENOMEM);
	if (rights(g) != 1 || rights(g + 3 * PG) != 1) fail("before the gap", 0, rights(g), 1);
	if (rights(g + 5 * PG) != 3 || rights(g + 7 * PG) != 3) fail("after the gap", 5, rights(g + 5 * PG), 3);

	/* threads write to every other page while the pages between change */
	busy = mmap(NULL, 1300 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	pthread_t t[2];
	for (int i = 0; i < 2; i++) pthread_create(&t[i], NULL, writer, (void *)0);
	for (int r = 0; r < 200; r++)
		if (mprotect(busy, 1300 * PG, PROT_READ | PROT_WRITE | (r & 1 ? PROT_EXEC : 0))) { fail("mprotect beside writers", 0, errno, 0); break; }
	stop = 1;
	unsigned long wrote = 0, sum = 0;
	for (int i = 0; i < 2; i++) { void *v; pthread_join(t[i], &v); wrote += (unsigned long)v; }
	for (unsigned long i = 0; i < 600; i++) sum += *(unsigned long *)(busy + 2 * i * PG);
	if (sum != wrote) fail("stores beside mprotect", 0, (long)sum, (long)wrote);
	puts(fails ? "FAILED" : "OK");
	return fails != 0;
}
