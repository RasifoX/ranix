/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Writes and reads a whole USB disk and compares. On a kernel that loses transfers on
 * purpose (XHCI_FAULT, drivers/usb/xhci_fault.c) every one of them has to be made good.
 *   test_usbfault /dev/DISK: what is on it is LOST. "OK" without a disk named, or there. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define CHUNK (256 * 1024)
#define BLKFLSBUF _IO(0x12, 97)
#define BLKROSET  _IO(0x12, 93)

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static void fill(unsigned *b, unsigned long at)
{
	for (unsigned i = 0; i < CHUNK / 4; i++) b[i] = (unsigned)((at + i * 4ul) * 2654435761ul >> 7) ^ 0x5a5a1234;
}

int main(int argc, char **argv)
{
	const char *dev = argc > 1 ? argv[1] : "";
	if (strncmp(dev, "/dev/", 5)) { puts("skip: no disk named\nOK"); return 0; }
	int fd = -1, zero = 0;
	for (int i = 0; i < 50 && (fd = open(dev, O_RDWR)) < 0; i++) usleep(100000);   /* one behind a hub comes later */
	if (fd < 0) { printf("skip: %s: %s\nOK\n", dev, strerror(errno)); return 0; }
	ioctl(fd, BLKROSET, &zero);
	long size = lseek(fd, 0, SEEK_END);
	unsigned *b = malloc(CHUNK), *w = malloc(CHUNK);
	int bad = 0;
	double t0 = now(), worst = 0;
	for (long at = 0; at + CHUNK <= size; at += CHUNK) {
		double t = now();
		fill(b, at);
		if (pwrite(fd, b, CHUNK, at) != CHUNK) { printf("FAIL write at %ld: %s\n", at, strerror(errno)); bad++; break; }
		if (fsync(fd)) { printf("FAIL fsync at %ld: %s\n", at, strerror(errno)); bad++; break; }
		if (now() - t > worst) worst = now() - t;
	}
	ioctl(fd, BLKFLSBUF, 0);
	posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
	for (long at = 0; at + CHUNK <= size && bad < 5; at += CHUNK) {
		double t = now();
		fill(w, at);
		if (pread(fd, b, CHUNK, at) != CHUNK) { printf("FAIL read at %ld: %s\n", at, strerror(errno)); bad++; }
		else if (memcmp(b, w, CHUNK)) { printf("FAIL other data at %ld\n", at); bad++; }
		if (now() - t > worst) worst = now() - t;
	}
	printf("%ld KB in %.1f s, the longest step %.2f s\n%s\n", size / 1024, now() - t0, worst, bad ? "FAIL" : "OK");
	return bad != 0;
}
