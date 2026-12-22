/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A FAT volume under mixed writes keeps every byte and a sound allocation
 * table. The test formats a 16 MB FAT16 image of its own (2 KB clusters), mounts
 * it through a loop device and runs appends, overwrites, sparse truncates and
 * removes on eight files of up to 1 MB, small and large, against a model in
 * memory. After the unmount it reads the image itself, not the filesystem:
 * both FATs agree, each file's chain has as many clusters as its size needs, no
 * cluster is in two chains or in none, and the bytes in the clusters are the
 * model's. Prints OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf(" (errno %d)\n", errno); return 1; } while (0)

#define IMG      "/tmp/fatmix.img"
#define DIR      "/tmp/fatmix.d"
#define SEC      512
#define SECTORS  32768
#define CLUS_SEC 4
#define CLUS     (CLUS_SEC * SEC)
#define FAT_SEC  33
#define ROOT_ENT 512
#define FAT0     1
#define ROOT0    (FAT0 + 2 * FAT_SEC)
#define DATA0    (ROOT0 + ROOT_ENT * 32 / SEC)
#define NCLUS    ((SECTORS - DATA0) / CLUS_SEC)

#define NFILE 8
#define MAX   (1 << 20)
#define STEPS 1500

static uint8_t *model[NFILE], buf[MAX], img[SECTORS * SEC];
static long len[NFILE];
static char dev[32];

