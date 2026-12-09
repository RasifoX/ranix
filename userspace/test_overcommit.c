/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* vm.overcommit_memory 0 as Linux's heuristic: one private writable mapping
 * larger than RAM and swap together is ENOMEM; the same with MAP_NORESERVE, or
 * PROT_NONE (a runtime's reservation), is taken; one of half of RAM is taken;
 * and a malloc loop doubling until NULL (LTP mallocstress) ends quickly.
 * Prints FAIL lines, then OK or FAIL. Needs overcommit_memory 0. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysinfo.h>
#include <time.h>

int main(void)
{
	int fails = 0;
	FILE *f = fopen("/proc/sys/vm/overcommit_memory", "r");
	int mode = -1;
	if (f) { if (fscanf(f, "%d", &mode) != 1) mode = -1; fclose(f); }
	if (mode != 0) { printf("OK (overcommit_memory %d: not the heuristic)\n", mode); return 0; }
	struct sysinfo si;
	sysinfo(&si);
	size_t all = (size_t)(si.totalram + si.totalswap) * si.mem_unit;
	size_t big = all + ((size_t)64 << 20);
	errno = 0;
	void *p = mmap(NULL, big, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p != MAP_FAILED || errno != ENOMEM) { printf("FAIL %zu MB private writable past RAM+swap: %s, Linux ENOMEM\n", big >> 20, p == MAP_FAILED ? strerror(errno) : "taken"); fails++; }
	if (p != MAP_FAILED) munmap(p, big);
	p = mmap(NULL, big, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (p == MAP_FAILED) { printf("FAIL MAP_NORESERVE past RAM+swap: %s\n", strerror(errno)); fails++; } else munmap(p, big);
	p = mmap(NULL, big, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED) { printf("FAIL PROT_NONE past RAM+swap: %s\n", strerror(errno)); fails++; } else munmap(p, big);
	size_t half = (size_t)si.totalram * si.mem_unit / 2;
	p = mmap(NULL, half, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED) { printf("FAIL half of RAM: %s\n", strerror(errno)); fails++; } else munmap(p, half);
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	void *keep[64]; int n = 0;
	for (size_t sz = 4096; n < 64; sz *= 2) { void *m = malloc(sz); if (!m) break; keep[n++] = m; }
	for (int i = 0; i < n; i++) free(keep[i]);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
	if (n >= 64) { printf("FAIL malloc doubling never returned NULL\n"); fails++; }
	if (ms > 2000) { printf("FAIL malloc doubling until NULL took %ld ms\n", ms); fails++; }
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
