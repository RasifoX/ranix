/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* An address given back is used again, and the page tables under it with it: a
 * program that maps, uses and unmaps memory for as long as it runs needs tables
 * for what it has mapped, not for all it ever had. VmPTE is read around rounds
 * of one size, of many sizes at once, of a file, of shared memory, of mremap and
 * of threads. What comes at a used address is new all the same: empty at first,
 * and what one thread wrote there is what the others read.
 * Last line: OK, or FAIL and the first case that failed. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <unistd.h>

#define K 1024UL
#define M (K * K)
#define PG 4096UL
#define RW (PROT_READ | PROT_WRITE)
#define ANON (MAP_PRIVATE | MAP_ANONYMOUS)
#define THREADS 4

static char first[160];
static int fails;

static void fail(const char *what, const char *why, long a, long b)
{
	char l[160];
	snprintf(l, sizeof l, "FAIL %s: %s (%ld, %ld)", what, why, a, b);
	if (__atomic_fetch_add(&fails, 1, __ATOMIC_RELAXED) == 0) strcpy(first, l);
	if (fails < 20) puts(l);
}

static long vmpte(void)
{
	char l[200];
	long kb = -1;
	FILE *f = fopen("/proc/self/status", "r");
	while (f && fgets(l, sizeof l, f)) if (sscanf(l, "VmPTE: %ld", &kb) == 1) break;
	if (f) fclose(f);
	return kb;
}

static long regions(void)
{
	char l[400];
	long n = 0;
	FILE *f = fopen("/proc/self/maps", "r");
	while (f && fgets(l, sizeof l, f)) n++;
	if (f) fclose(f);
	return n;
}

/* VmPTE may grow by kb over fn, which leaves nothing mapped */
static void rounds(const char *what, void (*fn)(void), long kb)
{
	fn();   /* what the C library keeps, and the first tables */
	long pte = vmpte(), n = regions();
	for (int i = 0; i < 4; i++) fn();
	long pte2 = vmpte(), n2 = regions();
	printf("%s: VmPTE %ld kB, then %ld kB; %ld mappings, then %ld\n", what, pte, pte2, n, n2);
	if (pte < 0 || pte2 - pte > kb) fail(what, "page tables left behind, kB", pte, pte2);
	if (n2 > n + 2) fail(what, "mappings left behind", n, n2);
}

/* new memory at p: empty where it is looked at, and then used */
static void use(const char *what, unsigned char *p, size_t n)
{
	if (p == MAP_FAILED) { fail(what, "no memory", (long)n, 0); return; }
	if (p[0] || p[n - 1]) fail(what, "new memory is not empty", p[0], p[n - 1]);
	p[0] = p[n - 1] = 0x5a;
}

static void same(void)
{
	for (int i = 0; i < 500; i++) {
		unsigned char *p = mmap(NULL, 8 * M, RW, ANON, -1, 0);
		use("one size", p, 8 * M);
		munmap(p, 8 * M);
	}
}

static void mixed(void)
{
	static unsigned seed = 7;
	struct { unsigned char *p; size_t n; } live[8] = { 0 };
	for (int i = 0; i < 1000; i++) {
		int k = rand_r(&seed) % 8;
		if (live[k].p) munmap(live[k].p, live[k].n);
		live[k].n = (1 + (size_t)rand_r(&seed) % 64) << (12 + rand_r(&seed) % 7);
		live[k].p = mmap(NULL, live[k].n, RW, ANON, -1, 0);
		use("many sizes", live[k].p, live[k].n);
	}
	for (int k = 0; k < 8; k++) if (live[k].p) munmap(live[k].p, live[k].n);
}

static void file(void)
{
	static int fd = -1;
	if (fd < 0) {
		char name[] = "/tmp/mapreuseXXXXXX";
		fd = mkstemp(name);
		if (fd < 0 || unlink(name) || ftruncate(fd, 4 * M)) { fail("a file", "no file", fd, 0); return; }
	}
	for (int i = 0; i < 300; i++) {
		unsigned char *p = mmap(NULL, 4 * M, RW, MAP_PRIVATE, fd, 0);
		use("a file", p, 4 * M);
		munmap(p, 4 * M);
	}
}

static void shm(void)
{
	int id = shmget(IPC_PRIVATE, 4 * M, IPC_CREAT | 0600);
	if (id < 0) { fail("shared memory", "shmget", id, 0); return; }
	for (int i = 0; i < 300; i++) {
		unsigned char *p = shmat(id, NULL, 0);
		if (p == (void *)-1) { fail("shared memory", "shmat", i, 0); break; }
		p[4 * M - 1] = p[0] = 1;
		shmdt(p);
	}
	shmctl(id, IPC_RMID, NULL);
}

