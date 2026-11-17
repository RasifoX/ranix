/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A sysfs read that fails must give its page back. /sys/kernel/backlight on a
 * machine with no panel to ask answers ENODEV, and that answer kept the page
 * the read had taken for its text: every read lost 4 KB until the machine ran
 * out. 20000 reads must not take memory with them. Prints OK or FAIL lines. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static long memfree_kb(void)
{
	char b[4096];
	int fd = open("/proc/meminfo", O_RDONLY);
	if (fd < 0) return -1;
	ssize_t n = read(fd, b, sizeof(b) - 1);
	close(fd);
	if (n <= 0) return -1;
	b[n] = '\0';
	char *p = strstr(b, "MemFree:");
	return p ? strtol(p + 8, NULL, 10) : -1;
}

int main(void)
{
	const char *path = "/sys/kernel/backlight";
	char v[32];
	int fd = open(path, O_RDONLY);
	if (fd < 0) { printf("SKIP: %s: %s\nOK\n", path, strerror(errno)); return 0; }
	ssize_t r = read(fd, v, sizeof(v));
	close(fd);
	if (r >= 0) printf("note: a panel answers here, the failing path is not reached\n");

	long before = memfree_kb();
	for (int i = 0; i < 20000; i++) {
		fd = open(path, O_RDONLY);
		if (fd < 0) break;
		if (read(fd, v, sizeof(v)) < 0 && errno != ENODEV) {
			printf("FAIL: read: %s, want ENODEV\n", strerror(errno));
			close(fd);
			return 1;
		}
		close(fd);
	}
	long after = memfree_kb();
	long lost = before - after;
	printf("MemFree %ld -> %ld kB\n", before, after);
	if (lost > 16 * 1024) { printf("FAIL: %ld kB gone after 20000 reads\n", lost); return 1; }
	printf("OK\n");
	return 0;
}
