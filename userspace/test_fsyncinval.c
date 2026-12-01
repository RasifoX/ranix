// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* fsync and sync_file_range as Linux: fsync of a pipe or socket is EINVAL, of
 * a regular file or directory 0; sync_file_range of a pipe is ESPIPE, unknown
 * flags or a negative offset or length EINVAL, a regular file 0. Ranix said 0
 * to every open fd (LTP fsync03, sync_file_range01). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

int main(void)
{
	int p[2], s = socket(AF_UNIX, SOCK_STREAM, 0);
	char path[] = "/tmp/fs.XXXXXX";
	int f = mkstemp(path), d = open("/tmp", O_RDONLY | O_DIRECTORY);
	if (pipe(p) || s < 0 || f < 0 || d < 0 || write(f, "x", 1) != 1) FAIL("setup");
	unlink(path);
	if (fsync(p[1]) != -1 || errno != EINVAL) FAIL("fsync pipe: errno %d", errno);
	if (fsync(s) != -1 || errno != EINVAL) FAIL("fsync socket: errno %d", errno);
	if (fsync(f) || fdatasync(f)) FAIL("fsync file: errno %d", errno);
	if (fsync(d)) FAIL("fsync directory: errno %d", errno);
	if (sync_file_range(p[0], 0, 1, SYNC_FILE_RANGE_WRITE) != -1 || errno != ESPIPE) FAIL("sync_file_range pipe: errno %d", errno);
	if (sync_file_range(f, 0, 1, 8) != -1 || errno != EINVAL) FAIL("unknown flag: errno %d", errno);
	if (sync_file_range(f, -1, 1, SYNC_FILE_RANGE_WRITE) != -1 || errno != EINVAL) FAIL("offset -1: errno %d", errno);
	if (sync_file_range(f, 0, -1, SYNC_FILE_RANGE_WRITE) != -1 || errno != EINVAL) FAIL("length -1: errno %d", errno);
	if (sync_file_range(f, 0, 1, SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER)) FAIL("file: errno %d", errno);
	if (sync_file_range(-1, 0, 1, SYNC_FILE_RANGE_WRITE) != -1 || errno != EBADF) FAIL("bad fd: errno %d", errno);
	puts("OK");
	return 0;
}
