// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* timer_create as the kernel's own call: SIGEV_THREAD is a signal to the
 * process there (the thread is the C library's), and CLOCK_TAI is a clock like
 * the others, CLOCK_REALTIME plus the offset adjtimex set (LTP timer_create01).
 * The offset is put back. Root. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/timex.h>
#include <time.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)
#ifndef ADJ_TAI
#define ADJ_TAI 0x0080
#endif

static volatile sig_atomic_t hits;
static void on(int s) { (void)s; hits++; }

/* one shot, 30 ms from now by the timer's own clock, absolute: 0 when it came in time */
static int shot(int clk, int notify)
{
	struct sigevent ev;
	int id = -1;
	memset(&ev, 0, sizeof ev);
	ev.sigev_notify = notify;
	ev.sigev_signo = SIGUSR1;
	if (syscall(SYS_timer_create, clk, &ev, &id)) return -errno;
	struct itimerspec it;
	memset(&it, 0, sizeof it);
	clock_gettime(clk, &it.it_value);
	it.it_value.tv_nsec += 30000000;
	if (it.it_value.tv_nsec >= 1000000000) { it.it_value.tv_sec++; it.it_value.tv_nsec -= 1000000000; }
	hits = 0;
	if (syscall(SYS_timer_settime, id, TIMER_ABSTIME, &it, NULL)) return -errno;
	usleep(10000);
	int early = hits;
	for (int i = 0; i < 100 && !hits; i++) usleep(10000);
	syscall(SYS_timer_delete, id);
	return early ? 1 : hits ? 0 : 2;
}

int main(void)
{
	int r;
	signal(SIGUSR1, on);
	if ((r = shot(CLOCK_MONOTONIC, SIGEV_SIGNAL))) FAIL("SIGEV_SIGNAL: %d", r);
	if ((r = shot(CLOCK_MONOTONIC, SIGEV_THREAD))) FAIL("SIGEV_THREAD: %d", r);
	if ((r = shot(CLOCK_MONOTONIC, 3)) != -EINVAL) FAIL("sigev_notify 3: %d, want EINVAL", r);
	if ((r = shot(CLOCK_TAI, SIGEV_SIGNAL))) FAIL("CLOCK_TAI: %d", r);

	struct timex tx = { .modes = 0 };
	if (adjtimex(&tx) < 0) FAIL("adjtimex: errno %d", errno);
	int was = tx.tai;
	tx.modes = ADJ_TAI;
	tx.constant = 37;
	if (adjtimex(&tx) < 0) FAIL("ADJ_TAI: errno %d", errno);
	struct timespec a, b, c;
	clock_gettime(CLOCK_REALTIME, &a);
	clock_gettime(CLOCK_TAI, &b);
	r = shot(CLOCK_TAI, SIGEV_SIGNAL);
	c = b;
	c.tv_nsec += 50000000;
	if (c.tv_nsec >= 1000000000) { c.tv_sec++; c.tv_nsec -= 1000000000; }
	struct timespec m0, m1;
	clock_gettime(CLOCK_MONOTONIC, &m0);
	int s = clock_nanosleep(CLOCK_TAI, TIMER_ABSTIME, &c, NULL);
	clock_gettime(CLOCK_MONOTONIC, &m1);
	memset(&tx, 0, sizeof tx);
	tx.modes = ADJ_TAI;
	tx.constant = was;
	adjtimex(&tx);
	double d = (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) / 1e9;
	if (d < 37 || d > 37.5) FAIL("CLOCK_TAI is %.3f s ahead, want 37", d);
	if (r) FAIL("CLOCK_TAI with an offset: %d", r);
	if (s || m1.tv_sec - m0.tv_sec > 2) FAIL("clock_nanosleep on CLOCK_TAI: %d after %ld s", s, (long)(m1.tv_sec - m0.tv_sec));
	puts("OK");
	return 0;
}
