/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ranix.safe: a USB stick booted on someone else's computer leaves that
 * computer as it was. Run as root on a disk the boot line did not allow:
 *   it is read-only, and root cannot lift that (BLKRANIXALLOW with the disk's
 *     own identity is EPERM; without ranix.safe it works)
 *   writes to it fail, swapon on it fails
 *   it was not mounted at boot (no automount)
 *   the hardware clock cannot be set (RTC_SET_TIME EPERM)
 * usage: test_safemode /dev/DISK   Prints SAFEMODE:OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/rtc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/swap.h>
#include <time.h>
#include <unistd.h>

#define BLKROGET      0x125E
#define BLKRANIXALLOW 0x12F0

static int fails;

static void check(int ok, const char *what)
{
	printf("%s: %s (errno %d)\n", ok ? "PASS" : "FAIL", what, errno);
	if (!ok) fails++;
}

int main(int argc, char **argv)
{
	if (argc < 2) { printf("usage: test_safemode /dev/DISK\n"); return 2; }
	const char *dev = argv[1], *name = strrchr(dev, '/') ? strrchr(dev, '/') + 1 : dev;
	int fd = open(dev, O_RDONLY);
	if (fd < 0) { printf("FAIL: open %s: %s\n", dev, strerror(errno)); return 1; }
	int ro = -1;
	ioctl(fd, BLKROGET, &ro);
	check(ro == 1, "the disk is read-only");

	/* its own identity, the one `fjord disk allow` would give */
	char p[128], id[128] = "";
	snprintf(p, sizeof p, "/sys/class/block/%s/id", name);   /* disks and partitions alike */
	FILE *f = fopen(p, "r");
	if (f) { if (fscanf(f, "%127s", id) != 1) id[0] = 0; fclose(f); }
	check(id[0] != 0, "the disk has an identity to name");
	errno = 0;
	check(ioctl(fd, BLKRANIXALLOW, id) == -1 && errno == EPERM, "root cannot lift the protection");
	ro = -1;
	ioctl(fd, BLKROGET, &ro);
	check(ro == 1, "still read-only");
	close(fd);

	fd = open(dev, O_WRONLY);
	char z[512] = {0};
	errno = 0;
	check(fd < 0 || pwrite(fd, z, sizeof z, 0) < 0, "a write fails");
	if (fd >= 0) close(fd);
	errno = 0;
	check(swapon(dev, 0) != 0, "swapon on it fails");

	char mounts[8192] = "";
	f = fopen("/proc/mounts", "r");
	if (f) { size_t n = fread(mounts, 1, sizeof mounts - 1, f); mounts[n] = 0; fclose(f); }
	snprintf(p, sizeof p, "/dev/%s", name);
	check(!strstr(mounts, p), "nothing of it was mounted at boot");

	int rfd = open("/dev/rtc0", O_RDONLY);
	struct rtc_time r;
	memset(&r, 0, sizeof r);
	r.tm_year = 126; r.tm_mon = 0; r.tm_mday = 1;
	errno = 0;
	check(rfd >= 0 && ioctl(rfd, RTC_SET_TIME, &r) == -1 && errno == EPERM, "the hardware clock cannot be set");

	printf(fails ? "SAFEMODE:FAIL %d\n" : "SAFEMODE:OK\n", fails);
	return fails != 0;
}
