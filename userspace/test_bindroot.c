/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A bind of "/" in another place is not the root: ".." from it leads to where it
 * was bound, a directory opened below it is at the path below it, and a mount made
 * or changed through such an open directory is the one there, not the one at the
 * same path from the root (systemd sets up a service's view that way). For a
 * process whose root is such a bind it is the root, and ".." stays. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int bad;
static char at[200], buf[4096], want_path[600];

static void want(int ok, const char *what)
{
	if (ok) return;
	printf("FAIL: %s (%s)\n", what, strerror(errno));
	bad = 1;
}

static const char *in(const char *rest)
{
	static char s[4][600];
	static int i;
	i = (i + 1) % 4;
	snprintf(s[i], sizeof s[i], "%s%s", at, rest);
	return s[i];
}

static int same(const char *a, int fd)
{
	struct stat x, y;
	return !stat(a, &x) && !fstat(fd, &y) && x.st_ino == y.st_ino && x.st_dev == y.st_dev;
}

/* mount(2) on a directory held open, by its /proc/self/fd link */
static int mount_at(const char *what, const char *dir, unsigned long flags)
{
	char link[64];
	int fd = open(dir, O_PATH | O_NOFOLLOW);
	if (fd < 0) return -1;
	snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
	int r = mount(what, link, NULL, flags, NULL), e = errno;
	close(fd);
	errno = e;
	return r;
}

/* R/b shows "/", and below it R again */
static void up_and_down(void)
{
	int b = open(in("/b"), O_RDONLY | O_DIRECTORY);
	want(b >= 0, "open the bind");
	int up = openat(b, "..", O_RDONLY | O_DIRECTORY);
	want(up >= 0 && same(at, up), "'..' of the open bind is where it was bound");
	close(up);
	up = open(in("/b/.."), O_RDONLY | O_DIRECTORY);
	want(up >= 0 && same(at, up), "'..' in a path through the bind");
	close(up);
	snprintf(want_path, sizeof want_path, "%s/b%s/d", at, at);
	int d = open(want_path, O_RDONLY | O_DIRECTORY);
	want(d >= 0, "open a directory below the bind");
	want(!fchdir(d) && getcwd(buf, sizeof buf) && !strcmp(buf, want_path), "its path as a working directory");
	want(!chdir("../b/.."), "go up and round again");
	snprintf(want_path, sizeof want_path, "%s/b%s", at, at);
	want(getcwd(buf, sizeof buf) && !strcmp(buf, want_path), "the path after it");
	if (chdir("/")) bad = 1;
	close(d);
	close(b);
}

/* A directory below the bind is covered and made read-only while files of the
 * directory it lies in are open for writing */
static void cover(void)
{
	snprintf(want_path, sizeof want_path, "%s/b%s/d", at, at);
	int wr = open(in("/w"), O_CREAT | O_WRONLY, 0600);
	want(!mount_at(in("/none"), want_path, MS_BIND), "bind over a directory below it");
	want(!mount_at(NULL, want_path, MS_BIND | MS_REMOUNT | MS_RDONLY | MS_NOEXEC), "make that read-only");
	strcat(want_path, "/new");
	want(open(want_path, O_CREAT | O_WRONLY, 0600) < 0 && errno == EROFS, "it is read-only");
	int fd = open(in("/new"), O_CREAT | O_WRONLY, 0600);
	want(fd >= 0, "what it lies in is not");
	close(fd);
	close(wr);
	unlink(in("/new"));
	unlink(in("/w"));
}

/* with the bind as its root a process cannot leave it by a directory it had open */
static int jailed(void)
{
	int b = open(in("/b"), O_RDONLY | O_DIRECTORY), d = open(at, O_RDONLY | O_DIRECTORY);
	int j = open(in("/j"), O_RDONLY | O_DIRECTORY);
	want(!chroot(in("/j")), "chroot into a bind");
	want(!fchdir(j), "stand on it by a directory opened before");
	want(!chdir(".."), "go up from it");
	want(!access("inside", F_OK), "the bind is the root: '..' stays");
	want(openat(j, "../inside", O_RDONLY) >= 0, "and from the open directory");
	(void)b; (void)d;
	return bad;
}

int main(int argc, char **argv)
{
	int st;
	snprintf(at, sizeof at, "%s/bindroot", argc > 1 ? argv[1] : "/tmp");
	fflush(stdout);
	pid_t p = fork();
	if (!p) {
		if (unshare(CLONE_NEWNS)) { puts("skip: no mount namespaces here"); _exit(0); }
		mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
		mkdir(at, 0755);
		want(!mount("tmpfs", at, "tmpfs", 0, NULL), "mount a tmpfs");
		mkdir(in("/b"), 0755); mkdir(in("/d"), 0755); mkdir(in("/none"), 0755);
		mkdir(in("/j"), 0755); mkdir(in("/jail"), 0755);
		close(open(in("/jail/inside"), O_CREAT | O_WRONLY, 0600));
		want(!mount("/", in("/b"), NULL, MS_BIND | MS_REC, NULL), "bind /");
		want(!mount(in("/jail"), in("/j"), NULL, MS_BIND, NULL), "bind a directory");
		up_and_down();
		cover();
		fflush(stdout);
		pid_t c = fork();
		if (!c) { int r = jailed(); fflush(stdout); _exit(r); }
		waitpid(c, &st, 0);
		if (st) bad = 1;
		fflush(stdout);
		_exit(bad);
	}
	waitpid(p, &st, 0);
	rmdir(at);
	puts(st ? "FAIL" : "OK");
	return st != 0;
}
