// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* One filesystem in two places, mounted at a and bound at b: what is asked of
 * a path acts on the mount that path ends on, however the path is written (a
 * symlink, relative), and leaves the other alone: umount, a bind remount to
 * read-only and every change it refuses, a change of propagation, MS_MOVE, the
 * hold an open file has, statx's mount ID. A name moves or links within one
 * mount only (EXDEV). b is the newer of the two, so taking the newest entry with
 * the right root gives the wrong one. A bind's source is no mount point (EINVAL).
 * The same for "/" and a bind of it. Root. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

#define P "/tmp/mountwhich.t"
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

/* path's mountinfo line: 0 none; else 1, with 2 added when shared, 4 when read-only; *id its mount ID */
static int seen_id(const char *path, unsigned *id)
{
	char line[2048], at[512], opt[256], tag[64];
	int r = 0;
	unsigned n;
	FILE *f = fopen("/proc/self/mountinfo", "r");
	while (f && fgets(line, sizeof line, f)) {
		tag[0] = 0;
		if (sscanf(line, "%u %*d %*s %*s %511s %255s %63s", &n, at, opt, tag) < 3 || strcmp(at, path)) continue;
		r = 1 + (strncmp(tag, "shared:", 7) ? 0 : 2) + (strncmp(opt, "ro", 2) ? 0 : 4);
		if (id) *id = n;
	}
	if (f) fclose(f);
	return r;
}

static int seen(const char *path) { return seen_id(path, NULL); }

/* path's mount ID as statx tells it and as mountinfo lists it are the same */
static int id_right(const char *path)
{
	struct statx sx;
	unsigned id = 0;
	seen_id(path, &id);
	if (statx(AT_FDCWD, path, 0, STATX_MNT_ID, &sx)) return 0;
	return !(sx.stx_mask & STATX_MNT_ID) || sx.stx_mnt_id == id;
}

#define OP(name, call) do { errno = 0; int e_ = (call) < 0 ? errno : 0; \
	if (e_ != want) FAIL("%s: %s gives %d (%s), not %d", dir, name, e_, strerror(e_), want); } while (0)

/* every kind of change in dir gives want (0, or EROFS); the file "mark" is there */
static int changes(const char *dir, int want)
{
	char mark[256], x[256], y[256];
	struct timespec ts[2] = { { 1, 0 }, { 1, 0 } };
	snprintf(mark, sizeof mark, "%s/mark", dir);
	snprintf(x, sizeof x, "%s/x", dir);
	snprintf(y, sizeof y, "%s/y", dir);
	int fd = open(x, O_CREAT | O_WRONLY, 0600), e = fd < 0 ? errno : 0;
	if (e != want) FAIL("%s: creating a file gives %d (%s), not %d", dir, e, strerror(e), want);
	if (fd >= 0) close(fd);
	fd = open(mark, O_WRONLY);
	e = fd < 0 ? errno : 0;
	if (e != want) FAIL("%s: opening a file for writing gives %d (%s), not %d", dir, e, strerror(e), want);
	if (fd >= 0) close(fd);
	fd = open(dir, O_TMPFILE | O_WRONLY, 0600);
	e = fd < 0 ? errno : 0;
	if (e != want) FAIL("%s: O_TMPFILE gives %d (%s), not %d", dir, e, strerror(e), want);
	if (fd >= 0) close(fd);
	OP("rename", rename(want ? mark : x, y));
	OP("unlink", unlink(want ? mark : y));
	OP("mkdir", mkdir(x, 0755));
	if (!want) OP("rmdir", rmdir(x));
	OP("symlink", symlink("mark", x));
	OP("lchown", lchown(want ? mark : x, 0, 0));
	if (!want) unlink(x);
	OP("link", link(mark, x));
	if (!want) unlink(x);
	OP("mkfifo", mkfifo(x, 0600));
	if (!want) unlink(x);
	OP("mknod", mknod(x, S_IFREG | 0600, 0));
	if (!want) unlink(x);
	OP("chmod", chmod(mark, 0600));
	OP("chown", chown(mark, 0, 0));
	OP("truncate", truncate(mark, 0));
	OP("utimensat", utimensat(AT_FDCWD, mark, ts, 0));
	OP("utimensat of the link", utimensat(AT_FDCWD, mark, ts, AT_SYMLINK_NOFOLLOW));
	OP("setxattr", setxattr(mark, "trusted.t", "1", 1, 0));
	OP("access", access(mark, W_OK));
	return 0;
}

