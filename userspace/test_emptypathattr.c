// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* fchmodat2 and fchownat with AT_EMPTY_PATH and "" act on the file the
 * descriptor names, an O_PATH one too, as Linux; fchmod on O_PATH stays EBADF.
 * They went through fchmod/fchown, which refuse O_PATH (LTP fchmodat2_01:
 * EBADF). Usage: test_emptypathattr DIR. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef SYS_fchmodat2
#define SYS_fchmodat2 452
#endif

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	char d[256];
	struct stat st;
	snprintf(d, sizeof d, "%s/emptypath-dir", dir);
	rmdir(d);
	if (mkdir(d, 0700)) { puts("FAIL mkdir"); return 1; }
	int fd = open(d, O_PATH | O_DIRECTORY);
	if (fd < 0) { puts("FAIL open O_PATH"); return 1; }
	if (syscall(SYS_fchmodat2, fd, "", 0751, AT_EMPTY_PATH)) { printf("FAIL fchmodat2 O_PATH: errno %d\n", errno); return 1; }
	if (stat(d, &st) || (st.st_mode & 07777) != 0751) { puts("FAIL mode not set"); return 1; }
	if (fchownat(fd, "", getuid(), getgid(), AT_EMPTY_PATH)) { printf("FAIL fchownat O_PATH: errno %d\n", errno); return 1; }
	/* the raw call: musl's fchmod retries an EBADF through /proc/self/fd */
	if (syscall(SYS_fchmod, fd, 0700) == 0 || errno != EBADF) { puts("FAIL fchmod on O_PATH must be EBADF"); return 1; }
	close(fd);
	rmdir(d);
	puts("OK");
	return 0;
}
