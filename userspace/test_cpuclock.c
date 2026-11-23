/* SPDX-License-Identifier: EUPL-1.2 */
/* CPU-time clocks as Linux has them: pthread_getcpuclockid and
 * clock_getcpuclockid give clock ids clock_gettime and clock_getres accept,
 * a thread's clock counts that thread, and CLOCK_PROCESS_CPUTIME_ID counts
 * every thread of the process (CPython's test_time.test_pthread_getcpuclockid).
 * Prints OK. */
#include <stdio.h>
#include <time.h>
#include <pthread.h>
#include <unistd.h>

static volatile int stop;
static clockid_t worker_clk;
static volatile int have_clk;

static double secs(clockid_t c)
{
	struct timespec t;
	if (clock_gettime(c, &t)) return -1;
	return t.tv_sec + t.tv_nsec / 1e9;
}

static void *spin(void *a)
{
	(void)a;
	pthread_getcpuclockid(pthread_self(), (clockid_t *)&worker_clk);
	have_clk = 1;
	while (!stop) ;
	return 0;
}

int main(void)
{
	clockid_t mine;
	if (pthread_getcpuclockid(pthread_self(), &mine)) { printf("FAIL: pthread_getcpuclockid\n"); return 1; }
	struct timespec r;
	if (secs(mine) < 0 || clock_getres(mine, &r)) { printf("FAIL: clock_gettime on a thread clock\n"); return 1; }
	clockid_t pc;
	if (clock_getcpuclockid(getpid(), &pc) || secs(pc) < 0) { printf("FAIL: clock_getcpuclockid(getpid())\n"); return 1; }

	double p0 = secs(CLOCK_PROCESS_CPUTIME_ID), m0 = secs(mine);
	pthread_t th;
	pthread_create(&th, 0, spin, 0);
	struct timespec half = { 0, 400000000 };
	nanosleep(&half, 0);                       /* the worker burns CPU, this thread sleeps */
	while (!have_clk) ;
	double w = secs(worker_clk);
	stop = 1;
	pthread_join(th, 0);
	double p1 = secs(CLOCK_PROCESS_CPUTIME_ID), m1 = secs(mine), pp = secs(pc);
	if (w < 0.1) { printf("FAIL: worker clock %.3f s, want >= 0.1\n", w); return 1; }
	if (m1 - m0 > 0.1) { printf("FAIL: sleeping thread's clock moved %.3f s\n", m1 - m0); return 1; }
	if (p1 - p0 < 0.1) { printf("FAIL: process clock moved %.3f s, the worker ran %.3f s\n", p1 - p0, w); return 1; }
	if (pp < p1 - 0.05) { printf("FAIL: clock_getcpuclockid clock %.3f s behind process clock %.3f s\n", pp, p1); return 1; }
	printf("OK\n");
	return 0;
}
