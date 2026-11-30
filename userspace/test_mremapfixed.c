// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* mremap(MREMAP_MAYMOVE | MREMAP_FIXED) moves the range to the address asked,
 * as Linux, also when the size stays the same. It returned the old address
 * untouched for a same-size move, and a growing one ignored the address (LTP
 * mremap06). Here: page 1 of a 4-page shared file mapping moves to page 3's
 * place and back, with and without an mprotect splitting the mapping in
 * between; every page keeps its own data. Then a private anonymous page moves
 * the same way and keeps its bytes. Usage: test_mremapfixed DIR. OK. */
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
	snprintf(path, sizeof path, "%s/mremap-fixed", dir);
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0 || ftruncate(fd, 4 * ps)) { puts("FAIL file"); return 1; }
	char *m = mmap(0, 4 * ps, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) { puts("FAIL mmap"); return 1; }
	for (int i = 0; i < 4; i++) m[i * ps] = '0' + i;
	munmap(m, 4 * ps);
	for (int c = 0; c < 3; c++) {
		char *b = mmap(0, 4 * ps, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		if (b == MAP_FAILED) { puts("FAIL mmap"); return 1; }
		char *t = mremap(b + ps, ps, ps, MREMAP_MAYMOVE | MREMAP_FIXED, b + 3 * ps);
		if (t != b + 3 * ps) { printf("FAIL case %d: moved to %p, asked %p\n", c, (void *)t, (void *)(b + 3 * ps)); return 1; }
		if (t[0] != '1') { printf("FAIL case %d: moved page reads %d\n", c, t[0]); return 1; }
		if (c && mprotect(b + (c == 1 ? 2 : 0) * ps, ps, PROT_READ)) { puts("FAIL mprotect"); return 1; }
		t = mremap(b + 3 * ps, ps, ps, MREMAP_MAYMOVE | MREMAP_FIXED, b + ps);
		if (t != b + ps) { printf("FAIL case %d: moved back to %p\n", c, (void *)t); return 1; }
		for (int i = 0; i < 3; i++)
			if (b[i * ps] != '0' + i) { printf("FAIL case %d: page %d reads %d\n", c, i, b[i * ps]); return 1; }
		munmap(b, 4 * ps);
	}
	close(fd);
	unlink(path);
	char *a = mmap(0, 4 * ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (a == MAP_FAILED) { puts("FAIL anon"); return 1; }
	memset(a, 'x', ps);
	char *t = mremap(a, ps, 2 * ps, MREMAP_MAYMOVE | MREMAP_FIXED, a + 2 * ps);
	if (t != a + 2 * ps || t[0] != 'x' || t[ps - 1] != 'x' || t[ps] != 0) { puts("FAIL anonymous move"); return 1; }
	unsigned char v;
	if (mincore(a, ps, &v) == 0) { puts("FAIL old range still mapped"); return 1; }
	puts("OK");
	return 0;
}
