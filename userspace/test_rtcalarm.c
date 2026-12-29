/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The alarm of /dev/rtc0, as rtcwake sets it: RTC_WKALM_SET, seen by RTC_WKALM_RD and
 * in /sys/class/rtc/rtc0/wakealarm, taken off again; ALM_SET with AIE_ON; a user may not.
 * Nothing sleeps here (test_suspend does). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/rtc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FAIL(...) do { printf("rtcalarm-fail " __VA_ARGS__); printf(" errno=%d\n", errno); return 1; } while (0)

static long long in_sysfs(void)
{
	char b[32] = "";
	int fd = open("/sys/class/rtc/rtc0/wakealarm", O_RDONLY);
	if (fd < 0) return -1;
	ssize_t k = read(fd, b, sizeof b - 1);
	close(fd);
	return k < 0 ? -1 : atoll(b);
}

static void to_rtc(time_t t, struct rtc_time *r)
{
	struct tm tm;
	gmtime_r(&t, &tm);
	memset(r, 0, sizeof *r);
	r->tm_sec = tm.tm_sec; r->tm_min = tm.tm_min; r->tm_hour = tm.tm_hour;
	r->tm_mday = tm.tm_mday; r->tm_mon = tm.tm_mon; r->tm_year = tm.tm_year;
}

int main(void)
{
	struct rtc_wkalrm w, g;
	struct rtc_time now;
	int fd = open("/dev/rtc0", O_RDONLY);
	if (fd < 0) { printf("SKIP no /dev/rtc0\n"); return 0; }
	if (ioctl(fd, RTC_RD_TIME, &now)) FAIL("rd_time");
	struct tm tm = { .tm_sec = now.tm_sec, .tm_min = now.tm_min, .tm_hour = now.tm_hour,
	                 .tm_mday = now.tm_mday, .tm_mon = now.tm_mon, .tm_year = now.tm_year };
	time_t t = timegm(&tm);

	memset(&w, 0, sizeof w);
	to_rtc(t + 3600, &w.time);
	w.enabled = 1;
	if (ioctl(fd, RTC_WKALM_SET, &w)) {
		if (errno == EINVAL && in_sysfs() <= 0) { printf("SKIP a clock without an alarm\n"); return 0; }
		FAIL("wkalm_set");
	}
	char en[16] = "";
	int wf = open("/sys/class/rtc/rtc0/device/power/wakeup", O_RDONLY);
	if (wf < 0 || read(wf, en, sizeof en - 1) < 1 || strcmp(en, "enabled\n")) FAIL("rtcwake would refuse to sleep: '%s'", en);
	close(wf);
	if (in_sysfs() != (long long)t + 3600) FAIL("sysfs says %lld, set %lld", in_sysfs(), (long long)t + 3600);
	memset(&g, 0xff, sizeof g);
	if (ioctl(fd, RTC_WKALM_RD, &g)) FAIL("wkalm_rd");
	if (g.enabled != 1 || g.time.tm_hour != w.time.tm_hour || g.time.tm_min != w.time.tm_min ||
	    g.time.tm_sec != w.time.tm_sec || g.time.tm_mday != w.time.tm_mday) FAIL("read back another alarm");

	pid_t c = fork();
	if (c == 0) {
		if (setgid(65534) || setuid(65534)) _exit(3);
		int u = open("/dev/rtc0", O_RDONLY);
		if (u < 0) _exit(0);
		_exit(ioctl(u, RTC_AIE_OFF, 0) == -1 && (errno == EPERM || errno == EACCES) ? 0 : 1);
	}
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) FAIL("a user turned it off (%d)", WEXITSTATUS(st));
	if (in_sysfs() != (long long)t + 3600) FAIL("gone after a user tried");

	/* off and on again keeps the time */
	if (ioctl(fd, RTC_AIE_OFF, 0) || in_sysfs() != 0) FAIL("aie_off, sysfs %lld", in_sysfs());
	if (ioctl(fd, RTC_AIE_ON, 0) || in_sysfs() != (long long)t + 3600) FAIL("aie_on, sysfs %lld", in_sysfs());

	/* rtcwake's way of taking it back */
	w.enabled = 0;
	if (ioctl(fd, RTC_WKALM_SET, &w) || in_sysfs() != 0) FAIL("disable, sysfs %lld", in_sysfs());

	/* one that rings while awake is off by itself, and another can be set */
	if (ioctl(fd, RTC_RD_TIME, &now)) FAIL("rd_time 2");
	tm = (struct tm){ .tm_sec = now.tm_sec, .tm_min = now.tm_min, .tm_hour = now.tm_hour,
	                  .tm_mday = now.tm_mday, .tm_mon = now.tm_mon, .tm_year = now.tm_year };
	t = timegm(&tm);
	to_rtc(t + 2, &w.time);
	w.enabled = 1;
	if (ioctl(fd, RTC_WKALM_SET, &w) || in_sysfs() != (long long)t + 2) FAIL("set 2, sysfs %lld", in_sysfs());
	sleep(3);
	if (ioctl(fd, RTC_WKALM_RD, &g) || g.enabled || in_sysfs() != 0) FAIL("rung and still on");

	/* an hour that has passed today is tomorrow's */
	struct rtc_time a;
	to_rtc(t - 60, &a);
	a.tm_mday = a.tm_mon = a.tm_year = -1;
	if (ioctl(fd, RTC_ALM_SET, &a)) FAIL("alm_set");
	if (in_sysfs() != 0) FAIL("alm_set alone turned it on");
	if (ioctl(fd, RTC_AIE_ON, 0)) FAIL("aie_on 2");
	long long d = in_sysfs() - (long long)t;
	if (d != 86400 - 60) FAIL("alm_set is %lld s away", d);
	if (ioctl(fd, RTC_AIE_OFF, 0)) FAIL("aie_off 2");

	w.enabled = 1;
	w.time.tm_mon = 12;
	if (ioctl(fd, RTC_WKALM_SET, &w) != -1 || errno != EINVAL) FAIL("month 13 taken");
	w.time.tm_mon = 0;
	w.time.tm_year = 0x7fffff00;
	if (ioctl(fd, RTC_WKALM_SET, &w) != -1 || errno != EINVAL) FAIL("the year 2 billion taken");
	printf("OK\n");
	return 0;
}