static void moved(void)
{
	for (int i = 0; i < 200; i++) {
		unsigned char *p = mmap(NULL, 2 * M, RW, ANON, -1, 0);
		use("mremap", p, 2 * M);
		unsigned char *q = mremap(p, 2 * M, 6 * M, MREMAP_MAYMOVE);
		if (q == MAP_FAILED || q[0] != 0x5a || q[2 * M - 1] != 0x5a || q[6 * M - 1]) fail("mremap", "wrong bytes", i, 0);
		else munmap(q, 6 * M);
	}
}

static void *short_life(void *arg)
{
	volatile char deep[64 * K];
	deep[0] = 1;
	char *p = malloc(100);
	if (p) p[0] = deep[0];
	free(p);
	return arg;
}

static void threads(void)
{
	pthread_attr_t a;
	pthread_attr_init(&a);
	pthread_attr_setstacksize(&a, 64 * M);   /* more than the C library keeps for the next one */
	for (int i = 0; i < 100; i++) {
		pthread_t t;
		if (pthread_create(&t, &a, short_life, NULL)) { fail("threads", "pthread_create", i, 0); break; }
		pthread_join(t, NULL);
	}
	pthread_attr_destroy(&a);
}

/* each thread's memory is its own while it has it, at addresses all of them use */
static void *own(void *arg)
{
	unsigned char me = (unsigned char)(uintptr_t)arg;
	unsigned seed = me;
	for (int i = 0; i < 1500 && !fails; i++) {
		size_t n = (1 + (size_t)rand_r(&seed) % 32) * PG;
		unsigned char *p = mmap(NULL, n, RW, ANON, -1, 0);
		if (p == MAP_FAILED) { fail("threads at once", "no memory", me, i); break; }
		for (size_t o = 0; o < n; o += PG) if (p[o]) fail("threads at once", "new memory is not empty", me, p[o]);
		for (size_t o = 0; o < n; o += PG) p[o] = me;
		for (size_t o = 0; o < n; o += PG) if (p[o] != me) fail("threads at once", "another's bytes", me, p[o]);
		munmap(p, n);
	}
	return NULL;
}

/* the reader has just read the page: its CPU may not go on with the old one */
static unsigned char *volatile shown;
static unsigned turn;

static void *reader(void *arg)
{
	for (unsigned i = 1; i <= *(unsigned *)arg; i++) {
		while (__atomic_load_n(&turn, __ATOMIC_ACQUIRE) != 2 * i - 1) usleep(0);
		if (*(volatile unsigned char *)shown != (unsigned char)i) fail("a reader", "old bytes at a used address", i, *shown);
		__atomic_store_n(&turn, 2 * i, __ATOMIC_RELEASE);
	}
	return NULL;
}

static void handed(void)
{
	unsigned n = 5000, again = 0;
	pthread_t t;
	unsigned char *last = NULL;
	if (pthread_create(&t, NULL, reader, &n)) { fail("a reader", "pthread_create", 0, 0); return; }
	for (unsigned i = 1; i <= n; i++) {
		unsigned char *p = mmap(NULL, PG, RW, ANON, -1, 0);
		if (p == MAP_FAILED) { fail("a reader", "no memory", i, 0); exit(1); }
		if (*p) fail("a reader", "new memory is not empty", i, *p);
		*p = (unsigned char)i;
		again += p == last;
		last = p;
		shown = p;
		__atomic_store_n(&turn, 2 * i - 1, __ATOMIC_RELEASE);
		while (__atomic_load_n(&turn, __ATOMIC_ACQUIRE) != 2 * i) usleep(0);
		munmap(p, PG);
	}
	pthread_join(t, NULL);
	printf("a reader: %u of %u rounds at the last one's address\n", again, n);
}

int main(void)
{
	pthread_t t[THREADS];
	rounds("one size", same, 64);
	rounds("many sizes", mixed, 640);   /* 8 at once, up to 16 MB each */
	rounds("a file", file, 64);
	rounds("shared memory", shm, 64);
	rounds("mremap", moved, 64);
	rounds("threads", threads, 128);
	for (long i = 0; i < THREADS; i++) pthread_create(&t[i], NULL, own, (void *)(i + 1));
	for (int i = 0; i < THREADS; i++) pthread_join(t[i], NULL);
	handed();
	puts(fails ? first : "OK");
	return fails != 0;
}
