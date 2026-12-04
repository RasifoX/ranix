// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Many mappings, as Linux handles them: 20000 one-page regions that cannot
 * merge (alternating protection), each touched, one in the middle of each run
 * mprotected (a split), then all unmapped, within 3 s (Linux: well under 0.2 s
 * on Casper-class hardware; Ranix's unsorted list took several seconds, and LTP
 * munmap04 with 65530 timed out). /proc/self/maps lists them in address order
 * and a fault lands in the right one. OK. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define N 20000
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

int main(void)
{
	long ps = sysconf(_SC_PAGESIZE);
	/* one reservation, then a protection per page: no two neighbours alike */
	char *base = mmap(NULL, (size_t)N * ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (base == MAP_FAILED) FAIL("mmap");
	double t0 = now();
	for (int i = 0; i < N; i += 2)
		if (mprotect(base + (size_t)i * ps, ps, PROT_READ)) FAIL("mprotect %d", i);
	for (int i = 1; i < N; i += 2) base[(size_t)i * ps] = (char)i;   /* writable ones */
	for (int i = 0; i < N; i += 2) if (base[(size_t)i * ps] != 0) FAIL("read-only page %d not zero", i);
	for (int i = 1; i < N; i += 2) if (base[(size_t)i * ps] != (char)i) FAIL("page %d lost its byte", i);
	/* maps: in address order, one line per region of ours */
	FILE *f = fopen("/proc/self/maps", "r");
	if (!f) FAIL("open maps");
	char line[512];
	unsigned long prev = 0, lo, hi;
	int mine = 0;
	while (fgets(line, sizeof line, f)) {
		if (sscanf(line, "%lx-%lx", &lo, &hi) != 2) continue;
		if (lo < prev) FAIL("maps not in address order at %lx", lo);
		prev = hi;
		/* ours, or ours merged with a like neighbour at either end */
		if (hi > (unsigned long)base && lo < (unsigned long)base + (size_t)N * ps) mine++;
	}
	fclose(f);
	if (mine != N) FAIL("maps shows %d regions of ours, %d made", mine, N);
	for (int i = 0; i < N; i++)
		if (munmap(base + (size_t)i * ps, ps)) FAIL("munmap %d", i);
	double t = now() - t0;
	if (t > 3.0) FAIL("%d regions made, touched, listed and unmapped in %.2f s (Linux well under 0.2 s)", N, t);
	puts("OK");
	return 0;
}
