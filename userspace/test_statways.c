// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* stat, lstat, fstat, fstatat and statx say the same of the same file, by its
 * path, by a descriptor, through /proc/self/fd, and of the current directory by
 * AT_FDCWD with an empty path (EBADF was the answer). A path that names nothing
 * is ENOENT whatever the buffer, "file/" is ENOTDIR, "link/" follows the link.
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifdef SYS_newfstatat
#define FSTATAT SYS_newfstatat
#else
#define FSTATAT SYS_fstatat64     /* a 32-bit ABI */
#endif

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static int same(const struct stat *a, const struct stat *b)
{
	return a->st_dev == b->st_dev && a->st_ino == b->st_ino && a->st_mode == b->st_mode && a->st_nlink == b->st_nlink &&
	       a->st_uid == b->st_uid && a->st_gid == b->st_gid && a->st_size == b->st_size && a->st_rdev == b->st_rdev &&
	       a->st_blksize == b->st_blksize && a->st_blocks == b->st_blocks && a->st_mtim.tv_sec == b->st_mtim.tv_sec &&
	       a->st_mtim.tv_nsec == b->st_mtim.tv_nsec && a->st_ctim.tv_sec == b->st_ctim.tv_sec;
}

static int same_x(const struct stat *a, const struct statx *x)
{
	return a->st_ino == x->stx_ino && a->st_mode == x->stx_mode && (uint64_t)a->st_size == x->stx_size && a->st_nlink == x->stx_nlink;
}

/* what is at path, open as fd (-1: not) */
static void ways(const char *path, int fd)
{
	struct stat s, o;
	struct statx x;
	char link[64];
	if (stat(path, &s)) { CHECK(0, "stat %s: errno %d", path, errno); return; }
	CHECK(fstatat(AT_FDCWD, path, &o, 0) == 0 && same(&s, &o), "fstatat %s differs from stat", path);
	CHECK(statx(AT_FDCWD, path, 0, STATX_BASIC_STATS, &x) == 0 && same_x(&s, &x), "statx %s differs from stat", path);
	CHECK(lstat(path, &o) == 0 && (same(&s, &o) || S_ISLNK(o.st_mode)), "lstat %s differs from stat", path);
	if (fd < 0) return;
	CHECK(fstat(fd, &o) == 0 && same(&s, &o), "fstat %s differs from stat", path);
	CHECK(fstatat(fd, "", &o, AT_EMPTY_PATH) == 0 && same(&s, &o), "fstatat of the descriptor of %s", path);
	CHECK(statx(fd, "", AT_EMPTY_PATH, STATX_BASIC_STATS, &x) == 0 && same_x(&s, &x), "statx of the descriptor of %s", path);
	snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
	CHECK(stat(link, &o) == 0 && same(&s, &o), "stat %s, which is %s", link, path);
}

int main(int argc, char **argv)
{
	char dir[256];
	struct stat s, o;
	struct statx x;
	int p[2];
	snprintf(dir, sizeof dir, "%s/statways.%d", argc > 1 ? argv[1] : "/tmp", getpid());
	if (mkdir(dir, 0755) || chdir(dir) || symlink("file", "link") || symlink(".", "dirlink")) { printf("FAIL: setup in %s: errno %d\n", dir, errno); return 1; }
	int fd = open("file", O_RDWR | O_CREAT, 0640), d = open(".", O_RDONLY | O_DIRECTORY);
	CHECK(fd >= 0 && d >= 0 && write(fd, "hello", 5) == 5, "file in %s: errno %d", dir, errno);
	ways("file", fd);
	ways("link", fd);
	ways(".", d);
	ways("/dev/null", -1);

	CHECK(stat(".", &s) == 0, "stat .");
	CHECK(fstatat(AT_FDCWD, "", &o, AT_EMPTY_PATH) == 0 && same(&s, &o), "fstatat(AT_FDCWD, \"\"): errno %d", errno);
	CHECK(statx(AT_FDCWD, "", AT_EMPTY_PATH, STATX_BASIC_STATS, &x) == 0 && same_x(&s, &x), "statx(AT_FDCWD, \"\"): errno %d", errno);
	CHECK(fstat(AT_FDCWD, &o) == -1 && errno == EBADF, "fstat(AT_FDCWD): errno %d", errno);

	CHECK(lstat("link", &o) == 0 && S_ISLNK(o.st_mode) && o.st_size == 4, "lstat link");
	CHECK(lstat("dirlink/", &o) == 0 && S_ISDIR(o.st_mode), "lstat dirlink/ does not follow it");
	CHECK(stat("file/", &o) == -1 && errno == ENOTDIR, "stat file/: errno %d", errno);
	CHECK(lstat("file/", &o) == -1 && errno == ENOTDIR, "lstat file/: errno %d", errno);
	CHECK(stat("nothing", &o) == -1 && errno == ENOENT, "stat nothing: errno %d", errno);
	/* by number: a C library that converts the struct would touch the buffer itself */
	CHECK(syscall(FSTATAT, AT_FDCWD, "nothing", 8L, 0) == -1 && errno == ENOENT, "fstatat of nothing into nowhere: errno %d", errno);
	CHECK(syscall(FSTATAT, AT_FDCWD, "file", 8L, 0) == -1 && errno == EFAULT, "fstatat into nowhere: errno %d", errno);

	char name[64];
	CHECK(pipe(p) == 0, "pipe");
	snprintf(name, sizeof name, "/proc/self/fd/%d", p[0]);
	CHECK(stat(name, &s) == 0 && S_ISFIFO(s.st_mode) && fstat(p[0], &o) == 0 && same(&s, &o), "stat %s, a pipe", name);
	strcat(name, "/");
	CHECK(stat(name, &o) == -1 && errno == ENOTDIR, "stat %s, a pipe: errno %d", name, errno);

	unlink("file"); unlink("link"); unlink("dirlink");
	CHECK(fstat(fd, &o) == 0 && o.st_nlink == 0 && o.st_size == 5, "fstat of an unlinked file: links %u", (unsigned)o.st_nlink);
	chdir("/");
	rmdir(dir);
	printf(fails ? "FAIL %d\n" : "OK\n", fails);
	return fails != 0;
}
