// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Nice shares the CPU, as Linux's weights: two loops on one CPU, at nice 0 and
 * nice 5 (weights 1024 and 335, about 3 to 1), the nice-0 one gets well over
 * half again the other's time. Ranix's nice changed only the slice length, and
 * loops a nice step apart ran almost evenly (LTP nice05). Unprivileged. OK. */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static pthread_barrier_t bar;
static volatile int stop;

static void *loop(void *arg)
{
	setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), (int)(long)arg);
	pthread_barrier_wait(&bar);
	volatile unsigned long n = 0;
	while (!stop) n++;
	return NULL;
}

static double cpu_s(pthread_t t)
{
	clockid_t c;
	struct timespec ts;
	pthread_getcpuclockid(t, &c);
	clock_gettime(c, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

int main(void)
{
	cpu_set_t set;
	CPU_ZERO(&set);
	if (sched_getaffinity(0, sizeof set, &set)) { puts("FAIL getaffinity"); return 1; }
	int cpu = 0;
	while (!CPU_ISSET(cpu, &set)) cpu++;
	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	if (sched_setaffinity(0, sizeof set, &set)) { puts("FAIL setaffinity"); return 1; }
	pthread_barrier_init(&bar, NULL, 3);
	pthread_t a, b;
	pthread_create(&a, NULL, loop, (void *)0L);
	pthread_create(&b, NULL, loop, (void *)5L);
	pthread_barrier_wait(&bar);
	sleep(2);
	double ta = cpu_s(a), tb = cpu_s(b);
	stop = 1;
	pthread_join(a, NULL);
	pthread_join(b, NULL);
	if (ta < 1.5 * tb) { printf("FAIL nice 0 got %.2f s, nice 5 %.2f s: Linux about 3 to 1\n", ta, tb); return 1; }
	puts("OK");
	return 0;
}
