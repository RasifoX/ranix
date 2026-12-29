/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The first settimeofday(NULL, tz) since the start moves the clock by the timezone, and
 * no later one does: how systemd tells the kernel that the hardware clock keeps local
 * time. Without it a laptop beside Windows was hours ahead until the network set it.
 * It has to be the first in the machine that calls it so; the clock is put back. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static int set(const struct timeval *tv, int west)
{
	struct { int west, dst; } z = { west, 0 };
	return syscall(SYS_settimeofday, tv, &z) ? -errno : 0;
}

/* seconds that the clock moved beside the monotonic one since the last look */
static double moved(void)
{
	static double was;
	struct timespec r, m;
	clock_gettime(CLOCK_REALTIME, &r);
	clock_gettime(CLOCK_MONOTONIC, &m);
	double d = (double)(r.tv_sec - m.tv_sec) + (double)(r.tv_nsec - m.tv_nsec) / 1e9, by = d - was;
	was = d;
	return by;
}

int main(void)
{
	int bad = 0, r;
	double by;
	moved();
	if ((r = set(NULL, -180))) { printf("FAIL the first: %s\n", strerror(-r)); return 1; }
	by = moved();
	if (by < -10801 || by > -10799) { printf("FAIL the first moved the clock by %.1f s, not by -10800\n", by); bad++; }
	set(NULL, 60);
	by = moved();
	if (by < -1 || by > 1) { printf("FAIL the second moved it too, by %.1f s\n", by); bad++; }
	struct timeval tv;
	gettimeofday(&tv, NULL);
	if (!bad) tv.tv_sec += 10800;
	if ((r = set(&tv, 0))) { printf("FAIL both at once: %s\n", strerror(-r)); bad++; }
	if (!bad) puts("OK");
	return bad != 0;
}
