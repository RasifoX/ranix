/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Giving memory back costs the kernel the same however much it holds free.
 * A process makes 50000 mappings of a page each, side by side with other
 * rights, so each is a small kernel object. It unmaps every second one, which
 * leaves the kernel 25000 free objects spread over pages still in use, then the
 * others, which empties those pages one by one. The second half is the same
 * number of the same calls and may not take much longer than the first. It prints
 * the slowest calls too, which other guests of the host have a say in.
 * Where /proc/vmstat has them (Ranix), the small objects' bytes and the pages they
 * are in say what became of the memory: after the first half the bytes are gone and
 * the pages still there, after the second the pages are back too.
 * Prints OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define N 50000

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000000ull + t.tv_nsec;
}

static int cmp(const void *a, const void *b)
{
	uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
	return x < y ? -1 : x > y;
}

static uint32_t each[N / 2];

/* a line of /proc/vmstat, -1: no such line */
static long vmstat(const char *name)
{
	static char b[65536];
	FILE *f = fopen("/proc/vmstat", "r");
	size_t n = f ? fread(b, 1, sizeof b - 1, f) : 0, l = strlen(name);
	if (f) fclose(f);
	b[n] = 0;
	for (char *p = b; p && *p; p = strchr(p, '\n'), p = p ? p + 1 : NULL)
		if (!strncmp(p, name, l) && p[l] == ' ') return atol(p + l);
	return -1;
}

/* unmap every second page from `from`: the total in ms; the 99.9th percentile of a call in us */
static double half(char *p, long pg, int from, double *slow)
{
	uint64_t t0 = now_ns(), t = t0;
	for (int i = 0; i < N / 2; i++) {
		if (munmap(p + (2L * i + from) * pg, (size_t)pg)) { printf("FAIL: munmap %d: %s\n", i, strerror(errno)); exit(1); }
		uint64_t n = now_ns();
		each[i] = (uint32_t)(n - t);
		t = n;
	}
	qsort(each, N / 2, sizeof each[0], cmp);
	*slow = each[N / 2 - N / 2000] / 1e3;
	return (double)(t - t0) / 1e6;
}

int main(void)
{
	long pg = sysconf(_SC_PAGESIZE);
	double a = 0, b = 0, sa = 0, sb = 0;
	long pages[4], bytes[4];   /* before, all made, every second gone, all gone */
	int bad = 0;
	for (int round = 0; round < 3; round++) {   /* the best of three: other work only adds */
		pages[0] = vmstat("kmalloc_slab_pages"); bytes[0] = vmstat("kmalloc_slab_bytes");
		char *p = mmap(NULL, (size_t)(N * pg), PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (p == MAP_FAILED) { printf("FAIL: mmap: %s\n", strerror(errno)); return 1; }
		for (int i = 0; i < N; i += 2)
			if (mprotect(p + i * pg, (size_t)pg, PROT_NONE)) { printf("FAIL: mprotect %d: %s\n", i, strerror(errno)); return 1; }
		double s0, s1, h0, h1;
		pages[1] = vmstat("kmalloc_slab_pages"); bytes[1] = vmstat("kmalloc_slab_bytes");
		h0 = half(p, pg, 0, &s0);
		pages[2] = vmstat("kmalloc_slab_pages"); bytes[2] = vmstat("kmalloc_slab_bytes");
		h1 = half(p, pg, 1, &s1);
		pages[3] = vmstat("kmalloc_slab_pages"); bytes[3] = vmstat("kmalloc_slab_bytes");
		if (!round || h0 < a) a = h0;
		if (!round || h1 < b) b = h1;
		if (!round || s0 < sa) sa = s0;
		if (!round || s1 < sb) sb = s1;
	}
	printf("%d unmaps leaving free objects behind %.1f ms, %d that empty their pages %.1f ms; slowest of 1000: %.1f and %.1f us\n",
	       N / 2, a, N / 2, b, sa, sb);
	if (b > 3 * a + 20) { puts("FAIL: giving back pages costs more the more is free"); bad = 1; }
	if (pages[0] >= 0) {
		long made = pages[1] - pages[0];
		printf("small objects: %ld KB more in %ld more pages, then %ld KB in %ld, then %ld KB in %ld\n",
		       (bytes[1] - bytes[0]) / 1024, made, (bytes[2] - bytes[0]) / 1024, pages[2] - pages[0],
		       (bytes[3] - bytes[0]) / 1024, pages[3] - pages[0]);
		if (bytes[1] < 0) { puts("FAIL: pages of small objects, but not what is in use of them"); bad = 1; }
		else if (bytes[1] - bytes[0] > made * pg || (bytes[1] - bytes[2]) * 5 < (bytes[1] - bytes[0]) * 2) {
			puts("FAIL: the bytes in use do not follow what is given back"); bad = 1; }
		if ((pages[3] - pages[0]) * 10 > made + 40) { puts("FAIL: the pages did not come back"); bad = 1; }
	}
	puts(bad ? "FAIL" : "OK");
	return bad;
}
