/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Loop devices, as Linux's and as LTP's tst_device uses them: /dev/loop-control
 * hands out a free /dev/loopN, LOOP_SET_FD binds a file, the device's sectors
 * are the file's bytes both ways, its size is the file's, LOOP_SET_STATUS64
 * names it and LOOP_GET_STATUS64 says which file it is, a bound device is
 * EBUSY to a second bind, LOOP_CLR_FD lets the file go (at once when this is
 * the only open, as LTP expects) and an unbound one answers ENXIO. A file opened read-only makes a read-only device. Prints OK or FAIL
 * lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/loop.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define IMG  "/tmp/loopdev.img"
#define SIZE (4 << 20)

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

/* Linux lets the file go after the last close, asynchronously, and udev may
 * hold the node open a moment: wait for ENXIO as LTP's tst_detach_device does */
static int wait_unbound(const char *dev)
{
	struct loop_info64 li;
	for (int i = 0; i < 300; i++) {
		int d = open(dev, O_RDONLY);
		if (d < 0) return 0;
		int r = ioctl(d, LOOP_GET_STATUS64, &li), e = errno;
		close(d);
		if (r < 0 && e == ENXIO) return 1;
		usleep(10000);
	}
	return 0;
}

int main(void)
{
	int img = open(IMG, O_CREAT | O_RDWR | O_TRUNC, 0600);
	if (img < 0 || ftruncate(img, SIZE)) { printf("FAIL image: %s\n", strerror(errno)); return 1; }
	int ctl = open("/dev/loop-control", O_RDWR);
	if (ctl < 0) { printf("FAIL /dev/loop-control: %s\n", strerror(errno)); return 1; }
	int n = ioctl(ctl, LOOP_CTL_GET_FREE);
	if (n < 0) { printf("FAIL LOOP_CTL_GET_FREE: %s\n", strerror(errno)); return 1; }
	char dev[32];
	snprintf(dev, sizeof dev, "/dev/loop%d", n);
	int d = open(dev, O_RDWR);
	if (d < 0) { printf("FAIL open %s: %s\n", dev, strerror(errno)); return 1; }
	struct stat ds;
	CHECK(fstat(d, &ds) == 0 && S_ISBLK(ds.st_mode) && major(ds.st_rdev) == 7 && minor(ds.st_rdev) == (unsigned)n,
	      "%s is not block device 7:%d", dev, n);

	struct loop_info64 li;
	CHECK(ioctl(d, LOOP_GET_STATUS64, &li) < 0 && errno == ENXIO, "GET_STATUS64 unbound: want ENXIO, got %s", strerror(errno));
	CHECK(ioctl(d, LOOP_SET_FD, img) == 0, "LOOP_SET_FD: %s", strerror(errno));
	CHECK(ioctl(d, LOOP_SET_FD, img) < 0 && errno == EBUSY, "second LOOP_SET_FD: want EBUSY, got %s", strerror(errno));
	int n2 = ioctl(ctl, LOOP_CTL_GET_FREE);
	CHECK(n2 >= 0 && n2 != n, "LOOP_CTL_GET_FREE gave the bound loop%d again", n);

	uint64_t bytes = 0;
	CHECK(ioctl(d, BLKGETSIZE64, &bytes) == 0 && bytes == SIZE, "BLKGETSIZE64 %llu, want %d", (unsigned long long)bytes, SIZE);

	memset(&li, 0, sizeof li);
	strcpy((char *)li.lo_file_name, IMG);
	CHECK(ioctl(d, LOOP_SET_STATUS64, &li) == 0, "LOOP_SET_STATUS64: %s", strerror(errno));
	memset(&li, 0, sizeof li);
	struct stat is;
	fstat(img, &is);
	CHECK(ioctl(d, LOOP_GET_STATUS64, &li) == 0 && li.lo_inode == is.st_ino && li.lo_number == (unsigned)n &&
	      !strcmp((char *)li.lo_file_name, IMG), "LOOP_GET_STATUS64: ino %llu/%llu number %u name %s",
	      (unsigned long long)li.lo_inode, (unsigned long long)is.st_ino, li.lo_number, li.lo_file_name);

	/* the device's sectors are the file's bytes, both ways */
	char a[4096], b[4096];
	for (int i = 0; i < 4096; i++) a[i] = (char)(i * 7 + 3);
	CHECK(pwrite(d, a, sizeof a, 1 << 20) == sizeof a, "write to %s: %s", dev, strerror(errno));
	fsync(d);
	CHECK(pread(img, b, sizeof b, 1 << 20) == sizeof b && !memcmp(a, b, sizeof a), "file does not hold what the device took");
	for (int i = 0; i < 4096; i++) a[i] = (char)(i * 13 + 1);
	CHECK(pwrite(img, a, sizeof a, 2 << 20) == sizeof a, "write to the file");
	CHECK(pread(d, b, sizeof b, 2 << 20) == sizeof b && !memcmp(a, b, sizeof a), "device does not show what the file took");
	CHECK(pread(d, b, 16, SIZE) == 0, "read past the device's end gave bytes");

	/* as Linux: the file goes at once when this is the only open; LTP polls
	 * for ENXIO on its own descriptor (tst_detach_device_by_fd) */
	CHECK(ioctl(d, LOOP_CLR_FD, 0) == 0, "LOOP_CLR_FD: %s", strerror(errno));
	int gone = 0;
	for (int k = 0; k < 300 && !gone; k++) {
		gone = ioctl(d, LOOP_GET_STATUS64, &li) < 0 && errno == ENXIO;
		if (!gone) usleep(10000);
	}
	CHECK(gone, "%s still bound 3 s after LOOP_CLR_FD with only our open", dev);
	close(d);
	CHECK(wait_unbound(dev), "%s still bound 3 s after CLR_FD and close", dev);
	d = open(dev, O_RDWR);
	CHECK(d >= 0, "reopen %s: %s", dev, strerror(errno));
	CHECK(ioctl(d, LOOP_CLR_FD, 0) < 0 && errno == ENXIO, "LOOP_CLR_FD unbound: want ENXIO, got %s", strerror(errno));

	/* a file open for reading only makes a read-only device */
	int ro = open(IMG, O_RDONLY);
	CHECK(ioctl(d, LOOP_SET_FD, ro) == 0, "LOOP_SET_FD read-only: %s", strerror(errno));
	/* nobody has named it since it was unbound: every byte of its name is zero */
	int named = 0;
	CHECK(ioctl(d, LOOP_GET_STATUS64, &li) == 0, "GET_STATUS64 bound again: %s", strerror(errno));
	for (unsigned k = 0; k < sizeof li.lo_file_name; k++) named += li.lo_file_name[k] != 0;
	CHECK(!named, "bound again without a name: %d bytes of one in lo_file_name", named);
	int rov = 0;
	CHECK(ioctl(d, BLKROGET, &rov) == 0 && rov == 1, "read-only file: BLKROGET %d", rov);
	CHECK(pwrite(d, a, 512, 0) < 0, "write to a read-only loop device succeeded");
	ioctl(d, LOOP_CLR_FD, 0);
	close(ro);
	close(d);
	CHECK(wait_unbound(dev), "read-only %s still bound after CLR_FD and close", dev);
	close(ctl); close(img);
	unlink(IMG);
	if (!fails) printf("OK\n");
	return fails != 0;
}
