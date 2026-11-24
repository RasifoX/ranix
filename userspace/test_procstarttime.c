// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* /proc/PID/stat field 22 (starttime) is in USER_HZ clock ticks, like the time
 * fields, and /proc/stat "btime" is the boot time in seconds since the epoch.
 * ps computes ELAPSED as uptime - starttime/CLK_TCK and STARTED as
 * btime + starttime/CLK_TCK; a starttime in kernel ticks gave negative ages
 * ("441077233-22:12:48") and btime 0 gave 1970. OK. */
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static double uptime_s(void)
{
	FILE *f = fopen("/proc/uptime", "r"); double u = -1;
	if (f) { if (fscanf(f, "%lf", &u) != 1) u = -1; fclose(f); }
	return u;
}

static long long starttime_ticks(void)
{
	FILE *f = fopen("/proc/self/stat", "r"); char l[1024]; long long v = -1;
	if (!f || !fgets(l, sizeof l, f)) { if (f) fclose(f); return -1; }
	fclose(f);
	char *p = strrchr(l, ')');   /* comm may hold spaces; fields 3.. follow ") " */
	if (!p) return -1;
	p += 2;
	for (int field = 3; field < 22 && p; field++) { p = strchr(p, ' '); if (p) p++; }
	if (p) sscanf(p, "%lld", &v);
	return v;
}

static long long btime(void)
{
	FILE *f = fopen("/proc/stat", "r"); char l[256]; long long b = -1;
	while (f && fgets(l, sizeof l, f)) if (!strncmp(l, "btime ", 6)) sscanf(l + 6, "%lld", &b);
	if (f) fclose(f);
	return b;
}

int main(void)
{
	long hz = sysconf(_SC_CLK_TCK);
	double up = uptime_s();
	long long st = starttime_ticks();
	if (hz <= 0 || up < 0 || st < 0) { puts("FAIL cannot read clk_tck, uptime or stat"); return 1; }
	double started = (double)st / (double)hz;
	if (started > up + 1.0) {
		printf("FAIL starttime %lld ticks = %.1f s after boot, but uptime is %.1f s\n", st, started, up);
		return 1;
	}
	long long b = btime();
	long long want = (long long)time(NULL) - (long long)up;
	if (b < want - 5 || b > want + 5) {
		printf("FAIL btime %lld, want now - uptime = %lld\n", b, want);
		return 1;
	}
	puts("OK");
	return 0;
}
