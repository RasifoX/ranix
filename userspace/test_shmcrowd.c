/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Threads map and touch one memfd while it is written, shortened, lengthened and
 * punched. What stays in the file is what every mapping shows; a page past the end
 * is SIGBUS; a page that comes back after a shrink or a hole is zeros; a store
 * through a mapping made at any moment is what read() gives afterwards.
 * Written from mmap(2), memfd_create(2), ftruncate(2), fallocate(2). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define PG   4096UL
#define KEEP 128UL           /* pages that never leave the file */
#define ALL  512UL
#define NT   3

static int fd;
static atomic_int stop, fails;
static atomic_ulong rounds;
static __thread sigjmp_buf back;
static __thread volatile int guarded;

static void on_bus(int s) { (void)s; if (guarded) siglongjmp(back, 1); _exit(99); }

static void fail(const char *what, unsigned long pg, unsigned long a, unsigned long b)
{
	if (atomic_fetch_add(&fails, 1) < 10) { printf("FAIL %s, page %lu: %lx, not %lx\n", what, pg, a, b); fflush(stdout); }
}

/* the first word of page i is i + 1 or, past KEEP, 0 while it is not written yet */
static void *reader(void *arg)
{
	unsigned long me = (unsigned long)(uintptr_t)arg;
	while (!stop) {
		int shared = rounds++ & 1;
		char *p = mmap(NULL, ALL * PG, shared ? PROT_READ | PROT_WRITE : PROT_READ, shared ? MAP_SHARED : MAP_PRIVATE, fd, 0);
		if (p == MAP_FAILED) { fail("mmap", 0, (unsigned long)errno, 0); break; }
		for (volatile unsigned long i = 0; i < ALL; i++) {
			guarded = 1;
			if (sigsetjmp(back, 1) == 0) {
				unsigned long v = *(volatile unsigned long *)(p + i * PG);
				if (v != i + 1 && !(i >= KEEP && v == 0)) fail("a page", i, v, i + 1);
				/* this thread's own word of a page that stays */
				if (shared && i < KEEP) (*(volatile unsigned long *)(p + i * PG + 64 * (me + 1)))++;
			} else if (i < KEEP) {
				fail("SIGBUS inside the file", i, 0, 0);
			}
			guarded = 0;
		}
		munmap(p, ALL * PG);
	}
	return NULL;
}

int main(int argc, char **argv)
{
	int secs = argc > 2 ? atoi(argv[2]) : 4;
	struct sigaction sa = { .sa_handler = on_bus };
	sigaction(SIGBUS, &sa, NULL);
	fd = memfd_create("shmcrowd", 0);
	if (fd < 0 || ftruncate(fd, ALL * PG)) { puts("FAIL memfd"); return 1; }
	for (unsigned long i = 0; i < ALL; i++) { unsigned long v = i + 1; (void)!pwrite(fd, &v, sizeof(v), (off_t)(i * PG)); }
	pthread_t t[NT];
	for (int i = 0; i < NT; i++) pthread_create(&t[i], NULL, reader, (void *)(uintptr_t)i);
	struct timespec a, b;
	clock_gettime(CLOCK_MONOTONIC, &a);
	unsigned long n = 0;
	do {
		if (n++ & 1) {
			if (ftruncate(fd, (off_t)(KEEP * PG)) || ftruncate(fd, (off_t)(ALL * PG))) fail("ftruncate", 0, (unsigned long)errno, 0);
		} else if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)(KEEP * PG), (off_t)((ALL - KEEP) * PG))) {
			fail("fallocate", 0, (unsigned long)errno, 0);
		}
		unsigned long at = KEEP + n * 37 % (ALL - KEEP), v = 0;
		if (pread(fd, &v, sizeof(v), (off_t)(at * PG)) != sizeof(v) || v) fail("read after the hole", at, v, 0);
		for (unsigned long i = KEEP; i < ALL; i += 3) { v = i + 1; (void)!pwrite(fd, &v, sizeof(v), (off_t)(i * PG)); }
		clock_gettime(CLOCK_MONOTONIC, &b);
	} while (b.tv_sec - a.tv_sec < secs);
	stop = 1;
	for (int i = 0; i < NT; i++) pthread_join(t[i], NULL);
	/* every mapping showed the file's own pages: a new one and read() agree */
	char *p = mmap(NULL, ALL * PG, PROT_READ, MAP_SHARED, fd, 0), buf[PG];
	for (unsigned long i = 0; i < ALL; i++) {
		if (pread(fd, buf, PG, (off_t)(i * PG)) != (ssize_t)PG || memcmp(buf, p + i * PG, PG)) fail("read and the mapping", i, 0, 0);
		if (i < KEEP && *(unsigned long *)buf != i + 1) fail("a page that stays", i, *(unsigned long *)buf, i + 1);
	}
	for (int k = 0; k < NT; k++) {      /* the three words each count one thread's rounds, alike in all pages */
		unsigned long w = *(unsigned long *)(p + 64 * (k + 1));
		for (unsigned long i = 1; i < KEEP; i++)
			if (*(unsigned long *)(p + i * PG + 64 * (k + 1)) != w) fail("a store", i, *(unsigned long *)(p + i * PG + 64 * (k + 1)), w);
	}
	printf("%s (%lu maps, %lu changes)\n", fails ? "FAILED" : "OK", (unsigned long)rounds, n);
	return fails != 0;
}
