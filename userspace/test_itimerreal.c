// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* ITIMER_REAL keeps time with the monotonic clock, as Linux's hrtimer does.
 * Ranix counted it down one tick at a time, so it fell behind real time by the
 * ticks it lost (1.5-2 % on Casper): after alarm(2) and sleep(1) more than a
 * second was left, and musl's alarm(0), which rounds what is left up, said 2
 * (LTP alarm06 wants 1); SIGALRM came late too. Checked: what is left after a
 * sleep, alarm(0) after alarm(2) + sleep(1), the arrival of alarm(1), and the
 * count of a 100 ms interval timer over 2 s. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static volatile int alarms;
static struct timespec t_alarm;
static void on_alarm(int s) { (void)s; alarms++; clock_gettime(CLOCK_MONOTONIC, &t_alarm); }

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

/* sleep exactly d seconds of monotonic time, signals or not */
static void sleep_mono(double d)
{
	double end = now() + d;
	while (now() < end) {
		double left = end - now();
		struct timespec ts = { (time_t)left, (long)((left - (time_t)left) * 1e9) };
		nanosleep(&ts, NULL);
	}
}

int main(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_alarm;
	sigaction(SIGALRM, &sa, NULL);

	for (int i = 0; i < 3; i++) {
		alarm(2);
		sleep_mono(1.0);
		struct itimerval it;
		getitimer(ITIMER_REAL, &it);
		double left = it.it_value.tv_sec + it.it_value.tv_usec / 1e6;
		unsigned r = alarm(0);
		CHECK(left > 0.9 && left <= 1.0, "after alarm(2) and 1 s, %.6f s left (the timer fell behind the clock)", left);
		CHECK(r == 1, "alarm(0) after alarm(2) and 1 s returned %u", r);
	}
	CHECK(alarms == 0, "%d SIGALRM from cancelled alarms", alarms);

	alarms = 0;
	double t0 = now();
	alarm(1);
	while (!alarms) pause();
	double took = t_alarm.tv_sec + t_alarm.tv_nsec / 1e9 - t0;
	CHECK(took >= 1.0 && took < 1.05, "alarm(1) came after %.3f s", took);

	alarms = 0;
	struct itimerval iv = { { 0, 100000 }, { 0, 100000 } };
	setitimer(ITIMER_REAL, &iv, NULL);
	sleep_mono(2.0);
	struct itimerval off = { { 0, 0 }, { 0, 0 } };
	setitimer(ITIMER_REAL, &off, NULL);
	CHECK(alarms >= 19 && alarms <= 21, "a 100 ms interval timer fired %d times in 2 s", alarms);

	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
