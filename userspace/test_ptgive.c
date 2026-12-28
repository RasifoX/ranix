/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Page tables a program no longer needs are given back: VmPTE stays bounded, and
 * fork does not slow down, whichever way the memory was mapped and unmapped. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static long vmpte(void)
{
	char l[200]; long k = -1;
	FILE *f = fopen("/proc/self/status", "r");
	while (f && fgets(l, sizeof l, f)) if (sscanf(l, "VmPTE: %ld", &k) == 1) break;
	if (f) fclose(f);
	return k;
}
static double fork_us(void)
{
	struct timespec a, b; double best = 1e9;
	for (int i = 0; i < 20; i++) {
		clock_gettime(CLOCK_MONOTONIC, &a);
		pid_t p = fork();
		if (!p) _exit(0);
		waitpid(p, 0, 0);
		clock_gettime(CLOCK_MONOTONIC, &b);
		double u = (b.tv_sec - a.tv_sec) * 1e6 + (b.tv_nsec - a.tv_nsec) / 1e3;
		if (u < best) best = u;
	}
	return best;
}
static int bad;
static long base;
static void look(const char *what)
{
	long k = vmpte();
	int no = k - base > 256;
	printf("%s: VmPTE %ld kB (start %ld), fork %.0f us%s\n", what, k, base, fork_us(), no ? "  FAIL" : "");
	bad |= no;
}
#define MB (1UL << 20)
static void die(const char *s) { perror(s); exit(1); }
int main(void)
{
	setbuf(stdout, NULL);
	base = vmpte();
	look("at start");
	for (int i = 0; i < 20000; i++) {
		char *p = mmap(0, 8 * MB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (p == MAP_FAILED) die("mmap");
		if (*p) { printf("FAIL: new memory not zero\n"); return 1; }
		*p = 1;
		munmap(p, 8 * MB);
	}
	look("20000 rounds of 8 MB");
	/* one large sparse mapping, gone again */
	size_t n = 16384 * MB;
	char *p = mmap(0, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (p == MAP_FAILED) die("mmap big");
	madvise(p, n, MADV_NOHUGEPAGE);
	for (size_t o = 0; o < n; o += 2 * MB) p[o] = 1;
	munmap(p, n);
	look("16 GB, a page in every 2 MB, unmapped");
	/* addresses the program names, always new ones */
	for (size_t i = 0; i < 8192; i++) {
		char *q = mmap((void *)(0x100000000000UL + i * 4 * MB), 4096, PROT_READ | PROT_WRITE,
		               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
		if (q == MAP_FAILED) die("mmap fixed");
		*q = 1;
		munmap(q, 4096);
	}
	look("8192 named addresses");
	/* the heap up and down */
	char *h = sbrk(0);
	if (sbrk(512 * MB) == (void *)-1) die("sbrk");
	madvise((void *)(((unsigned long)h + 4095) & ~4095UL), 512 * MB, MADV_NOHUGEPAGE);
	for (size_t o = 0; o < 512 * MB; o += 2 * MB) h[o] = 1;
	if (brk(h)) die("brk");
	look("heap 512 MB up and down");
	/* the pages given back, the mapping kept (Linux keeps its tables: shown, not judged) */
	p = mmap(0, 512 * MB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	madvise(p, 512 * MB, MADV_NOHUGEPAGE);
	for (size_t o = 0; o < 512 * MB; o += 2 * MB) p[o] = 1;
	madvise(p, 512 * MB, MADV_DONTNEED);
	printf("MADV_DONTNEED of 512 MB: VmPTE %ld kB\n", vmpte());
	munmap(p, 512 * MB);
	look("then unmapped");
	puts(bad ? "FAIL" : "OK");
	return bad;
}
