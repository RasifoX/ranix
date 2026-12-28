/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* BLKZEROOUT (linux/fs.h) on a loop device: the range is zero in the file below
 * and nothing beside it is, and a range that is not whole sectors inside the
 * device, a reader's descriptor and a bad pointer are refused. Prints OK or
 * FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <linux/loop.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#ifndef BLKZEROOUT
#define BLKZEROOUT _IO(0x12, 127)
#endif
#define SIZE (1 << 20)

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf(" (errno %d)\n", errno); fails++; } } while (0)

static unsigned char b[SIZE];

static int zero(int fd, uint64_t at, uint64_t len)
{
	uint64_t r[2] = { at, len };
	errno = 0;
	return ioctl(fd, BLKZEROOUT, r) ? errno : 0;
}

int main(void)
{
	char dev[32];
	int img = open("/tmp/zeroout.img", O_CREAT | O_RDWR | O_TRUNC, 0600), ctl = open("/dev/loop-control", O_RDWR);
	memset(b, 0xa5, SIZE);
	if (img < 0 || write(img, b, SIZE) != SIZE || ctl < 0) { printf("FAIL setup: %s\n", strerror(errno)); return 1; }
	snprintf(dev, sizeof dev, "/dev/loop%d", ioctl(ctl, LOOP_CTL_GET_FREE));
	int d = open(dev, O_RDWR), rd = open(dev, O_RDONLY);
	if (d < 0 || rd < 0 || ioctl(d, LOOP_SET_FD, img)) { printf("FAIL %s: %s\n", dev, strerror(errno)); return 1; }
	CHECK(zero(d, 1536, 300 * 1024) == 0, "a range of 300 KiB");
	CHECK(zero(d, SIZE - 512, 512) == 0, "the last sector");
	CHECK(pread(d, b, SIZE, 0) == SIZE, "read back");
	fsync(d);
	for (int k = 0; k < 2; k++) {
		int ok = 1;
		for (int i = 0; i < SIZE; i++) ok &= b[i] == ((i >= 1536 && i < 1536 + 300 * 1024) || i >= SIZE - 512 ? 0 : 0xa5);
		CHECK(ok, "%s", k ? "the file below" : "the device");
		CHECK(pread(img, b, SIZE, 0) == SIZE, "read the file");
	}
	CHECK(zero(d, 0, 100) == EINVAL, "a part of a sector");
	CHECK(zero(d, 100, 512) == EINVAL, "from inside a sector");
	CHECK(zero(d, 0, 0) == EINVAL, "nothing");
	CHECK(zero(d, SIZE - 512, 1024) == EINVAL, "over the end");
	CHECK(zero(d, SIZE, 512) == EINVAL, "past the end");
	CHECK(zero(d, 512, ~0ull - 511) == EINVAL, "a length that wraps");
	CHECK(zero(rd, 0, 512) == EBADF, "a descriptor for reading");
	CHECK(ioctl(d, BLKZEROOUT, 8) == -1 && errno == EFAULT, "a bad pointer");
	int ro = 1;
	CHECK(ioctl(d, BLKROSET, &ro) == 0 && zero(d, 0, 512) == EPERM, "a read-only device");
	ro = 0;
	ioctl(d, BLKROSET, &ro);
	CHECK(pread(img, b, 512, 0) == 512 && b[0] == 0xa5 && b[511] == 0xa5, "a refused range is left alone");
	ioctl(d, LOOP_CLR_FD, 0);
	unlink("/tmp/zeroout.img");
	if (!fails) puts("OK");
	return fails != 0;
}
