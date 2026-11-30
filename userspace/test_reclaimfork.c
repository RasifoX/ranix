// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Clean file cache is memory to hand out: with RAM full of cached file blocks
 * and almost nothing free, fork still works, as on Linux, whose allocator
 * reclaims the page cache directly. Ranix's failed without trying: Casper's
 * update service hit 'can't fork: Out of memory' with 3.6 GB of clean ext2
 * cache in RAM (11-30). Needs the cache filled first (tests/reclaimboot.sh reads
 * a large ext2 file). Takes all free memory but 6 MB in anonymous pages, then
 * forks 400 children that wait on a pipe: none may fail. OK. */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static long meminfo_kb(const char *key)
{
	FILE *f = fopen("/proc/meminfo", "r");
	char l[160];
	long v = -1;
	size_t k = strlen(key);
	while (f && fgets(l, sizeof l, f))
		if (!strncmp(l, key, k) && l[k] == ':') v = atol(l + k + 1);
	if (f) fclose(f);
	return v;
}

int main(void)
{
	long cached = meminfo_kb("Cached"), freekb = meminfo_kb("MemFree");
	printf("before: MemFree %ld kB, Cached %ld kB\n", freekb, cached);
	if (cached < 16 * 1024) { puts("FAIL setup: less than 16 MB cached"); return 1; }
	long take = freekb - 6 * 1024;
	if (take < 0) take = 0;
	char *m = mmap(0, (size_t)take * 1024, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED) { puts("FAIL mmap"); return 1; }
	for (long i = 0; i < take * 1024; i += 4096) m[i] = 1;
	printf("filled: MemFree %ld kB, Cached %ld kB\n", meminfo_kb("MemFree"), meminfo_kb("Cached"));
	int p[2];
	if (pipe(p)) { puts("FAIL pipe"); return 1; }
	int ok = 0, bad = 0, err = 0;
	for (int i = 0; i < 400; i++) {
		pid_t c = fork();
		if (c == 0) { char x; close(p[1]); if (read(p[0], &x, 1) < 0) _exit(1); _exit(0); }
		if (c < 0) { bad++; err = errno; } else ok++;
	}
	close(p[1]);
	while (wait(0) > 0) ;
	printf("forks: %d ok, %d failed (errno %d); MemFree %ld kB, Cached %ld kB\n", ok, bad, err,
	       meminfo_kb("MemFree"), meminfo_kb("Cached"));
	if (bad) { puts("FAIL fork failed with clean cache in RAM"); return 1; }
	puts("OK");
	return 0;
}
