/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A store to a private file mapping stays the mapping's own: the page has the
 * file's bytes around the store, whether it was read before or not, the file and
 * other mappings do not see it, a fork child has it, and threads that store to one
 * page at the same time all find their stores. A mapping that a sibling makes
 * read-only meanwhile refuses the store from then on, and one that is replaced by a
 * shared mapping of the same file meanwhile is a shared one: its stores are the file's.
 * Written from mmap(2), mprotect(2), fork(2). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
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
#define N  300UL
#define NT 4

static int fails;
static void fail(const char *what, unsigned long at, unsigned long a, unsigned long b)
{
	if (fails++ < 10) { printf("FAIL %s, page %lu: %lx, not %lx\n", what, at, a, b); fflush(stdout); }
}

static char *m;
static int fd;
static pthread_barrier_t bar;
static void *storer(void *arg)
{
	unsigned long me = (unsigned long)(uintptr_t)arg;
	for (int r = 0; r < 40; r++) {
		pthread_barrier_wait(&bar);
		for (unsigned long i = 0; i < N; i++) {
			if ((i + me + (unsigned long)r) % 5 == 0) (void)*(volatile char *)(m + i * PG);
			m[i * PG + 100 + me] = (char)(r + 1);
		}
		pthread_barrier_wait(&bar);      /* main looks */
	}
	return NULL;
}

static sigjmp_buf back;
static void on_segv(int s) { (void)s; siglongjmp(back, 1); }
static atomic_int go, closed;
static void *closer(void *arg)
{
	while (!go) ;
	mprotect(arg, 8 * PG, PROT_READ);
	closed = 1;
	return NULL;
}

static unsigned long word(const char *p) { unsigned long v; memcpy(&v, p, sizeof(v)); return v; }

