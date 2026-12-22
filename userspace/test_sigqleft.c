/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What is taken from the signal queue is gone from it, whoever takes it.
 *   1. real-time signals read from a signalfd come with their value, every one of
 *      several queued, and a thousand of them leave room for the next (Ranix kept
 *      them queued: no value, one read for three sent, and EAGAIN from the 257th).
 *   2. the same through sigtimedwait and through a handler.
 *   3. two interval timers with the same standard signal both go on after they
 *      came due together while it was blocked (one of them never fired again). */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <time.h>
#include <unistd.h>

#define MANY 1000
#define FAIL(...) do { printf("FAIL: " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static volatile int got[2], last;
static void on(int s, siginfo_t *si, void *u)
{
	(void)s; (void)u;
	last = si->si_value.sival_int;
	if (si->si_code == SI_TIMER && last >= 0 && last < 2) got[last]++;
}

static int send(int sig, int v) { return sigqueue(getpid(), sig, (union sigval){ .sival_int = v }); }

static int read_one(int fd, int *v)
{
	struct signalfd_siginfo si;
	ssize_t n = read(fd, &si, sizeof si);
	if (n != sizeof si) return -1;
	*v = si.ssi_int;
	return (int)si.ssi_signo;
}

int main(void)
{
	sigset_t rt, one, old;
	int sig = SIGRTMIN + 3, v = -1;
	setvbuf(stdout, NULL, _IONBF, 0);
	sigemptyset(&rt); sigaddset(&rt, sig);
	sigprocmask(SIG_BLOCK, &rt, &old);

	int fd = signalfd(-1, &rt, SFD_NONBLOCK | SFD_CLOEXEC);
	if (fd < 0) FAIL("signalfd: %s", strerror(errno));
	for (int i = 0; i < 3; i++) if (send(sig, 70 + i)) FAIL("sigqueue: %s", strerror(errno));
	for (int i = 0; i < 3; i++) {
		int s = read_one(fd, &v);
		if (s != sig || v != 70 + i) FAIL("signalfd: read %d gave signal %d value %d, want %d value %d", i, s, v, sig, 70 + i);
	}
	if (read_one(fd, &v) != -1 || errno != EAGAIN) FAIL("signalfd: a fourth for three sent");
	for (int i = 0; i < MANY; i++) {
		if (send(sig, i)) FAIL("signalfd: %d read, and the next cannot be sent: %s", i, strerror(errno));
		if (read_one(fd, &v) != sig || v != i) FAIL("signalfd: value %d, want %d", v, i);
	}

	for (int i = 0; i < MANY; i++) {
		siginfo_t si;
		struct timespec now = { 0, 0 };
		if (send(sig, i)) FAIL("sigtimedwait: %d taken, and the next cannot be sent: %s", i, strerror(errno));
		if (sigtimedwait(&rt, &si, &now) != sig || si.si_value.sival_int != i) FAIL("sigtimedwait: value of %d", i);
	}
	struct sigaction sa = { .sa_sigaction = on, .sa_flags = SA_SIGINFO };
	sigaction(sig, &sa, NULL);
	sigaction(SIGUSR1, &sa, NULL);
	sigprocmask(SIG_SETMASK, &old, NULL);
	for (int i = 0; i < MANY; i++) {
		last = -1;
		if (send(sig, i)) FAIL("handler: %d run, and the next cannot be sent: %s", i, strerror(errno));
		if (last != i) FAIL("handler: value %d, want %d", last, i);
	}

	/* both come due while the signal is blocked, then every 5 ms */
	timer_t t[2];
	sigemptyset(&one); sigaddset(&one, SIGUSR1);
	sigprocmask(SIG_BLOCK, &one, NULL);
	for (int i = 0; i < 2; i++) {
		struct sigevent ev = { .sigev_notify = SIGEV_SIGNAL, .sigev_signo = SIGUSR1, .sigev_value.sival_int = i };
		struct itimerspec it = { { 0, 5000000 }, { 0, 5000000 } };
		if (timer_create(CLOCK_MONOTONIC, &ev, &t[i]) || timer_settime(t[i], 0, &it, NULL)) FAIL("timer: %s", strerror(errno));
	}
	usleep(30000);
	got[0] = got[1] = 0;
	sigprocmask(SIG_UNBLOCK, &one, NULL);
	for (int i = 0; i < 100 && (got[0] < 20 || got[1] < 20); i++) usleep(10000);
	timer_delete(t[0]); timer_delete(t[1]);
	printf("two timers on one signal fired %d and %d times\n", got[0], got[1]);
	if (got[0] < 20 || got[1] < 20) FAIL("a timer stopped");
	puts("OK");
	return 0;
}
