/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2 */
/* Extended attributes on ext2, ext3 and ext4 are on the disk: they are there
 * after a remount, through every name of the file, on files of every kind, and a
 * change stamps ctime. They were kept with the inode in memory only, one list for
 * each copy of it. As on Linux: XATTR_CREATE and XATTR_REPLACE, ENOSPC for a value
 * no block holds, with nothing changed.
 * Usage: test_extxattr DEVICE MOUNTPOINT (mounted; is mounted again). Prints OK. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

static int bad;
static char buf[70000], big[60000];

#define CHECK(c, ...) do { if (!(c)) { int e_ = errno; bad = 1; printf("FAIL: " __VA_ARGS__); printf(" (%s)\n", strerror(e_)); } } while (0)

/* the attribute's value is val, by the link itself */
static void has(const char *path, const char *name, const void *val, size_t len)
{
	ssize_t n = lgetxattr(path, name, buf, sizeof buf);
	CHECK(n == (ssize_t)len && !memcmp(buf, val, len), "%s %s: %zd bytes, want %zu", path, name, n, len);
}

static int names(const char *path)
{
	ssize_t n = llistxattr(path, buf, sizeof buf);
	int k = 0;
	for (ssize_t i = 0; i < n; i += (ssize_t)strlen(buf + i) + 1)
		k += strncmp(buf + i, "security.selinux", 16) != 0;
	return n < 0 ? -1 : k;
}

static void look(const char *when)
{
	printf("%s\n", when);
	has("f", "user.small", "hello", 5);
	has("f", "user.empty", "", 0);
	has("f", "user.big", big, 900);
	has("f", "trusted.t", "t", 1);
	has("f2", "user.big", big, 900);
	has("d", "user.dir", "on a directory", 14);
	has("l", "trusted.link", "on a link", 9);
	has("p", "trusted.fifo", "on a fifo", 9);
	CHECK(names("f") == 4 && names("f2") == 4, "names on f: %d, f2: %d, want 4", names("f"), names("f2"));
	CHECK(names("l") == 1 && names("p") == 1 && names("d") == 1, "names on l, p, d");
}

int main(int argc, char **argv)
{
	if (argc < 3) { printf("FAIL: usage\n"); return 1; }
	memset(big, 'B', sizeof big);
	if (chdir(argv[2])) { printf("FAIL: chdir %s: %s\n", argv[2], strerror(errno)); return 1; }
	const char *all[] = { "f", "f2", "l", "p", "d", "s" };
	for (int i = 0; i < 6; i++) if (unlink(all[i])) rmdir(all[i]);
	int fd = open("f", O_CREAT | O_RDWR | O_EXCL, 0644);
	CHECK(fd >= 0 && !link("f", "f2") && !mkdir("d", 0755) && !symlink("nowhere", "l") && !mkfifo("p", 0644), "make the files");

	struct stat a, b;
	fstat(fd, &a);
	usleep(a.st_ctim.tv_nsec ? 20000 : 1100000);   /* 128-byte inodes count whole seconds */
	CHECK(!setxattr("f", "user.small", "hello", 5, 0), "set user.small");
	stat("f2", &b);
	CHECK(b.st_ctim.tv_sec > a.st_ctim.tv_sec || b.st_ctim.tv_nsec > a.st_ctim.tv_nsec, "ctime after setxattr");
	CHECK(b.st_mtim.tv_nsec == a.st_mtim.tv_nsec, "mtime is left alone");
	CHECK(!fsetxattr(fd, "user.big", big, 900, XATTR_CREATE), "set user.big");
	CHECK(!setxattr("f2", "user.empty", "", 0, 0) && !setxattr("f", "trusted.t", "t", 1, 0), "set the others");
	CHECK(!setxattr("d", "user.dir", "on a directory", 14, 0), "set on a directory");
	CHECK(!lsetxattr("l", "trusted.link", "on a link", 9, 0), "set on a link");
	CHECK(!setxattr("p", "trusted.fifo", "on a fifo", 9, 0), "set on a fifo");

	errno = 0;
	CHECK(setxattr("f2", "user.small", "x", 1, XATTR_CREATE) == -1 && errno == EEXIST, "XATTR_CREATE by the other name");
	errno = 0;
	CHECK(setxattr("f", "user.none", "x", 1, XATTR_REPLACE) == -1 && errno == ENODATA, "XATTR_REPLACE of none");
	errno = 0;
	CHECK(removexattr("f", "user.none") == -1 && errno == ENODATA, "remove none");
	errno = 0;
	CHECK(setxattr("f", "user.small", big, sizeof big, 0) == -1 && errno == ENOSPC, "60000 bytes");
	errno = 0;
	CHECK(getxattr("f", "user.big", buf, 899) == -1 && errno == ERANGE, "a short buffer");
	look("before");

	close(fd);
	CHECK(!chdir("/") && !umount(argv[2]), "umount");
	if (mount(argv[1], argv[2], "ext4", 0, NULL)) CHECK(!mount(argv[1], argv[2], "ext2", 0, NULL), "mount");
	CHECK(!chdir(argv[2]), "chdir");
	look("after a remount");

	CHECK(!removexattr("f", "user.big") && !setxattr("f2", "user.small", "HELLO, longer", 13, XATTR_REPLACE), "change");
	CHECK(getxattr("f2", "user.big", buf, sizeof buf) == -1 && errno == ENODATA, "gone through the other name");
	has("f", "user.small", "HELLO, longer", 13);
	for (int i = 0; i < 6; i++) if (unlink(all[i])) rmdir(all[i]);
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
