/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Who may read and change extended attributes, as Linux xattr_permission and
 * its capability rules, for the path and the fd forms alike. As nobody, on
 * root's files in /tmp:
 *   set/remove user.* on a 0644 file: EACCES (setxattr, removexattr, and
 *     fsetxattr, fremovexattr on a read-only fd: the fd's mode does not matter)
 *   get user.* on a 0600 file: EACCES (getxattr and fgetxattr)
 *   get trusted.*: ENODATA, and listxattr/flistxattr do not show it
 *   remove trusted.*: EPERM (path and fd)
 *   set trusted.* or security.* on its own file: EPERM (path and fd);
 *     user.* on its own file works (the control)
 * Root then still sees user.a and trusted.t as they were, and lists trusted.t.
 * Run as root. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>

#define F_PUB  "/tmp/xattrperm-pub"
#define F_PRIV "/tmp/xattrperm-priv"
#define F_MINE "/tmp/xattrperm-mine"

static int failed;

static void fail(const char *what, long r)
{
	printf("FAIL: %s: r=%ld errno=%d (%s)\n", what, r, errno, strerror(errno));
	fflush(stdout);
	failed = 1;
}

#define WANT(call, err, what) do { errno = 0; long r_ = (long)(call); \
	if (r_ != -1 || errno != (err)) fail(what, r_); } while (0)

static int mkfile(const char *p, mode_t m)
{
	unlink(p);
	int fd = open(p, O_CREAT | O_WRONLY | O_TRUNC, m);
	if (fd < 0) return -1;
	int ok = write(fd, "x", 1) == 1 && fchmod(fd, m) == 0;
	close(fd);
	return ok ? 0 : -1;
}

static int lists(const char *buf, long n, const char *name)
{
	for (long i = 0; i < n; i += (long)strlen(buf + i) + 1)
		if (!strcmp(buf + i, name)) return 1;
	return 0;
}

static void as_nobody(void)
{
	char buf[256];
	if (setgroups(0, NULL) || setgid(65534) || setuid(65534)) { fail("drop to nobody", -1); return; }
	WANT(setxattr(F_PUB, "user.a", "2", 1, 0), EACCES, "setxattr user.a on root's 0644 file");
	WANT(removexattr(F_PUB, "user.a"), EACCES, "removexattr user.a on root's 0644 file");
	int fd = open(F_PUB, O_RDONLY);
	if (fd < 0) { fail("open root's 0644 file", fd); return; }
	WANT(fsetxattr(fd, "user.a", "2", 1, 0), EACCES, "fsetxattr user.a on root's 0644 file");
	WANT(fremovexattr(fd, "user.a"), EACCES, "fremovexattr user.a on root's 0644 file");
	WANT(getxattr(F_PRIV, "user.a", buf, sizeof buf), EACCES, "getxattr user.a on root's 0600 file");
	WANT(getxattr(F_PUB, "trusted.t", buf, sizeof buf), ENODATA, "getxattr trusted.t");
	WANT(fgetxattr(fd, "trusted.t", buf, sizeof buf), ENODATA, "fgetxattr trusted.t");
	long n = listxattr(F_PUB, buf, sizeof buf);
	if (n < 0) fail("listxattr", n);
	else if (lists(buf, n, "trusted.t")) fail("listxattr shows trusted.t", n);
	else if (!lists(buf, n, "user.a")) fail("listxattr lost user.a", n);
	n = flistxattr(fd, buf, sizeof buf);
	if (n < 0) fail("flistxattr", n);
	else if (lists(buf, n, "trusted.t")) fail("flistxattr shows trusted.t", n);
	WANT(removexattr(F_PUB, "trusted.t"), EPERM, "removexattr trusted.t");
	WANT(fremovexattr(fd, "trusted.t"), EPERM, "fremovexattr trusted.t");
	close(fd);
	if (mkfile(F_MINE, 0644)) { fail("own file", -1); return; }
	int mfd = open(F_MINE, O_RDWR);
	if (mfd < 0) { fail("open own file", mfd); return; }
	WANT(setxattr(F_MINE, "trusted.x", "1", 1, 0), EPERM, "setxattr trusted.x on own file");
	WANT(fsetxattr(mfd, "trusted.x", "1", 1, 0), EPERM, "fsetxattr trusted.x on own file");
	WANT(fsetxattr(mfd, "security.x", "1", 1, 0), EPERM, "fsetxattr security.x on own file");
	if (setxattr(F_MINE, "user.ok", "1", 1, 0)) fail("setxattr user.ok on own file", -1);
	if (fsetxattr(mfd, "user.ok2", "1", 1, 0)) fail("fsetxattr user.ok2 on own file", -1);
	if (fremovexattr(mfd, "user.ok")) fail("fremovexattr user.ok on own file", -1);
	close(mfd);
	unlink(F_MINE);
}

int main(void)
{
	if (mkfile(F_PUB, 0644) || mkfile(F_PRIV, 0600)) { fail("setup", -1); goto out; }
	if (setxattr(F_PUB, "user.a", "1", 1, 0)) { fail("root setxattr user.a", -1); goto out; }
	if (setxattr(F_PRIV, "user.a", "1", 1, 0)) { fail("root setxattr user.a (0600)", -1); goto out; }
	if (setxattr(F_PUB, "trusted.t", "s", 1, 0)) { fail("root setxattr trusted.t", -1); goto out; }
	pid_t pid = fork();
	if (pid == 0) { as_nobody(); _exit(failed); }
	int st;
	if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st)) failed = 1;
	char v[64] = {0};
	if (getxattr(F_PUB, "user.a", v, sizeof v) != 1 || v[0] != '1') fail("user.a changed", -1);
	if (getxattr(F_PUB, "trusted.t", v, sizeof v) != 1 || v[0] != 's') fail("trusted.t changed", -1);
	long n = listxattr(F_PUB, v, sizeof v);
	if (n < 0 || !lists(v, n, "trusted.t")) fail("root's listxattr does not show trusted.t", n);
out:
	unlink(F_PUB); unlink(F_PRIV); unlink(F_MINE);
	puts(failed ? "FAIL" : "OK");
	return failed;
}
