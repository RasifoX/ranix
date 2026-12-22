// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* An inotify watch ends with the last mount of its filesystem, and only then:
 * not when its path is unmounted in another mount namespace, nor when a bind of
 * the filesystem or another one mounted over the path goes; when the last mount
 * is another namespace's, it ends as that namespace goes. systemd lost its
 * watches on cgroup.events when a service's sandbox unmounted /sys/fs/cgroup.
 * Run as root. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails, in;
static char mp[64], other[64], file[96];
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

/* what the watch got: one bit each for IN_MODIFY, IN_UNMOUNT, IN_IGNORED */
static int got(int ms)
{
	struct pollfd p = { in, POLLIN, 0 };
	char b[4096] __attribute__((aligned(8)));
	int m = 0;
	while (!(m & 4) && poll(&p, 1, ms) > 0) {
		ssize_t n = read(in, b, sizeof b);
		for (char *q = b; n > 0 && q < b + n; ) {
			struct inotify_event *e = (struct inotify_event *)q;
			m |= (e->mask & IN_MODIFY ? 1 : 0) | (e->mask & IN_UNMOUNT ? 2 : 0) | (e->mask & IN_IGNORED ? 4 : 0);
			q += sizeof(*e) + e->len;
		}
	}
	return m;
}

static void put(void)
{
	int fd = open(file, O_WRONLY | O_APPEND);
	if (fd < 0 || write(fd, "x", 1) != 1) CHECK(0, "write: %s", strerror(errno));
	close(fd);
}

static void alive(const char *after)
{
	int e = got(200);
	CHECK(e == 0, "%s: events %d", after, e);
	put();
	e = got(200);
	CHECK(e == 1, "a write after %s: events %d", after, e);
}

/* a child with a mount namespace of its own; it unmounts mp there when um, says
 * so on up, and stays until dn closes */
static pid_t ns_child(int um, int *up, int *dn)
{
	int a[2], b[2];
	if (pipe(a) || pipe(b)) return -1;
	pid_t c = fork();
	if (c == 0) {
		char ch = 'n';
		close(a[0]);
		close(b[1]);
		close(in);
		if (unshare(CLONE_NEWNS) == 0 && mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) == 0 &&
		    (!um || umount(mp) == 0)) ch = 'y';
		if (write(a[1], &ch, 1) != 1 || read(b[0], &ch, 1) < 0) _exit(1);
		_exit(0);
	}
	close(a[1]);
	close(b[0]);
	*up = a[0];
	*dn = b[1];
	return c;
}

int main(void)
{
	char ch = 0;
	int up, dn;
	snprintf(mp, sizeof mp, "/tmp/unmw.%d", getpid());
	snprintf(other, sizeof other, "/tmp/unmw-b.%d", getpid());
	snprintf(file, sizeof file, "%s/file", mp);
	mkdir(mp, 0755);
	mkdir(other, 0755);
	if (mount("none", mp, "tmpfs", 0, NULL)) { printf("FAIL mount: %s\n", strerror(errno)); return 1; }
	mount(NULL, mp, NULL, MS_PRIVATE, NULL);
	close(open(file, O_CREAT | O_WRONLY, 0644));
	in = inotify_init1(IN_NONBLOCK);
	CHECK(inotify_add_watch(in, file, IN_MODIFY) > 0, "inotify_add_watch: %s", strerror(errno));
	alive("nothing");

	pid_t c = ns_child(1, &up, &dn);
	CHECK(read(up, &ch, 1) == 1 && ch == 'y', "the unmount in another namespace");
	alive("an unmount in another namespace");
	close(dn);
	waitpid(c, NULL, 0);
	alive("that namespace's end");

	CHECK(mount(mp, other, NULL, MS_BIND, NULL) == 0 && umount(other) == 0, "a bind elsewhere: %s", strerror(errno));
	alive("a bind's unmount");
	CHECK(mount("none", mp, "tmpfs", 0, NULL) == 0 && umount(mp) == 0, "a mount on top: %s", strerror(errno));
	alive("the unmount of another filesystem on top");

	ch = 0;
	c = ns_child(0, &up, &dn);
	CHECK(read(up, &ch, 1) == 1 && ch == 'y', "a namespace with a copy of the mount");
	CHECK(umount(mp) == 0, "umount: %s", strerror(errno));
	int e = got(300);
	CHECK(e == 0, "unmounted here, still mounted there: events %d", e);
	close(dn);
	waitpid(c, NULL, 0);
	e = got(3000);
	CHECK(e == 6, "the last mount went with its namespace: events %d", e);

	rmdir(mp);
	rmdir(other);
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
