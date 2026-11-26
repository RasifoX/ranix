/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /proc/meminfo counts the file cache, as Linux's does: after an 8 MB file on
 * a disk filesystem is written and read back, Cached holds most of it and
 * MemAvailable counts it as memory to be had (the kernel gives clean cache
 * back under pressure): MemAvailable less MemFree grows by at least half of
 * what Cached grew (Linux keeps back at most half of the cache, up to the low
 * watermark, so on a machine with little cache it may still sit below
 * MemFree; the growth is what counts). free, htop,
 * earlyoom and Fjord's own slot tool decide on MemAvailable: with the cache
 * left out a machine that only read files looked full. Also the fields tools
 * look for are there (Shmem, Dirty).
 *   test_meminfo [DIR]   DIR on a disk filesystem, default /mnt (on ramfs or
 *   tmpfs only Cached is checked: that cache is not memory to be had)
 * Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/vfs.h>

#define FILE_MB 8

static int failed;

static long key_kb(const char *key)
{
	char b[8192];
	int fd = open("/proc/meminfo", O_RDONLY);
	if (fd < 0) return -1;
	ssize_t n = read(fd, b, sizeof b - 1);
	close(fd);
	if (n <= 0) return -1;
	b[n] = '\0';
	char want[64];
	snprintf(want, sizeof want, "\n%s:", key);
	char *p = strstr(b, want);
	if (!p && !strncmp(b, want + 1, strlen(want + 1))) p = b - 1;
	return p ? strtol(p + strlen(want), NULL, 10) : -1;
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/mnt";
	char path[256];
	snprintf(path, sizeof path, "%s/meminfo-test", dir);

	const char *keys[] = { "MemTotal", "MemFree", "MemAvailable", "Buffers", "Cached", "Dirty", "Shmem" };
	for (unsigned i = 0; i < sizeof keys / sizeof keys[0]; i++)
		if (key_kb(keys[i]) < 0) { printf("FAIL: no %s line\n", keys[i]); failed = 1; }

	long cached0 = key_kb("Cached"), spare0 = key_kb("MemAvailable") - key_kb("MemFree");
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) { printf("FAIL: create %s: %s\n", path, strerror(errno)); return 1; }
	static char chunk[1 << 16];
	memset(chunk, 'm', sizeof chunk);
	for (int i = 0; i < FILE_MB * 16; i++)
		if (write(fd, chunk, sizeof chunk) != (ssize_t)sizeof chunk) {
			printf("FAIL: write: %s\n", strerror(errno));   /* and leave the disk as it was */
			close(fd);
			unlink(path);
			return 1;
		}
	fsync(fd);
	lseek(fd, 0, SEEK_SET);
	while (read(fd, chunk, sizeof chunk) > 0) {}

	long cached = key_kb("Cached"), freek = key_kb("MemFree"), avail = key_kb("MemAvailable"), total = key_kb("MemTotal");
	if (cached - cached0 < FILE_MB * 1024 / 2)
		{ printf("FAIL: Cached grew %ld kB for a %d MB file just read\n", cached - cached0, FILE_MB); failed = 1; }
	long grew = cached - cached0, spare = avail - freek;
	/* a file in RAM (ramfs, tmpfs: the modem's root) is cached but not memory
	 * to be had: Linux leaves it out of MemAvailable too */
	struct statfs sf;
	int in_ram = statfs(dir, &sf) == 0 && (sf.f_type == 0x858458f6 /* RAMFS */ || sf.f_type == 0x01021994 /* TMPFS */);
	if (!in_ram && spare - spare0 < grew / 2 - 1024)
		{ printf("FAIL: MemAvailable less MemFree went %ld -> %ld kB while Cached grew %ld kB: the cache is not counted\n",
		         spare0, spare, grew); failed = 1; }
	if (avail > total || cached > total)
		{ printf("FAIL: MemAvailable %ld or Cached %ld above MemTotal %ld\n", avail, cached, total); failed = 1; }

	close(fd);
	unlink(path);
	printf(failed ? "FAIL\n" : "OK\n");
	return failed;
}
