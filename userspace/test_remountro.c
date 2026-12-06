// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A read-only remount is EBUSY while a file of that filesystem is open for
 * writing (Linux sb_prepare_remount_readonly; LTP mount02), and goes through
 * once it is closed or when only readers are open. Ranix remounted under the
 * writer. A remount of a directory that is not a mount point is EINVAL (it
 * remounted the filesystem the directory is on). Run as root. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static int remount(const char *mp, unsigned long fl)
{
	return mount(NULL, mp, NULL, MS_REMOUNT | fl, NULL) ? -errno : 0;
}

int main(void)
{
	char mp[64], f[96];
	snprintf(mp, sizeof mp, "/tmp/rmro.%d", getpid());
	snprintf(f, sizeof f, "%s/file", mp);
	mkdir(mp, 0755);
	if (mount("none", mp, "tmpfs", 0, NULL)) { printf("FAIL mount: %s\n", strerror(errno)); return 1; }
	int w = open(f, O_CREAT | O_WRONLY, 0644);
	int r = remount(mp, MS_RDONLY);
	CHECK(r == -EBUSY, "read-only remount with a writer open: %d, want -EBUSY", r);
	close(w);
	int rd = open(f, O_RDONLY);
	r = remount(mp, MS_RDONLY);
	CHECK(r == 0, "read-only remount with only a reader open: %d", r);
	CHECK(open(f, O_WRONLY) == -1 && errno == EROFS, "a write open after the remount was not EROFS");
	r = remount(mp, 0);
	CHECK(r == 0, "remount read-write: %d", r);
	close(rd);
	w = open(f, O_RDWR);
	CHECK(w >= 0, "a write open after the read-write remount: %s", strerror(errno));
	r = remount(mp, MS_RDONLY);
	CHECK(r == -EBUSY, "an O_RDWR file is a writer too: %d", r);
	close(w);
	CHECK(remount(mp, MS_RDONLY) == 0, "read-only remount after the last writer closed");
	char sub[96];
	snprintf(sub, sizeof sub, "%s/dir", mp);
	remount(mp, 0);
	mkdir(sub, 0755);
	r = remount(sub, MS_RDONLY);
	CHECK(r == -EINVAL, "remount of a directory that is not a mount point: %d, want -EINVAL", r);
	rmdir(sub);
	umount(mp);
	rmdir(mp);
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
