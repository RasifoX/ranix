/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* inotify delivers by path, and an event on a path nothing watches is turned
 * away before the watch lists are walked. Every way a watch's path comes and
 * goes must keep that right: added, a directory watch hearing its names, a
 * non-canonical path ("dir/./f", "dir//f"), a watch carried along when its
 * directory is renamed (events then come at the new path, none at the old),
 * removed, and its instance closed. Usage: test_inotifyfilter [DIR]. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <poll.h>
#include <sys/stat.h>
#include <sys/inotify.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)

/* events read within ms: count of those for wd with any of mask */
static int events(int fd, int wd, uint32_t mask, int ms)
{
	char buf[4096] __attribute__((aligned(8)));
	int n = 0;
	struct pollfd p = { fd, POLLIN, 0 };
	while (poll(&p, 1, ms) > 0) {
		ssize_t r = read(fd, buf, sizeof buf);
		if (r <= 0) break;
		for (char *c = buf; c < buf + r; ) {
			struct inotify_event *e = (struct inotify_event *)c;
			if (e->wd == wd && (e->mask & mask)) n++;
			c += sizeof *e + e->len;
		}
		ms = 50;
	}
	return n;
}

static void touch(const char *p)
{
	int f = open(p, O_WRONLY | O_CREAT | O_APPEND, 0644);
	if (f >= 0) { if (write(f, "x", 1) < 0) {} close(f); }
}

int main(int argc, char **argv)
{
	const char *base = argc > 1 ? argv[1] : "/tmp";
	char d[128], d2[128], f[512], g[512], odd[512];
	snprintf(d, sizeof d, "%s/inf.%d", base, getpid());
	snprintf(d2, sizeof d2, "%s/inf2.%d", base, getpid());
	snprintf(f, sizeof f, "%s/f", d);
	CHECK(mkdir(d, 0755) == 0, "mkdir");
	touch(f);
	int fd = inotify_init1(IN_NONBLOCK);
	CHECK(fd >= 0, "init");

	/* a file watch hears writes to it, and nothing about other files */
	int wf = inotify_add_watch(fd, f, IN_MODIFY);
	CHECK(wf >= 0, "watch f");
	for (int i = 0; i < 50; i++) { snprintf(g, sizeof g, "%s/other%d", d, i); touch(g); unlink(g); }
	CHECK(events(fd, wf, IN_MODIFY, 100) == 0, "event on f from other files");
	touch(f);
	CHECK(events(fd, wf, IN_MODIFY, 1000) == 1, "f modify not heard");

	/* a watch added through a non-canonical path hears the canonical events */
	snprintf(odd, sizeof odd, "%s/.//f", d);
	int wf2 = inotify_add_watch(fd, odd, IN_MODIFY | IN_MASK_ADD);
	CHECK(wf2 == wf, "same file, same watch (%d %d)", wf2, wf);

	/* a directory watch hears its names */
	int wd = inotify_add_watch(fd, d, IN_CREATE);
	CHECK(wd >= 0, "watch d");
	snprintf(g, sizeof g, "%s/new", d);
	touch(g);
	CHECK(events(fd, wd, IN_CREATE, 1000) == 1, "create in d not heard");

	/* the directory renamed: both watches follow it, the new path hears */
	CHECK(rename(d, d2) == 0, "rename");
	events(fd, -1, 0, 100);   /* drain the move events */
	snprintf(f, sizeof f, "%s/f", d2);
	touch(f);
	CHECK(events(fd, wf, IN_MODIFY, 1000) == 1, "f modify after rename not heard");
	snprintf(g, sizeof g, "%s/new2", d2);
	touch(g);
	CHECK(events(fd, wd, IN_CREATE, 1000) == 1, "create after rename not heard");
	/* the old path is no one's now */
	CHECK(mkdir(d, 0755) == 0, "mkdir old");
	snprintf(g, sizeof g, "%s/f", d); touch(g);
	CHECK(events(fd, wf, IN_MODIFY, 100) == 0, "old path still heard by f's watch");
	unlink(g); rmdir(d);

	/* removed: nothing more */
	CHECK(inotify_rm_watch(fd, wf) == 0, "rm_watch");
	events(fd, -1, 0, 100);
	touch(f);
	CHECK(events(fd, wf, IN_MODIFY, 100) == 0, "removed watch still heard");

	/* a second instance on the same file, the first closed: the second hears */
	int fd2 = inotify_init1(IN_NONBLOCK);
	int w2 = inotify_add_watch(fd2, f, IN_MODIFY);
	int w3 = inotify_add_watch(fd, f, IN_MODIFY);
	CHECK(w2 >= 0 && w3 >= 0, "watch again");
	close(fd);
	touch(f);
	CHECK(events(fd2, w2, IN_MODIFY, 1000) == 1, "second instance not heard after first closed");
	close(fd2);

	unlink(f);
	snprintf(g, sizeof g, "%s/new", d2); unlink(g);
	snprintf(g, sizeof g, "%s/new2", d2); unlink(g);
	rmdir(d2);
	printf(fails ? "FAIL\n" : "OK\n");
	return fails != 0;
}