/* a mounted, b its bind; the paths used for a: itself, a symlink, relative */
static int round_with(const char *a)
{
	if (mount("t", P "/a", "tmpfs", 0, "size=1m")) FAIL("mount: %s", strerror(errno));
	close(open(P "/a/mark", O_CREAT | O_WRONLY, 0600));
	if (mount(P "/a", P "/b", NULL, MS_BIND, NULL)) FAIL("bind: %s", strerror(errno));
	if (seen(P "/a") != 1 || seen(P "/b") != 1) FAIL("%s: before: a %d b %d", a, seen(P "/a"), seen(P "/b"));
	if (!id_right(P "/a") || !id_right(P "/b")) FAIL("statx names another mount than mountinfo");
	if (!rename(P "/a/mark", P "/b/m2") || errno != EXDEV) FAIL("rename from a to b: %s, not EXDEV", strerror(errno));
	if (!link(P "/a/mark", P "/b/m2") || errno != EXDEV) FAIL("link from a to b: %s, not EXDEV", strerror(errno));

	if (mount(NULL, a, NULL, MS_SHARED, NULL)) FAIL("%s: MS_SHARED: %s", a, strerror(errno));
	if (seen(P "/a") != 3 || seen(P "/b") != 1) FAIL("%s: shared: a %d b %d", a, seen(P "/a"), seen(P "/b"));
	if (mount(NULL, a, NULL, MS_PRIVATE, NULL) || seen(P "/a") != 1) FAIL("%s: private again: a %d", a, seen(P "/a"));

	if (mount(NULL, a, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL)) FAIL("%s: remount: %s", a, strerror(errno));
	if (seen(P "/a") != 5 || seen(P "/b") != 1) FAIL("%s: read-only: a %d b %d", a, seen(P "/a"), seen(P "/b"));
	if (changes(P "/a", EROFS) || changes(P "/b", 0)) return 1;
	if (mount(NULL, a, NULL, MS_REMOUNT | MS_BIND, NULL)) FAIL("%s: remount rw: %s", a, strerror(errno));

	if (mount(a, P "/c", NULL, MS_MOVE, NULL)) FAIL("%s: MS_MOVE: %s", a, strerror(errno));
	if (seen(P "/a") || seen(P "/b") != 1 || seen(P "/c") != 1) FAIL("%s: moved: a %d b %d c %d", a, seen(P "/a"), seen(P "/b"), seen(P "/c"));
	if (mount(P "/c", P "/a", NULL, MS_MOVE, NULL)) FAIL("%s: MS_MOVE back: %s", a, strerror(errno));

	int fd = open(P "/b/held", O_CREAT | O_RDWR, 0600);   /* holds b, not a */
	if (!umount(P "/b") || errno != EBUSY) FAIL("umount of b with a file open in it: %s, not EBUSY", strerror(errno));
	if (umount(a)) FAIL("%s: umount: %s", a, strerror(errno));
	close(fd);
	if (seen(P "/a") || seen(P "/b") != 1) FAIL("%s: after umount: a %d b %d", a, seen(P "/a"), seen(P "/b"));
	if (!access(P "/a/mark", F_OK) || access(P "/b/mark", F_OK)) FAIL("%s: after umount the file shows in the wrong place", a);
	if (rmdir(P "/a") || mkdir(P "/a", 0755)) FAIL("%s: the place it was unmounted from: %s", a, strerror(errno));
	mkdir(P "/b/dir", 0755);   /* a bind's source is no mount point itself */
	if (mount(P "/b/dir", P "/c", NULL, MS_BIND, NULL)) FAIL("bind of b/dir: %s", strerror(errno));
	if (!umount(P "/b/dir") || errno != EINVAL) FAIL("umount of a bind's source: %s, not EINVAL", strerror(errno));
	if (!mount(NULL, P "/b/dir", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL) || errno != EINVAL)
		FAIL("remount of a bind's source: %s, not EINVAL", strerror(errno));
	if (seen(P "/c") != 1 || umount(P "/c")) FAIL("the bind of b/dir: %d, %s", seen(P "/c"), strerror(errno));
	if (umount(P "/b")) FAIL("umount b: %s", strerror(errno));
	return 0;
}

/* a read-only bind of "/" leaves "/" itself writable */
static int root_bound(void)
{
	if (mount("/", P "/c", NULL, MS_BIND, NULL)) FAIL("bind of /: %s", strerror(errno));
	if (mount(NULL, P "/c", NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL)) FAIL("remount of the bind of /: %s", strerror(errno));
	if (mkdir("/mountwhich.r", 0755)) FAIL("mkdir in / with a read-only bind of it elsewhere: %s", strerror(errno));
	if (!rmdir(P "/c/mountwhich.r") || errno != EROFS) FAIL("rmdir in the read-only bind of /: %s, not EROFS", strerror(errno));
	if (rmdir("/mountwhich.r")) FAIL("rmdir in /: %s", strerror(errno));
	if (seen(P "/c") != 5 || seen("/") & 4) FAIL("a read-only bind of /: %d, / %d", seen(P "/c"), seen("/"));
	if (umount(P "/c")) FAIL("umount of the bind of /: %s", strerror(errno));
	return 0;
}

int main(void)
{
	mkdir(P, 0755);
	if (unshare(CLONE_NEWNS)) FAIL("unshare: %s", strerror(errno));
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) FAIL("private /: %s", strerror(errno));
	if (mount("top", P, "tmpfs", 0, "size=8m")) FAIL("mount " P ": %s", strerror(errno));
	mkdir(P "/a", 0755); mkdir(P "/b", 0755); mkdir(P "/c", 0755);
	if (symlink(P "/a", P "/link") || chdir(P)) FAIL("symlink, chdir: %s", strerror(errno));
	if (round_with(P "/a") || round_with(P "/link") || round_with("a") || round_with("./b/../a") || root_bound()) return 1;
	if (chdir("/") || umount(P)) FAIL("umount " P ": %s", strerror(errno));
	rmdir(P);
	puts("OK");
	return 0;
}
