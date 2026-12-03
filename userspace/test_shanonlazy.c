// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Shared anonymous memory, as Linux's (a file without a name): pages come on
 * first touch (mincore shows only the touched ones), a fork child and the
 * parent share every page, touched before the fork or after, a mapping moved
 * by mremap still shares with the child, and MAP_POPULATE brings them all in.
 * Ranix allocated it all at mmap time and mremap made a private copy. OK. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fflush(stdout); return 1; } while (0)

static long PG;

static int resident(void *a, size_t len)
{
	size_t n = len / PG;
	unsigned char *v = malloc(n);
	if (!v || mincore(a, len, v)) { free(v); return -1; }
	int c = 0;
	for (size_t i = 0; i < n; i++) c += v[i] & 1;
	free(v);
	return c;
}

static int lazy(void)
{
	size_t len = 4096 * PG;
	char *a = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (a == MAP_FAILED) FAIL("mmap");
	int r = resident(a, len);
	if (r != 0) FAIL("%d of 4096 untouched shared pages in memory", r);
	a[0] = 1; a[100 * PG] = 2; a[4095 * PG] = 3;
	if ((r = resident(a, len)) != 3) FAIL("%d pages in memory after touching 3", r);
	munmap(a, len);
	char *b = mmap(NULL, 64 * PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
	if (b == MAP_FAILED) FAIL("mmap populate");
	if ((r = resident(b, 64 * PG)) != 64) FAIL("MAP_POPULATE: %d of 64 pages in memory", r);
	munmap(b, 64 * PG);
	return 0;
}

static int forkshare(void)
{
	char *a = mmap(NULL, 64 * PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (a == MAP_FAILED) FAIL("mmap");
	a[0] = 7;   /* touched before the fork */
	int p1[2], p2[2];
	if (pipe(p1) || pipe(p2)) FAIL("pipe");
	pid_t c = fork();
	if (c == 0) {
		char z;
		a[40 * PG] = 0x40;                      /* untouched until now, by the child */
		if (write(p1[1], "x", 1) != 1) _exit(1);
		if (read(p2[0], &z, 1) != 1) _exit(1);
		_exit(a[50 * PG] == 0x50 && a[0] == 9 ? 0 : 2);   /* the parent's, after the fork */
	}
	char z;
	if (read(p1[0], &z, 1) != 1) FAIL("sync");
	if (a[40 * PG] != 0x40) FAIL("the child's store to an untouched page is not the parent's");
	a[50 * PG] = 0x50; a[0] = 9;
	if (write(p2[1], "x", 1) != 1) FAIL("sync");
	int st;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) FAIL("the parent's stores after the fork are not the child's (%d)", WEXITSTATUS(st));
	munmap(a, 64 * PG);
	return 0;
}

static int mremapshare(void)
{
	char *a = mmap(NULL, 4 * PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	char *dst = mmap(NULL, 4 * PG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (a == MAP_FAILED || dst == MAP_FAILED) FAIL("mmap");
	a[PG] = 1;
	int p1[2], p2[2];
	if (pipe(p1) || pipe(p2)) FAIL("pipe");
	pid_t c = fork();
	if (c == 0) {
		char z;
		if (write(p1[1], "x", 1) != 1) _exit(1);
		if (read(p2[0], &z, 1) != 1) _exit(1);
		_exit(a[PG] == 0x5a && a[3 * PG] == 0x5b ? 0 : 2);
	}
	char z;
	if (read(p1[0], &z, 1) != 1) FAIL("sync");
	char *n = mremap(a, 4 * PG, 4 * PG, MREMAP_MAYMOVE | MREMAP_FIXED, dst);
	if (n == MAP_FAILED) FAIL("mremap");
	n[PG] = 0x5a; n[3 * PG] = 0x5b;   /* a touched page and an untouched one, through the moved mapping */
	if (write(p2[1], "x", 1) != 1) FAIL("sync");
	int st;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) FAIL("after mremap moved it, the mapping no longer shares with the child");
	munmap(n, 4 * PG);
	return 0;
}

int main(void)
{
	PG = sysconf(_SC_PAGESIZE);
	if (lazy() || forkshare() || mremapshare()) return 1;
	puts("OK");
	return 0;
}
