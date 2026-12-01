// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* readlinkat as Linux: with an empty path it reads the link the descriptor
 * names (opened O_PATH|O_NOFOLLOW), ENOENT when that is not a link; a file in
 * the middle of the path is ENOTDIR, not EACCES. Ranix said ENOENT for the
 * first and EACCES for the second (LTP readlinkat01, readlinkat02). The raw
 * syscall throughout. Usage: test_readlinkat2 DIR. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	char file[256], link[256], mid[300], b[64];
	snprintf(file, sizeof file, "%s/rla-file", dir);
	snprintf(link, sizeof link, "%s/rla-link", dir);
	snprintf(mid, sizeof mid, "%s/rla-file/x", dir);
	unlink(file); unlink(link);
	int f = open(file, O_CREAT | O_WRONLY, 0644);
	if (f < 0 || symlink("rla-file", link)) { puts("FAIL setup"); return 1; }
	int lf = open(link, O_PATH | O_NOFOLLOW);
	if (lf < 0) { puts("FAIL open O_PATH"); return 1; }
	memset(b, 0, sizeof b);
	long n = syscall(SYS_readlinkat, lf, "", b, sizeof b);
	if (n != 8 || strcmp(b, "rla-file")) { printf("FAIL readlinkat(link fd, \"\"): %ld [%s] errno %d\n", n, b, errno); return 1; }
	if (syscall(SYS_readlinkat, f, "", b, sizeof b) != -1 || errno != ENOENT) { printf("FAIL readlinkat(file fd, \"\"): errno %d, want ENOENT\n", errno); return 1; }
	if (syscall(SYS_readlinkat, AT_FDCWD, mid, b, sizeof b) != -1 || errno != ENOTDIR) { printf("FAIL a file in the path: errno %d, want ENOTDIR\n", errno); return 1; }
	if (syscall(SYS_readlinkat, AT_FDCWD, link, b, 0) != -1 || errno != EINVAL) { printf("FAIL bufsiz 0: errno %d, want EINVAL\n", errno); return 1; }
	close(lf); close(f); unlink(link); unlink(file);
	puts("OK");
	return 0;
}
