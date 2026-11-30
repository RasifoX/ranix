// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* mremap(MREMAP_MAYMOVE) growing a shared file mapping keeps it the file's:
 * a store past the old end, msync'ed, is in the file, as Linux. Ranix copied
 * the range into anonymous memory, and nothing written there reached the file
 * (LTP mremap01). An anonymous private mapping grown the same way keeps its
 * bytes. Usage: test_mremapgrow DIR. OK. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	long ps = sysconf(_SC_PAGESIZE);
	char path[256];
	snprintf(path, sizeof path, "%s/mremap-grow", dir);
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0 || ftruncate(fd, 8 * ps)) { puts("FAIL file"); return 1; }
	char *m = mmap(0, 2 * ps, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) { puts("FAIL mmap"); return 1; }
	m[0] = 'a';
	char *g = mremap(m, 2 * ps, 8 * ps, MREMAP_MAYMOVE);
	if (g == MAP_FAILED) { puts("FAIL mremap"); return 1; }
	if (g[0] != 'a') { puts("FAIL grown mapping lost its first byte"); return 1; }
	g[8 * ps - 1] = 'z';
	g[3 * ps] = 'm';
	if (msync(g, 8 * ps, MS_SYNC)) { puts("FAIL msync"); return 1; }
	char c[3] = { 0 };
	if (pread(fd, &c[0], 1, 8 * ps - 1) != 1 || pread(fd, &c[1], 1, 3 * ps) != 1 || pread(fd, &c[2], 1, 0) != 1) { puts("FAIL pread"); return 1; }
	if (c[0] != 'z' || c[1] != 'm' || c[2] != 'a') { printf("FAIL the file reads %d %d %d, want z m a\n", c[0], c[1], c[2]); return 1; }
	munmap(g, 8 * ps);
	close(fd);
	unlink(path);
	char *a = mmap(0, ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	memset(a, 'x', ps);
	char *b = mremap(a, ps, 16 * ps, MREMAP_MAYMOVE);
	if (b == MAP_FAILED || b[0] != 'x' || b[ps - 1] != 'x' || b[ps] != 0) { puts("FAIL anonymous growth"); return 1; }
	b[16 * ps - 1] = 1;
	puts("OK");
	return 0;
}
