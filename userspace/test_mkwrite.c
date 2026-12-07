// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* test_mkwrite DEV DIR OFFSET: on an ext2 with blocks smaller than a page
 * (mounted from DEV at DIR with offset=OFFSET), a shared mapping is a copy of
 * the file; a store that needs blocks the full disk does not have must be the
 * storer's SIGBUS, as Linux's page_mkwrite, not data lost at write-back.
 * (A) a store into a hole of a sparse file; (B) LTP mmap16's case, a store
 * past the old end of the first page after ftruncate made the file longer.
 * With room again the same store lands and reaches the file. Ranix gave no
 * signal and the bytes vanished. Prints OK last. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)
#define PG 4096

static char dir[256], filler[300];

static int fill(void)
{
	int fd = open(filler, O_CREAT | O_WRONLY | O_TRUNC, 0600);
	if (fd < 0) return -1;
	char b[1024];
	memset(b, 'f', sizeof b);
	while (write(fd, b, sizeof b) == (ssize_t)sizeof b) {}
	int e = errno;
	fsync(fd);
	close(fd);
	return e == ENOSPC ? 0 : -1;
}

/* In a child: store c at m[at]; its end: 0 survived, else the signal */
static int store(char *m, long at, char c)
{
	pid_t p = fork();
	if (!p) { m[at] = c; msync(m, PG * 2, MS_SYNC); _exit(0); }
	int st;
	waitpid(p, &st, 0);
	return WIFSIGNALED(st) ? WTERMSIG(st) : 0;
}

static int byte_at(const char *path, long at)
{
	int fd = open(path, O_RDONLY);
	char c = 0;
	if (fd < 0 || pread(fd, &c, 1, at) != 1) c = -1;
	if (fd >= 0) close(fd);
	return c;
}

static int case_hole(void)
{
	char path[300];
	snprintf(path, sizeof path, "%s/mkw-a", dir);
	int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0600);
	if (fd < 0 || ftruncate(fd, PG * 2)) FAIL("A: sparse file");
	char *m = mmap(NULL, PG * 2, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) FAIL("A: mmap");
	if (fill()) FAIL("A: filling the disk");
	int s = store(m, PG + 10, 'A');
	if (s != SIGBUS) FAIL("A: store into a hole on a full disk: %s", s ? strsignal(s) : "no signal (data lost)");
	unlink(filler);
	sync();
	if ((s = store(m, PG + 10, 'A'))) FAIL("A: store with room: %s", strsignal(s));
	munmap(m, PG * 2);
	close(fd);
	if (byte_at(path, PG + 10) != 'A') FAIL("A: the store did not reach the file");
	unlink(path);
	return 0;
}

static int case_extended(void)
{
	char path[300];
	snprintf(path, sizeof path, "%s/mkw-b", dir);
	int fd = open(path, O_CREAT | O_RDWR | O_TRUNC, 0600);
	char b[1024];
	memset(b, 'a', sizeof b);
	if (fd < 0 || write(fd, b, sizeof b) != (ssize_t)sizeof b) FAIL("B: file of one block");
	char *m = mmap(NULL, PG * 2, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) FAIL("B: mmap");
	m[0] = 'a';                         /* the page goes writable with one block in the file */
	if (ftruncate(fd, PG * 2)) FAIL("B: ftruncate up");
	if (fill()) FAIL("B: filling the disk");
	int s = store(m, 2048, 'B');
	if (s != SIGBUS) FAIL("B: store past the old end on a full disk: %s", s ? strsignal(s) : "no signal (data lost)");
	unlink(filler);
	sync();
	if ((s = store(m, 2048, 'B'))) FAIL("B: store with room: %s", strsignal(s));
	munmap(m, PG * 2);
	close(fd);
	if (byte_at(path, 2048) != 'B') FAIL("B: the store did not reach the file");
	unlink(path);
	return 0;
}

int main(int argc, char **argv)
{
	if (argc < 4) { puts("FAIL usage: test_mkwrite DEV DIR OFFSET"); return 1; }
	snprintf(dir, sizeof dir, "%s", argv[2]);
	snprintf(filler, sizeof filler, "%s/mkw-fill", dir);
	char opt[64];
	snprintf(opt, sizeof opt, "offset=%s", argv[3]);
	mkdir(dir, 0755);
	if (mount(argv[1], dir, "ext2", 0, strcmp(argv[3], "0") ? opt : NULL)) FAIL("mount: %s", strerror(errno));
	int r = case_hole();
	if (!r) r = case_extended();
	unlink(filler);
	if (umount(dir)) FAIL("umount: %s", strerror(errno));
	if (!r) puts("OK");
	return r;
}
