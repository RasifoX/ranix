// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* st_blocks on tmpfs counts the pages the file holds, as Linux: a sparse memfd
 * shows only its written pages, a punched page comes off, and fstat, stat and
 * statx agree. Ranix derived it from the size everywhere (LTP fallocate04:
 * "not expected allocated size"). OK. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include "statx_compat.h"
#include <sys/syscall.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)
#define PG 4096

static long blocks_fd(int fd) { struct stat st; return fstat(fd, &st) ? -1 : (long)st.st_blocks; }

int main(void)
{
	int fd = (int)syscall(SYS_memfd_create, "blk", 0);
	char b[PG];
	memset(b, 'x', sizeof b);
	if (fd < 0 || pwrite(fd, b, 100, 0) != 100) FAIL("setup");
	if (blocks_fd(fd) != 8) FAIL("100 bytes: %ld blocks, want 8", blocks_fd(fd));
	/* pages 0, 1 and 5 of a 6-page file */
	if (pwrite(fd, b, PG, PG) != PG || pwrite(fd, b, PG, 5 * PG) != PG) FAIL("write");
	if (blocks_fd(fd) != 24) FAIL("sparse: %ld blocks, want 24", blocks_fd(fd));
	if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, PG, PG)) FAIL("punch");
	if (blocks_fd(fd) != 16) FAIL("punched: %ld blocks, want 16", blocks_fd(fd));
	char p[64];
	snprintf(p, sizeof p, "/proc/self/fd/%d", fd);
	struct stat st;
	if (stat(p, &st) || st.st_blocks != 16) FAIL("stat: %ld", (long)st.st_blocks);
	struct statx sx;
	if (statx(fd, "", AT_EMPTY_PATH, STATX_BLOCKS | STATX_MTIME, &sx) || sx.stx_blocks != 16) FAIL("statx: %llu", (unsigned long long)sx.stx_blocks);
	if (sx.stx_mtime.tv_sec == 0) FAIL("statx on the fd has no mtime");
	if (ftruncate(fd, 0) || blocks_fd(fd) != 0) FAIL("truncated: %ld", blocks_fd(fd));
	puts("OK");
	return 0;
}
