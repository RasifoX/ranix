/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Page tables come and go under threads that use the ones beside them. Every
 * thread maps, writes, checks and unmaps memory: at addresses the kernel picks,
 * and in its own 256 KB of 2 MB spans all of them share, so that one thread's
 * munmap empties a table another is about to fill. Beside them: fork with a child
 * that checks its copy, mremap, MADV_DONTNEED, 2 MB pages, readers of
 * /proc/self/smaps and pagemap, process_vm_readv from another process, and
 * prefetches where nothing is mapped. New memory reads zero, written memory reads as written, always.
 * test_ptstress [ignored directory] [seconds]; last line OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PG 4096UL
#define M  (1UL << 20)
#define THREADS 7
#define SPANS   40                          /* 2 MB spans shared by the threads */
#define STEP    (34 * M)                    /* apart: some share a directory, some do not */
#define WINDOW  0x100000000000UL            /* where no kernel puts a mapping, or a thread stack, by itself */
#define PIECE   (256UL << 10)
#define RW (PROT_READ | PROT_WRITE)
#define ANON (MAP_PRIVATE | MAP_ANONYMOUS)

static volatile int stop, fails;
static unsigned long count[8];

static void fail(const char *what, void *p, uint64_t got, uint64_t want)
{
	if (__atomic_fetch_add(&fails, 1, __ATOMIC_RELAXED) < 10)
		printf("FAIL %s at %p: %lx, not %lx (errno %d)\n", what, p, (long)got, (long)want, errno);
	stop = 1;
}
static uint64_t rnd(uint64_t *s) { *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17; return *s; }
static uint64_t mark(const void *p, uint64_t seed) { return ((uint64_t)p * 0x9E3779B97F4A7C15UL) ^ seed; }

static void fill(char *p, size_t n, size_t step, uint64_t seed)
{
	for (size_t o = 0; o < n; o += step) {
		uint64_t *w = (uint64_t *)(p + o);
		if (w[0] || w[511]) { fail("new memory", w, w[0] | w[511], 0); return; }
		w[0] = mark(w, seed); w[511] = ~w[0];
	}
}
static void check(const char *what, char *p, size_t n, size_t step, uint64_t seed, char *origin)
{
	for (size_t o = 0; o < n; o += step) {
		uint64_t *w = (uint64_t *)(p + o), want = mark(origin + o, seed);
		if (w[0] != want || w[511] != ~want) { fail(what, w, w[0], want); return; }
	}
}

