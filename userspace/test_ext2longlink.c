/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* An ext2 image with 1 KB blocks whose symbolic link says it is 3000 bytes
 * long: the text of a link is one block, so readlink fails or gives bytes of
 * that block, nothing else. The good link beside it reads whole. The image is
 * built here (ext4 disk layout documentation) on a loop device.
 * Usage: test_ext2longlink [DIR]. Root. Prints FAIL lines, then OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define BS 1024
#define BLOCKS 256
#define INODES 32
static uint8_t im[BLOCKS * BS];
static void p16(uint8_t *p, unsigned v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void p32(uint8_t *p, uint32_t v) { p16(p, v & 0xffff); p16(p + 2, v >> 16); }

/* 1 super, 2 group table, 3 block map, 4 inode map, 5..8 inodes, 9 root dir, 10 and 11 the links' text */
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
	inode(11, 0120777, 3000, 1, 10);
	inode(12, 0120777, 500, 1, 11);
	uint8_t *d = entry(im + 9 * BS, 2, 12, ".", 2);
	d = entry(d, 2, 12, "..", 2);
	d = entry(d, 11, 16, "long", 7);
	entry(d, 12, BS - 40, "good", 7);
	memset(im + 10 * BS, 'x', BS);
	memset(im + 11 * BS, 'y', 500);
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	char img[256], mnt[256], dev[32], path[300], t[4097];
	int fails = 0;
	snprintf(img, sizeof(img), "%s/longlink.img", dir);
	snprintf(mnt, sizeof(mnt), "%s/longlink.mnt", dir);
	build();
	int f = open(img, O_CREAT | O_RDWR | O_TRUNC, 0600), ctl = open("/dev/loop-control", O_RDWR);
	if (f < 0 || write(f, im, sizeof(im)) != (ssize_t)sizeof(im)) { printf("FAIL image: %s\n", strerror(errno)); return 1; }
	snprintf(dev, sizeof(dev), "/dev/loop%d", ctl < 0 ? 0 : ioctl(ctl, LOOP_CTL_GET_FREE));
	int d = open(dev, O_RDWR);
	if (d < 0 || ioctl(d, LOOP_SET_FD, f)) { printf("SKIP %s: %s\n", dev, strerror(errno)); return 0; }
	mkdir(mnt, 0755);
	if (mount(dev, mnt, "ext2", MS_RDONLY, NULL) && mount(dev, mnt, "ext4", MS_RDONLY, NULL)) {
		printf("FAIL mount: %s\n", strerror(errno));
		fails++;
	} else {
		snprintf(path, sizeof(path), "%s/good", mnt);
		ssize_t n = readlink(path, t, sizeof(t));
		if (n != 500 || t[0] != 'y' || t[499] != 'y') { printf("FAIL the good link: %zd\n", n); fails++; }
		snprintf(path, sizeof(path), "%s/long", mnt);
		for (int k = 0, bad = 0; k < 200 && !bad; k++) {
			pid_t p = fork();       /* memory that has been used */
			if (p == 0) {
				char *m = mmap(NULL, 16 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
				if (m != MAP_FAILED) memset(m, 'z', 16 << 20);
				_exit(0);
			}
			waitpid(p, NULL, 0);
			n = readlink(path, t, sizeof(t));
			ssize_t i = 0;
			while (i < n && t[i] == 'x') i++;
			if (n > BS || i < n) { printf("FAIL the long link: %zd bytes, %zd of its block\n", n, i); bad = 1; fails++; }
		}
		umount(mnt);
	}
	ioctl(d, LOOP_CLR_FD, 0);
	unlink(img);
	rmdir(mnt);
	if (!fails) puts("OK");
	return fails != 0;
}
