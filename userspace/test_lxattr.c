/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The l*xattr calls act on a symlink itself, never on what it points to.
 * Python's shutil.copytree(symlinks=True) copies a link's xattrs with
 * llistxattr: when that followed the link, every dangling link (and an
 * Arch or Debian root is full of them) failed the copy with ENOENT.
 *
 * As on Linux:
 *   llistxattr on a dangling link: succeeds, no user.* names
 *   llistxattr on a link to a file with user.a: does not see user.a,
 *     while listxattr through the same link does
 *   lgetxattr user.* on a link: ENODATA; lsetxattr/lremovexattr user.*: EPERM
 *     (user attributes live only on regular files and directories)
 * Prints OK or a FAIL line. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/xattr.h>

#define DIR_  "/tmp/lxattr"
#define FILE_ DIR_ "/f"
#define LINK  DIR_ "/to-f"
#define DANG  DIR_ "/dangling"

static int failed;

static void fail(const char *what, long r)
{
	printf("FAIL: %s: r=%ld errno=%d (%s)\n", what, r, errno, strerror(errno));
	failed = 1;
}

static int has_name(const char *list, long n, const char *name)
{
	for (long i = 0; i < n; i += (long)strlen(list + i) + 1)
		if (!strcmp(list + i, name)) return 1;
	return 0;
}

int main(void)
{
	char buf[256];
	long r;

	unlink(LINK); unlink(DANG); unlink(FILE_); rmdir(DIR_);
	if (mkdir(DIR_, 0755) && errno != EEXIST) { fail("mkdir", -1); goto out; }
	int fd = open(FILE_, O_CREAT | O_WRONLY | O_TRUNC, 0644);
	if (fd < 0) { fail("create", fd); goto out; }
	close(fd);
	if (setxattr(FILE_, "user.a", "1", 1, 0)) { fail("setxattr file", -1); goto out; }
	if (symlink(FILE_, LINK) || symlink(DIR_ "/nowhere", DANG)) { fail("symlink", -1); goto out; }

	errno = 0;
	r = llistxattr(DANG, buf, sizeof(buf));
	if (r < 0 || has_name(buf, r, "user.a")) fail("llistxattr dangling", r);
	r = llistxattr(DANG, NULL, 0);
	if (r < 0) fail("llistxattr dangling size query", r);

	errno = 0;
	r = llistxattr(LINK, buf, sizeof(buf));
	if (r < 0 || has_name(buf, r, "user.a")) fail("llistxattr link saw the target's user.a", r);
	r = listxattr(LINK, buf, sizeof(buf));
	if (r < 0 || !has_name(buf, r, "user.a")) fail("listxattr through link lost user.a", r);

	errno = 0;
	r = lgetxattr(LINK, "user.a", buf, sizeof(buf));
	if (r != -1 || errno != ENODATA) fail("lgetxattr link user.a", r);
	r = getxattr(LINK, "user.a", buf, sizeof(buf));
	if (r != 1 || buf[0] != '1') fail("getxattr through link", r);

	errno = 0;
	r = lsetxattr(DANG, "user.b", "2", 1, 0);
	if (r != -1 || errno != EPERM) fail("lsetxattr dangling user.b", r);
	errno = 0;
	r = lremovexattr(LINK, "user.a");
	if (r != -1 || errno != EPERM) fail("lremovexattr link user.a", r);
	r = getxattr(FILE_, "user.a", buf, sizeof(buf));
	if (r != 1) fail("lremovexattr reached the target", r);

out:
	unlink(LINK); unlink(DANG); unlink(FILE_); rmdir(DIR_);
	printf(failed ? "FAIL\n" : "OK\n");
	return failed;
}
