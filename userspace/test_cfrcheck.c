// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* copy_file_range's checks in Linux's order (LTP copy_file_range02): a
 * directory is EISDIR before its open mode is looked at (it was EBADF); two
 * opens of one file are one file, and overlapping ranges in it are EINVAL (ext2
 * gives each open its own inode, so the copy went ahead); offsets that would
 * wrap are EOVERFLOW (it said EFBIG); an immutable target is EPERM before
 * the source is read (its position moved on). argv[1]: a directory on the filesystem
 * to test. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/fs.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static long cfr(int in, off_t *oi, int out, off_t *oo, size_t len)
{
	long r = copy_file_range(in, oi, out, oo, len, 0);
	return r < 0 ? -errno : r;
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	char a[256];
	snprintf(a, sizeof a, "%s/cfrcheck.%d", dir, getpid());
	int src = open(a, O_CREAT | O_TRUNC | O_RDWR, 0644);
	if (src < 0 || write(src, "0123456789abcdef0123456789abcdef", 32) != 32) { puts("FAIL setup"); return 1; }
	close(src);
	src = open(a, O_RDONLY);
	int dup = open(a, O_WRONLY);   /* the same file, opened again */
	int d = open(dir, O_RDONLY | O_DIRECTORY);

	off_t o = 0;
	long r = cfr(src, NULL, d, &o, 32);
	CHECK(r == -EISDIR, "copy to a directory opened read-only: %ld, want -EISDIR", r);
	o = 0;
	r = cfr(src, NULL, dup, &o, 16);
	CHECK(r == -EINVAL, "overlapping copy within one file opened twice: %ld, want -EINVAL", r);
	o = 64;
	r = cfr(src, NULL, dup, &o, 16);
	CHECK(r == 16, "a copy within one file that does not overlap: %ld", r);
	o = INT64_MAX - 8;
	off_t io = 0;
	r = cfr(src, &io, dup, &o, SIZE_MAX);
	CHECK(r == -EOVERFLOW, "a length that wraps the offset: %ld, want -EOVERFLOW", r);

	/* a refused copy moves nothing: an immutable target is EPERM before the
	 * source is read, its position stays where it was */
	char im[256];
	snprintf(im, sizeof im, "%s/cfrcheck-im.%d", dir, getpid());
	int t = open(im, O_CREAT | O_TRUNC | O_RDWR, 0644);
	int fl = 0;
	if (t >= 0 && ioctl(t, FS_IOC_GETFLAGS, &fl) == 0) {
		fl |= FS_IMMUTABLE_FL;
		if (ioctl(t, FS_IOC_SETFLAGS, &fl) == 0) {
			lseek(src, 0, SEEK_SET);
			r = cfr(src, NULL, t, NULL, 16);
			CHECK(r == -EPERM, "copy to an immutable file: %ld, want -EPERM", r);
			off_t pos = lseek(src, 0, SEEK_CUR);
			CHECK(pos == 0, "the source moved to %ld on a refused copy", (long)pos);
			fl &= ~FS_IMMUTABLE_FL;
			ioctl(t, FS_IOC_SETFLAGS, &fl);
		}
	}
	if (t >= 0) close(t);
	unlink(im);
	close(src);
	close(dup);
	close(d);
	unlink(a);
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
