/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* getrusage(RUSAGE_SELF) and times(2) count the whole process, as Linux: every
 * thread, live or ended; RUSAGE_THREAD the caller alone; RUSAGE_CHILDREN only
 * reaped child processes, never the process's own threads. SELF counted the
 * calling thread only, and an ended thread's time went to the children's.
 * Two threads spin 300 ms of CPU each and end. Prints OK. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/times.h>
#include <time.h>
#include <unistd.h>

static double cpu_s(struct timeval t) { return t.tv_sec + t.tv_usec / 1e6; }

static void *spin(void *a)
{
	(void)a;
	struct timespec t0, t;
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t0);
	do clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
	while ((t.tv_sec - t0.tv_sec) * 1000 + (t.tv_nsec - t0.tv_nsec) / 1000000 < 300);
	return NULL;
}

int main(void)
{
	pthread_t a, b;
	pthread_create(&a, NULL, spin, NULL);
	pthread_create(&b, NULL, spin, NULL);
	pthread_join(a, NULL);
	pthread_join(b, NULL);
	struct rusage self, thr, ch;
	getrusage(RUSAGE_SELF, &self);
	getrusage(RUSAGE_THREAD, &thr);
	getrusage(RUSAGE_CHILDREN, &ch);
	double s = cpu_s(self.ru_utime) + cpu_s(self.ru_stime), t = cpu_s(thr.ru_utime) + cpu_s(thr.ru_stime);
	double c = cpu_s(ch.ru_utime) + cpu_s(ch.ru_stime);
	if (s < 0.5) { printf("FAIL RUSAGE_SELF %.3f s for two 0.3 s threads\n", s); return 1; }
	if (t > 0.2) { printf("FAIL RUSAGE_THREAD %.3f s for a thread that only waited\n", t); return 1; }
	if (c > 0.1) { printf("FAIL RUSAGE_CHILDREN %.3f s with no child process\n", c); return 1; }
	struct tms tm;
	times(&tm);
	long hz = sysconf(_SC_CLK_TCK);
	if ((double)(tm.tms_utime + tm.tms_stime) / hz < 0.5) { printf("FAIL times() %.3f s\n", (double)(tm.tms_utime + tm.tms_stime) / hz); return 1; }
	if ((double)(tm.tms_cutime + tm.tms_cstime) / hz > 0.1) { printf("FAIL times() children %.3f s\n", (double)(tm.tms_cutime + tm.tms_cstime) / hz); return 1; }
	/* /proc/self/stat fields 14-15 (utime, stime): the process's, as ps reads */
	FILE *f = fopen("/proc/self/stat", "r");
	char line[1024] = {0};
	if (f) { size_t n = fread(line, 1, sizeof line - 1, f); line[n] = 0; fclose(f); }
	char *q = strrchr(line, ')');
	unsigned long ut = 0, st = 0;
	if (!q || sscanf(q + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %lu %lu", &ut, &st) != 2) { puts("FAIL /proc/self/stat"); return 1; }
	if ((double)(ut + st) / hz < 0.5) { printf("FAIL /proc/self/stat utime+stime %.3f s\n", (double)(ut + st) / hz); return 1; }
	puts("OK");
	return 0;
}
