/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /proc/config.gz, as Linux's CONFIG_IKCONFIG_PROC: LTP (tst_kconfig), docker's
 * check-config and systemd read the kernel's options there before they run,
 * and without it LTP called 98 syscall tests broken instead of running them or
 * saying TCONF. A gzip stream whose size stat gives, and, through zcat when
 * there is one, Linux option lines that include the loop device. Prints OK or
 * FAIL lines. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void)
{
	int fails = 0;
	int fd = open("/proc/config.gz", O_RDONLY);
	if (fd < 0) { printf("FAIL no /proc/config.gz\n"); return 1; }
	struct stat st;
	unsigned char b[65536];
	ssize_t n = 0, r;
	while ((r = read(fd, b + n, sizeof b - (size_t)n)) > 0) n += r;
	close(fd);
	if (n < 18 || b[0] != 0x1f || b[1] != 0x8b || b[2] != 8) { printf("FAIL not gzip (%zd bytes)\n", n); fails++; }
	if (stat("/proc/config.gz", &st) || st.st_size != n) { printf("FAIL stat size %lld, read %zd\n", (long long)st.st_size, n); fails++; }
	if (access("/bin/zcat", X_OK) == 0 || access("/usr/bin/zcat", X_OK) == 0) {
		FILE *p = popen("zcat /proc/config.gz", "r");
		char line[256];
		int opts = 0, loop = 0;
		while (p && fgets(line, sizeof line, p)) {
			if (!strncmp(line, "CONFIG_", 7) || !strncmp(line, "# CONFIG_", 9)) opts++;
			if (!strcmp(line, "CONFIG_BLK_DEV_LOOP=y\n")) loop = 1;
		}
		if (p) pclose(p);
		if (opts < 20 || !loop) { printf("FAIL zcat: %d option lines, loop %d\n", opts, loop); fails++; }
	}
	if (!fails) printf("OK\n");
	return fails != 0;
}
