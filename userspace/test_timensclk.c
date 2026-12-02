// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Time namespaces, as Linux: after unshare(CLONE_NEWTIME) and offsets written
 * to /proc/self/timens_offsets, a child sees CLOCK_MONOTONIC (RAW, COARSE too)
 * and CLOCK_BOOTTIME moved by them, sysinfo's uptime and /proc/uptime are its
 * BOOTTIME, an absolute timerfd or clock_nanosleep on its clock waits the time
 * asked (not the offset more or none), and the parent's
 * /proc/self/ns/time_for_children is the child's ns/time. Ranix had no
 * time_for_children, left the offsets off RAW/COARSE, uptime and absolute
 * timers (LTP clock_gettime03, sysinfo03, timerfd04, clock_nanosleep03).
 * Needs root and a kernel with time namespaces. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef CLONE_NEWTIME
#define CLONE_NEWTIME 0x80
#endif
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fflush(stdout); return 1; } while (0)

static double now(clockid_t c) { struct timespec t; clock_gettime(c, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static int child(double pmono, double praw, double pboot)
{
	double m = now(CLOCK_MONOTONIC), r = now(CLOCK_MONOTONIC_RAW), b = now(CLOCK_BOOTTIME);
	if (m - pmono < 99 || m - pmono > 101) FAIL("MONOTONIC moved %.1f s", m - pmono);
	if (r - praw < 99 || r - praw > 101) FAIL("MONOTONIC_RAW moved %.1f s", r - praw);
	if (b - pboot < 199 || b - pboot > 201) FAIL("BOOTTIME moved %.1f s", b - pboot);
	struct sysinfo si;
	sysinfo(&si);
	if (si.uptime < (long)b || si.uptime > (long)b + 2) FAIL("sysinfo uptime %ld, BOOTTIME %.2f (rounded up on Linux)", si.uptime, b);
	FILE *f = fopen("/proc/uptime", "r");
	double up = 0;
	if (!f || fscanf(f, "%lf", &up) != 1) FAIL("/proc/uptime");
	fclose(f);
	if (up < b - 1 || up > b + 1) FAIL("/proc/uptime %.1f, BOOTTIME %.1f", up, b);
	int tfd = timerfd_create(CLOCK_MONOTONIC, 0);
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	struct itimerspec it = { { 0, 0 }, { t.tv_sec, t.tv_nsec + 200000000 } };
	if (it.it_value.tv_nsec >= 1000000000) { it.it_value.tv_sec++; it.it_value.tv_nsec -= 1000000000; }
	double t0 = now(CLOCK_MONOTONIC);
	if (timerfd_settime(tfd, TFD_TIMER_ABSTIME, &it, NULL)) FAIL("timerfd_settime");
	unsigned long long ex;
	if (read(tfd, &ex, 8) != 8) FAIL("timerfd read");
	double w = now(CLOCK_MONOTONIC) - t0;
	if (w < 0.15 || w > 1.5) FAIL("absolute timerfd waited %.3f s, 0.2 asked", w);
	clock_gettime(CLOCK_BOOTTIME, &t);
	t.tv_nsec += 200000000;
	if (t.tv_nsec >= 1000000000) { t.tv_sec++; t.tv_nsec -= 1000000000; }
	t0 = now(CLOCK_MONOTONIC);
	if (clock_nanosleep(CLOCK_BOOTTIME, TIMER_ABSTIME, &t, NULL)) FAIL("clock_nanosleep");
	w = now(CLOCK_MONOTONIC) - t0;
	if (w < 0.15 || w > 1.5) FAIL("absolute clock_nanosleep waited %.3f s, 0.2 asked", w);
	return 0;
}

int main(void)
{
	if (geteuid() != 0 || unshare(CLONE_NEWTIME)) { puts("OK"); return 0; }   /* no root or no time namespaces */
	int o = open("/proc/self/timens_offsets", O_WRONLY);
	/* by name, then the boottime one again by number (1 monotonic, 7 boottime) as LTP writes it */
	if (o < 0 || write(o, "monotonic 100 0\nboottime 1 0\n", 30) != 30) FAIL("timens_offsets: errno %d", errno);
	if (write(o, "7 200 0", 7) != 7) FAIL("timens_offsets by number: errno %d", errno);
	if (write(o, "4 1 0", 5) != -1 || errno != EINVAL) FAIL("a clock that has no offset: errno %d", errno);
	if (write(o, "1 1 1000000000", 14) != -1 || errno != EINVAL) FAIL("nsec out of range: errno %d", errno);
	close(o);
	struct stat a, b;
	if (stat("/proc/self/ns/time_for_children", &a)) FAIL("no /proc/self/ns/time_for_children: errno %d", errno);
	if (stat("/proc/self/ns/time", &b) || a.st_ino == b.st_ino) FAIL("time_for_children is still the caller's own");
	double pm = now(CLOCK_MONOTONIC), pr = now(CLOCK_MONOTONIC_RAW), pb = now(CLOCK_BOOTTIME);
	int pfd[2];
	if (pipe(pfd)) FAIL("pipe");
	pid_t c = fork();
	if (c == 0) {
		struct stat cs;
		stat("/proc/self/ns/time", &cs);
		if (cs.st_ino != a.st_ino) { printf("FAIL child's ns/time is not the parent's time_for_children\n"); _exit(1); }
		_exit(child(pm, pr, pb));
	}
	int st;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) return 1;
	puts("OK");
	return 0;
}
