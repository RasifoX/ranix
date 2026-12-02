// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* /proc/self/smaps and smaps_rollup, as Linux: one block per maps line, with
 * Size, Rss (the pages touched), Anonymous and Private_Dirty for private
 * anonymous memory, Locked once mlocked, and a rollup whose Rss is the blocks'
 * sum. Ranix had neither file (LTP mlock05 TBROK; ps_mem, smem and browsers'
 * memory pages read them). OK. */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

/* the fields of the smaps block whose range starts at a */
static int block(unsigned long a, long *size, long *rss, long *anon, long *pdirty, long *locked)
{
	FILE *f = fopen("/proc/self/smaps", "r");
	if (!f) return -1;
	char l[512];
	int in = 0, found = 0;
	unsigned long lo, hi;
	while (fgets(l, sizeof l, f)) {
		if (sscanf(l, "%lx-%lx ", &lo, &hi) == 2 && strchr(l, '-') < strchr(l, ' ')) { in = lo == a; found |= in; continue; }
		if (!in) continue;
		sscanf(l, "Size: %ld", size); sscanf(l, "Rss: %ld", rss); sscanf(l, "Anonymous: %ld", anon);
		sscanf(l, "Private_Dirty: %ld", pdirty); sscanf(l, "Locked: %ld", locked);
	}
	fclose(f);
	return found ? 0 : -2;
}

static long sum_rss(const char *path, int *blocks)
{
	FILE *f = fopen(path, "r");
	if (!f) return -1;
	char l[512];
	long v, s = 0;
	*blocks = 0;
	while (fgets(l, sizeof l, f)) {
		if (sscanf(l, "Rss: %ld", &v) == 1) { s += v; (*blocks)++; }
	}
	fclose(f);
	return s;
}

int main(void)
{
	long pg = sysconf(_SC_PAGESIZE), kb = pg / 1024;
	/* a guard page on each side keeps the block its own VMA */
	char *g = mmap(NULL, 18 * pg, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (g == MAP_FAILED) FAIL("mmap");
	char *a = mmap(g + pg, 16 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	if (a == MAP_FAILED) FAIL("mmap fixed");
	for (int i = 0; i < 5; i++) a[i * pg] = 1;
	long size = -1, rss = -1, anon = -1, pd = -1, lck = -1;
	int r = block((unsigned long)a, &size, &rss, &anon, &pd, &lck);
	if (r == -1) FAIL("/proc/self/smaps: no such file");
	if (r == -2) FAIL("no smaps block starts at the mapping");
	if (size != 16 * kb) FAIL("Size %ld kB, want %ld", size, 16 * kb);
	if (rss != 5 * kb || anon != 5 * kb || pd != 5 * kb) FAIL("Rss/Anonymous/Private_Dirty %ld/%ld/%ld kB, want %ld (5 pages touched)", rss, anon, pd, 5 * kb);
	if (lck != 0) FAIL("Locked %ld kB before mlock", lck);
	if (mlock(a, 16 * pg)) FAIL("mlock");
	block((unsigned long)a, &size, &rss, &anon, &pd, &lck);
	if (rss != 16 * kb || lck != 16 * kb) FAIL("after mlock: Rss %ld Locked %ld kB, want %ld", rss, lck, 16 * kb);
	munlock(a, 16 * pg);

	int nb, nr, nmaps = 0;
	long whole = sum_rss("/proc/self/smaps", &nb), roll = sum_rss("/proc/self/smaps_rollup", &nr);
	if (roll < 0) FAIL("/proc/self/smaps_rollup: no such file");
	if (nr != 1) FAIL("smaps_rollup has %d Rss lines, want 1", nr);
	if (roll < whole - 64 || roll > whole + 64) FAIL("smaps_rollup Rss %ld kB, the blocks sum to %ld", roll, whole);
	FILE *m = fopen("/proc/self/maps", "r");
	char l[512];
	while (m && fgets(l, sizeof l, m)) nmaps++;
	if (m) fclose(m);
	/* reading the files changes no mapping, but stdio buffers may: allow one */
	if (nb < nmaps - 1 || nb > nmaps + 1) FAIL("smaps has %d blocks, maps %d lines", nb, nmaps);
	puts("OK");
	return 0;
}
