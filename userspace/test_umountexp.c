// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* umount2 as Linux (LTP umount2_02): MNT_EXPIRE marks an unused mount and says
 * EAGAIN, the next call unmounts it, but any use of the mount in between (an
 * access below it) takes the mark away again, so it is EAGAIN once more;
 * UMOUNT_NOFOLLOW on a symlink to the mountpoint is EINVAL (it unmounted
 * through the link). Run as root. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef MNT_EXPIRE
#define MNT_EXPIRE 4
#endif
#ifndef UMOUNT_NOFOLLOW
#define UMOUNT_NOFOLLOW 8
#endif

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static int um(const char *t, int fl) { return umount2(t, fl) ? -errno : 0; }

int main(void)
{
	char mp[64], ln[64];
	snprintf(mp, sizeof mp, "/tmp/umexp.%d", getpid());
	snprintf(ln, sizeof ln, "/tmp/umexp-ln.%d", getpid());
	mkdir(mp, 0755);
	symlink(mp, ln);
	if (mount("none", mp, "tmpfs", 0, NULL)) { printf("FAIL mount: %s\n", strerror(errno)); return 1; }

	CHECK(um(mp, MNT_EXPIRE) == -EAGAIN, "first MNT_EXPIRE not EAGAIN");
	access(mp, F_OK);
	int r = um(mp, MNT_EXPIRE);
	CHECK(r == -EAGAIN, "MNT_EXPIRE after a use of the mount: %d, want -EAGAIN", r);
	r = um(mp, MNT_EXPIRE);
	CHECK(r == 0, "MNT_EXPIRE twice with no use between: %d", r);

	if (r != 0) umount(mp);
	mount("none", mp, "tmpfs", 0, NULL);
	r = um(ln, UMOUNT_NOFOLLOW);
	CHECK(r == -EINVAL, "UMOUNT_NOFOLLOW on a symlink: %d, want -EINVAL", r);
	r = um(mp, UMOUNT_NOFOLLOW);
	CHECK(r == 0, "UMOUNT_NOFOLLOW on the mountpoint: %d", r);
	if (r) umount(mp);
	unlink(ln);
	rmdir(mp);
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
