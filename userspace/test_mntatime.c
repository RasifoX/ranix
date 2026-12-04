// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Mount flags as Linux keeps them: statfs's f_flags says ST_RDONLY, ST_NOEXEC,
 * ST_NOATIME, ST_RELATIME (the default) and ST_NOSYMFOLLOW (Ranix: 0); exec on
 * a noexec mount is EACCES before the file is looked at (an empty one gave
 * ENOEXEC); a symlink on a nosymfollow mount is ELOOP to follow; a read moves
 * the atime under relatime (when the atime is not past the mtime) and
 * strictatime, and not under noatime (Ranix never moved it); a remount without
 * atime flags keeps them. LTP mount03/07. Root; mounts tmpfs on its own
 * directory. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#ifndef MS_NOSYMFOLLOW
#define MS_NOSYMFOLLOW 256
#endif
#ifndef ST_NOSYMFOLLOW
#define ST_NOSYMFOLLOW 0x2000
#endif
#define ST_VALID_ 0x20

static const char *dir = "/tmp/mntatime.t";
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); umount(dir); rmdir(dir); return 1; } while (0)

static long fflags(void)
{
	struct statfs s;
	return statfs(dir, &s) ? -1 : (long)s.f_flags;
}

static int mnt(unsigned long fl)
{
	umount(dir);
	return mount("tmpfs", dir, "tmpfs", fl, "size=1m");
}

/* 1 if one read of f moved its atime, set first old (past: 0) or ahead of the mtime (1) */
static int read_moves_atime(const char *f, int ahead)
{
	int fd = open(f, O_CREAT | O_RDWR | O_TRUNC, 0644);
	if (fd < 0) return -1;
	if (write(fd, "x", 1) != 1) { close(fd); return -1; }
	close(fd);
	struct timespec ts[2] = { { ahead ? time(NULL) + 3600 : 1000, 0 }, { 0, UTIME_OMIT } };
	if (utimensat(AT_FDCWD, f, ts, 0)) return -1;
	struct stat a, b;
	stat(f, &a);
	char c;
	fd = open(f, O_RDONLY);
	if (fd < 0 || read(fd, &c, 1) != 1) return -1;
	close(fd);
	stat(f, &b);
	return b.st_atim.tv_sec != a.st_atim.tv_sec || b.st_atim.tv_nsec != a.st_atim.tv_nsec;
}

int main(void)
{
	char f[64], l[64];
	snprintf(f, sizeof f, "%s/f", dir);
	snprintf(l, sizeof l, "%s/l", dir);
	mkdir(dir, 0755);
	if (mnt(0)) FAIL("mount tmpfs: %s", strerror(errno));
	long fl = fflags();
	if (!(fl & ST_VALID_) || !(fl & ST_RELATIME) || (fl & (ST_RDONLY | ST_NOEXEC | ST_NOATIME)))
		FAIL("default mount f_flags %#lx, Linux ST_VALID|ST_RELATIME", fl);
	if (read_moves_atime(f, 0) != 1) FAIL("relatime: a read did not move an old atime");
	if (read_moves_atime(f, 1) != 0) FAIL("relatime: a read moved an atime past the mtime");

	if (mnt(MS_STRICTATIME)) FAIL("mount strictatime: %s", strerror(errno));
	if (fflags() & ST_RELATIME) FAIL("strictatime mount says ST_RELATIME");
	if (read_moves_atime(f, 1) != 1) FAIL("strictatime: a read did not move the atime");
	{   /* a read at the end of the file moves it too (LTP mount03 reads after its write) */
		int fd = open(f, O_RDWR | O_TRUNC);
		char c;
		struct stat a, b;
		if (fd < 0 || write(fd, "y", 1) != 1) FAIL("rewrite: %s", strerror(errno));
		struct timespec ts[2] = { { 1000, 0 }, { 0, UTIME_OMIT } };
		futimens(fd, ts);
		fstat(fd, &a);
		if (read(fd, &c, 1) != 0) FAIL("read at the end gave data");
		fstat(fd, &b);
		close(fd);
		if (b.st_atime == a.st_atime) FAIL("strictatime: a read at the end did not move the atime");
	}

	if (mnt(MS_NOATIME)) FAIL("mount noatime: %s", strerror(errno));
	if (!(fflags() & ST_NOATIME)) FAIL("noatime mount: f_flags %#lx without ST_NOATIME", fflags());
	if (read_moves_atime(f, 0) != 0) FAIL("noatime: a read moved the atime");
	if (mount("tmpfs", dir, "tmpfs", MS_REMOUNT | MS_NOSUID, "")) FAIL("remount nosuid: %s", strerror(errno));
	if (!(fflags() & ST_NOATIME) || !(fflags() & ST_NOSUID)) FAIL("remount nosuid dropped noatime: f_flags %#lx", fflags());

	if (mnt(MS_NOEXEC)) FAIL("mount noexec: %s", strerror(errno));
	if (!(fflags() & ST_NOEXEC)) FAIL("noexec mount: f_flags %#lx without ST_NOEXEC", fflags());
	int fd = open(f, O_CREAT | O_WRONLY | O_TRUNC, 0755);
	close(fd);
	char *av[] = { f, NULL }, *ev[] = { NULL };
	errno = 0;
	execve(f, av, ev);
	if (errno != EACCES) FAIL("exec of an empty file on noexec: %s, Linux EACCES", strerror(errno));

	if (mnt(MS_NOSYMFOLLOW)) FAIL("mount nosymfollow: %s", strerror(errno));
	if (!(fflags() & ST_NOSYMFOLLOW)) FAIL("nosymfollow mount: f_flags %#lx", fflags());
	fd = open(f, O_CREAT | O_WRONLY, 0644);
	close(fd);
	if (symlink(f, l)) FAIL("symlink: %s", strerror(errno));
	errno = 0;
	fd = open(l, O_RDONLY);
	if (fd >= 0 || errno != ELOOP) FAIL("open through a link on nosymfollow: %s, Linux ELOOP", fd >= 0 ? "opened" : strerror(errno));
	char t[64];
	if (readlink(l, t, sizeof t) <= 0) FAIL("readlink on nosymfollow: %s", strerror(errno));

	if (mnt(MS_RDONLY)) FAIL("mount ro: %s", strerror(errno));
	struct statvfs v;
	if (statvfs(dir, &v) || !(v.f_flag & ST_RDONLY)) FAIL("ro mount: statvfs f_flag without ST_RDONLY");
	umount(dir);
	rmdir(dir);
	puts("OK");
	return 0;
}
