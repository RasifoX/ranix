/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What stands at an address changes while the CPU still has the page before it
 * at hand: given back, mapped over, moved onto, copied on a write, closed and
 * opened again, mapped where a moment ago there was nothing. The next access
 * sees the new page, for a single page and for a run of them, and the pages a
 * file fault maps around the touched one hold the file's own bytes. Each
 * failure on a line, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define PG 4096UL
#define MAXPG 40

static int fails, pfd[2], fd;
#define CHECK(c, ...) do { if (!(c)) { int e_ = errno; printf("FAIL: "); printf(__VA_ARGS__); \
	printf(" (errno %d)\n", e_); fails++; } } while (0)

static int get(const volatile char *p)            /* the byte as the kernel reads it; -1: EFAULT */
{
	unsigned char c;
	if (write(pfd[1], (const void *)p, 1) != 1) return -1;
	return read(pfd[0], &c, 1) == 1 ? c : -2;
}

static int put(volatile char *p, char v)          /* a store by the kernel; -1: EFAULT */
{
	char c = v, d;
	if (write(pfd[1], &c, 1) != 1) return -2;
	if (read(pfd[0], (void *)p, 1) == 1) return 0;
	return read(pfd[0], &d, 1) == 1 ? -1 : -2;    /* the byte is still in the pipe */
}

static char *anon(void *at, int n)
{
	char *m = mmap(at, (size_t)n * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | (at ? MAP_FIXED : 0), -1, 0);
	if (m == MAP_FAILED) { puts("FAIL: mmap"); exit(1); }
	return m;
}

static void fill(volatile char *m, int n, int v) { for (int i = 0; i < n; i++) m[(size_t)i * PG + 7] = (char)(v + i); }

/* user mode and the kernel see v, v + step, ... in the n pages */
static void want(const volatile char *m, int n, int v, int step, const char *what)
{
	for (int i = 0; i < n; i++) {
		int is = (unsigned char)m[(size_t)i * PG + 7], k = get(m + (size_t)i * PG + 7), w = (v + i * step) & 0xff;
		if (is != w || k != w) { CHECK(0, "%s: page %d of %d holds %x, the kernel reads %x, not %x", what, i, n, is, k, w); return; }
	}
}

static void replaced(int n)
{
	size_t len = (size_t)n * PG;
	volatile char *m = anon(NULL, n);
	fill(m, n, 1);
	CHECK(madvise((void *)m, len, MADV_DONTNEED) == 0, "madvise");
	want(m, n, 0, 0, "given back");
	fill(m, n, 2);
	anon((void *)m, n);
	want(m, n, 0, 0, "mapped over with new memory");
	fill(m, n, 3);
	CHECK(mmap((void *)m, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd, 0) == (void *)m, "mmap of the file");
	want(m, n, 'a', 1, "mapped over with a file");
	fill(m, n, 100);                              /* read first, now written: copies */
	want(m, n, 100, 1, "a private file page after a write");
	char c = 0;
	CHECK(pread(fd, &c, 1, 7) == 1 && c == 'a', "the file kept its byte");
	volatile char *o = anon(NULL, n);
	fill(o, n, 50);
	CHECK(mremap((void *)o, len, len, MREMAP_MAYMOVE | MREMAP_FIXED, (void *)m) == (void *)m, "mremap");
	want(m, n, 50, 1, "moved onto");
	CHECK(get(o + 7) == -1, "the place it moved from still reads");
	anon((void *)o, n);                           /* where there was nothing */
	want(o, n, 0, 0, "mapped into the empty place");
	fill(o, n, 60);
	want(o, n, 60, 1, "written there");
	CHECK(munmap((void *)o, len) == 0 && get(o + 7) == -1, "unmapped");
	munmap((void *)m, len);
}

static void closed(int n)
{
	size_t len = (size_t)n * PG;
	volatile char *m = anon(NULL, n);
	fill(m, n, 9);
	CHECK(mprotect((void *)m, len, PROT_READ) == 0, "mprotect read-only");
	want(m, n, 9, 1, "read-only");
	for (int i = 0; i < n; i++) CHECK(put(m + (size_t)i * PG + 7, 1) == -1, "page %d of %d took a store while read-only", i, n);
	CHECK(mprotect((void *)m, len, PROT_READ | PROT_WRITE) == 0, "mprotect read-write");
	want(m, n, 9, 1, "after read-only");
	fill(m, n, 30);
	want(m, n, 30, 1, "written again");
	munmap((void *)m, len);
}

static void copied(int n)
{
	volatile char *m = anon(NULL, n);
	int go[2];
	char x = 0;
	fill(m, n, 70);
	CHECK(pipe(go) == 0, "pipe");
	fflush(stdout);
	pid_t c = fork();
	if (c == 0) {
		int was = fails;
		if (read(go[0], &x, 1) != 1) _exit(9);
		want(m, n, 70, 1, "the child's page after the parent wrote");
		fill(m, n, 90);
		want(m, n, 90, 1, "the child's own write");
		fflush(stdout);
		_exit(fails != was);
	}
	fill(m, n, 80);
	want(m, n, 80, 1, "the parent's write after a fork");
	int s = 0;
	CHECK(write(go[1], "x", 1) == 1 && waitpid(c, &s, 0) == c && s == 0, "the child, status %x", s);
	want(m, n, 80, 1, "the parent's page after the child wrote");
	munmap((void *)m, (size_t)n * PG);
}

/* one touch maps the file's pages around it too: each its own, and they go with a truncate */
static void around(int shared)
{
	const volatile unsigned char *m = mmap(NULL, MAXPG * PG, PROT_READ, shared ? MAP_SHARED : MAP_PRIVATE, fd, 0);
	CHECK(m != MAP_FAILED, "mmap of the file");
	for (int at = 5; at < MAXPG; at += 13) CHECK(m[(size_t)at * PG + 7] == 'a' + at, "file page %d", at);
	want((const volatile char *)m, MAXPG, 'a', 1, "the file, shared or private");
	char c = 'Z';
	CHECK(pwrite(fd, &c, 1, 21 * PG + 7) == 1 && m[21 * PG + 7] == 'Z', "a write(2) shows in the mapping");
	CHECK(ftruncate(fd, 21 * PG) == 0 && get((const volatile char *)m + 21 * PG + 7) == -1 &&
	      get((const volatile char *)m + 20 * PG + 7) == 'a' + 20, "a page past the new end");
	munmap((void *)m, MAXPG * PG);
}

static void write_file(void)
{
	char b[PG];
	for (int i = 0; i < MAXPG; i++) { memset(b, 'a' + i, sizeof b); if (pwrite(fd, b, sizeof b, (off_t)i * PG) != (ssize_t)sizeof b) puts("FAIL: pwrite"); }
}

int main(void)
{
	char name[] = "/tmp/ptereplace.XXXXXX";
	fd = mkstemp(name);
	if (fd < 0 || pipe(pfd)) { puts("FAIL: setup"); return 1; }
	unlink(name);
	for (int turn = 0; turn < 3; turn++)
		for (int n = 1; n <= MAXPG; n = n == 1 ? 17 : n + 23) {
			write_file();
			replaced(n);
			closed(n);
			copied(n);
			around(turn & 1);
		}
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
