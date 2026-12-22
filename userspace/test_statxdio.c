// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* statx STATX_DIOALIGN of a regular file on a disk (the argument is a directory
 * there): its O_DIRECT alignments, the disk's own, as Linux's ext4 and xfs say;
 * only when asked, and not for a directory. O_DIRECT I/O so aligned works.
 * Ranix answered for the disk's node alone (LTP statx10 skipped itself). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define DIOALIGN 0x2000
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static int dio(const char *p, unsigned mask, uint32_t *mem, uint32_t *off)   /* 1: answered */
{
	uint32_t b[64] = { 0 };   /* struct statx, 256 bytes */
	if (syscall(SYS_statx, AT_FDCWD, p, 0, mask, b)) return -1;
	*mem = b[0x98 / 4];
	*off = b[0x9c / 4];
	return (b[0] & DIOALIGN) != 0;
}

int main(int argc, char **argv)
{
	struct stat st;
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	char f[128];
	uint32_t mem = 0, off = 0;
	if (stat(dir, &st) || !major(st.st_dev)) { puts("OK"); return 0; }   /* no disk behind it */
	snprintf(f, sizeof f, "%s/statxdio.tmp", dir);
	int fd = open(f, O_CREAT | O_TRUNC | O_RDWR | O_DIRECT, 0600);
	if (fd < 0) FAIL("open O_DIRECT: %s", strerror(errno));
	if (dio(f, DIOALIGN, &mem, &off) != 1) FAIL("not answered for a file");
	if (mem < 4 || (mem & (mem - 1)) || off < 512 || (off & (off - 1))) FAIL("memory %u, offset %u", mem, off);
	char *b;
	if (posix_memalign((void **)&b, off > mem ? off : mem, 2 * off)) FAIL("memalign");
	memset(b, 'd', 2 * off);
	if (write(fd, b, 2 * off) != (ssize_t)(2 * off) || pread(fd, b, off, off) != (ssize_t)off || b[0] != 'd') FAIL("O_DIRECT I/O so aligned: %s", strerror(errno));
	close(fd);
	if (dio(f, 0x7ff, &mem, &off) != 0 || mem || off) FAIL("answered without being asked: %u %u", mem, off);
	if (dio(dir, DIOALIGN, &mem, &off) != 0) FAIL("answered for a directory");
	unlink(f);
	puts("OK");
	return 0;
}
