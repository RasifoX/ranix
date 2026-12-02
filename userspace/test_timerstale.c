// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A POSIX timer set again drops the signal its old setting fired, as Linux
 * (posixtimer_deliver_signal): a firing of a 1 ns periodic timer decided just
 * before the handler's timer_settime posted its signal after it, and the next
 * round took that stale signal with the new setting's overrun, 0 (c-overrun
 * failed so once under suite load). 30 rounds of: 3 s back at 1 ns (overrun
 * INT_MAX), then 1 s back at 100 ms (overrun about 10). OK. */
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static timer_t tid;
static volatile int called, over;

static void on_sig(int s)
{
	(void)s;
	if (called) return;
	over = timer_getoverrun(tid);
	struct itimerspec z;
	memset(&z, 0, sizeof z);
	timer_settime(tid, 0, &z, NULL);
	called = 1;
}

static int run(long back_ns, long interval_ns)
{
	struct itimerspec its;
	memset(&its, 0, sizeof its);
	clock_gettime(CLOCK_REALTIME, &its.it_value);
	long long t = its.it_value.tv_sec * 1000000000LL + its.it_value.tv_nsec - back_ns;
	its.it_value.tv_sec = t / 1000000000LL;
	its.it_value.tv_nsec = t % 1000000000LL;
	its.it_interval.tv_nsec = interval_ns;
	called = 0;
	if (timer_settime(tid, TIMER_ABSTIME, &its, NULL)) return -2;
	struct timespec w0, w;
	clock_gettime(CLOCK_MONOTONIC, &w0);
	do clock_gettime(CLOCK_MONOTONIC, &w); while (!called && w.tv_sec - w0.tv_sec < 5);
	return called ? over : -3;
}

int main(void)
{
	struct sigevent ev;
	memset(&ev, 0, sizeof ev);
	ev.sigev_notify = SIGEV_SIGNAL;
	ev.sigev_signo = SIGUSR1;
	signal(SIGUSR1, on_sig);
	if (timer_create(CLOCK_REALTIME, &ev, &tid)) { puts("FAIL timer_create"); return 1; }
	for (int i = 0; i < 30; i++) {
		int o = run(3000000000L, 1);
		if (o != INT_MAX) { printf("FAIL round %d, 3 s back at 1 ns: overrun %d\n", i, o); return 1; }
		o = run(1000000000L, 100000000L);
		if (o < 8 || o > 12) { printf("FAIL round %d, 1 s back at 100 ms: overrun %d, want about 10\n", i, o); return 1; }
	}
	puts("OK");
	return 0;
}
