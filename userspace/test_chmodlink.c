// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A symlink's own mode cannot change, as Linux since 6.6: chmod through the
 * /proc/self/fd of an O_PATH|O_NOFOLLOW descriptor of the link is EOPNOTSUPP,
 * and neither the link nor its target changes. Ranix said EPERM (LTP chmod09).
 * Usage: test_chmodlink DIR (as root). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	char f[256], l[256], p[64];
	struct stat st;
	snprintf(f, sizeof f, "%s/chmodlink-file", dir);
	snprintf(l, sizeof l, "%s/chmodlink-link", dir);
	unlink(f); unlink(l);
	int fd = open(f, O_CREAT | O_WRONLY, 0644);
	if (fd < 0 || symlink("chmodlink-file", l)) { puts("FAIL setup"); return 1; }
	close(fd);
	int lf = open(l, O_PATH | O_NOFOLLOW);
	if (lf < 0) { puts("FAIL O_PATH"); return 1; }
	snprintf(p, sizeof p, "/proc/self/fd/%d", lf);
	if (chmod(p, 0) != -1 || errno != EOPNOTSUPP) { printf("FAIL chmod of the link through its fd: errno %d, want EOPNOTSUPP\n", errno); return 1; }
	if (stat(f, &st) || (st.st_mode & 07777) != 0644) { printf("FAIL the target changed: %04o\n", (unsigned)(st.st_mode & 07777)); return 1; }
	close(lf); unlink(l); unlink(f);
	puts("OK");
	return 0;
}
