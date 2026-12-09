/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A private mapping of a file with no page cache of its own (tmpfs, ramfs,
 * ext2 with 1 KB blocks) reads each page in when touched, as on Linux. It read
 * the whole file into fresh pages at mmap time: 1 GB of a sparse tmpfs file
 * could not be mapped privately in 2 GB of RAM. Here a 3 GB sparse file in DIR
 * is mapped privately on a machine with far less RAM: head, tail and a hole
 * read right, a write stays out of the file, munmap of the middle leaves the
 * rest at its own offsets, and a forked child reads its own copy. Usage:
 * test_mmaplazycopy DIR. Prints OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define GB (1LL << 30)
#define SZ (3 * GB)

int main(int argc, char **argv)
{
	if (argc < 2) { puts("FAIL usage: test_mmaplazycopy DIR"); return 2; }
	char path[256];
	snprintf(path, sizeof path, "%s/mmaplazycopy", argv[1]);
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) { printf("FAIL open: %s\n", strerror(errno)); return 1; }
	const char *bad = NULL;
	char *m = MAP_FAILED;
	if (pwrite(fd, "HEAD", 4, 0) != 4 || pwrite(fd, "TAIL", 4, SZ - 4) != 4) { bad = "pwrite"; goto out; }
	/* MAP_NORESERVE: past RAM and swap a private writable mapping is ENOMEM
	 * under overcommit_memory 0 (Linux too); laziness is what is tested */
	m = mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_NORESERVE, fd, 0);
	if (m == MAP_FAILED) { printf("FAIL private mmap 3 GB: %s\n", strerror(errno)); unlink(path); return 1; }
	if (memcmp(m, "HEAD", 4) || memcmp(m + SZ - 4, "TAIL", 4)) { bad = "head or tail wrong"; goto out; }
	if (m[GB + 4096] != 0) { bad = "a hole not zero"; goto out; }
	memcpy(m, "MINE", 4);
	char b[4];
	if (pread(fd, b, 4, 0) != 4 || memcmp(b, "HEAD", 4)) { bad = "a private write reached the file"; goto out; }
	if (munmap(m + GB, GB)) { bad = "munmap of the middle"; goto out; }
	if (memcmp(m + SZ - 4, "TAIL", 4) || memcmp(m, "MINE", 4)) { bad = "pieces read the wrong offset"; goto out; }
	pid_t c = fork();
	if (c == 0) {
		int ok = memcmp(m, "MINE", 4) == 0 && memcmp(m + SZ - 4, "TAIL", 4) == 0;
		memcpy(m + 2 * GB, "KIDS", 4);
		_exit(ok ? 0 : 1);
	}
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { bad = "child could not read its copy"; goto out; }
	if (m[2 * GB] != 0) { bad = "the child's write reached the parent"; goto out; }
out:
	if (m != MAP_FAILED) { munmap(m, GB); munmap(m + 2 * GB, GB); }
	close(fd);
	unlink(path);
	if (bad) { printf("FAIL %s\n", bad); return 1; }
	puts("OK");
	return 0;
}
