/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A file mapping's pages come in when touched, as on Linux: mapping a file
 * costs nothing up front. Every page was fetched at mmap time, so a 2 GB
 * sparse file could not be mapped in 2 GB of RAM (ENOMEM; CPython's test_mmap
 * test_around_2GB). Here: a 5 GB sparse file on an ext2 with 4 KB blocks,
 * mapped whole on a machine with far less RAM. Its first and last pages and a
 * hole read right; a private write stays out of the file, a shared one reaches
 * it; munmap and mprotect of the middle leave the rest reading from the right
 * offsets; a forked child reads it too. Usage: test_mmaplazy DIR. Prints OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define SZ (5LL << 30)
#define GB (1LL << 30)

int main(int argc, char **argv)
{
	if (argc < 2) { puts("FAIL usage: test_mmaplazy DIR"); return 2; }
	char path[256];
	snprintf(path, sizeof path, "%s/mmaplazy", argv[1]);
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) { printf("FAIL open: %s\n", strerror(errno)); return 1; }
	const char *bad = NULL;
	if (pwrite(fd, "HEAD", 4, 0) != 4 || pwrite(fd, "TAIL", 4, SZ - 4) != 4) { bad = "pwrite"; goto out; }

	char *m = mmap(NULL, SZ, PROT_READ, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) { printf("FAIL mmap 5 GB: %s\n", strerror(errno)); unlink(path); return 1; }
	if (memcmp(m, "HEAD", 4) || memcmp(m + SZ - 4, "TAIL", 4)) { bad = "head or tail wrong"; goto out; }
	if (m[3 * GB] != 0) { bad = "a hole not zero"; goto out; }

	/* the middle goes; the parts around it still read from their own offsets */
	if (munmap(m + GB, GB)) { bad = "munmap of the middle"; goto out; }
	if (mprotect(m + 2 * GB, GB, PROT_NONE)) { bad = "mprotect of the middle"; goto out; }
	if (memcmp(m + SZ - 4, "TAIL", 4) || memcmp(m, "HEAD", 4)) { bad = "split pieces read the wrong offset"; goto out; }

	pid_t c = fork();
	if (c == 0) _exit(memcmp(m + SZ - 4, "TAIL", 4) == 0 ? 0 : 1);
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { bad = "child could not read the mapping"; goto out; }
	munmap(m, GB);
	munmap(m + 2 * GB, SZ - 2 * GB);

	/* private: a write stays in the copy. MAP_NORESERVE: a private writable
	 * mapping past RAM and swap is ENOMEM under overcommit_memory 0, on Linux
	 * as here; this is about pages coming in lazily, not about that */
	char *pv = mmap(NULL, SZ, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_NORESERVE, fd, 0);
	if (pv == MAP_FAILED) { bad = "private mmap"; goto out; }
	memcpy(pv + 4 * GB, "PRIV", 4);
	char b[4] = {0};
	if (memcmp(pv + 4 * GB, "PRIV", 4)) bad = "private write lost";
	else if (pread(fd, b, 4, 4 * GB) != 4 || memcmp(b, "\0\0\0\0", 4)) bad = "private write reached the file";
	else if (memcmp(pv + SZ - 4, "TAIL", 4)) bad = "private tail wrong";
	munmap(pv, SZ);
	if (bad) goto out;

	/* shared and writable: a store reaches the file */
	char *sw = mmap(NULL, 3 * 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 4096);
	if (sw == MAP_FAILED) { bad = "shared writable mmap"; goto out; }
	memcpy(sw + 4096, "SHRD", 4);
	msync(sw, 3 * 4096, MS_SYNC);
	munmap(sw, 3 * 4096);
	if (pread(fd, b, 4, 8192) != 4 || memcmp(b, "SHRD", 4)) bad = "shared write did not reach the file";
out:
	close(fd);
	unlink(path);
	if (bad) { printf("FAIL %s\n", bad); return 1; }
	puts("OK");
	return 0;
}