static void *worker(void *arg)
{
	long me = (long)arg;
	uint64_t s = 0x1234567 + 7919 * me;
	while (!stop) {
		uint64_t r = rnd(&s), seed = rnd(&s);
		switch (r % 8) {
		case 0: case 1: case 2: {                 /* its piece of a shared span */
			char *p = (char *)WINDOW + (r >> 8) % SPANS * STEP + me * PIECE;
			size_t n = ((r >> 20) % 64 + 1) * PG;
			if (mmap(p, n, RW, ANON | MAP_FIXED, -1, 0) != p) { fail("mmap fixed", p, 0, 0); break; }
			fill(p, n, PG, seed);
			check("a piece", p, n, PG, seed, p);
			munmap(p, n);
			break; }
		case 3: case 4: {                         /* where the kernel likes */
			size_t n = ((r >> 8) % 2048 + 1) * PG, step = ((r >> 30) % 200 + 1) * PG;
			char *p = mmap(0, n, RW, ANON, -1, 0);
			if (p == MAP_FAILED) { fail("mmap", 0, n, 0); break; }
			fill(p, n, step, seed);
			size_t cut = (r >> 40) % (n / PG) * PG;
			if (cut) munmap(p, cut);                /* the front first */
			size_t from = (cut + step - 1) / step * step;
			if (from < n) check("the rest", p + from, n - from, step, seed, p + from);
			munmap(p + cut, n - cut);
			break; }
		case 5: {                                 /* moved */
			size_t n = ((r >> 8) % 32 + 1) * PG;
			char *p = mmap(0, n, RW, ANON, -1, 0), *q;
			if (p == MAP_FAILED) { fail("mmap", 0, n, 0); break; }
			fill(p, n, PG, seed);
			q = mremap(p, n, n + 3 * M, MREMAP_MAYMOVE);
			if (q == MAP_FAILED) { fail("mremap", p, n, 0); break; }
			check("moved memory", q, n, PG, seed, p);
			if (q[n + 2 * M]) fail("the grown part", q, q[n + 2 * M], 0);
			munmap(q, n + 3 * M);
			break; }
		case 6: {                                 /* given back, mapping kept */
			size_t n = 6 * M;
			char *p = mmap(0, n, RW, ANON, -1, 0);
			if (p == MAP_FAILED) { fail("mmap", 0, n, 0); break; }
			for (int i = 0; i < 3; i++) {
				fill(p, n, 128 * PG, seed + i);
				check("before DONTNEED", p, n, 128 * PG, seed + i, p);
				madvise(p, n, MADV_DONTNEED);
			}
			munmap(p, n);
			break; }
		case 7: {                                 /* 2 MB pages, where there are any */
			char *p = mmap(0, 2 * M, RW, ANON | MAP_HUGETLB, -1, 0);
			if (p == MAP_FAILED) {                /* or a span made one, by request */
				p = mmap(0, 4 * M, RW, ANON, -1, 0);
				if (p == MAP_FAILED) { fail("mmap", 0, 4 * M, 0); break; }
				char *a = (char *)(((uintptr_t)p + 2 * M - 1) & ~(2 * M - 1));
				fill(a, 2 * M, PG, seed);
				madvise(a, 2 * M, MADV_HUGEPAGE);
				check("a joined span", a, 2 * M, PG, seed, a);
				munmap(p, 4 * M);
				break;
			}
			fill(p, 2 * M, 16 * PG, seed);
			check("a 2 MB page", p, 2 * M, 16 * PG, seed, p);
			munmap(p, 2 * M);
			break; }
		}
		__atomic_fetch_add(&count[me & 7], 1, __ATOMIC_RELAXED);
	}
	return 0;
}

static char *kept;
static void *forker(void *arg)
{
	(void)arg;
	while (!stop) {
		pid_t p = fork();
		if (p < 0) { usleep(1000); continue; }
		if (!p) {
			fails = 0;
			check("the child's copy", kept, 9 * M, 64 * PG, 42, kept);
			uint64_t v = 0;
			struct iovec l = { &v, 8 }, r = { kept, 8 };
			for (int i = 0; i < 50; i++) {
				if (process_vm_readv(getppid(), &l, 1, &r, 1, 0) == 8 && v != mark(kept, 42)) fail("the parent's memory", kept, v, mark(kept, 42));
				r.iov_base = (char *)WINDOW + i % SPANS * STEP;
				process_vm_readv(getppid(), &l, 1, &r, 1, 0);
				r.iov_base = kept;
			}
			char *q = mmap(0, 5 * M, RW, ANON, -1, 0);
			if (q != MAP_FAILED) { fill(q, 5 * M, 64 * PG, 9); check("the child's own", q, 5 * M, 64 * PG, 9, q); munmap(q, 5 * M); }
			_exit(fails ? 1 : 0);
		}
		int st = 0;
		waitpid(p, &st, 0);
		if (st) fail("the child's status", 0, (uint64_t)st, 0);
		__atomic_fetch_add(&count[7], 1, __ATOMIC_RELAXED);
	}
	return 0;
}

