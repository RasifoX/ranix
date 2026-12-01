// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* readahead works on a regular file and refuses what has no page cache, as
 * Linux: a directory, a pipe, a socket, an eventfd are EINVAL (a pipe's write
 * end, not open for reading, EBADF), a bad fd EBADF; an io_uring fd has no
 * file type. Ranix said yes to all, and typed io_uring a regular file (LTP
 * readahead01). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <string.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static int refused(int fd) { return readahead(fd, 0, 4096) == -1 && (errno == EINVAL || errno == EBADF || errno == ESPIPE); }

int main(void)
{
	char path[] = "/tmp/ra.XXXXXX";
	int f = mkstemp(path);
	if (f < 0 || write(f, "data", 4) != 4) FAIL("file");
	unlink(path);
	if (readahead(f, 0, 4096)) FAIL("regular file: errno %d", errno);
	if (readahead(-1, 0, 4096) != -1 || errno != EBADF) FAIL("fd -1: errno %d", errno);
	int d = open("/", O_RDONLY | O_DIRECTORY), p[2], s[2], e = eventfd(0, 0);
	if (pipe(p) || socketpair(AF_UNIX, SOCK_STREAM, 0, s)) FAIL("setup");
	if (readahead(d, 0, 4096) != -1 || errno != EINVAL) FAIL("directory: errno %d", errno);
	if (!refused(p[0]) || !refused(p[1])) FAIL("pipe: errno %d", errno);
	if (!refused(s[0])) FAIL("socket: errno %d", errno);
	if (!refused(e)) FAIL("eventfd: errno %d", errno);
	char params[120];
	memset(params, 0, sizeof params);
	int u = (int)syscall(SYS_io_uring_setup, 4, params);
	if (u >= 0) {
		struct stat st;
		if (fstat(u, &st) || (st.st_mode & S_IFMT)) FAIL("io_uring fd type %o", st.st_mode & S_IFMT);
		if (!refused(u)) FAIL("io_uring: errno %d", errno);
	}
	puts("OK");
	return 0;
}
