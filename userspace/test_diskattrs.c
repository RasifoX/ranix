/* SPDX-License-Identifier: EUPL-1.2 */
/* What a disk says about itself before anyone looks inside: ext_range, range,
 * removable and diskseq in /sys/block/DISK, the same sequence number in its
 * uevent and from BLKGETDISKSEQ, and none of them in a partition's directory.
 * A loop device is another disk each time it gets a file, so its number grows.
 * libblkid skips a disk without ext_range; then "mount UUID=" finds nothing until
 * udev has made its links. Usage: test_diskattrs. Prints OK. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define GETDISKSEQ _IOR(0x12, 128, unsigned long long)

static int bad;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); bad = 1; } while (0)

static int text(const char *dir, const char *name, char *b, int cap)
{
	char p[400];
	snprintf(p, sizeof p, "%s/%s", dir, name);
	int fd = open(p, O_RDONLY), n = fd < 0 ? -1 : (int)read(fd, b, (size_t)cap - 1);
	if (fd >= 0) close(fd);
	b[n > 0 ? n : 0] = '\0';
	return n;
}
static long long number(const char *dir, const char *name)
{
	char b[64], *end;
	if (text(dir, name, b, sizeof b) <= 0) return -1;
	long long v = strtoll(b, &end, 10);
	return end != b && !strcmp(end, "\n") ? v : -2;
}
static long long uevent_seq(const char *dir)
{
	char b[512];
	text(dir, "uevent", b, sizeof b);
	char *s = strstr(b, "\nDISKSEQ=");
	return s ? atoll(s + 9) : -1;
}

/* a partition says which disk it is on, and nothing of what only a disk has */
static void partition(const char *dir, long long seq)
{
	static const char *const only[] = { "range", "ext_range", "removable", "diskseq" };
	for (unsigned i = 0; i < sizeof only / sizeof only[0]; i++)
		if (number(dir, only[i]) >= 0) FAIL("%s has %s", dir, only[i]);
	if (uevent_seq(dir) != seq) FAIL("%s: DISKSEQ %lld, its disk's is %lld", dir, uevent_seq(dir), seq);
}

static void disk(const char *name)
{
	char dir[300], p[600];
	snprintf(dir, sizeof dir, "/sys/block/%s", name);
	long long ext = number(dir, "ext_range"), range = number(dir, "range"), rm = number(dir, "removable"), seq = number(dir, "diskseq");
	if (ext != 256 && ext != 1) FAIL("%s: ext_range %lld", name, ext);
	if (range < 0 || range > 256) FAIL("%s: range %lld", name, range);
	if (rm != 0 && rm != 1) FAIL("%s: removable %lld", name, rm);
	if (seq < 1) FAIL("%s: diskseq %lld", name, seq);
	if (uevent_seq(dir) != seq) FAIL("%s: DISKSEQ %lld in the uevent, diskseq %lld", name, uevent_seq(dir), seq);
	if (!strncmp(name, "zram", 4) && ext != 1) FAIL("%s takes no partitions, but ext_range is %lld", name, ext);
	unsigned long long v = 0;
	snprintf(p, sizeof p, "/dev/%s", name);
	int fd = open(p, O_RDONLY | O_NONBLOCK);
	if (fd >= 0) {
		if (ioctl(fd, GETDISKSEQ, &v) || (long long)v != seq) FAIL("%s: BLKGETDISKSEQ %llu (errno %d), diskseq %lld", name, v, errno, seq);
		close(fd);
	}
	DIR *d = opendir(dir);
	int listed = 0;
	for (struct dirent *e; d && (e = readdir(d));) {
		listed += !strcmp(e->d_name, "ext_range") || !strcmp(e->d_name, "removable") || !strcmp(e->d_name, "diskseq") || !strcmp(e->d_name, "range");
		snprintf(p, sizeof p, "%s/%s/partition", dir, e->d_name);
		if (e->d_name[0] == '.' || access(p, F_OK)) continue;
		*strrchr(p, '/') = '\0';
		partition(p, seq);
	}
	if (d) closedir(d);
	if (listed != 4) FAIL("%s: %d of the 4 files are listed", name, listed);
}

/* two files after each other in one loop device: two disks */
static void loop(void)
{
	char dev[40], dir[60], path[] = "/tmp/diskattrs.XXXXXX";
	int ctl = open("/dev/loop-control", O_RDWR), n = ctl < 0 ? -1 : ioctl(ctl, LOOP_CTL_GET_FREE);
	if (n < 0) { puts("SKIP the loop device: none here"); return; }
	snprintf(dev, sizeof dev, "/dev/loop%d", n);
	snprintf(dir, sizeof dir, "/sys/block/loop%d", n);
	int img = mkstemp(path);
	if (img < 0 || ftruncate(img, 1 << 20)) { FAIL("%s: errno %d", path, errno); return; }
	unlink(path);
	long long seen[3] = { number(dir, "diskseq") };
	for (int i = 1; i < 3; i++) {
		int lo = open(dev, O_RDWR), r;
		/* the file before goes with the last close, and udev may still be looking at it */
		for (int t = 0; (r = ioctl(lo, LOOP_SET_FD, img)) && errno == EBUSY && t < 100; t++) {
			close(lo);
			usleep(20000);
			lo = open(dev, O_RDWR);
		}
		if (r) { FAIL("LOOP_SET_FD: errno %d", errno); close(lo); break; }
		seen[i] = number(dir, "diskseq");
		if (seen[i] <= seen[i - 1]) FAIL("file %d in %s: diskseq %lld after %lld", i, dev, seen[i], seen[i - 1]);
		if (number(dir, "partscan") > 0) FAIL("partscan without LO_FLAGS_PARTSCAN");
		struct loop_info64 in;
		memset(&in, 0, sizeof in);
		in.lo_flags = LO_FLAGS_PARTSCAN;
		if (!ioctl(lo, LOOP_SET_STATUS64, &in) && number(dir, "partscan") == 0) FAIL("partscan 0 with LO_FLAGS_PARTSCAN");
		ioctl(lo, LOOP_CLR_FD, 0);
		close(lo);
	}
	close(img);
	close(ctl);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	int n = 0;
	DIR *d = opendir("/sys/block");
	for (struct dirent *e; d && (e = readdir(d));)
		if (e->d_name[0] != '.') { disk(e->d_name); n++; }
	if (d) closedir(d);
	if (!n) FAIL("no disk in /sys/block");
	loop();
	puts(bad ? "FAIL" : "OK");
	return bad;
}
