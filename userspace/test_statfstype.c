/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2 */
/* statfs and statvfs of each filesystem Linux and Ranix both have: the type number
 * programs branch on, and the sizes. One that keeps no blocks says 0 and df leaves it
 * out. Ranix gave ramfs's number for five of them (ext3's too) and devpts's for /dev,
 * and made up 1024 blocks for /proc, /sys and /dev. Root. FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <unistd.h>

enum { NONE, SOME, ANY };   /* blocks: 0, some, not compared */
static const struct { const char *type, *opt; unsigned long magic; int blocks; } fs[] = {
	{ "proc",      "",        0x9fa0,     NONE },
	{ "sysfs",     "",        0x62656572, NONE },
	{ "tmpfs",     "size=1m", 0x01021994, SOME },
	{ "ramfs",     "",        0x858458f6, NONE },
	{ "devpts",    "",        0x1cd1,     NONE },
	{ "devtmpfs",  "",        0x01021994, ANY },   /* Linux's has tmpfs's limit, Ranix's has none */
	{ "mqueue",    "",        0x19800202, NONE },
	{ "cgroup2",   "",        0x63677270, NONE },
	{ "hugetlbfs", "",        0x958458f6, NONE },
	{ "overlay",   "lowerdir=l,upperdir=u,workdir=w", 0x794c7630, SOME },
};

int main(void)
{
	int bad = 0;
	char dir[] = "/tmp/statfstype.XXXXXX";
	if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) || !mkdtemp(dir) ||
	    mount("t", dir, "tmpfs", 0, "") || chdir(dir) || mkdir("m", 0755) || mkdir("l", 0755) || mkdir("u", 0755) || mkdir("w", 0755)) {
		perror("FAIL: setup");
		return 1;
	}
	for (unsigned i = 0; i < sizeof fs / sizeof *fs; i++) {
		char opt[256];
		snprintf(opt, sizeof opt, "%s", fs[i].opt);
		if (!strcmp(fs[i].type, "overlay")) snprintf(opt, sizeof opt, "lowerdir=%s/l,upperdir=%s/u,workdir=%s/w", dir, dir, dir);
		if (mount("x", "m", fs[i].type, 0, opt)) {
			if (errno == ENODEV) continue;   /* a kernel without it */
			printf("FAIL: mount %s: %s\n", fs[i].type, strerror(errno));
			bad = 1;
			continue;
		}
		struct statfs a = { 0 }, b = { 0 };
		struct statvfs v = { 0 };
		int fd = open("m", O_RDONLY | O_DIRECTORY);
		if (statfs("m", &a) || fstatfs(fd, &b) || statvfs("m", &v)) { printf("FAIL: statfs %s: %s\n", fs[i].type, strerror(errno)); bad = 1; }
		if ((unsigned long)a.f_type != fs[i].magic || a.f_type != b.f_type) { printf("FAIL: %s is %#lx, through its fd %#lx, want %#lx\n", fs[i].type, (unsigned long)a.f_type, (unsigned long)b.f_type, fs[i].magic); bad = 1; }
		if (fs[i].blocks != ANY && (fs[i].blocks == SOME) != (a.f_blocks > 0)) { printf("FAIL: %s has %lu blocks\n", fs[i].type, (unsigned long)a.f_blocks); bad = 1; }
		if (a.f_bfree > a.f_blocks || a.f_ffree > a.f_files || a.f_bavail > a.f_bfree) { printf("FAIL: %s has more free than there is\n", fs[i].type); bad = 1; }
		if (a.f_bsize <= 0 || a.f_frsize != a.f_bsize || v.f_frsize != (unsigned long)a.f_bsize || a.f_namelen != 255) { printf("FAIL: %s: block size %ld, fragment %ld, names of %ld\n", fs[i].type, (long)a.f_bsize, (long)a.f_frsize, (long)a.f_namelen); bad = 1; }
		close(fd);
		if (umount("m")) { printf("FAIL: umount %s: %s\n", fs[i].type, strerror(errno)); bad = 1; }
	}
	chdir("/");
	umount(dir);
	rmdir(dir);
	puts(bad ? "FAIL" : "OK");
	return bad;
}
