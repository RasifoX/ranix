// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* mlock and mlock2 lock whole pages, as Linux: a length a little over two
 * pages locks three, a little under two locks two, and the mapping's other
 * pages stay unlocked. Ranix split the VMA at the unrounded end, mid-page, so
 * VmLck (the sum of locked VMAs) showed one page short and a VMA ended inside a
 * page (LTP mlock201). Checked on VmLck and on /proc/self/maps boundaries. OK. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static long vmlck(void)
{
	FILE *f = fopen("/proc/self/status", "r");
	char l[256];
	long kb = -1;
	while (f && fgets(l, sizeof l, f))
		if (sscanf(l, "VmLck: %ld", &kb) == 1) break;
	if (f) fclose(f);
	return kb;
}

/* every maps line starting or ending inside [a, a+n) is page aligned */
static int maps_aligned(char *a, size_t n, long pg)
{
	FILE *f = fopen("/proc/self/maps", "r");
	unsigned long lo, hi;
	char l[512];
	int ok = 1;
	while (f && fgets(l, sizeof l, f))
		if (sscanf(l, "%lx-%lx", &lo, &hi) == 2 && hi > (unsigned long)a && lo < (unsigned long)a + n)
			if ((lo | hi) % (unsigned long)pg) ok = 0;
	if (f) fclose(f);
	return ok;
}

int main(void)
{
	long pg = sysconf(_SC_PAGESIZE);
	struct { long len_pages, off; int two; long want; } c[] = {
		{ 1, 0, 0, 1 }, { 2, 1, 0, 3 }, { 2, -1, 0, 2 }, { 2, 1, 1, 3 }, { 4, -1, 1, 4 },
	};
	for (unsigned i = 0; i < sizeof c / sizeof c[0]; i++) {
		char *a = mmap(NULL, 8 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (a == MAP_FAILED) FAIL("mmap");
		long before = vmlck();
		size_t len = (size_t)(c[i].len_pages * pg + c[i].off);
		long r = c[i].two ? syscall(SYS_mlock2, a, len, 0) : mlock(a, len);
		if (r) FAIL("case %u: mlock: %m", i);
		long got = (vmlck() - before) * 1024 / pg;
		if (got != c[i].want) FAIL("case %u (%s %ld pages %+ld bytes): VmLck grew %ld pages, want %ld",
		                          i, c[i].two ? "mlock2" : "mlock", c[i].len_pages, c[i].off, got, c[i].want);
		if (!maps_aligned(a, 8 * pg, pg)) FAIL("case %u: a mapping now starts or ends inside a page", i);
		if (munlock(a, len)) FAIL("munlock");
		if (vmlck() != before) FAIL("case %u: munlock left %ld kB locked", i, vmlck() - before);
		munmap(a, 8 * pg);
	}
	puts("OK");
	return 0;
}
