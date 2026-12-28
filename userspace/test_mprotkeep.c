/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What a program wrote is still there after mprotect() took every right away
 * and gave it back: anonymous memory, a private file mapping's own pages, small
 * and large ranges, a part of a range, and after a fork on both sides. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/wait.h>

static int bad;
static void fill(unsigned char *p, size_t n, int k) { for (size_t i = 0; i < n; i += 512) p[i] = (unsigned char)(i / 512 * 7 + (size_t)k + 1) | 1; }
static void look(const char *what, const unsigned char *p, size_t n, int k)
{
	size_t lost = 0;
	for (size_t i = 0; i < n; i += 512) lost += p[i] != ((unsigned char)(i / 512 * 7 + (size_t)k + 1) | 1);
	if (lost) { printf("FAIL %s: %zu of %zu places lost\n", what, lost, n / 512); bad = 1; }
}
static void both(const char *what, unsigned char *p, size_t n)
{
	if (mprotect(p, n, PROT_NONE) || mprotect(p, n, PROT_READ | PROT_WRITE)) { perror(what); bad = 1; }
}

int main(void)
{
	size_t sizes[] = { 4096, 65536, 8 << 20 };
	for (int s = 0; s < 3; s++) {
		size_t n = sizes[s];
		unsigned char *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		fill(p, n, s);
		both("anonymous", p, n);
		look("anonymous", p, n, s);
		both("a part", p + n / 4096 / 2 * 4096, 4096);
		look("a part", p, n, s);
		fflush(stdout);
		pid_t c = fork();
		if (!c) { both("child", p, n); look("child", p, n, s); fflush(stdout); _exit(bad); }
		int st = 0;
		waitpid(c, &st, 0);
		if (st) bad = 1;
		both("parent", p, n);
		look("parent", p, n, s);
		munmap(p, n);
	}
	FILE *f = tmpfile();
	unsigned char *p = MAP_FAILED;
	if (f && ftruncate(fileno(f), 65536) == 0) p = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE, fileno(f), 0);
	if (p != MAP_FAILED) { fill(p, 65536, 9); both("private file", p, 65536); look("private file", p, 65536, 9); }
	if (!bad) puts("OK");
	return bad;
}
