// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* FICLONE and FICLONERANGE on files whose filesystem cannot share blocks:
 * EOPNOTSUPP, as Linux (it was ENOTTY; LTP ioctl_ficlone02), after Linux's
 * own checks: a bad source fd is EBADF, a directory EISDIR, a read-only
 * target EBADF, files on two mounts EXDEV. argv[1]: a directory on the
 * filesystem to test; argv[2], optional: a directory on another mount.
 * Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static int clone_err(int dst, int src) { return ioctl(dst, FICLONE, src) ? errno : 0; }

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	char a[256], b[256];
	snprintf(a, sizeof a, "%s/ficlone-a.%d", dir, getpid());
	snprintf(b, sizeof b, "%s/ficlone-b.%d", dir, getpid());
	int s = open(a, O_CREAT | O_TRUNC | O_RDWR, 0644), d = open(b, O_CREAT | O_TRUNC | O_RDWR, 0644);
	if (s < 0 || d < 0 || write(s, "data", 4) != 4) { puts("FAIL setup"); return 1; }
	int e = clone_err(d, s);
	CHECK(e == EOPNOTSUPP || e == 0, "FICLONE: %s, want EOPNOTSUPP (or a clone where blocks are shared)", strerror(e));
	struct file_clone_range r = { .src_fd = s, .src_offset = 0, .src_length = 4, .dest_offset = 0 };
	e = ioctl(d, FICLONERANGE, &r) ? errno : 0;
	CHECK(e == EOPNOTSUPP || e == 0, "FICLONERANGE: %s, want EOPNOTSUPP", strerror(e));
	CHECK(clone_err(d, 9999) == EBADF, "a source fd that is not open: not EBADF");
	int dd = open(dir, O_RDONLY | O_DIRECTORY);
	e = clone_err(d, dd);
	CHECK(e == EISDIR, "a directory as the source: %s, want EISDIR", strerror(e));
	int ro = open(b, O_RDONLY);
	e = clone_err(ro, s);
	CHECK(e == EBADF, "a read-only target: %s, want EBADF", strerror(e));
	if (argc > 2) {
		char c[256];
		snprintf(c, sizeof c, "%s/ficlone-c.%d", argv[2], getpid());
		int o = open(c, O_CREAT | O_TRUNC | O_RDWR, 0644);
		e = clone_err(o, s);
		CHECK(e == EXDEV, "files on two mounts: %s, want EXDEV", strerror(e));
		close(o);
		unlink(c);
	}
	close(ro); close(dd); close(s); close(d);
	unlink(a); unlink(b);
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