static void whole(const char *path)
{
	fd = path ? open(path, O_RDWR | O_CREAT | O_TRUNC, 0600) : memfd_create("filecow", 0);
	if (fd < 0) { fail("open", 0, (unsigned long)errno, 0); return; }
	char buf[PG];
	for (unsigned long i = 0; i < N; i++) {
		memset(buf, (int)(i % 200 + 1), PG);
		if (write(fd, buf, PG) != (ssize_t)PG) { fail("write", i, (unsigned long)errno, 0); return; }
	}
	/* one thread: page 3k stored to first, 3k+1 read first, 3k+2 never touched */
	char *p = mmap(NULL, N * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0), *q = mmap(NULL, N * PG, PROT_READ, MAP_SHARED, fd, 0);
	for (unsigned long i = 0; i < N; i++) {
		if (i % 3 == 1) (void)*(volatile char *)(p + i * PG);
		if (i % 3 != 2) p[i * PG + 8] = (char)250;
	}
	pid_t c = fork();
	if (!c) {
		for (unsigned long i = 0; i < N; i++) if ((unsigned char)p[i * PG + 8] != (i % 3 != 2 ? 250 : i % 200 + 1)) _exit(1);
		for (unsigned long i = 0; i < N; i++) p[i * PG + 9] = 0;
		_exit(0);
	}
	int st = 0;
	waitpid(c, &st, 0);
	if (st) fail("the child's look", 0, (unsigned long)st, 0);
	for (unsigned long i = 0; i < N; i++) {
		unsigned long f = 0x0101010101010101UL * (i % 200 + 1);
		if (word(p + i * PG) != f || word(p + i * PG + PG - 8) != f || (unsigned char)p[i * PG + 9] != i % 200 + 1) fail("around the store", i, word(p + i * PG), f);
		if (word(q + i * PG + 8) != f) fail("the file", i, word(q + i * PG + 8), f);
		if (pread(fd, buf, PG, (off_t)(i * PG)) != (ssize_t)PG || word(buf + 8) != f) fail("read", i, word(buf + 8), f);
	}
	munmap(p, N * PG);

	/* four threads, one page each time */
	pthread_t t[NT];
	pthread_barrier_init(&bar, NULL, NT + 1);
	for (unsigned long k = 0; k < NT; k++) pthread_create(&t[k], NULL, storer, (void *)(uintptr_t)k);
	for (int r = 0; r < 40; r++) {
		m = mmap(NULL, N * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
		pthread_barrier_wait(&bar);
		pthread_barrier_wait(&bar);
		for (unsigned long i = 0; i < N; i++) {
			for (int k = 0; k < NT; k++) if (m[i * PG + 100 + (unsigned)k] != r + 1) fail("a thread's store", i, (unsigned long)m[i * PG + 100 + (unsigned)k], (unsigned long)r + 1);
			if (word(m + i * PG + 200) != 0x0101010101010101UL * (i % 200 + 1)) fail("beside the stores", i, word(m + i * PG + 200), 0);
			if (word(q + i * PG + 100) != 0x0101010101010101UL * (i % 200 + 1)) fail("the file after threads", i, word(q + i * PG + 100), 0);
		}
		munmap(m, N * PG);
	}
	for (int k = 0; k < NT; k++) pthread_join(t[k], NULL);

	/* a store beside the mprotect that forbids it */
	signal(SIGSEGV, on_segv);
	for (volatile int r = 0; r < 300; r++) {
		char *w = mmap(NULL, 8 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
		pthread_t x;
		go = closed = 0;
		pthread_create(&x, NULL, closer, w);
		if (sigsetjmp(back, 1) == 0) { go = 1; w[(r % 8) * (long)PG] = 1; }
		while (!closed) ;
		pthread_join(x, NULL);
		if (sigsetjmp(back, 1) == 0) { w[(r % 8) * (long)PG + 1] = 1; fail("a store after mprotect", (unsigned long)r % 8, 1, 0); }
		munmap(w, 8 * PG);
	}
	munmap(q, N * PG);
	close(fd);
	if (path) unlink(path);
}

/* A private mapping gives way to a shared one of the same file while a thread stores
 * to it: whichever the store met, the page there now is the file's. */
static char *spot;
static void once_more(int n) { (void)n; }      /* the store runs again */
static atomic_int turn, stored;
/* Both threads run at the same moment where there are CPUs for it; on one CPU the
 * other gets its turn at once, not at the end of a time slice. */
static void spin(int *n) { if (++*n > 2000) { *n = 0; sched_yield(); } }
static void *storing(void *arg)
{
	(void)arg;
	for (int k = 1; ; k++) {
		int t, n = 0;
		while ((t = turn) < k && t >= 0) spin(&n);
		if (t < 0) return NULL;
		for (volatile int i = k * 7919 % 400; i > 0; i--) ;
		spot[0] = 1;
		stored = k;
	}
}

static void replaced(void)
{
	int f = memfd_create("filecow", 0);
	unsigned long bad = 0;
	pthread_t t;
	if (f < 0 || ftruncate(f, PG)) { fail("memfd", 0, (unsigned long)errno, 0); return; }
	signal(SIGSEGV, once_more);
	turn = stored = 0;
	spot = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, f, 0);
	pthread_create(&t, NULL, storing, NULL);
	for (int k = 1; k <= 30000; k++) {
		char v = (char)(k % 100 + 1), got = 0;
		mmap(spot, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, f, 0);
		turn = k;
		for (volatile int i = k % 400 * 329 % 400; i > 0; i--) ;
		mmap(spot, PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, f, 0);
		for (int n = 0; stored < k; ) spin(&n);
		spot[8] = v;
		if (pread(f, &got, 1, 8) != 1 || got != v) bad++;
	}
	turn = -1;
	pthread_join(t, NULL);
	if (bad) fail("stores to a shared mapping that are not the file's", 0, bad, 0);
	munmap(spot, PG);
	close(f);
}

int main(int argc, char **argv)
{
	(void)argc; (void)argv;
	whole("/tmp/filecow");
	whole(NULL);
	replaced();
	puts(fails ? "FAILED" : "OK");
	return fails != 0;
}
