// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A POSIX timer's overrun count while its signal waits, as Linux: with the
 * signal blocked, a 1 ms periodic timer that runs 60 ms queues one signal and
 * counts the expiries it misses; unblocked while it still runs, the handler
 * gets that count in its siginfo and from timer_getoverrun. Ranix replaced the count at every
 * firing, so a late handler read only the latest firing's (c-overrun failed
 * under load with 115716 for INT_MAX). OK. */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static timer_t tid;
static volatile int got, si_over, get_over;

static void on_sig(int s, siginfo_t *si, void *u)
{
	(void)s; (void)u;
	si_over = si->si_overrun;
	get_over = timer_getoverrun(tid);
	got++;
}

int main(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = on_sig;
	sa.sa_flags = SA_SIGINFO;
	sigaction(SIGUSR1, &sa, NULL);
	sigset_t m;
	sigemptyset(&m);
	sigaddset(&m, SIGUSR1);
	sigprocmask(SIG_BLOCK, &m, NULL);
	struct sigevent ev;
	memset(&ev, 0, sizeof ev);
	ev.sigev_notify = SIGEV_SIGNAL;
	ev.sigev_signo = SIGUSR1;
	if (timer_create(CLOCK_MONOTONIC, &ev, &tid)) { puts("FAIL timer_create"); return 1; }
	struct itimerspec its = { { 0, 1000000 }, { 0, 1000000 } };
	timer_settime(tid, 0, &its, NULL);
	usleep(60000);
	sigprocmask(SIG_UNBLOCK, &m, NULL);   /* delivered now, the timer still running */
	struct itimerspec z;
	memset(&z, 0, sizeof z);
	timer_settime(tid, 0, &z, NULL);      /* (a disarm before delivery resets the count, as Linux) */
	if (got < 1) { printf("FAIL no signal delivered\n"); return 1; }
	if (si_over < 30 || si_over > 100) { printf("FAIL si_overrun %d, want about 59\n", si_over); return 1; }
	if (get_over != si_over) { printf("FAIL timer_getoverrun %d, si_overrun %d\n", get_over, si_over); return 1; }
	puts("OK");
	return 0;
}
