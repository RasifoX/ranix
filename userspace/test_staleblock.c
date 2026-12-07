// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A file's new block never shows the disk's old contents: a removed file's
 * blocks are written with a pattern, the caches dropped, and while one thread
 * fills a sparse file block by block (reusing those blocks), readers read it at
 * random. Ranix linked a new block's pointer before zeroing its cache page, so
 * a reader of the hole in between read the removed file's bytes from the disk
 * (another user's data, for anyone who can write a file). argv[1]: a directory
 * on a disk filesystem; argv[2]: rounds (default 3). Run as root (drop_caches).
 * Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define BLK 4096
#define NB 2048           /* 8 MB */
#define OLD 0xAB

static int fd;
static volatile int stop;
static volatile long leaks;

static void *reader(void *a)
{
	unsigned char b[BLK];
	unsigned s = (unsigned)(long)a * 7919u;
	while (!stop) {
		s = s * 1103515245u + 12345u;
		long blk = (s >> 8) % NB;
		if (pread(fd, b, BLK, blk * BLK) == BLK)
			for (int i = 0; i < BLK; i += 64)
				if (b[i] == OLD) { __atomic_add_fetch(&leaks, 1, __ATOMIC_RELAXED); break; }
	}
	return NULL;
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	int rounds = argc > 2 ? atoi(argv[2]) : 3;
	char pa[256], pb[256];
	snprintf(pa, sizeof pa, "%s/stale-old.%d", dir, getpid());
	snprintf(pb, sizeof pb, "%s/stale-new.%d", dir, getpid());
	unsigned char *buf = malloc(1 << 20);
	memset(buf, OLD, 1 << 20);
	for (int r = 0; r < rounds; r++) {
		int a = open(pa, O_CREAT | O_TRUNC | O_WRONLY, 0644);
		for (int i = 0; i < NB * BLK / (1 << 20); i++) if (write(a, buf, 1 << 20) != 1 << 20) break;
		fsync(a);
		close(a);
		unlink(pa);
		sync();
		int d = open("/proc/sys/vm/drop_caches", O_WRONLY);
		if (d >= 0) { if (write(d, "3", 1) < 0) {} close(d); }
		fd = open(pb, O_CREAT | O_TRUNC | O_RDWR, 0644);
		if (fd < 0 || ftruncate(fd, (off_t)NB * BLK)) { puts("FAIL setup"); return 1; }
		stop = 0;
		pthread_t th[4];
		for (long t = 0; t < 4; t++) pthread_create(&th[t], NULL, reader, (void *)(t + 1 + r * 10));
		unsigned char w[BLK];
		memset(w, 0x11, BLK);
		for (long blk = 0; blk < NB; blk++) if (pwrite(fd, w, BLK, blk * BLK) != BLK) break;
		stop = 1;
		for (int t = 0; t < 4; t++) pthread_join(th[t], NULL);
		close(fd);
		unlink(pb);
	}
	free(buf);
	if (leaks) { printf("FAIL %ld reads saw a removed file's bytes in a new block\n", leaks); return 1; }
	puts("OK");
	return 0;
}
