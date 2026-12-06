// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* An unmount ends the inotify watches on that filesystem: a watch on a file in
 * it, and one on its root, each get IN_UNMOUNT then IN_IGNORED (Linux
 * fsnotify_unmount_inodes; LTP inotify03, whose read waited for ever). A watch
 * outside it keeps going. Run as root. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

int main(void)
{
	char mp[64], f[96], out[64];
	snprintf(mp, sizeof mp, "/tmp/inumnt.%d", getpid());
	snprintf(f, sizeof f, "%s/file", mp);
	snprintf(out, sizeof out, "/tmp/inumnt-out.%d", getpid());
	mkdir(mp, 0755);
	mkdir(out, 0755);
	if (mount("none", mp, "tmpfs", 0, NULL)) { printf("FAIL mount: %s\n", strerror(errno)); return 1; }
	close(open(f, O_CREAT | O_WRONLY, 0644));
	int in = inotify_init1(IN_NONBLOCK);
	int wf = inotify_add_watch(in, f, IN_ALL_EVENTS);
	int wr = inotify_add_watch(in, mp, IN_ALL_EVENTS);
	int wo = inotify_add_watch(in, out, IN_ALL_EVENTS);
	CHECK(in >= 0 && wf > 0 && wr > 0 && wo > 0, "setup of the watches");
	CHECK(umount(mp) == 0, "umount: %s", strerror(errno));

	int unm_f = 0, ign_f = 0, unm_r = 0, ign_r = 0, other = 0, order_ok = 1;
	struct pollfd pf = { in, POLLIN, 0 };
	char buf[4096] __attribute__((aligned(8)));
	while (poll(&pf, 1, 1000) > 0) {
		ssize_t n = read(in, buf, sizeof buf);
		if (n <= 0) break;
		for (char *p = buf; p < buf + n; ) {
			struct inotify_event *e = (struct inotify_event *)p;
			if (e->wd == wf && (e->mask & IN_UNMOUNT)) unm_f++;
			else if (e->wd == wf && (e->mask & IN_IGNORED)) { ign_f++; if (!unm_f) order_ok = 0; }
			else if (e->wd == wr && (e->mask & IN_UNMOUNT)) unm_r++;
			else if (e->wd == wr && (e->mask & IN_IGNORED)) { ign_r++; if (!unm_r) order_ok = 0; }
			else if (e->wd == wo) other++;
			p += sizeof(*e) + e->len;
		}
	}
	CHECK(unm_f == 1 && ign_f == 1, "the file's watch: %d IN_UNMOUNT, %d IN_IGNORED", unm_f, ign_f);
	CHECK(unm_r == 1 && ign_r == 1, "the root's watch: %d IN_UNMOUNT, %d IN_IGNORED", unm_r, ign_r);
	CHECK(order_ok, "IN_IGNORED came before IN_UNMOUNT");
	CHECK(other == 0, "%d events on a watch outside the mount", other);
	close(open(f, O_CREAT | O_WRONLY, 0644));   /* now on the directory under it */
	char tf[96];
	snprintf(tf, sizeof tf, "%s/x", out);
	close(open(tf, O_CREAT | O_WRONLY, 0644));
	int got = 0;
	while (poll(&pf, 1, 500) > 0) {
		ssize_t n = read(in, buf, sizeof buf);
		if (n <= 0) break;
		for (char *p = buf; p < buf + n; ) {
			struct inotify_event *e = (struct inotify_event *)p;
			if (e->wd == wo && (e->mask & IN_CREATE)) got++;
			p += sizeof(*e) + e->len;
		}
	}
	CHECK(got == 1, "the watch outside the mount saw %d creates after the unmount", got);
	unlink(f);
	unlink(tf);
	rmdir(mp);
	rmdir(out);
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
