// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A bind mount is busy only through itself, as Linux counts the vfsmount:
 * it unmounts while files of the same filesystem are open elsewhere, a
 * directory bound onto itself unmounts, and a file open through the bind
 * makes it EBUSY until closed. A bind of a disk with anything open on it
 * could never be unmounted (LTP mount06 and fanotify21 left theirs behind).
 * argv[1]: a directory on the filesystem to test. Run as root. Prints OK or
 * FAIL lines. */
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

static int um(const char *p) { return umount(p) ? -errno : 0; }

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	char a[256], b[256], f[300], g[300];
	snprintf(a, sizeof a, "%s/bindu-a.%d", dir, getpid());
	snprintf(b, sizeof b, "%s/bindu-b.%d", dir, getpid());
	snprintf(f, sizeof f, "%s/file", b);
	snprintf(g, sizeof g, "%s/bindu-open.%d", dir, getpid());
	mkdir(a, 0755);
	mkdir(b, 0755);
	int elsewhere = open(g, O_CREAT | O_RDWR, 0644);   /* the filesystem is in use, not the bind */

	CHECK(mount(a, b, NULL, MS_BIND, NULL) == 0, "bind: %s", strerror(errno));
	int r = um(b);
	CHECK(r == 0, "umount of a bind with the filesystem in use elsewhere: %d", r);

	CHECK(mount(a, a, NULL, MS_BIND, NULL) == 0, "self bind: %s", strerror(errno));
	r = um(a);
	CHECK(r == 0, "umount of a directory bound onto itself: %d", r);

	CHECK(mount(a, b, NULL, MS_BIND, NULL) == 0, "bind again: %s", strerror(errno));
	int in = open(f, O_CREAT | O_RDWR, 0644);
	r = um(b);
	CHECK(r == -EBUSY, "umount with a file open through the bind: %d, want -EBUSY", r);
	close(in);
	r = um(b);
	CHECK(r == 0, "umount after that file closed: %d", r);

	close(elsewhere);
	unlink(g);
	char af[300];
	snprintf(af, sizeof af, "%s/file", a);
	unlink(af);
	CHECK(rmdir(a) == 0 && rmdir(b) == 0, "the directories stayed busy: %s", strerror(errno));
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
