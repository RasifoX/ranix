// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Units and cross-checks of /proc, the class of bug where a value is right but
 * in the wrong unit (stat starttime in kernel ticks, not USER_HZ: ps showed
 * ages of 441077233 days). Each check compares two independent sources that
 * must agree on Linux: /proc against syscalls (getrusage, sysconf, time) and
 * /proc files against each other. It runs unchanged on Linux as the reference.
 * Prints every disagreement as a FAIL line, or OK. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/wait.h>

static long HZ, PG;

static int fail(const char *what, double got, double want)
{
	printf("FAIL %s: got %.3f want %.3f\n", what, got, want);
	return 1;
}

static int near(const char *what, double got, double want, double tol_abs, double tol_rel)
{
	double d = got > want ? got - want : want - got;
	if (d <= tol_abs || (want > 0 && d <= want * tol_rel)) return 0;
	return fail(what, got, want);
}

static double uptime_s(double *idle)
{
	FILE *f = fopen("/proc/uptime", "r"); double u = -1, i = -1;
	if (f) { if (fscanf(f, "%lf %lf", &u, &i) != 2) u = -1; fclose(f); }
	if (idle) *idle = i;
	return u;
}

/* field n (1-based) of /proc/self/stat, past the parenthesised comm */
static long long stat_field(const char *path, int n)
{
	FILE *f = fopen(path, "r"); char l[1024]; long long v = -1;
	if (!f || !fgets(l, sizeof l, f)) { if (f) fclose(f); return -1; }
	fclose(f);
	char *p = strrchr(l, ')');
	if (!p) return -1;
	p += 2;
	for (int field = 3; field < n && p; field++) { p = strchr(p, ' '); if (p) p++; }
	if (p) sscanf(p, "%lld", &v);
	return v;
}

static long long kv(const char *path, const char *key)
{
	FILE *f = fopen(path, "r"); char l[256]; long long v = -1; size_t k = strlen(key);
	while (f && fgets(l, sizeof l, f))
		if (!strncmp(l, key, k) && (l[k] == ':' || l[k] == ' ')) { sscanf(l + k + 1, " %lld", &v); break; }
	if (f) fclose(f);
	return v;
}

static void burn(double secs)
{
	struct timespec a, b;
	clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &a);
	volatile unsigned x = 1;
	do {
		for (int i = 0; i < 100000; i++) x = x * 1103515245u + 12345u;
		clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &b);
	} while ((b.tv_sec - a.tv_sec) + (b.tv_nsec - a.tv_nsec) / 1e9 < secs);
}

static double tv(struct timeval t) { return t.tv_sec + t.tv_usec / 1e6; }

int main(void)
{
	int bad = 0;
	HZ = sysconf(_SC_CLK_TCK); PG = sysconf(_SC_PAGESIZE);
	long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
	if (HZ <= 0 || PG <= 0 || ncpu <= 0) { puts("FAIL sysconf"); return 1; }

	/* own CPU time: /proc ticks / CLK_TCK against getrusage seconds */
	burn(0.6);
	struct rusage ru; getrusage(RUSAGE_SELF, &ru);
	double proc_cpu = (double)(stat_field("/proc/self/stat", 14) + stat_field("/proc/self/stat", 15)) / HZ;
	bad += near("stat utime+stime (s) vs getrusage", proc_cpu, tv(ru.ru_utime) + tv(ru.ru_stime), 0.15, 0.25);

	/* children's CPU time: cutime+cstime against RUSAGE_CHILDREN */
	pid_t c = fork();
	if (c == 0) { burn(0.4); _exit(0); }
	waitpid(c, NULL, 0);
	getrusage(RUSAGE_CHILDREN, &ru);
	double proc_ccpu = (double)(stat_field("/proc/self/stat", 16) + stat_field("/proc/self/stat", 17)) / HZ;
	bad += near("stat cutime+cstime (s) vs RUSAGE_CHILDREN", proc_ccpu, tv(ru.ru_utime) + tv(ru.ru_stime), 0.15, 0.25);

	/* starttime is ticks since boot: not after now */
	double idle, up = uptime_s(&idle);
	double started = (double)stat_field("/proc/self/stat", 22) / HZ;
	if (up < 0 || started < 0) { puts("FAIL cannot read uptime or starttime"); return 1; }
	if (started > up + 1.0) bad += fail("stat starttime (s since boot) <= uptime", started, up);

	/* uptime idle is summed over CPUs */
	if (idle > up * ncpu * 1.05 + 1.0) bad += fail("uptime idle <= uptime * ncpu", idle, up * ncpu);

	/* btime + uptime = now */
	bad += near("stat btime + uptime vs time()", (double)kv("/proc/stat", "btime") + up, (double)time(NULL), 5, 0);

	/* the cpu line counts every tick of every CPU, in USER_HZ */
	FILE *f = fopen("/proc/stat", "r"); char l[512]; double sum = 0;
	if (f && fgets(l, sizeof l, f) && !strncmp(l, "cpu ", 4)) {
		char *p = l + 4, *e; for (;;) { long long v = strtoll(p, &e, 10); if (e == p) break; sum += v; p = e; }
	}
	if (f) fclose(f);
	double cpu_s = sum / HZ, want = up * ncpu;
	if (cpu_s < want * 0.5 || cpu_s > want * 1.5 + 2) bad += fail("stat cpu total (s) vs uptime * ncpu", cpu_s, want);

	/* memory in bytes, pages and kB must agree (a unit slip is a factor of 4 or
	 * 1024; the margins only absorb the reads being moments apart) */
	long long vsize = stat_field("/proc/self/stat", 23), rss = stat_field("/proc/self/stat", 24);
	long long vmsize = kv("/proc/self/status", "VmSize"), vmrss = kv("/proc/self/status", "VmRSS");
	bad += near("stat vsize (kB) vs status VmSize", vsize / 1024.0, (double)vmsize, 64, 0.05);
	bad += near("stat rss (kB) vs status VmRSS", rss * PG / 1024.0, (double)vmrss, 512, 0.5);
	f = fopen("/proc/self/statm", "r"); long long sz = -1;
	if (f) { if (fscanf(f, "%lld", &sz) != 1) sz = -1; fclose(f); }
	bad += near("statm size (kB) vs status VmSize", sz * PG / 1024.0, (double)vmsize, 64, 0.05);
	double memtotal = (double)sysconf(_SC_PHYS_PAGES) * PG / 1024.0;
	bad += near("meminfo MemTotal (kB) vs sysconf phys pages", (double)kv("/proc/meminfo", "MemTotal"), memtotal, 1024, 0.05);

	if (bad) return 1;
	puts("OK");
	return 0;
}
