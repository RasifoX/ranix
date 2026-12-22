// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A mounted filesystem's place is where it is mounted now, not where it was
 * mounted first: moved away (MS_MOVE), or kept by a bind while the first mount
 * was taken down, and the directories above that first place removed. All that
 * asks what a mount is below goes by the present place: a recursive change of
 * propagation (what systemd does first in every service's namespace), "..",
 * "../.." from a directory descriptor, mountinfo's parent ID, and umount's
 * EBUSY for a mount with another one inside. Root. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#define P "/tmp/mntrootparent.t"
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

/* a busy system between two checks: files with attributes made and removed,
 * pipes filled and closed */
static void churn(void)
{
	static char junk[4000];
	char n[300];
	memset(junk, 0x5a, sizeof junk);
	for (int i = 0; i < 400; i++) {
		snprintf(n, sizeof n, P "/churn%d", i);
		close(open(n, O_CREAT | O_WRONLY, 0600));
		for (size_t l = 200; l <= 1000; l += 100) setxattr(n, "user.t", junk, l, 0);
		unlink(n);
	}
	for (int k = 0; k < 64; k++) {
		int p[2];
		if (pipe(p)) break;
		if (write(p[1], junk, sizeof junk) < 0) break;
		close(p[0]); close(p[1]);
	}
}

/* mountinfo's parent of the mount at path: its mountpoint, or "" */
static int parent_of(const char *path, char *out, size_t cap)
{
	static char line[4096];
	int want = -1;
	for (int pass = 0; pass < 2; pass++) {
		FILE *f = fopen("/proc/self/mountinfo", "r");
		if (!f) return -1;
		while (fgets(line, sizeof line, f)) {
			int id, up; char root[256], at[512];
			if (sscanf(line, "%d %d %*s %255s %511s", &id, &up, root, at) != 4) continue;
			if (!pass && !strcmp(at, path)) want = up;
			if (pass && id == want) snprintf(out, cap, "%s", at);
		}
		fclose(f);
	}
	return want < 0 ? -1 : 0;
}

static int same_dir(const char *a, const char *b)
{
	struct stat x, y;
	return !stat(a, &x) && !stat(b, &y) && x.st_dev == y.st_dev && x.st_ino == y.st_ino;
}

/* the tree at to (a tmpfs with a tmpfs on to/sub), after its first place went */
static int check_moved(const char *to)
{
	char s[256], up[512] = "", q[256];
	churn();
	snprintf(s, sizeof s, "%s/sub", to);
	for (int i = 0; i < 4; i++) {
		if (mount(NULL, "/", NULL, MS_REC | (i & 1 ? MS_PRIVATE : MS_SLAVE), NULL)) FAIL("recursive propagation change: %s", strerror(errno));
		churn();
	}
	if (parent_of(s, up, sizeof up) || strcmp(up, to)) FAIL("%s hangs from '%s' in mountinfo, not from %s", s, up, to);
	if (parent_of(to, up, sizeof up) || strcmp(up, P)) FAIL("%s hangs from '%s' in mountinfo, not from " P, to, up);
	snprintf(q, sizeof q, "%s/sub/..", to);
	if (!same_dir(q, to)) FAIL("%s is not %s", q, to);
	snprintf(q, sizeof q, "%s/..", to);
	if (!same_dir(q, P)) FAIL("%s is not " P, q);
	int d = open(s, O_RDONLY | O_DIRECTORY);
	if (d < 0) FAIL("open %s: %s", s, strerror(errno));
	struct stat x, y;
	if (fstatat(d, "../..", &x, 0) || stat(P, &y) || x.st_ino != y.st_ino || x.st_dev != y.st_dev)
		FAIL("../.. from a directory fd in %s is not " P, s);
	if (umount(to) == 0 || errno != EBUSY) FAIL("umount %s with a mount below it: %s, Linux EBUSY", to, errno ? strerror(errno) : "taken");
	close(d);
	return 0;
}

static int moved(void)
{
	mkdir(P "/a", 0755); mkdir(P "/a/b", 0755); mkdir(P "/a/b/c", 0755); mkdir(P "/z", 0755);
	if (mount("t1", P "/a/b/c", "tmpfs", 0, "size=1m")) FAIL("mount: %s", strerror(errno));
	if (mount(P "/a/b/c", P "/z", NULL, MS_MOVE, NULL)) FAIL("MS_MOVE: %s", strerror(errno));
	if (rmdir(P "/a/b/c") || rmdir(P "/a/b") || rmdir(P "/a")) FAIL("rmdir of the old place: %s", strerror(errno));
	mkdir(P "/z/sub", 0755);
	if (mount("t2", P "/z/sub", "tmpfs", 0, "size=1m")) FAIL("mount sub: %s", strerror(errno));
	if (check_moved(P "/z")) return 1;
	if (umount(P "/z/sub") || umount(P "/z")) FAIL("umount: %s", strerror(errno));
	return 0;
}

/* a bind keeps the filesystem, its first mount goes with the directories above */
static int bound(void)
{
	mkdir(P "/k", 0755); mkdir(P "/k/l", 0755); mkdir(P "/k/l/m", 0755); mkdir(P "/y", 0755);
	if (mount("t3", P "/k/l/m", "tmpfs", 0, "size=1m")) FAIL("mount 3: %s", strerror(errno));
	if (mount(P "/k/l/m", P "/y", NULL, MS_BIND, NULL)) FAIL("bind: %s", strerror(errno));
	if (umount(P "/k/l/m")) FAIL("umount of the first place: %s", strerror(errno));
	if (rmdir(P "/k/l/m") || rmdir(P "/k/l") || rmdir(P "/k")) FAIL("rmdir 3: %s", strerror(errno));
	mkdir(P "/y/sub", 0755);
	if (mount("t4", P "/y/sub", "tmpfs", 0, "size=1m")) FAIL("mount sub 4: %s", strerror(errno));
	if (check_moved(P "/y")) return 1;
	if (umount(P "/y/sub") || umount(P "/y")) FAIL("umount 3: %s", strerror(errno));
	return 0;
}

int main(void)
{
	mkdir(P, 0755);
	if (unshare(CLONE_NEWNS)) FAIL("unshare: %s", strerror(errno));
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) FAIL("private /: %s", strerror(errno));
	if (mount("top", P, "tmpfs", 0, "size=8m")) FAIL("mount " P ": %s", strerror(errno));
	if (moved() || bound()) return 1;
	umount(P);
	rmdir(P);
	puts("OK");
	return 0;
}
