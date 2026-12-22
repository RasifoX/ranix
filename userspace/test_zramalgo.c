/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* zram's compressor is chosen by name, as Linux: /sys/block/zram0/comp_algorithm
 * lists the choices with the one in use in brackets, takes a name while the
 * device is empty (EBUSY once sized, EINVAL for one it does not have), and pages
 * written then read back are the same. Debian's zramswap writes "lz4" there and
 * stops when it cannot: on Ranix the file was missing, so the swap Linux gets at
 * boot (255 MB on Casper's Debian 12) never came up. Root only; leaves zram0
 * empty and on its first compressor. Prints OK, SKIP or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define ALGO "/sys/block/zram0/comp_algorithm"
#define SIZE "/sys/block/zram0/disksize"
#define RESET "/sys/block/zram0/reset"

static int put(const char *path, const char *v)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0) return -errno;
	int r = write(fd, v, strlen(v)) < 0 ? -errno : 0;
	close(fd);
	return r;
}

static int get(const char *path, char *buf, size_t cap)
{
	int fd = open(path, O_RDONLY);
	if (fd < 0) return -errno;
	ssize_t n = read(fd, buf, cap - 1);
	close(fd);
	if (n < 0) return -errno;
	buf[n] = 0;
	return 0;
}

int main(void)
{
	char buf[256], first[32] = "";
	if (get(SIZE, buf, sizeof buf)) { puts("SKIP no zram0"); return 0; }
	if (strtoull(buf, NULL, 10) != 0) { puts("SKIP zram0 is in use"); return 0; }
	if (get(ALGO, buf, sizeof buf)) { printf("FAIL read comp_algorithm: %s\n", strerror(errno)); return 1; }
	char *b = strchr(buf, '['), *e = b ? strchr(b, ']') : NULL;
	if (!b || !e || !strstr(buf, "lz4")) { printf("FAIL comp_algorithm reads \"%s\"\n", buf); return 1; }
	snprintf(first, sizeof first, "%.*s", (int)(e - b - 1), b + 1);
	int r = put(ALGO, "no-such-algo");
	if (r != -EINVAL) { printf("FAIL an unknown name: %d, want EINVAL\n", r); return 1; }
	if ((r = put(ALGO, "lz4\n"))) { printf("FAIL choose lz4: %s\n", strerror(-r)); return 1; }
	get(ALGO, buf, sizeof buf);
	if (!strstr(buf, "[lz4]")) { printf("FAIL after choosing lz4 it reads \"%s\"\n", buf); return 1; }
	if ((r = put(SIZE, "16M"))) { printf("FAIL size: %s\n", strerror(-r)); return 1; }
	int bad = 0;
	if (put(ALGO, first) != -EBUSY) { puts("FAIL a sized device changed its compressor"); bad++; }
	/* pages of the shapes swap sees, written and read back */
	static unsigned char w[65536], rd[65536];
	for (int i = 0; i < 65536; i++) w[i] = i < 16384 ? 0 : i < 32768 ? (unsigned char)(i / 100) : "zram lz4 text "[i % 14];
	int fd = open("/dev/zram0", O_RDWR);
	if (fd < 0 || pwrite(fd, w, sizeof w, 4096) != (ssize_t)sizeof w) { printf("FAIL write: %s\n", strerror(errno)); bad++; }
	else {
		fsync(fd);
		int fd2 = open("/dev/zram0", O_RDONLY | O_DIRECT);
		ssize_t n = fd2 >= 0 ? pread(fd2, rd, sizeof rd, 4096) : -1;
		if (n != (ssize_t)sizeof rd) n = pread(fd, rd, sizeof rd, 4096);
		if (n != (ssize_t)sizeof rd || memcmp(w, rd, sizeof w)) { puts("FAIL the pages read back differ"); bad++; }
		if (fd2 >= 0) close(fd2);
	}
	if (fd >= 0) close(fd);
	unsigned long long orig = 0, compr = 0;
	if (!get("/sys/block/zram0/mm_stat", buf, sizeof buf)) sscanf(buf, "%llu %llu", &orig, &compr);
	if (!orig || compr >= orig) { printf("FAIL mm_stat: %llu bytes kept in %llu\n", orig, compr); bad++; }
	if ((r = put(RESET, "1"))) { printf("FAIL reset: %s\n", strerror(-r)); bad++; }
	if ((r = put(ALGO, first))) { printf("FAIL back to %s: %s\n", first, strerror(-r)); bad++; }
	if (bad) return 1;
	puts("OK");
	return 0;
}
