// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* lseek SEEK_DATA / SEEK_HOLE, as Linux: on a memfd (tmpfs) the holes are found
 * at page granularity (a punched page, a gap left by writing past EOF), EOF is
 * a hole, an offset at or past EOF is ENXIO; on a file elsewhere (the test's
 * own directory) the whole file is data and the hole is at EOF. Ranix said
 * EINVAL to both (LTP fallocate04, lseek tests). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#ifndef SEEK_DATA   /* musl before 1.2.4 does not name them (Linux 3.1 values) */
#define SEEK_DATA 3
#define SEEK_HOLE 4
#endif

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)
#define PG 4096

int main(void)
{
	int fd = (int)syscall(SYS_memfd_create, "sh", 0);
	char b[PG];
	memset(b, 'x', sizeof b);
	/* pages 0, 1 data; 2..4 never written; 5 data; size 6 pages */
	if (fd < 0 || pwrite(fd, b, PG, 0) != PG || pwrite(fd, b, PG, PG) != PG || pwrite(fd, b, PG, 5 * PG) != PG) FAIL("setup");
	off_t r;
	if ((r = lseek(fd, 0, SEEK_DATA)) != 0) FAIL("DATA 0 -> %ld", (long)r);
	if ((r = lseek(fd, 0, SEEK_HOLE)) != 2 * PG) FAIL("HOLE 0 -> %ld errno %d", (long)r, errno);
	if ((r = lseek(fd, 2 * PG + 10, SEEK_DATA)) != 5 * PG) FAIL("DATA in gap -> %ld", (long)r);
	if ((r = lseek(fd, 5 * PG + 7, SEEK_HOLE)) != 6 * PG) FAIL("HOLE in last -> %ld", (long)r);
	if ((r = lseek(fd, 3 * PG, SEEK_HOLE)) != 3 * PG) FAIL("HOLE in gap -> %ld", (long)r);
	if (lseek(fd, 6 * PG, SEEK_DATA) != -1 || errno != ENXIO) FAIL("DATA at EOF: errno %d", errno);
	if (lseek(fd, 6 * PG, SEEK_HOLE) != -1 || errno != ENXIO) FAIL("HOLE at EOF: errno %d", errno);
	if (fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, PG)) FAIL("punch");
	if ((r = lseek(fd, 0, SEEK_DATA)) != PG) FAIL("DATA after punch -> %ld", (long)r);
	if ((r = lseek(fd, 0, SEEK_HOLE)) != 0) FAIL("HOLE after punch -> %ld", (long)r);
	/* a large sparse memfd: found without walking every page */
	if (ftruncate(fd, 1LL << 40) || pwrite(fd, b, 1, (1LL << 39)) != 1) FAIL("sparse");
	if ((r = lseek(fd, 6 * PG, SEEK_DATA)) != (1LL << 39)) FAIL("DATA far -> %ld", (long)r);
	if ((r = lseek(fd, (1LL << 39), SEEK_HOLE)) != (1LL << 39) + PG) FAIL("HOLE far -> %ld", (long)r);
	close(fd);

	char path[] = "./seekhole.XXXXXX";
	int g = mkstemp(path);
	if (g < 0 || write(g, b, 100) != 100) FAIL("file");
	unlink(path);
	if (lseek(g, 10, SEEK_DATA) != 10 || lseek(g, 10, SEEK_HOLE) != 100) FAIL("file DATA/HOLE");
	if (lseek(g, 100, SEEK_DATA) != -1 || errno != ENXIO) FAIL("file DATA at EOF: errno %d", errno);
	puts("OK");
	return 0;
}
