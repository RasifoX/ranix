// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* /proc/uptime counts from the kernel's start, as the kernel log's stamps do
 * (Linux: both from boot): a line written to /dev/kmsg now carries a stamp
 * within a second of the uptime, plus 10 ppm of it (Linux's stamps come from a
 * clock NTP does not steer: 3 s apart after 7.5 days on the Pi). Ranix's
 * monotonic clock counted from when the firmware enabled the HPET, about 10 s
 * before the kernel. A time asleep counts in the uptime and not in the stamps, on
 * Linux too: CLOCK_BOOTTIME less CLOCK_MONOTONIC says how long. Needs root. OK. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

int main(void)
{
	char mark[64];
	snprintf(mark, sizeof mark, "uptimebase-%d", getpid());
	int fd = open("/dev/kmsg", O_WRONLY);
	if (fd < 0) FAIL("open /dev/kmsg (root needed)");
	char line[80];
	snprintf(line, sizeof line, "%s\n", mark);   /* without the newline Linux holds it as a partial line */
	if (write(fd, line, strlen(line)) < 0) FAIL("write /dev/kmsg");
	close(fd);
	double up = -1;
	FILE *u = fopen("/proc/uptime", "r");
	if (u) { if (fscanf(u, "%lf", &up) != 1) up = -1; fclose(u); }
	/* the log's records, as dmesg reads them: "prio,seq,usec,flags;text" */
	int kf = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
	if (kf < 0) FAIL("open /dev/kmsg for reading");
	static char rec[8192];
	double stamp = -1;
	ssize_t r;
	while ((r = read(kf, rec, sizeof rec - 1)) > 0 || (r < 0 && errno == EPIPE)) {
		if (r <= 0) continue;   /* EPIPE: records overwritten meanwhile; go on */
		rec[r] = 0;
		char *semi = strchr(rec, ';');
		if (!semi || !strstr(semi, mark)) continue;
		unsigned long long us = 0;
		if (sscanf(rec, "%*u,%*u,%llu", &us) == 1) stamp = us / 1e6;
	}
	close(kf);
	if (stamp < 0) FAIL("the marker is not in the kernel log");
	struct timespec b, m;
	if (clock_gettime(CLOCK_BOOTTIME, &b) || clock_gettime(CLOCK_MONOTONIC, &m)) FAIL("clock_gettime");
	double slept = (double)(b.tv_sec - m.tv_sec) + (double)(b.tv_nsec - m.tv_nsec) / 1e9;
	double d = up - slept - stamp;
	double lim = 1.0 + up * 1e-5;
	if (d < -lim || d > lim) FAIL("uptime %.2f s, the log stamps the same moment %.2f s: %.2f s apart without the %.2f s asleep (limit %.2f)", up, stamp, d, slept, lim);
	puts("OK");
	return 0;
}
