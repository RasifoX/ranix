/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A name below a directory descriptor is looked up where the directory is, also
 * in a bind of "/" elsewhere: what is mounted in the bind alone is found, what
 * is mounted in the tree itself is not. systemd's service sandbox works that
 * way (its copy of "/" at /run/systemd/mount-rootfs gets a sysfs of its own, and
 * statx of "cgroup" below its fs directory asks whether a mount is there).
 * Root. FAIL lines, then OK or FAILED n. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

static int fails;
#define CHECK(c, what) do { int e_ = errno; if (!(c)) { printf("FAIL %s (errno %d)\n", what, e_); fails++; } } while (0)

static void put(const char *p) { close(open(p, O_CREAT | O_WRONLY, 0644)); }
static int has(int dfd, const char *n) { struct stat st; return fstatat(dfd, n, &st, 0) == 0; }

int main(void)
{
	const char *copy = "/tmp/bdfd/copy";
	if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) {
		printf("FAIL unshare (errno %d)\nFAILED 1\n", errno);
		return 1;
	}
	mkdir("/tmp/bdfd", 0755);
	mkdir(copy, 0755);
	mkdir("/tmp/bdfd-m", 0755);
	/* in the tree: m, with a mount of its own at m/sub */
	CHECK(mount("t", "/tmp/bdfd-m", "tmpfs", 0, NULL) == 0, "tmpfs");
	mkdir("/tmp/bdfd-m/sub", 0755);
	CHECK(mount("t", "/tmp/bdfd-m/sub", "tmpfs", 0, NULL) == 0, "tmpfs below it");
	put("/tmp/bdfd-m/sub/tree");
	CHECK(mount("/", copy, NULL, MS_BIND | MS_REC, NULL) == 0, "rbind of /");

	/* in the copy: another filesystem over m, whose sub is a plain directory */
	char m[128], p[160];
	snprintf(m, sizeof m, "%s/tmp/bdfd-m", copy);
	CHECK(mount("t", m, "tmpfs", 0, NULL) == 0, "tmpfs in the copy");
	snprintf(p, sizeof p, "%s/sub", m);
	mkdir(p, 0755);
	snprintf(p, sizeof p, "%s/sub/copy", m);
	put(p);

	int d = open(m, O_PATH | O_DIRECTORY | O_CLOEXEC), up = -1, sub = -1;
	CHECK(d >= 0 && has(d, "sub/copy") && !has(d, "sub/tree"), "below the directory");
	struct statx x;
	CHECK(statx(d, "sub", AT_NO_AUTOMOUNT, STATX_TYPE, &x) == 0 && !(x.stx_attributes & STATX_ATTR_MOUNT_ROOT),
	      "no mount at sub in the copy");
	CHECK((sub = openat(d, "sub", O_PATH | O_DIRECTORY)) >= 0 && has(sub, "copy"), "openat");
	up = open(copy, O_PATH | O_DIRECTORY | O_CLOEXEC);
	CHECK(up >= 0 && has(up, "tmp/bdfd-m/sub/copy") && !has(up, "tmp/bdfd-m/sub/tree"), "from the copy's root");
	CHECK(has(up, "../copy") && has(sub, "../sub/copy"), "\"..\"");

	/* and the tree itself is as it was */
	int t = open("/tmp/bdfd-m", O_PATH | O_DIRECTORY | O_CLOEXEC);
	CHECK(t >= 0 && has(t, "sub/tree") && !has(t, "sub/copy"), "the tree");
	CHECK(statx(t, "sub", AT_NO_AUTOMOUNT, STATX_TYPE, &x) == 0 && (x.stx_attributes & STATX_ATTR_MOUNT_ROOT),
	      "the tree's mount at sub");
	close(d); close(up); close(sub); close(t);
	umount2(m, MNT_DETACH);
	umount2(copy, MNT_DETACH);
	umount2("/tmp/bdfd-m", MNT_DETACH);
	if (fails) { printf("FAILED %d\n", fails); return 1; }
	puts("OK");
	return 0;
}
