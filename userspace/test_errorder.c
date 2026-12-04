// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Which error Linux reports first, from the LTP survey of 12-04: chroot of a
 * directory one may not search is EACCES before the EPERM of the missing
 * capability (chroot04), and of a missing one ENOENT; the fchmod and fchown
 * system calls on an O_PATH descriptor are EBADF (open13 fails under musl,
 * whose fchmod retries through /proc/self/fd); the xattr calls give
 * the path's own error, EFAULT for a bad pointer and ENAMETOOLONG for a long
 * name (lgetxattr02, listxattr02: ENOENT); fstatat with an unknown flag is
 * EINVAL (fstatat01: taken). Runs unprivileged (drops to
 * nobody when root). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)
#define WANT(call, e, what) do { errno = 0; long r_ = (long)(call); \
	if (r_ != -1 || errno != (e)) FAIL("%s: %s, Linux %s", what, r_ != -1 ? "taken" : strerror(errno), strerror(e)); } while (0)

static int run(void)
{
	char d[64], f[80];
	snprintf(d, sizeof d, "/tmp/errorder.%d", (int)getpid());
	snprintf(f, sizeof f, "%s/f", d);
	if (mkdir(d, 0700)) FAIL("mkdir: %s", strerror(errno));
	int fd = open(f, O_CREAT | O_WRONLY, 0600);
	if (fd < 0) FAIL("create: %s", strerror(errno));
	close(fd);

	chmod(d, 0600);   /* no search */
	WANT(chroot(d), EACCES, "chroot of an unsearchable directory");
	chmod(d, 0700);
	WANT(chroot("/tmp/errorder.none"), ENOENT, "chroot of a missing directory");
	WANT(chroot(d), EPERM, "chroot without CAP_SYS_CHROOT");

	int p = open(f, O_PATH);
	if (p < 0) FAIL("O_PATH open: %s", strerror(errno));
	WANT(syscall(SYS_fchmod, p, 0644), EBADF, "fchmod of an O_PATH fd");
	WANT(syscall(SYS_fchown, p, -1, -1), EBADF, "fchown of an O_PATH fd");
	close(p);

	char v[16], longname[5000];
	memset(longname, 'a', sizeof longname - 1);
	longname[sizeof longname - 1] = 0;
	WANT(lgetxattr((const char *)8, "user.x", v, sizeof v), EFAULT, "lgetxattr with a bad path pointer");
	WANT(listxattr(longname, v, sizeof v), ENAMETOOLONG, "listxattr of a too long name");
	WANT(getxattr("/tmp/errorder.none", "user.x", v, sizeof v), ENOENT, "getxattr of a missing file");

	struct stat sb;
	WANT(fstatat(AT_FDCWD, d, &sb, 9999), EINVAL, "fstatat with flags 9999");

	unlink(f);
	rmdir(d);
	puts("OK");
	return 0;
}

int main(void)
{
	if (getuid() != 0) return run();
	pid_t c = fork();
	if (c == 0) {
		if (setgid(65534) || setuid(65534)) { puts("FAIL setuid"); _exit(1); }
		int r = run();
		fflush(stdout);   /* _exit drops stdio */
		_exit(r);
	}
	int st;
	waitpid(c, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
}
