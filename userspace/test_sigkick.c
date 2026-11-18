/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A signal to a thread running on another CPU arrives at once, as on Linux
 * (signal_wake_up -> kick_process: an IPI makes that CPU look). Ranix only woke
 * a sleeping target; a running one saw the signal at its CPU's next tick, a
 * millisecond later. A VMM kicks its vcpu threads out of KVM_RUN with a signal
 * (QEMU's SIG_IPI) to inject an interrupt: each guest timer tick waited that
 * millisecond, and a guest's 1000 Hz clock lost ticks.
 * A thread spins on CPU 1; the main thread on CPU 0 signals it 50 times. The
 * median time to the handler must be under 200 us (Linux: a few us).
 * Prints OK, SKIP (one CPU) or FAIL. */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define N 50

static volatile int got, stop;
static volatile uint64_t t_got;

static uint64_t now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void on_sig(int s) { (void)s; t_got = now(); got = 1; }

static void pin(int cpu)
{
	cpu_set_t c;
	CPU_ZERO(&c);
	CPU_SET(cpu, &c);
	sched_setaffinity(0, sizeof c, &c);
}

static void *spin(void *a) { (void)a; pin(1); while (!stop) {} return NULL; }

static int cmp(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return x < y ? -1 : x > y;
}

int main(void)
{
	if (sysconf(_SC_NPROCESSORS_ONLN) < 2) { printf("SKIP\n"); return 0; }
	pin(0);
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_sig;
	sigaction(SIGUSR1, &sa, NULL);
	pthread_t t;
	pthread_create(&t, NULL, spin, NULL);
	usleep(100000);
	uint64_t d[N];
	for (int i = 0; i < N; i++) {
		got = 0;
		uint64_t t0 = now(), lim = t0 + 2000000000ull;
		pthread_kill(t, SIGUSR1);
		while (!got && now() < lim) {}
		d[i] = got ? t_got - t0 : 2000000000ull;
		usleep(2000);
	}
	stop = 1;
	pthread_join(t, NULL);
	qsort(d, N, sizeof d[0], cmp);
	printf("signal to a thread spinning on another CPU: median %.1f us, p90 %.1f us\n", d[N / 2] / 1e3, d[N * 9 / 10] / 1e3);
	printf(d[N / 2] < 200000 ? "OK\n" : "FAIL\n");
	return d[N / 2] >= 200000;
}
