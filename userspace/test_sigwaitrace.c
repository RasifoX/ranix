/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* sigwaitinfo/sigtimedwait never miss a signal sent while they go to sleep. The
 * wait looked for its signals, found none, and slept; a signal posted in between
 * woke a task that was still running, and the sleep that followed never ended
 * (the suite's c-pidfdinfo, about 1 in 100 on Casper, and a whole-suite stall).
 * A child blocks SIGUSR1 and waits; the parent sends after a delay that changes
 * every round, so some sends land between the child's look and its sleep.
 * A child that misses it is ended by its alarm. 3000 rounds each of kill,
 * sigqueue and a timed wait (which must return the signal within a second, not
 * at its timeout). A zero timeout does not wait: under a storm of another signal,
 * with a handler, it still says EAGAIN and never EINTR. OK. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <signal.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/wait.h>

#define ROUNDS 3000

static int round_one(int how, int jitter)
{
	sigset_t s;
	sigemptyset(&s);
	sigaddset(&s, SIGUSR1);
	sigprocmask(SIG_BLOCK, &s, NULL);
	pid_t c = fork();
	if (c == 0) {
		alarm(3);                       /* a missed signal ends here */
		siginfo_t si;
		int r;
		if (how == 2) {
			struct timespec t0, t1, to = { 5, 0 };
			clock_gettime(CLOCK_MONOTONIC, &t0);
			r = sigtimedwait(&s, &si, &to);
			clock_gettime(CLOCK_MONOTONIC, &t1);
			long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
			_exit(r == SIGUSR1 && ms < 1000 ? 0 : 2);
		}
		r = sigwaitinfo(&s, &si);
		_exit(r == SIGUSR1 ? 0 : 1);
	}
	if (c < 0) { sigprocmask(SIG_UNBLOCK, &s, NULL); return -4; }   /* never kill(-1, ...) */
	/* a delay that walks across the child's way into its wait, so the send lands
	 * between its look and its sleep in some rounds */
	for (volatile int k = 0; k < jitter; k++) ;
	if (how == 1) {
		union sigval v = { .sival_int = 7 };
		sigqueue(c, SIGUSR1, v);
	} else {
		kill(c, SIGUSR1);
	}
	int st = 0;
	waitpid(c, &st, 0);
	sigprocmask(SIG_UNBLOCK, &s, NULL);
	if (WIFSIGNALED(st)) return WTERMSIG(st) == SIGALRM ? -1 : -2;
	return WEXITSTATUS(st) ? -3 : 0;
}

static volatile sig_atomic_t storm;
static void on_usr2(int sig) { (void)sig; storm++; }

/* how many of the polls said anything but EAGAIN */
static int poll_in_storm(void)
{
	struct timespec none = { 0, 0 };
	sigset_t s;
	sigemptyset(&s);
	sigaddset(&s, SIGUSR1);
	sigprocmask(SIG_BLOCK, &s, NULL);
	signal(SIGUSR2, on_usr2);
	pid_t me = getpid(), c = fork();
	if (c == 0) for (;;) if (kill(me, SIGUSR2)) _exit(0);
	if (c < 0) return -1;
	int wrong = 0;
	time_t end = time(NULL) + 10;
	while (storm < 20000 && time(NULL) < end)
		if (sigtimedwait(&s, NULL, &none) != -1 || errno != EAGAIN) wrong++;
	kill(c, SIGKILL);
	while (waitpid(c, NULL, 0) < 0 && errno == EINTR) ;
	signal(SIGUSR2, SIG_DFL);
	sigprocmask(SIG_UNBLOCK, &s, NULL);
	return wrong;
}

int main(void)
{
	static const char *const name[3] = { "kill", "sigqueue", "sigtimedwait" };
	int fails = 0;
	for (int how = 0; how < 3; how++) {
		int missed = 0, other = 0;
		for (int i = 0; i < ROUNDS; i++) {
			int r = round_one(how, (i % 97) * 40);
			if (r == -1 || (how == 2 && r == -3)) missed++;
			else if (r) other++;
		}
		if (getenv("SWR_DEBUG")) printf("%s: missed %d other %d\n", name[how], missed, other);
		if (missed || other) {
			printf("FAIL %s: %d missed, %d other of %d\n", name[how], missed, other, ROUNDS);
			fails++;
		}
	}
	int wrong = poll_in_storm();
	if (wrong) { printf("FAIL zero timeout: %d not EAGAIN\n", wrong); fails++; }
	puts(fails ? "FAIL" : "OK");
	return 0;
}
