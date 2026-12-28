/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* fsync on a file of an overlay puts its data on the disk the upper layer is
 * on. The disk is a loop device over a file in memory, so what has reached it
 * can be read there without waiting for the periodic write back. The ext2 image
 * is built here (ext4 disk layout documentation); fsync(2), overlayfs
 * documentation. Usage: test_ovlsync. Root. Prints FAIL lines, then OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#define BS 1024
#define BLOCKS 256
#define INODES 32
static uint8_t im[BLOCKS * BS];
static void p16(uint8_t *p, unsigned v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void p32(uint8_t *p, uint32_t v) { p16(p, v & 0xffff); p16(p + 2, v >> 16); }

/* 1 super, 2 group table, 3 block map, 4 inode map, 5..8 inodes, 9 root dir */
static uint8_t *inode(int n, unsigned mode, uint32_t size, unsigned links, uint32_t block)
{
	uint8_t *i = im + 5 * BS + (n - 1) * 128;
	p16(i, mode); p32(i + 4, size); p16(i + 26, links); p32(i + 28, 2); p32(i + 40, block);
	return i;
}

static uint8_t *entry(uint8_t *d, uint32_t ino, unsigned rec, const char *name, int type)
{
	p32(d, ino); p16(d + 4, rec); d[6] = (uint8_t)strlen(name); d[7] = (uint8_t)type;
	memcpy(d + 8, name, strlen(name));
	return d + rec;
}

static void build(void)
{
	uint8_t *s = im + BS;
	p32(s, INODES); p32(s + 4, BLOCKS); p32(s + 12, BLOCKS - 12); p32(s + 16, INODES - 12);
	p32(s + 20, 1); p32(s + 32, 8192); p32(s + 36, 8192); p32(s + 40, INODES);
	p16(s + 54, 0xffff); p16(s + 56, 0xEF53); p16(s + 58, 1); p16(s + 60, 1);
	p32(s + 76, 1); p32(s + 84, 11); p16(s + 88, 128); p32(s + 96, 2);   /* rev 1, FILETYPE */
	uint8_t *g = im + 2 * BS;
	p32(g, 3); p32(g + 4, 4); p32(g + 8, 5); p16(g + 12, BLOCKS - 12); p16(g + 14, INODES - 12); p16(g + 16, 1);
	memset(im + 3 * BS, 0xff, BS); memset(im + 4 * BS, 0xff, BS);
	for (int b = 11; b < BLOCKS - 1; b++) im[3 * BS + b / 8] &= (uint8_t)~(1 << (b % 8));
	for (int i = 12; i < INODES; i++) im[4 * BS + i / 8] &= (uint8_t)~(1 << (i % 8));
	inode(2, 040755, BS, 2, 9);
	uint8_t *d = entry(im + 9 * BS, 2, 12, ".", 2);
	entry(d, 2, BS - 12, "..", 2);
}

/* how many of the n marks are in the disk's file */
static int marks(int f, unsigned seed, int n)
{
	static uint8_t now[BLOCKS * BS];
	int have = 0;
	if (pread(f, now, sizeof(now), 0) != (ssize_t)sizeof(now)) return -1;
	for (int k = 0; k < n; k++) {
		uint32_t m[2] = { 0x5ca1ab1eu ^ seed, (uint32_t)k };
		have += memmem(now, sizeof(now), m, sizeof(m)) != NULL;
	}
	return have;
}

int main(void)
{
	const char *top = "/tmp/ovlsync";
	char dev[32], o[200];
	int fails = 0;
	mkdir(top, 0755);
	if (chdir(top)) { perror("FAIL chdir"); return 1; }
	build();
	int f = open("img", O_CREAT | O_RDWR | O_TRUNC, 0600), ctl = open("/dev/loop-control", O_RDWR);
	if (f < 0 || write(f, im, sizeof(im)) != (ssize_t)sizeof(im)) { printf("FAIL image: %s\n", strerror(errno)); return 1; }
	snprintf(dev, sizeof(dev), "/dev/loop%d", ctl < 0 ? 0 : ioctl(ctl, LOOP_CTL_GET_FREE));
	int d = open(dev, O_RDWR);
	if (d < 0 || ioctl(d, LOOP_SET_FD, f)) { printf("SKIP %s: %s\n", dev, strerror(errno)); return 0; }
	mkdir("disk", 0755); mkdir("lower", 0755); mkdir("merged", 0755);
	if (mount(dev, "disk", "ext2", 0, NULL) && mount(dev, "disk", "ext4", 0, NULL)) {
		printf("FAIL mount: %s\n", strerror(errno));
		return 1;
	}
	mkdir("disk/upper", 0755); mkdir("disk/work", 0755);
	snprintf(o, sizeof(o), "lowerdir=%s/lower,upperdir=%s/disk/upper,workdir=%s/disk/work", top, top, top);
	if (mount("overlay", "merged", "overlay", 0, o)) { printf("FAIL overlay: %s\n", strerror(errno)); fails++; }
	else {
		int t = open("merged/file", O_CREAT | O_RDWR, 0644);
		for (unsigned round = 1; round <= 8; round++) {
			for (int k = 0; k < 8; k++) {
				uint32_t m[2] = { 0x5ca1ab1eu ^ round, (uint32_t)k };
				if (pwrite(t, m, sizeof(m), k * 1024) != sizeof(m)) { printf("FAIL write: %s\n", strerror(errno)); fails++; }
			}
			int r = round & 1 ? fsync(t) : fdatasync(t), n = marks(f, round, 8);
			if (r || n != 8) { printf("FAIL round %u: %d, %d of 8 blocks are on the disk\n", round, r, n); fails++; }
		}
		close(t);
		umount("merged");
	}
	umount("disk");
	ioctl(d, LOOP_CLR_FD, 0);
	unlink("img"); rmdir("merged"); rmdir("lower"); rmdir("disk"); rmdir(top);
	if (!fails) puts("OK");
	return fails != 0;
}