static void le16(uint8_t *p, unsigned v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static unsigned get16(const uint8_t *p) { return p[0] | p[1] << 8; }

static int format(int fd)
{
	uint8_t b[SEC] = { 0xEB, 0x3C, 0x90, 'M', 'S', 'D', 'O', 'S', '5', '.', '0' };
	le16(b + 11, SEC);
	b[13] = CLUS_SEC;
	le16(b + 14, FAT0);
	b[16] = 2;
	le16(b + 17, ROOT_ENT);
	le16(b + 19, SECTORS);
	b[21] = 0xF8;
	le16(b + 22, FAT_SEC);
	le16(b + 24, 32); le16(b + 26, 2);
	b[36] = 0x80; b[38] = 0x29; b[39] = 1;
	memcpy(b + 43, "FATMIX     FAT16   ", 19);
	b[510] = 0x55; b[511] = 0xAA;
	if (ftruncate(fd, 0) || ftruncate(fd, SECTORS * SEC) || pwrite(fd, b, SEC, 0) != SEC) return -1;
	uint8_t f[4] = { 0xF8, 0xFF, 0xFF, 0xFF };
	for (int i = 0; i < 2; i++)
		if (pwrite(fd, f, 4, (FAT0 + i * FAT_SEC) * SEC) != 4) return -1;
	return 0;
}

static int attach(int fd)
{
	int ctl = open("/dev/loop-control", O_RDWR);
	for (int t = 0; ctl >= 0 && t < 20; t++) {   /* another user may take the free one first */
		int n = ioctl(ctl, LOOP_CTL_GET_FREE);
		if (n < 0) break;
		snprintf(dev, sizeof dev, "/dev/loop%d", n);
		int d = open(dev, O_RDWR);
		if (d >= 0 && ioctl(d, LOOP_SET_FD, fd) == 0) { close(ctl); return d; }
		if (d >= 0) close(d);
	}
	if (ctl >= 0) close(ctl);
	return -1;
}

static void name(char *p, int i) { sprintf(p, DIR "/F%d.BIN", i); }

static int mix(void)
{
	int fd[NFILE];
	char p[64];
	for (int i = 0; i < NFILE; i++) {
		name(p, i);
		if ((fd[i] = open(p, O_CREAT | O_RDWR | O_TRUNC, 0644)) < 0) FAIL("create %s", p);
	}
	for (int k = 0; k < STEPS; k++) {
		int i = rand() % NFILE, op = rand() % 16;
		if (op < 12) {
			long o = op < 6 ? len[i] : rand() % (len[i] + 1);
			long n = op & 1 ? rand() % 700 + 1 : rand() % 100000 + 1;
			if (o + n > MAX) continue;
			for (long j = 0; j < n; j++) buf[j] = model[i][o + j] = (uint8_t)(rand() >> 7);
			if (pwrite(fd[i], buf, (size_t)n, o) != n) FAIL("step %d: write %ld at %ld", k, n, o);
			if (o + n > len[i]) len[i] = o + n;
		} else if (op < 14) {
			long n = op == 13 ? rand() % (len[i] + 1) : rand() % MAX;
			if (ftruncate(fd[i], n)) FAIL("step %d: truncate to %ld", k, n);
			if (n < len[i]) memset(model[i] + n, 0, (size_t)(len[i] - n));
			len[i] = n;
		} else if (op == 14) {
			close(fd[i]);
			name(p, i);
			if (unlink(p)) FAIL("step %d: unlink", k);
			if ((fd[i] = open(p, O_CREAT | O_RDWR, 0644)) < 0) FAIL("step %d: create again", k);
			memset(model[i], 0, MAX);
			len[i] = 0;
		} else {
			long o = rand() % (len[i] + 1), n = rand() % 100000;
			long want = len[i] - o < n ? len[i] - o : n;
			if (pread(fd[i], buf, (size_t)n, o) != want || memcmp(buf, model[i] + o, (size_t)want))
				FAIL("step %d: file %d reads back wrong at %ld", k, i, o);
		}
	}
	for (int i = 0; i < NFILE; i++) close(fd[i]);
	return 0;
}

/* the volume as the image holds it */
static int check_image(int fd)
{
	static uint8_t used[NCLUS + 2];
	if (pread(fd, img, sizeof img, 0) != (ssize_t)sizeof img) FAIL("read the image");
	const uint8_t *fat = img + FAT0 * SEC;
	if (memcmp(fat, fat + FAT_SEC * SEC, FAT_SEC * SEC)) FAIL("the two FATs differ");
	int seen = 0;
	for (int e = 0; e < ROOT_ENT; e++) {
		const uint8_t *d = img + ROOT0 * SEC + e * 32;
		if (!d[0]) break;
		if (d[0] == 0xE5 || (d[11] & 0x08)) continue;   /* removed, a label or a long name's part */
		if (d[0] != 'F' || d[1] < '0' || d[1] >= '0' + NFILE || memcmp(d + 2, "      BIN", 9))
			FAIL("a stray name %.11s", d);
		int i = d[1] - '0';
		long size = (long)(get16(d + 28) | (unsigned long)get16(d + 30) << 16), at = 0;
		if (size != len[i]) FAIL("file %d is %ld bytes on disk, want %ld", i, size, len[i]);
		unsigned c = get16(d + 26);
		for (; size && c >= 2 && c < 0xFFF8; c = get16(fat + 2 * c)) {
			if (c >= NCLUS + 2) FAIL("file %d: cluster %u is past the end", i, c);
			if (used[c]++) FAIL("file %d: cluster %u is in two chains", i, c);
			long n = size - at < CLUS ? size - at : CLUS;
			if (n <= 0) FAIL("file %d: a chain longer than %ld bytes", i, size);
			if (memcmp(img + (DATA0 + (long)(c - 2) * CLUS_SEC) * SEC, model[i] + at, (size_t)n))
				FAIL("file %d: wrong bytes on disk at %ld", i, at);
			at += n;
		}
		if (at != size) FAIL("file %d: the chain ends at %ld of %ld", i, at, size);
		seen++;
	}
	if (seen != NFILE) FAIL("%d names on disk, want %d", seen, NFILE);
	for (unsigned c = 2; c < NCLUS + 2; c++)
		if (get16(fat + 2 * c) && !used[c]) FAIL("cluster %u is taken and in no chain", c);
	return 0;
}

int main(void)
{
	int fd = open(IMG, O_CREAT | O_RDWR | O_TRUNC, 0600);
	if (fd < 0 || format(fd)) FAIL("image");
	mkdir(DIR, 0755);
	int d = attach(fd);
	if (d < 0) FAIL("loop device");
	for (int i = 0; i < NFILE; i++)
		if (!(model[i] = calloc(1, MAX))) FAIL("memory");
	int bad = 1;
	srand(7);
	if (mount(dev, DIR, "vfat", 0, NULL)) printf("FAIL mount %s (errno %d)\n", dev, errno);
	else {
		bad = mix();
		if (umount(DIR)) { printf("FAIL umount (errno %d)\n", errno); bad = 1; }
	}
	fsync(d);
	ioctl(d, LOOP_CLR_FD, 0);
	close(d);
	if (!bad) bad = check_image(fd);
	close(fd);
	unlink(IMG);
	rmdir(DIR);
	if (!bad) printf("OK\n");
	return bad;
}
