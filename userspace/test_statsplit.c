/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /proc/stat tells user time from system time: a loop in user mode adds to the
 * first column, one of system calls to the third, and the CPUs' lines add up to
 * the first line. /proc/uptime's second number is the CPUs' idle time together. */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int read_cpu(long long *all, long long *sum)
{
	char l[512];
	FILE *f = fopen("/proc/stat", "r");
	if (!f) return -1;
	memset(sum, 0, 4 * sizeof *sum);
	int n = 0;
	while (fgets(l, sizeof l, f) && !strncmp(l, "cpu", 3)) {
		long long v[4];
		char *p = strchr(l, ' ');
		if (!p || sscanf(p, "%lld %lld %lld %lld", v, v + 1, v + 2, v + 3) != 4) break;
		if (n++ == 0) memcpy(all, v, sizeof v);
		else for (int i = 0; i < 4; i++) sum[i] += v[i];
	}
	fclose(f);
	return n > 1 ? 0 : -1;
}

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

int main(void)
{
	long long a[4], b[4], c[4], s[4];
	volatile unsigned long x = 0;
	static char buf[1 << 20];
	int bad = 0, z = open("/dev/zero", O_RDONLY);
	if (z < 0 || read_cpu(a, s)) { puts("FAIL cannot read /proc/stat"); return 1; }
	for (double t = now(); now() - t < 1.0; ) for (int i = 0; i < 1000000; i++) x += i;
	read_cpu(b, s);
	for (double t = now(); now() - t < 1.0; ) if (read(z, buf, sizeof buf) < 0) break;
	read_cpu(c, s);
	/* half of the second, so that a busy machine does not matter */
	if (b[0] - a[0] < 50) { printf("user loop: user +%lld\n", b[0] - a[0]); bad++; }
	if (c[2] - b[2] < 50) { printf("read loop: system +%lld\n", c[2] - b[2]); bad++; }
	for (int i = 0; i < 4; i++) {
		long long d = s[i] - c[i];
		if (d > 64 || d < -64) { printf("column %d: cpus %lld, all %lld\n", i, s[i], c[i]); bad++; }
	}
	double up, idle = -1;
	FILE *f = fopen("/proc/uptime", "r");
	if (!f || fscanf(f, "%lf %lf", &up, &idle) != 2) bad++;
	if (f) fclose(f);
	double d = idle - c[3] / (double)sysconf(_SC_CLK_TCK);
	if (d > 2 || d < -2) { printf("uptime idle %.2f, stat idle %lld\n", idle, c[3]); bad++; }
	puts(bad ? "FAIL" : "OK");
	return bad != 0;
}
