/* SPDX-License-Identifier: EUPL-1.2 */
/* Threads reading one file through one descriptor with pread at once each get
 * their own bytes. libext2fs 1.47 reads a filesystem's bitmaps this way; on
 * Ranix one read in a few came back wrong, and e2fsck reported bitmap damage
 * that was not on the disk, differently from run to run (Casper, 11-27:
 * Nitro's USB image, 3 errors then 0, 0, 0). Every 4 KiB block of a file
 * starts with its own number; four threads read random blocks; any block
 * whose first word is not its number is a wrong read.
 * Usage: test_preadrace [DIR [MIB]] (32 MiB by default). Prints OK. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <pthread.h>

#define BLK 4096
#define READS 20000
#define THREADS 4

static int fd;
static uint32_t NBLK = 8192;   /* 32 MiB */
static volatile int bad;
static char bad_msg[160];

static void *reader(void *arg)
{
	unsigned s = (unsigned)(uintptr_t)arg * 2654435761u + 1;
	static __thread char buf[BLK];
	for (int i = 0; i < READS && !bad; i++) {
		s = s * 1103515245u + 12345u;
		uint32_t b = (s >> 8) % NBLK;
		ssize_t r = pread(fd, buf, BLK, (off_t)b * BLK);
		uint32_t got, tail;
		memcpy(&got, buf, 4);
		memcpy(&tail, buf + BLK - 4, 4);
		if (r != BLK || got != b || tail != ~b) {
			snprintf(bad_msg, sizeof bad_msg, "block %u: read %zd bytes, first word %u, last %08x",
			         b, r, got, tail);
			bad = 1;
		}
	}
	return NULL;
}

int main(int argc, char **argv)
{
	char path[256];
	snprintf(path, sizeof path, "%s/preadrace.dat", argc > 1 ? argv[1] : "/tmp");
	if (argc > 2 && atoi(argv[2]) > 0) NBLK = (uint32_t)atoi(argv[2]) * (1u << 20) / BLK;
	int w = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0644);
	if (w < 0) { perror("FAIL: create"); return 1; }
	static char blk[BLK];
	for (uint32_t b = 0; b < NBLK; b++) {
		memset(blk, (int)(b & 0xff), BLK);
		uint32_t inv = ~b;
		memcpy(blk, &b, 4);
		memcpy(blk + BLK - 4, &inv, 4);
		if (write(w, blk, BLK) != BLK) { perror("FAIL: write"); return 1; }
	}
	close(w);
	fd = open(path, O_RDWR);
	if (fd < 0) { perror("FAIL: open"); return 1; }
	pthread_t t[THREADS];
	for (int i = 0; i < THREADS; i++) pthread_create(&t[i], NULL, reader, (void *)(uintptr_t)(i + 1));
	for (int i = 0; i < THREADS; i++) pthread_join(t[i], NULL);
	close(fd);
	unlink(path);
	if (bad) { printf("FAIL: %s\n", bad_msg); return 1; }
	printf("OK\n");
	return 0;
}
