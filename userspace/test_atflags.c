/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* *at() flag/dirfd conformance: fchmodat2 AT_SYMLINK_NOFOLLOW on a link is
 * EOPNOTSUPP and leaves the target alone (a link has no mode, as on Linux), unlinkat AT_REMOVEDIR is rmdir (and rejects files / non-dirs), and a
 * relative path resolves against the dir fd, not the cwd. */
#define _GNU_SOURCE
#include "new_sysnr.h"
#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/syscall.h>

/* call the raw syscalls: musl's fchmodat emulates AT_SYMLINK_NOFOLLOW via
 * O_PATH+/proc, hiding the kernel. The old fchmodat has no flags argument;
 * fchmodat2 (452) is the one that takes them. */
static int raw_fchmodat(int dfd, const char *p, mode_t m)
{
	return syscall(SYS_fchmodat, dfd, p, m);
}
static int raw_fchmodat2(int dfd, const char *p, mode_t m, int f)
{
	return syscall(SYS_fchmodat2, dfd, p, m, f);
}
static int raw_fchownat(int dfd, const char *p, uid_t u, gid_t g, int f)
{
	return syscall(SYS_fchownat, dfd, p, u, g, f);
}

int main(void)
{
	mkdir("/tmp/atd", 0755);
	int fd = open("/tmp/atd/real", O_CREAT | O_RDWR | O_TRUNC, 0644);
	if (fd < 0) { printf("fail create\n"); return 0; }
	close(fd);
	if (symlink("/tmp/atd/real", "/tmp/atd/lnk") != 0) { printf("fail symlink\n"); return 0; }

	/* fchmodat2 NOFOLLOW on a link: EOPNOTSUPP, and the target's mode stays */
	chmod("/tmp/atd/real", 0644);
	errno = 0;
	if (raw_fchmodat2(AT_FDCWD, "/tmp/atd/lnk", 0600, AT_SYMLINK_NOFOLLOW) != -1 || errno != EOPNOTSUPP) {
		printf("fail fchmodat2-link errno=%d\n", errno); return 0;
	}
	struct stat st;
	if (stat("/tmp/atd/real", &st) != 0 || (st.st_mode & 07777) != 0644) {
		printf("fail nofollow-chmod mode=%o\n", st.st_mode & 07777); return 0;
	}
	/* without NOFOLLOW it follows to the target */
	if (raw_fchmodat(AT_FDCWD, "/tmp/atd/lnk", 0600) != 0) { printf("fail fchmodat2\n"); return 0; }
	if (stat("/tmp/atd/real", &st) != 0 || (st.st_mode & 07777) != 0600) {
		printf("fail follow-chmod mode=%o\n", st.st_mode & 07777); return 0;
	}
	(void)raw_fchownat;

	/* dirfd-relative resolve: open the dir, operate on a relative name */
	int dfd = open("/tmp/atd", O_RDONLY | O_DIRECTORY);
	if (dfd < 0) { printf("fail opendir\n"); return 0; }
	if (faccessat(dfd, "real", F_OK, 0) != 0) { printf("fail dirfd-access\n"); return 0; }
	errno = 0;
	if (faccessat(dfd, "nope", F_OK, 0) != -1 || errno != ENOENT) { printf("fail dirfd-enoent\n"); return 0; }

	/* unlinkat AT_REMOVEDIR refuses a regular file */
	errno = 0;
	if (unlinkat(dfd, "real", AT_REMOVEDIR) != -1 || errno != ENOTDIR) { printf("fail removedir-on-file errno=%d\n", errno); return 0; }
	/* plain unlinkat refuses a directory */
	mkdir("/tmp/atd/sub", 0755);
	errno = 0;
	if (unlinkat(dfd, "sub", 0) != -1 || errno != EISDIR) { printf("fail unlink-on-dir errno=%d\n", errno); return 0; }
	/* AT_REMOVEDIR removes the dir */
	if (unlinkat(dfd, "sub", AT_REMOVEDIR) != 0) { printf("fail removedir\n"); return 0; }
	if (faccessat(dfd, "sub", F_OK, 0) == 0) { printf("fail dir-still-there\n"); return 0; }

	/* a bad dirfd is EBADF on a relative path */
	errno = 0;
	if (faccessat(70000, "x", F_OK, 0) != -1 || errno != EBADF) { printf("fail ebadf errno=%d\n", errno); return 0; }
	/* a non-directory fd is ENOTDIR */
	int ffd = open("/tmp/atd/real", O_RDONLY);
	errno = 0;
	if (faccessat(ffd, "x", F_OK, 0) != -1 || errno != ENOTDIR) { printf("fail enotdir errno=%d\n", errno); return 0; }
	close(ffd);
	close(dfd);

	printf("OK\n");
	return 0;
}
