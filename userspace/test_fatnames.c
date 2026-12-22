/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Names on FAT, on an 8 MB FAT16 image the test formats and mounts through a loop
 * device. A lookup there reads the directory through, which takes long in a big one.
 * Names that come and go in another filesystem meanwhile do not spoil it: a directory
 * just made can be mounted on. Linux passes. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define IMG      "/tmp/fatnames.img"
#define DIR      "/tmp/fatnames.d"
#define CHURN    "/tmp/fatnames.c"
#define SEC      512
#define SECTORS  16384
#define FAT_SEC  32
#define ROOT_ENT 512

static int bad;
static char dev[32];

#define CHECK(ok, ...) do { if (!(ok)) { printf("FAIL "); printf(__VA_ARGS__); printf("\n"); bad++; } } while (0)

static const char *name(int e) { return e ? strerrorname_np(e) : "0"; }
static void le16(uint8_t *p, unsigned v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

static int format(int fd)
{
	uint8_t b[SEC] = { 0xEB, 0x3C, 0x90, 'M', 'S', 'D', 'O', 'S', '5', '.', '0' };
	le16(b + 11, SEC);
	b[13] = 2;                     /* sectors per cluster */
	le16(b + 14, 1);               /* reserved sectors */
	b[16] = 2;                     /* FATs */
	le16(b + 17, ROOT_ENT);
	le16(b + 19, SECTORS);
	b[21] = 0xF8;
	le16(b + 22, FAT_SEC);
	le16(b + 24, 32); le16(b + 26, 2);
	b[36] = 0x80; b[38] = 0x29; b[39] = 1;
	memcpy(b + 43, "FATNAMES   FAT16   ", 19);
	b[510] = 0x55; b[511] = 0xAA;
	if (ftruncate(fd, SECTORS * SEC) || pwrite(fd, b, SEC, 0) != SEC) return -1;
	uint8_t f[4] = { 0xF8, 0xFF, 0xFF, 0xFF };
	return pwrite(fd, f, 4, SEC) != 4 || pwrite(fd, f, 4, (1 + FAT_SEC) * SEC) != 4;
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

/* names come and go in a tmpfs, by three tasks, while directories in a full one on
 * FAT are made, mounted on and removed */
static void elsewhere(void)
{
	static const char *const step[] = { "mkdir", "mount", "umount", "rmdir" };
	int failed[4] = {0}, err[4] = {0};
	pid_t pid[3];
	char p[64];
	CHECK(!mkdir(DIR "/full", 0755) && !mkdir(CHURN, 0755) && !mount("churn", CHURN, "tmpfs", 0, NULL),
	      "elsewhere: %s", strerror(errno));
	for (int i = 0; i < 1200; i++) {
		snprintf(p, sizeof p, DIR "/full/F%04d.DAT", i);
		int fd = open(p, O_CREAT | O_WRONLY, 0600);
		if (fd < 0) { CHECK(0, "%s: %s", p, strerror(errno)); return; }
		close(fd);
	}
	for (int t = 0; t < 3; t++) {
		if ((pid[t] = fork())) continue;
		char a[64], b[64];
		snprintf(a, sizeof a, CHURN "/a%d", t);
		snprintf(b, sizeof b, CHURN "/b%d", t);
		for (;;) { close(open(a, O_CREAT | O_WRONLY, 0600)); rename(a, b); unlink(b); }
	}
	for (int n = 0; n < 40; n++) {
		snprintf(p, sizeof p, DIR "/full/D%04d", n);
		for (int i = 0; i < 4; i++) {
			int r = i == 0 ? mkdir(p, 0755) : i == 1 ? mount("fatnames", p, "tmpfs", 0, NULL) : i == 2 ? umount(p) : rmdir(p);
			if (r) { failed[i]++; err[i] = errno; }
			if (r && i == 1) i++;   /* nothing to unmount */
		}
	}
	for (int t = 0; t < 3; t++) { kill(pid[t], SIGKILL); waitpid(pid[t], NULL, 0); }
	for (int i = 0; i < 4; i++)
		CHECK(!failed[i], "elsewhere: %s: %d of 40 failed, the last with %s", step[i], failed[i], name(err[i]));
	umount(CHURN);
	rmdir(CHURN);
}

int main(void)
{
	int fd = open(IMG, O_CREAT | O_TRUNC | O_RDWR, 0600), l;
	if (fd < 0 || format(fd) || (l = attach(fd)) < 0) { printf("FAIL no image: %s\n", strerror(errno)); return 1; }
	mkdir(DIR, 0755);
	if (mount(dev, DIR, "vfat", 0, NULL)) { printf("FAIL mount: %s\n", strerror(errno)); return 1; }
	elsewhere();
	CHECK(!umount(DIR), "umount: %s", strerror(errno));
	ioctl(l, LOOP_CLR_FD);
	rmdir(DIR);
	unlink(IMG);
	puts(bad ? "FAIL" : "OK");
	return bad != 0;
}
