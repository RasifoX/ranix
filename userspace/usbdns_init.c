/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The init of tests/usbdnsboot.sh: which DNS servers does the system have, and
 * how many frames did usbnet0 throw away while 2 MB came in over it? */
#include <arpa/inet.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/socket.h>
#include <unistd.h>

static void show(const char *name, const char *path)
{
	char b[512] = "", *s = 0;
	int fd = open(path, O_RDONLY);
	if (fd >= 0) { ssize_t n = read(fd, b, sizeof b - 1); if (n > 0) b[n] = 0; close(fd); }
	printf("USBDNS %s:", name);
	for (char *l = strtok_r(b, "\n", &s); l; l = strtok_r(0, "\n", &s))
		if (!strncmp(l, "nameserver ", 11)) printf(" %s", l + 11);
	printf(" end\n");
}

int main(void)
{
	mount("proc", "/proc", "proc", 0, 0);
	mount("devtmpfs", "/dev", "devtmpfs", 0, 0);
	int fd = open("/dev/console", O_RDWR);
	if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); }
	sleep(7);
	static char buf[65536];
	long got = 0, drop = -1;
	int c = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(7) };
	inet_pton(AF_INET, "172.20.10.100", &a.sin_addr);
	if (connect(c, (struct sockaddr *)&a, sizeof a) == 0)
		for (ssize_t n; (n = read(c, buf, sizeof buf)) > 0; ) got += n;
	close(c);
	FILE *f = fopen("/proc/net/dev", "r");
	while (f && fgets(buf, sizeof buf, f)) {
		char *p = strstr(buf, "usbnet0:");
		if (p) sscanf(p + 8, "%*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %ld", &drop);
	}
	printf("\n");
	show("resolv", "/etc/resolv.conf");
	show("pnp", "/proc/net/pnp");
	printf("USBDNS got %ld dropped %ld\n", got, drop);
	fflush(stdout);
	sleep(1);
	reboot(RB_POWER_OFF);
	return 0;
}
