/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The hardware clock is left alone, as on Linux: setting the system time
 * (settimeofday, as `date -s` does) does not write it; only RTC_SET_TIME on
 * /dev/rtc0 (hwclock --systohc) does. RTC_RD_TIME reads the chip, not the
 * system time. A Windows on the same machine keeps local time in that clock;
 * Ranix writing UTC into it moved Windows' clock by hours. The system time is
 * put back at the end. Prints OK, SKIP (no /dev/rtc0, not root) or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/rtc.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static int failed;

static long long hw(int fd)
{
	struct rtc_time r;
	memset(&r, 0, sizeof r);
	if (ioctl(fd, RTC_RD_TIME, &r)) return -1;
	struct tm t = { .tm_sec = r.tm_sec, .tm_min = r.tm_min, .tm_hour = r.tm_hour,
	                .tm_mday = r.tm_mday, .tm_mon = r.tm_mon, .tm_year = r.tm_year };
	return (long long)timegm(&t);
}

int main(void)
{
	int fd = open("/dev/rtc0", O_RDONLY);
	if (fd < 0 || geteuid() != 0) { printf("SKIP\n"); return 0; }
	long long h0 = hw(fd);
	if (h0 < 0) { printf("FAIL: RTC_RD_TIME: %s\n", strerror(errno)); return 1; }

	struct timeval tv;
	gettimeofday(&tv, NULL);
	struct timespec m0;
	clock_gettime(CLOCK_MONOTONIC, &m0);
	struct timeval ahead = { tv.tv_sec + 7200, tv.tv_usec };
	if (settimeofday(&ahead, NULL)) { printf("FAIL: settimeofday: %s\n", strerror(errno)); return 1; }
	long long h1 = hw(fd);
	struct timespec m1;
	clock_gettime(CLOCK_MONOTONIC, &m1);
	struct timeval back = { tv.tv_sec + (m1.tv_sec - m0.tv_sec), tv.tv_usec };
	settimeofday(&back, NULL);   /* the system time as it was */

	if (h1 < 0 || h1 - h0 > 5 || h1 < h0)
		{ printf("FAIL: the hardware clock moved %lld s when the system time moved 7200 s\n", h1 - h0); failed = 1; }

	struct rtc_time bad;
	memset(&bad, 0, sizeof bad);
	bad.tm_mon = 13; bad.tm_mday = 1; bad.tm_year = 126;
	if (ioctl(fd, RTC_SET_TIME, &bad) == 0 || errno != EINVAL)
		{ printf("FAIL: RTC_SET_TIME of month 13 not EINVAL (%s)\n", strerror(errno)); failed = 1; }

	printf(failed ? "FAIL\n" : "OK\n");
	return failed;
}