static void *reader(void *arg)
{
	static char buf[1 << 16];
	uint64_t e[64];
	(void)arg;
	while (!stop) {
		int fd = open("/proc/self/smaps", O_RDONLY);
		while (fd >= 0 && read(fd, buf, sizeof buf) > 0) {}
		if (fd >= 0) close(fd);
		if ((fd = open("/proc/self/pagemap", O_RDONLY)) >= 0) {
			for (int i = 0; i < SPANS; i++) if (pread(fd, e, sizeof e, (off_t)((WINDOW + i * STEP) / PG * 8)) < 0) break;
			close(fd);
		}
		unsigned char in[64];
		mincore(kept, 64 * PG, in);
	}
	return 0;
}

/* Before the crowd, two threads by themselves: one maps a page in each span, touches
 * it and unmaps all of them at once, the other meanwhile prefetches a page beside
 * each that nobody ever maps. A prefetch makes the CPU walk the tables and remember
 * the way, without a fault. Right after the munmap a read there must still find
 * nothing, whatever became of the tables. */
static volatile int turn, probing;
static char *beside(int i) { return (char *)WINDOW + i * STEP + 2 * M - PG; }

static void *prober(void *arg)
{
	int fd[2], seen = 0;
	(void)arg;
	if (pipe(fd)) { fail("pipe", 0, 0, 0); return 0; }
	probing = 1;
	while (!stop) {
		int now = turn;
		if (now < 0) break;
		if (now == seen) {
			for (int i = 0; i < SPANS; i++) __builtin_prefetch(beside(i));
			continue;
		}
		seen = now;
		for (int i = 0; i < SPANS; i++) {
			char c = 0;
			if (write(fd[1], beside(i), 1) == 1 && read(fd[0], &c, 1) == 1) fail("memory nobody mapped", beside(i), (uint8_t)c, 0);
		}
		probing = 1;
	}
	close(fd[0]); close(fd[1]);
	return 0;
}

static void walk_beside(int rounds)
{
	pthread_t t;
	if (sysconf(_SC_NPROCESSORS_ONLN) < 2) return;
	pthread_create(&t, 0, prober, 0);
	for (int r = 1; r <= rounds && !stop; r++) {
		while (!probing && !stop) sched_yield();
		probing = 0;
		for (int i = 0; i < SPANS; i++) {
			char *p = (char *)WINDOW + i * STEP;
			if (mmap(p, PG, RW, ANON | MAP_FIXED, -1, 0) != p) { fail("mmap", p, 0, 0); break; }
			*p = 1;
		}
		munmap((char *)WINDOW, SPANS * STEP);
		turn = r;
	}
	while (!probing && !stop) sched_yield();
	turn = -1;
	pthread_join(t, 0);
}

static long vmpte(void)
{
	char l[200]; long kb = -1;
	FILE *f = fopen("/proc/self/status", "r");
	while (f && fgets(l, sizeof l, f)) if (sscanf(l, "VmPTE: %ld", &kb) == 1) break;
	if (f) fclose(f);
	return kb;
}

int main(int argc, char **argv)
{
	int secs = argc > 2 ? atoi(argv[2]) : 10;
	setbuf(stdout, NULL);
	kept = mmap(0, 9 * M, RW, ANON, -1, 0);
	fill(kept, 9 * M, 64 * PG, 42);
	walk_beside(3000);
	pthread_t t[THREADS + 2];
	for (long i = 0; i < THREADS; i++) pthread_create(&t[i], 0, worker, (void *)i);
	pthread_create(&t[THREADS], 0, forker, 0);
	pthread_create(&t[THREADS + 1], 0, reader, 0);
	long most = 0;
	for (int i = 0; i < secs * 10 && !stop; i++) { usleep(100000); long k = vmpte(); if (k > most) most = k; }
	stop = 1;
	for (int i = 0; i < THREADS + 2; i++) pthread_join(t[i], 0);
	check("what was kept", kept, 9 * M, 64 * PG, 42, kept);
	unsigned long n = 0;
	for (int i = 0; i < 7; i++) n += count[i];
	printf("%lu rounds, %lu forks, VmPTE at most %ld kB, at the end %ld kB\n", n, count[7], most, vmpte());
	if (most > 2048) { printf("FAIL: page tables piled up\n"); fails++; }
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
