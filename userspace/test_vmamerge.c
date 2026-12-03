// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Alike anonymous private mappings that meet are one region, as Linux: four
 * one-page MAP_FIXED mmaps side by side show as one line of /proc/self/maps;
 * an mprotect of the middle page splits it into three, and putting the
 * protection back makes it one again. A shared mapping beside them stays
 * apart. Ranix kept one region per mmap and per split. A fork's copy of a
 * touched private region does not merge with one the child maps beside it
 * (Linux: its anon_vma is shared with the parent's; LTP vma01). An mprotect
 * keeps the region's other state: an mlocked range stays locked (Ranix dropped
 * VMA_LOCKED and the madvise flags there). OK. */
#define _GNU_SOURCE
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <string.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

/* maps lines that overlap [lo, hi) */
static int lines(unsigned long lo, unsigned long hi)
{
	FILE *f = fopen("/proc/self/maps", "r");
	char l[512];
	unsigned long a, b;
	int n = 0;
	while (f && fgets(l, sizeof l, f))
		if (sscanf(l, "%lx-%lx", &a, &b) == 2 && a < hi && b > lo) n++;
	if (f) fclose(f);
	return n;
}

int main(void)
{
	long pg = sysconf(_SC_PAGESIZE);
	char *r = mmap(NULL, 8 * pg, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (r == MAP_FAILED) FAIL("reserve");
	char *a = r + pg;
	for (int i = 0; i < 4; i++)
		if (mmap(a + i * pg, pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) FAIL("mmap %d", i);
	unsigned long lo = (unsigned long)a, hi = lo + 4 * pg;
	int n = lines(lo, hi);
	if (n != 1) FAIL("four side-by-side anonymous mmaps show as %d regions, want 1", n);
	if (mprotect(a + pg, pg, PROT_READ)) FAIL("mprotect");
	if ((n = lines(lo, hi)) != 3) FAIL("after mprotect of the second page: %d regions, want 3", n);
	if (mprotect(a + pg, pg, PROT_READ | PROT_WRITE)) FAIL("mprotect back");
	if ((n = lines(lo, hi)) != 1) FAIL("protection put back: %d regions, want 1", n);
	a[0] = 1; a[3 * pg] = 2;
	if (a[0] != 1 || a[3 * pg] != 2) FAIL("the merged region lost its contents");
	if (mmap(a + 4 * pg, pg, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) FAIL("shared mmap");
	if ((n = lines(lo, hi + pg)) != 2) FAIL("a shared mapping beside it: %d regions, want 2", n);
	if (munmap(a + pg, pg)) FAIL("munmap");
	if ((n = lines(lo, hi)) != 2) FAIL("after munmap of the second page: %d regions, want 2", n);
	munmap(r, 8 * pg);

	/* a fork's copy stays apart from what the child maps beside it */
	char *t = mmap(NULL, 9 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (t == MAP_FAILED) FAIL("mmap 9");
	munmap(t + 3 * pg, 6 * pg);
	memset(t, 1, pg);
	pid_t c = fork();
	if (c == 0) {
		char *u = mmap(t + 3 * pg, 3 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
		if (u == MAP_FAILED) _exit(2);
		memset(u, 2, pg);
		_exit(lines((unsigned long)t, (unsigned long)(t + 6 * pg)) == 2 ? 0 : 1);
	}
	int st;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) FAIL("in a fork child, its copy merged with a new region beside it (status %d)", st);
	munmap(t, 3 * pg);

	/* mprotect keeps mlock */
	char *m = mmap(NULL, 4 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED) FAIL("mmap m");
	if (mlock(m, 4 * pg)) FAIL("mlock");
	if (mprotect(m, 4 * pg, PROT_READ)) FAIL("mprotect m");
	FILE *f = fopen("/proc/self/smaps", "r");
	char l[512];
	unsigned long a0, b0;
	int in = 0;
	long lk = -1;
	while (f && fgets(l, sizeof l, f)) {
		if (sscanf(l, "%lx-%lx", &a0, &b0) == 2 && strchr(l, '-') < strchr(l, ' ')) { in = a0 == (unsigned long)m; continue; }
		if (in) sscanf(l, "Locked: %ld", &lk);
	}
	if (f) fclose(f);
	if (lk != 4 * pg / 1024) FAIL("after mprotect an mlocked range shows Locked %ld kB, want %ld", lk, 4 * pg / 1024);
	munlock(m, 4 * pg);
	munmap(m, 4 * pg);
	puts("OK");
	return 0;
}
