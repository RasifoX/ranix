/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A bind mount reports the type of the filesystem it shows, as Linux: statfs
 * on a read-only bind of a cgroup2 mount is CGROUP2_SUPER_MAGIC (systemd's
 * sandbox does exactly that with /sys/fs/cgroup; logind checks it), and
 * mountinfo names cgroup2. Root, own mount namespace. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

int main(void)
{
	if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) { printf("FAIL unshare: %s\n", strerror(errno)); return 1; }
	mkdir("/tmp/bst.a", 0755); mkdir("/tmp/bst.b", 0755);
	int bad = 0;
	if (mount("none", "/tmp/bst.a", "cgroup2", 0, NULL)) { printf("FAIL mount cgroup2: %s\n", strerror(errno)); return 1; }
	if (mount("/tmp/bst.a", "/tmp/bst.b", NULL, MS_BIND, NULL) ||
	    mount(NULL, "/tmp/bst.b", NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL)) { printf("FAIL bind: %s\n", strerror(errno)); bad = 1; }
	struct statfs a, b;
	if (statfs("/tmp/bst.a", &a) || statfs("/tmp/bst.b", &b)) { printf("FAIL statfs: %s\n", strerror(errno)); bad = 1; }
	else if (b.f_type != 0x63677270 || a.f_type != b.f_type) { printf("FAIL the bind's f_type is %#lx, the source's %#lx, Linux both 0x63677270\n", (unsigned long)b.f_type, (unsigned long)a.f_type); bad = 1; }
	FILE *mi = fopen("/proc/self/mountinfo", "r");
	char line[512]; int seen = 0;
	while (mi && fgets(line, sizeof line, mi)) if (strstr(line, " /tmp/bst.b ") && strstr(line, " - cgroup2 ")) seen = 1;
	if (mi) fclose(mi);
	if (!seen) { puts("FAIL mountinfo does not name the bind cgroup2"); bad = 1; }
	umount("/tmp/bst.b"); umount("/tmp/bst.a"); rmdir("/tmp/bst.b"); rmdir("/tmp/bst.a");
	puts(bad ? "FAILED" : "OK");
	return bad;
}
