// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* POSIX timers on the CPU-time clocks, as Linux: a CLOCK_PROCESS_CPUTIME_ID or
 * CLOCK_THREAD_CPUTIME_ID timer of 100 ms fires once the process (the thread)
 * has run 100 ms, not after 100 ms of sleep, and timer_gettime counts down CPU
 * time. Ranix refused both clocks in timer_create (LTP timer_settime01-03). The
 * same with Linux's encoded clock ids, which glibc's timer_create passes (-6 for
 * the process, -2 for the thread) and clock_getcpuclockid returns: Ranix took
 * only 2 and 3, so a glibc program got EINVAL (12-20 Casper suite). OK. */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/syscall.h>

static volatile sig_atomic_t fired;
static void on_sig(int s) { (void)s; fired = 1; }

static double now(clockid_t c)
{
	struct timespec t;
	clock_gettime(c, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static int one(clockid_t c, const char *name)
{
	timer_t id;
	struct sigevent ev;
	memset(&ev, 0, sizeof ev);
	ev.sigev_notify = SIGEV_SIGNAL;
	ev.sigev_signo = SIGUSR1;
	if (syscall(SYS_timer_create, c, &ev, &id)) { printf("FAIL timer_create(%s): errno %d\n", name, errno); return 1; }
	struct itimerspec its = { .it_value = { 0, 100000000 } };
	fired = 0;
	if (timer_settime(id, 0, &its, NULL)) { printf("FAIL timer_settime(%s): errno %d\n", name, errno); return 1; }
	struct timespec nap = { 0, 300000000 };
	nanosleep(&nap, NULL);   /* 300 ms asleep: no CPU time, no expiry */
	if (fired) { printf("FAIL %s timer fired while the process slept\n", name); return 1; }
	struct itimerspec left;
	timer_gettime(id, &left);
	if (left.it_value.tv_sec == 0 && left.it_value.tv_nsec == 0) { printf("FAIL %s timer disarmed while asleep\n", name); return 1; }
	double w0 = now(CLOCK_MONOTONIC), c0 = now(c);
	while (!fired && now(CLOCK_MONOTONIC) - w0 < 5.0)
		;   /* burn CPU */
	double used = now(c) - c0;
	timer_delete(id);
	if (!fired) { printf("FAIL %s timer never fired (%.3f s CPU)\n", name, used); return 1; }
	if (used < 0.05) { printf("FAIL %s timer fired after %.3f s CPU, want about 0.1\n", name, used); return 1; }
	return 0;
}

int main(void)
{
	signal(SIGUSR1, on_sig);
	if (one(CLOCK_PROCESS_CPUTIME_ID, "process") || one(CLOCK_THREAD_CPUTIME_ID, "thread")) return 1;
	/* Linux's encoding: ~pid << 3 | thread 4 | SCHED 2; pid 0 is the caller */
	if (one(-6, "process -6") || one(-2, "thread -2")) return 1;
	clockid_t mine;
	if (clock_getcpuclockid(getpid(), &mine)) { puts("FAIL clock_getcpuclockid"); return 1; }
	if (one(mine, "clock_getcpuclockid(getpid())")) return 1;
	/* the reserved kind 3 on a thread clock (-1) is EINVAL, as Linux; -5 (kind 3
	 * without the thread bit) is a posix clock fd on Linux, not a CPU clock */
	timer_t bad;
	struct sigevent ev = { .sigev_notify = SIGEV_NONE };
	if (syscall(SYS_timer_create, -1, &ev, &bad) != -1 || errno != EINVAL) { puts("FAIL clock -1 accepted"); return 1; }
	puts("OK");
	return 0;
}
