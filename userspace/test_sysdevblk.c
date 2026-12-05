// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* /sys/dev/block, as Linux's: every block device with a node has
 * /sys/block/NAME/dev ("MAJ:MIN", the node's st_rdev) and a link
 * /sys/dev/block/MAJ:MIN -> ../../block/NAME, listed in that directory, through
 * which its attributes read the same. util-linux finds a device's sysfs
 * directory this way: without it losetup -a and -l listed nothing and
 * "losetup /dev/loop0" said ENOENT. A bound loop device's backing_file is
 * reached through the link too. Following the link needs ".." to climb one
 * uncached sysfs directory at a time, and a relative link met in one to go on
 * from its own directory; the walk lost both. Partitions sit inside their
 * disk's directory (sda/sda1, with "partition" and "start"), not in
 * /sys/block itself, and /sys/class/block links every device: lsblk builds its
 * tree from that. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/loop.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static int slurp(const char *path, char *buf, size_t sz)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0) return -1;
	ssize_t n = read(fd, buf, sz - 1);
	close(fd);
	if (n < 0) return -1;
	buf[n] = 0;
	return (int)n;
}

static int listed(const char *dir, const char *name)
{
	DIR *d = opendir(dir);
	if (!d) return 0;
	struct dirent *e;
	int found = 0;
	while ((e = readdir(d))) if (!strcmp(e->d_name, name)) found = 1;
	closedir(d);
	return found;
}

/* one device: dev file, node, link, listing, an attribute read through it */
static int check_dev(const char *name)
{
	char p[256], devs[32], node[64], link[128], a[64], b[64];
	snprintf(p, sizeof p, "/sys/block/%s/dev", name);
	if (slurp(p, devs, sizeof devs) < 0) return 0;   /* kernel only: no node, no number */
	unsigned ma, mi;
	CHECK(sscanf(devs, "%u:%u\n", &ma, &mi) == 2 && devs[strlen(devs) - 1] == '\n', "%s: dev file '%s'", name, devs);
	snprintf(p, sizeof p, "/sys/block/%s", name);
	CHECK(listed(p, "dev"), "%s: dev not listed in its directory", name);
	struct stat st;
	snprintf(node, sizeof node, "/dev/%s", name);
	CHECK(stat(node, &st) == 0 && S_ISBLK(st.st_mode) && major(st.st_rdev) == ma && minor(st.st_rdev) == mi,
	      "%s: node %u:%u, dev file %u:%u", name, major(st.st_rdev), minor(st.st_rdev), ma, mi);
	char mm[24];
	snprintf(mm, sizeof mm, "%u:%u", ma, mi);
	snprintf(p, sizeof p, "/sys/dev/block/%s", mm);
	/* where the link leads, not its text: Linux's goes into /sys/devices */
	char rl[PATH_MAX], rd[PATH_MAX], dir[96];
	snprintf(dir, sizeof dir, "/sys/block/%s", name);
	CHECK(realpath(p, rl) && realpath(dir, rd) && !strcmp(rl, rd), "%s: %s leads to '%s', %s is '%s' (errno %d)",
	      name, p, rl, dir, rd, errno);
	(void)link;
	CHECK(lstat(p, &st) == 0 && S_ISLNK(st.st_mode), "%s: %s not a link", name, p);
	CHECK(listed("/sys/dev/block", mm), "%s: %s not listed in /sys/dev/block", name, mm);
	snprintf(p, sizeof p, "/sys/dev/block/%s/size", mm);
	int ra = slurp(p, a, sizeof a);
	snprintf(p, sizeof p, "/sys/block/%s/size", name);
	int rb = slurp(p, b, sizeof b);
	CHECK(ra > 0 && rb > 0 && !strcmp(a, b), "%s: size through the link '%s', direct '%s'", name, ra > 0 ? a : "", rb > 0 ? b : "");
	return 1;
}

/* a bound loop device: what losetup -a reads, through the number */
static void check_loop(void)
{
	const char *img = "/tmp/sysdevblk.img";
	int f = open(img, O_RDWR | O_CREAT | O_TRUNC, 0600);
	int ctl = open("/dev/loop-control", O_RDWR);
	if (f < 0 || ctl < 0 || ftruncate(f, 1 << 20)) { CHECK(0, "loop setup"); return; }
	int n = ioctl(ctl, LOOP_CTL_GET_FREE);
	char dev[32], p[96], bf[128];
	snprintf(dev, sizeof dev, "/dev/loop%d", n);
	int l = open(dev, O_RDWR);
	if (n < 0 || l < 0 || ioctl(l, LOOP_SET_FD, f)) { CHECK(0, "loop bind %s", dev); goto out; }
	struct stat st;
	if (fstat(l, &st) == 0) {
		snprintf(p, sizeof p, "/sys/dev/block/%u:%u/loop/backing_file", major(st.st_rdev), minor(st.st_rdev));
		CHECK(slurp(p, bf, sizeof bf) > 0 && !strcmp(bf, "/tmp/sysdevblk.img\n"), "%s: backing_file '%s'", p, bf);
	}
	snprintf(p, sizeof p, "/sys/block/loop%d", n);
	CHECK(listed(p, "loop"), "%s: loop not listed", p);
	ioctl(l, LOOP_CLR_FD, 0);
out:
	if (l >= 0) close(l);
	close(ctl);
	close(f);
	unlink(img);
}

