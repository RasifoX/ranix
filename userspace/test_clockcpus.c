/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The monotonic clock is one clock on every CPU. A thread on each other CPU
 * takes turns with one on CPU 0 under a lock, and each compares its reading with
 * the last one of the other: never less, by the vDSO and by the system call.
 * One CPU: nothing to compare. */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static volatile int lock, start;
static long long last, worst;
static int by_call;

static long long ns(void)
{
	struct timespec t;
	if (by_call) syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &t);
	else clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000000LL + t.tv_nsec;
}

static int pin(int cpu)
{
	cpu_set_t s;
	CPU_ZERO(&s);
	CPU_SET(cpu, &s);
	return sched_setaffinity(0, sizeof(s), &s);
}

static void *turns(void *arg)
{
	int cpu = (int)(long)arg;
	if (pin(cpu)) return (void *)1;
	__atomic_add_fetch(&start, 1, __ATOMIC_SEQ_CST);
	for (long long end = ns() + 1000000000LL; start < 2 && ns() < end;) sched_yield();
	for (int i = 0; i < 20000; i++) {
		while (__atomic_exchange_n(&lock, 1, __ATOMIC_ACQUIRE)) sched_yield();
		long long t = ns();
		if (last - t > worst) worst = last - t;
		last = t;
		__atomic_store_n(&lock, 0, __ATOMIC_RELEASE);
	}
	return 0;
}

int main(void)
{
	int n = (int)sysconf(_SC_NPROCESSORS_ONLN), bad = 0;
	for (by_call = 0; by_call < 2; by_call++) {
		for (int c = 1; c < n && c < 16; c++) {
			pthread_t a, b;
			void *ra, *rb;
			start = 0; last = 0; worst = 0;
			pthread_create(&a, 0, turns, (void *)0L);
			pthread_create(&b, 0, turns, (void *)(long)c);
			pthread_join(a, &ra);
			pthread_join(b, &rb);
			if (ra || rb || worst > 0) {
				printf("cpu%d, %s: %lld ns back%s\n", c, by_call ? "system call" : "vDSO", worst, ra || rb ? ", a thread could not be placed" : "");
				bad = 1;
			}
		}
	}
	puts(bad ? "FAIL" : "OK");
	return bad;
}
