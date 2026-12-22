// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* O_TMPFILE on the filesystem of the directory given (/tmp; tmpfs or ext2/3/4), as Linux: open(dir, O_TMPFILE|O_RDWR) makes a file with
 * no name (the directory stays empty), linkat of /proc/self/fd/N with
 * AT_SYMLINK_FOLLOW names it (mode as create gives it, umask applied), with
 * O_EXCL it can never be named (ENOENT), O_TMPFILE needs write access and no
 * O_CREAT (EINVAL), it outlives its directory, and its inode goes back at the
 * last close; as root linkat(fd, "", AT_EMPTY_PATH) names it too. A file
 * open after its unlink, and an O_TMPFILE one, fstat as nlink 0 (Ranix said 1). Ranix took
 * O_TMPFILE for opening the directory and said EISDIR (LTP open14, openat03).
 * OK. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static int entries(const char *d)
{
	DIR *dp = opendir(d);
	int n = 0;
	struct dirent *e;
	while (dp && (e = readdir(dp))) if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) n++;
	if (dp) closedir(dp);
	return n;
}

int main(int argc, char **argv)
{
	struct statfs sf;
	const char *top = argc > 1 ? argv[1] : "/tmp";
	if (statfs(top, &sf) || (sf.f_type != 0x01021994 && sf.f_type != 0x858458f6 && sf.f_type != 0xEF53)) { puts("OK"); return 0; }
	char dir[64], p[96], q[96];
	snprintf(dir, sizeof dir, "%s/tmpf.XXXXXX", top);
	if (!mkdtemp(dir)) FAIL("mkdtemp");
	umask(022);
	struct statvfs v0, v1;
	statvfs(dir, &v0);
	int fd = open(dir, O_TMPFILE | O_RDWR, 0777);
	if (fd < 0) FAIL("O_TMPFILE: errno %d", errno);
	if (write(fd, "hello", 5) != 5) FAIL("write");
	struct stat st;
	if (fstat(fd, &st) || st.st_size != 5 || st.st_nlink != 0 || !S_ISREG(st.st_mode)) FAIL("fstat: size %ld nlink %ld", (long)st.st_size, (long)st.st_nlink);
	if (entries(dir)) FAIL("the directory shows %d entries", entries(dir));
	snprintf(p, sizeof p, "/proc/self/fd/%d", fd);
	snprintf(q, sizeof q, "%s/named", dir);
	if (linkat(AT_FDCWD, p, AT_FDCWD, q, AT_SYMLINK_FOLLOW)) FAIL("linkat: errno %d", errno);
	if (stat(q, &st) || st.st_size != 5 || st.st_nlink != 1 || (st.st_mode & 07777) != 0755) FAIL("named: size %ld nlink %ld mode %o", (long)st.st_size, (long)st.st_nlink, st.st_mode & 07777);
	if (fstat(fd, &st) || st.st_nlink != 1) FAIL("named, the fd says nlink %ld", (long)st.st_nlink);
	if (chmod(q, 0640) || fstat(fd, &st) || (st.st_mode & 07777) != 0640) FAIL("chmod by the name, mode through the fd %o", st.st_mode & 07777);
	if (pwrite(fd, "HE", 2, 0) != 2) FAIL("write after it was named");
	close(fd);
	if (stat(q, &st)) FAIL("the named file went with its fd");
	char h[6] = { 0 };
	int rd = open(q, O_RDONLY);
	if (rd < 0 || read(rd, h, 5) != 5 || strcmp(h, "HEllo")) FAIL("the named file reads \"%s\"", h);
	close(rd);
	unlink(q);
	/* a plain file open after its unlink has no link left either */
	fd = open(q, O_CREAT | O_RDWR, 0600);
	unlink(q);
	if (fd < 0 || fstat(fd, &st) || st.st_nlink != 0) FAIL("unlinked open file: nlink %ld", (long)st.st_nlink);
	close(fd);

	fd = open(dir, O_TMPFILE | O_RDWR | O_EXCL, 0600);
	if (fd < 0) FAIL("O_TMPFILE|O_EXCL: errno %d", errno);
	snprintf(p, sizeof p, "/proc/self/fd/%d", fd);
	if (linkat(AT_FDCWD, p, AT_FDCWD, q, AT_SYMLINK_FOLLOW) != -1 || errno != ENOENT) FAIL("O_EXCL linked: errno %d", errno);
	close(fd);

	if (open(dir, O_TMPFILE | O_RDONLY, 0600) != -1 || errno != EINVAL) FAIL("O_RDONLY: errno %d", errno);
	if (open(dir, O_TMPFILE | O_RDWR | O_CREAT, 0600) != -1 || errno != EINVAL) FAIL("O_CREAT: errno %d", errno);

	char sub[128];
	snprintf(sub, sizeof sub, "%s/sub", dir);
	mkdir(sub, 0700);
	fd = open(sub, O_TMPFILE | O_RDWR, 0600);
	if (fd < 0 || rmdir(sub)) FAIL("tmpfile in a removed directory: errno %d", errno);
	char b[6] = { 0 };
	if (write(fd, "after", 5) != 5 || pread(fd, b, 5, 0) != 5 || strcmp(b, "after")) FAIL("io after rmdir");
	close(fd);

	if (geteuid() == 0) {
		fd = open(dir, O_TMPFILE | O_RDWR, 0600);
		if (fd < 0 || linkat(fd, "", AT_FDCWD, q, AT_EMPTY_PATH)) FAIL("AT_EMPTY_PATH: errno %d", errno);
		close(fd);
		if (access(q, F_OK)) FAIL("AT_EMPTY_PATH did not name it");
		unlink(q);
	}
	/* one named, taken off its name again, and still open: gone with the fd */
	fd = open(dir, O_TMPFILE | O_RDWR, 0600);
	snprintf(p, sizeof p, "/proc/self/fd/%d", fd);
	if (linkat(AT_FDCWD, p, AT_FDCWD, q, AT_SYMLINK_FOLLOW) || unlink(q)) FAIL("named and unlinked: errno %d", errno);
	if (linkat(AT_FDCWD, p, AT_FDCWD, q, AT_SYMLINK_FOLLOW) != -1 || errno != ENOENT) FAIL("named again: errno %d", errno);
	if (write(fd, "x", 1) != 1 || fstat(fd, &st) || st.st_nlink != 0) FAIL("open after its unlink: nlink %ld", (long)st.st_nlink);
	close(fd);
	/* "." from inside, as mktemp-like helpers open it (LTP open14) */
	if (chdir(dir) || (fd = open(".", O_TMPFILE | O_RDWR, 0600)) < 0) FAIL("O_TMPFILE of \".\": errno %d", errno);
	close(fd);
	if (chdir("/")) FAIL("chdir");
	statvfs(dir, &v1);
	if (v1.f_ffree != v0.f_ffree) FAIL("inodes not given back: %lu free, %lu before", (unsigned long)v1.f_ffree, (unsigned long)v0.f_ffree);
	rmdir(dir);
	puts("OK");
	return 0;
}
