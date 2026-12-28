/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Appending to a FAT file, and reading it in order, costs the disk the same
 * however long the file already is: the sectors read per piece are counted
 * (/sys/block/loopN/stat, not time). FAT keeps a file as a chain of clusters,
 * and Ranix walked it from the start for every piece appended: 165000 sectors
 * read to write 100 MB (LTP fallocate05 and fallocate06 timed out on vfat).
 * Where the driver remembers it left off must not outlive the clusters: a file
 * cut, emptied, replaced or removed while open, with another file taking what
 * it freed, keeps its own bytes, also after a remount. Prints OK. */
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

#define IMG      "/tmp/fatappend.img"
#define DIR      "/tmp/fatappend.d"
#define SEC      512
#define SECTORS  32768        /* 16 MB, FAT16, one-sector clusters: a chain of many FAT sectors */
#define FAT_SEC  127
#define PIECE    32768
#define PIECES   256          /* 8 MB */

static char dev[32];
static int  devn;
static uint8_t buf[PIECE], got[PIECE];

static void le16(uint8_t *p, unsigned v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

static int format(int fd)
{
	uint8_t b[SEC] = { 0xEB, 0x3C, 0x90, 'M', 'S', 'D', 'O', 'S', '5', '.', '0' };
	le16(b + 11, SEC);
	b[13] = 1;
	le16(b + 14, 1);
	b[16] = 2;
	le16(b + 17, 512);
	le16(b + 19, SECTORS);
	b[21] = 0xF8;
	le16(b + 22, FAT_SEC);
	le16(b + 24, 32); le16(b + 26, 2);
	b[36] = 0x80; b[38] = 0x29; b[39] = 1;
	memcpy(b + 43, "FATAPPEND  FAT16   ", 19);
	b[510] = 0x55; b[511] = 0xAA;
	if (ftruncate(fd, SECTORS * SEC) || pwrite(fd, b, SEC, 0) != SEC) return -1;
	uint8_t f[4] = { 0xF8, 0xFF, 0xFF, 0xFF };
	for (int i = 0; i < 2; i++)
		if (pwrite(fd, f, 4, (1 + i * FAT_SEC) * SEC) != 4) return -1;
	return 0;
}

static int attach(int fd)
{
	int c = open("/dev/loop-control", O_RDWR);
	devn = c < 0 ? -1 : ioctl(c, LOOP_CTL_GET_FREE);
	if (c >= 0) close(c);
	if (devn < 0) return -1;
	snprintf(dev, sizeof dev, "/dev/loop%d", devn);
	int d = open(dev, O_RDWR);
	if (d >= 0 && ioctl(d, LOOP_SET_FD, fd)) { close(d); return -1; }
	return d;
}

static long sectors_read(void)
{
	char p[64];
	long ios, merged, secs = -1;
	snprintf(p, sizeof p, "/sys/block/loop%d/stat", devn);
	FILE *f = fopen(p, "r");
	if (!f || fscanf(f, "%ld %ld %ld", &ios, &merged, &secs) != 3) secs = -1;
	if (f) fclose(f);
	return secs;
}

/* every 4 bytes say which file and where */
static void fill(int id, long at)
{
	for (int i = 0; i < PIECE; i += 4) { uint32_t v = (uint32_t)id << 24 ^ (uint32_t)(at + i); memcpy(buf + i, &v, 4); }
}

static int append(int fd, int id, long at, int pieces)
{
	for (int i = 0; i < pieces; i++, at += PIECE) {
		fill(id, at);
		if (pwrite(fd, buf, PIECE, at) != PIECE) return -1;
	}
	return 0;
}

static int same(int fd, int id, long at, long end)
{
	for (; at < end; at += PIECE) {
		long n = end - at < PIECE ? end - at : PIECE;
		fill(id, at);
		if (pread(fd, got, n, at) != n || memcmp(got, buf, n)) return 0;
	}
	return 1;
}

/* the last sixteenth of the pieces against the first: 0 fine */
static int cost(void)
{
	int fd = open(DIR "/long", O_CREAT | O_RDWR | O_TRUNC, 0600), n = PIECES / 16;
	if (fd < 0) FAIL("create");
	long s0 = sectors_read();
	if (append(fd, 1, 0, n)) FAIL("append");
	long s1 = sectors_read();
	if (append(fd, 1, (long)n * PIECE, PIECES - 2 * n)) FAIL("append");
	long s2 = sectors_read();
	if (append(fd, 1, (long)(PIECES - n) * PIECE, n)) FAIL("append");
	long s3 = sectors_read();
	if (s0 < 0) FAIL("no read count for the loop device");
	if (s3 - s2 > 2 * (s1 - s0) + n) FAIL("appending %d pieces read %ld sectors at the start of the file, %ld at 8 MB", n, s1 - s0, s3 - s2);
	/* read in order: the data and a FAT sector now and then */
	s0 = sectors_read();
	if (!same(fd, 1, 0, (long)n * PIECE)) FAIL("the start reads wrong");
	s1 = sectors_read();
	if (!same(fd, 1, (long)n * PIECE, (long)(PIECES - n) * PIECE)) FAIL("the middle reads wrong");
	s2 = sectors_read();
	if (!same(fd, 1, (long)(PIECES - n) * PIECE, (long)PIECES * PIECE)) FAIL("the end reads wrong");
	s3 = sectors_read();
	if (s3 - s2 > (s1 - s0) + (s1 - s0) / 8 + 4 * n) FAIL("reading %d pieces read %ld sectors at the start, %ld at 8 MB", n, s1 - s0, s3 - s2);
	close(fd);
	return unlink(DIR "/long") ? 1 : 0;
}

/* the same for pieces of one cluster: each ends where the chain ends, and the
 * place it left off was not kept at all */
static int cost_cluster(void)
{
	enum { N = 512, ALL = 8192 };
	int fd = open(DIR "/clusters", O_CREAT | O_RDWR | O_TRUNC, 0600);
	if (fd < 0) FAIL("create");
	fill(1, 0);
	long s[4] = { sectors_read() };
	int part[] = { N, ALL - 2 * N, N };
	for (int p = 0; p < 3; p++) {
		for (int i = 0; i < part[p]; i++) if (write(fd, buf, SEC) != SEC) FAIL("append a cluster");
		s[p + 1] = sectors_read();
	}
	if (s[3] - s[2] > 2 * (s[1] - s[0]) + N) FAIL("appending %d clusters read %ld sectors at the start of the file, %ld at 4 MB", N, s[1] - s[0], s[3] - s[2]);
	close(fd);
	return unlink(DIR "/clusters") ? 1 : 0;
}

/* a file of 8 pieces, its end just written, loses clusters in way w; another
 * takes them; then the first grows again */
static int cut(int w)
{
	static const long keep[] = { 3 * PIECE + 700, 0, 0, 8 * PIECE, 8 * PIECE };
	char a[64], b[64], c[64];
	snprintf(a, sizeof a, DIR "/a%d", w); snprintf(b, sizeof b, DIR "/b%d", w); snprintf(c, sizeof c, DIR "/c%d", w);
	int fa = open(a, O_CREAT | O_RDWR, 0600), fb = open(b, O_CREAT | O_RDWR, 0600), t = -1;
	if (fa < 0 || fb < 0 || append(fa, 10 + w, 0, 8)) FAIL("way %d: create", w);
	switch (w) {
	case 0: case 1: if (ftruncate(fa, keep[w])) FAIL("ftruncate"); break;
	case 2: if ((t = open(a, O_RDWR | O_TRUNC)) < 0) FAIL("O_TRUNC"); close(t); break;
	case 3: if (unlink(a)) FAIL("unlink"); break;
	case 4: if ((t = open(c, O_CREAT | O_RDWR, 0600)) < 0 || append(t, 30, 0, 2) || rename(c, a)) FAIL("rename over"); break;
	}
	long at = keep[w];
	if (append(fb, 20 + w, 0, 12)) FAIL("way %d: the other file", w);
	if (append(fa, 10 + w, at, 4)) FAIL("way %d: append after it", w);
	if (!same(fa, 10 + w, 0, keep[w]) || !same(fa, 10 + w, at, at + 4 * PIECE)) FAIL("way %d: the file is not its own bytes", w);
	if (!same(fb, 20 + w, 0, 12 * PIECE)) FAIL("way %d: the other file changed", w);
	if (t >= 0 && w == 4) {
		if (append(t, 30, 2 * PIECE, 2) || !same(t, 30, 0, 4 * PIECE)) FAIL("way %d: the file moved over it", w);
		close(t);
	}
	close(fa);
	close(fb);
	return 0;
}

static int after_remount(int w)
{
	char p[64];
	snprintf(p, sizeof p, DIR "/b%d", w);
	int fd = open(p, O_RDONLY);
	if (fd < 0 || !same(fd, 20 + w, 0, 12 * PIECE)) FAIL("way %d: the other file after a remount", w);
	close(fd);
	snprintf(p, sizeof p, DIR "/a%d", w);
	fd = open(p, O_RDONLY);
	if (w == 3) return fd < 0 ? 0 : 1;
	long at = w == 0 ? 3 * PIECE + 700 : 0;
	if (fd < 0 || !same(fd, w == 4 ? 30 : 10 + w, at, at + 4 * PIECE)) FAIL("way %d: the file after a remount", w);
	close(fd);
	return 0;
}

int main(void)
{
	int fd = open(IMG, O_CREAT | O_RDWR | O_TRUNC, 0600), bad = 1;
	if (fd < 0 || format(fd)) FAIL("image");
	mkdir(DIR, 0755);
	int d = attach(fd);
	if (d < 0) FAIL("loop device");
	if (mount(dev, DIR, "vfat", 0, NULL)) printf("FAIL mount %s (errno %d)\n", dev, errno);
	else {
		bad = cost() | cost_cluster();
		for (int w = 0; w < 5; w++) bad |= cut(w);
		if (umount(DIR)) { printf("FAIL umount (errno %d)\n", errno); bad = 1; umount2(DIR, MNT_DETACH); }
		else if (mount(dev, DIR, "vfat", 0, NULL)) { printf("FAIL mount again (errno %d)\n", errno); bad = 1; }
		else {
			for (int w = 0; w < 5; w++) bad |= after_remount(w);
			umount(DIR);
		}
	}
	ioctl(d, LOOP_CLR_FD, 0);
	close(d);
	close(fd);
	unlink(IMG);
	rmdir(DIR);
	if (!bad) printf("OK\n");
	return bad;
}