/* /sys/class/block: each name a link to its directory, a partition's inside
 * its disk's; the same place /sys/dev/block names. Returns partitions seen. */
static int check_class(void)
{
	DIR *d = opendir("/sys/class/block");
	if (!d) { CHECK(0, "no /sys/class/block"); return 0; }
	struct dirent *e;
	int parts = 0;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		char p[PATH_MAX + 16], t[PATH_MAX], t2[PATH_MAX], v[64];
		snprintf(p, sizeof p, "/sys/class/block/%s", e->d_name);
		struct stat ls;
		CHECK(lstat(p, &ls) == 0 && S_ISLNK(ls.st_mode), "%s is not a link", p);
		if (!realpath(p, t)) { CHECK(0, "%s leads nowhere", p); continue; }
		const char *base = strrchr(t, '/') + 1;
		CHECK(!strcmp(base, e->d_name), "%s leads to %s: not its own name", p, t);
		char devf[PATH_MAX + 8];
		snprintf(devf, sizeof devf, "%s/dev", t);
		if (slurp(devf, v, sizeof v) > 0) {   /* numbered: /sys/dev/block leads to the same place */
			v[strcspn(v, "\n")] = 0;
			snprintf(p, sizeof p, "/sys/dev/block/%s", v);
			CHECK(realpath(p, t2) && !strcmp(t, t2), "%s leads to %s, /sys/class/block/%s to %s", p, t2, e->d_name, t);
		}
		snprintf(p, sizeof p, "%s/partition", t);
		int isp = slurp(p, v, sizeof v) > 0;
		if (!isp) { CHECK(listed("/sys/block", e->d_name), "disk %s not in /sys/block", e->d_name); continue; }
		parts++;
		/* a partition: inside its disk's directory, which /sys/block lists */
		char diskdir[PATH_MAX], rdisk[PATH_MAX];
		snprintf(diskdir, sizeof diskdir, "%.*s", (int)(base - 1 - t), t);
		const char *disk = strrchr(diskdir, '/') + 1;
		snprintf(p, sizeof p, "/sys/block/%s", disk);
		CHECK(realpath(p, rdisk) && !strcmp(rdisk, diskdir), "partition %s: its directory is in %s, /sys/block/%s is %s",
		      e->d_name, diskdir, disk, rdisk);
		CHECK(atoi(v) >= 1, "%s: partition '%s'", e->d_name, v);
		CHECK(!listed("/sys/block", e->d_name), "partition %s listed in /sys/block", e->d_name);
		CHECK(listed(p, e->d_name), "partition %s not listed in %s", e->d_name, p);
		snprintf(p, sizeof p, "%s/start", t);
		CHECK(slurp(p, v, sizeof v) > 0, "%s missing", p);
	}
	closedir(d);
	return parts;
}

int main(void)
{
	DIR *d = opendir("/sys/block");
	if (!d) { puts("FAIL no /sys/block"); return 1; }
	struct dirent *e;
	int seen = 0;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		seen += check_dev(e->d_name);
	}
	closedir(d);
	CHECK(seen > 0, "no block device has a dev file");
	CHECK(listed("/sys/dev", "block") && listed("/sys/dev", "char"), "/sys/dev lists block and char");
	struct stat st;
	CHECK(stat("/sys/dev/char", &st) == 0 && S_ISDIR(st.st_mode), "/sys/dev/char");
	/* ".." below uncached directories goes up one level, not to the
	 * nearest cached one (it went from /sys/dev/block to /sys) */
	CHECK(listed("/sys/dev/block/..", "char") && !listed("/sys/dev/block/..", "kernel"), "/sys/dev/block/.. is not /sys/dev");
	CHECK(stat("/sys/dev/block/../../block", &st) == 0 && S_ISDIR(st.st_mode), "/sys/dev/block/../../block");
	CHECK(listed("/sys/class/net/../../dev/block/../char/..", "block"), "a chain of .. through uncached directories");
	/* the test disks carry a GPT partition from sector 2048 (Makefile gpt-test.img) */
	CHECK(check_class() > 0, "no partition in /sys/class/block");
	check_loop();
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
