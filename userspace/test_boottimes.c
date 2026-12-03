// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Boot-relative times agree with each other, as Linux's all come from
 * CLOCK_BOOTTIME: /proc/stat btime + /proc/uptime is the time within a second,
 * and a process started just now has /proc/self/stat starttime within a second
 * of the uptime. Ranix took btime from the tick count, which falls behind the
 * clock when ticks are lost (a KVM guest): btime + uptime ran 5.3 s ahead in
 * the suite (c-procunits). The loss cannot be made to happen on demand, so
 * this guards the agreement. OK. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static double uptime(void)
{
	FILE *f = fopen("/proc/uptime", "r");
	double u = -1;
	if (f) { if (fscanf(f, "%lf", &u) != 1) u = -1; fclose(f); }
	return u;
}

static long long btime(void)
{
	FILE *f = fopen("/proc/stat", "r");
	char l[256];
	long long b = -1;
	while (f && fgets(l, sizeof l, f)) if (sscanf(l, "btime %lld", &b) == 1) break;
	if (f) fclose(f);
	return b;
}

static double starttime(void)
{
	FILE *f = fopen("/proc/self/stat", "r");
	char l[1024];
	if (!f || !fgets(l, sizeof l, f)) { if (f) fclose(f); return -1; }
	fclose(f);
	char *p = strrchr(l, ')');   /* comm may hold spaces */
	if (!p) return -1;
	unsigned long long v = 0;
	int field = 2;
	for (char *t = strtok(p + 1, " "); t; t = strtok(NULL, " ")) {
		if (++field == 22) { v = strtoull(t, NULL, 10); break; }
	}
	return (double)v / sysconf(_SC_CLK_TCK);
}

int main(void)
{
	double up = uptime();
	long long bt = btime();
	time_t now = time(NULL);
	if (up < 0 || bt < 0) FAIL("reading /proc/uptime or /proc/stat btime");
	double d = (double)bt + up - (double)now;
	if (d < -1.5 || d > 1.5) FAIL("btime %lld + uptime %.2f is %.2f s off the time", bt, up, d);
	double st = starttime(), up2 = uptime();
	if (st < 0) FAIL("reading starttime");
	if (st > up2 + 0.05 || up2 - st > 1.0) FAIL("a process started now has starttime %.2f s, uptime is %.2f s", st, up2);
	puts("OK");
	return 0;
}
