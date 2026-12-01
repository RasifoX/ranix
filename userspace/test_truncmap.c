// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A file shrunk under a mapping that already touched its pages, as Linux
 * (truncate_pagecache): past the page holding the new end the next touch is
 * SIGBUS, and the rest of that page reads zeros, for ftruncate and for
 * open(O_TRUNC). Ranix left the old pages mapped and read the old data.
 * Usage: test_truncmap DIR. OK. */
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static sigjmp_buf env;
static void on_bus(int s) { (void)s; siglongjmp(env, 1); }
static int bus(volatile char *p) { if (sigsetjmp(env, 1) == 0) { (void)*p; return 0; } return 1; }

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

int main(int argc, char **argv)
{
	char path[256];
	snprintf(path, sizeof path, "%s/truncmap-file", argc > 1 ? argv[1] : "/tmp");
	long pg = sysconf(_SC_PAGESIZE);
	signal(SIGBUS, on_bus);
	for (int how = 0; how < 2; how++) {
		int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
		char buf[8192];
		memset(buf, 'x', sizeof buf);
		if (fd < 0 || write(fd, buf, 2 * pg) != 2 * pg) FAIL("setup");
		volatile char *a = mmap(NULL, 2 * pg, PROT_READ, MAP_SHARED, fd, 0);
		if (a == MAP_FAILED) FAIL("mmap");
		if (a[10] != 'x' || a[pg + 10] != 'x') FAIL("before: not the file's data");
		if (how == 0) { if (ftruncate(fd, 0)) FAIL("ftruncate"); }
		else { int t = open(path, O_RDWR | O_TRUNC); if (t < 0) FAIL("open O_TRUNC"); close(t); }
		if (!bus(a + pg + 10)) FAIL("%s: the second page still mapped after the file shrank", how ? "O_TRUNC" : "ftruncate");
		if (!bus(a + 10)) FAIL("%s: the first page still mapped after the file shrank to 0", how ? "O_TRUNC" : "ftruncate");
		munmap((void *)a, 2 * pg);
		close(fd);
	}
	/* shrink to half a page: that page stays, zeros after the end */
	int fd = open(path, O_RDWR | O_TRUNC);
	char buf[8192];
	memset(buf, 'y', sizeof buf);
	if (write(fd, buf, 2 * pg) != 2 * pg) FAIL("setup 2");
	volatile char *a = mmap(NULL, 2 * pg, PROT_READ, MAP_SHARED, fd, 0);
	(void)a[pg + 1];
	if (ftruncate(fd, pg / 2)) FAIL("ftruncate half");
	if (bus(a + 10) || a[10] != 'y') FAIL("half: the data before the end is gone");
	if (bus(a + pg / 2 + 10) || a[pg / 2 + 10] != 0) FAIL("half: the rest of the last page is not zeros");
	if (!bus(a + pg + 1)) FAIL("half: the page past the end still mapped");
	unlink(path);
	puts("OK");
	return 0;
}
