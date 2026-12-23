/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * Once SIGCHLD is here the child can be waited for: waitpid(pid, WNOHANG) finds
 * it, as on Linux. Who asks once for each signal and then sleeps in sigsuspend,
 * as timeout(1) does, sleeps for good on a "not yet". The parent watches for
 * the signal awake, the child on another CPU, and asks after 0 to 4 us,
 * for some 8 s, with timers going off all the while: the answer was wrong when
 * an interrupt came in the middle of it. waitpid(-1) and waitid(P_PID) in turn
 * as well. FAIL, or OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define BATCH 64   /* children asleep on a pipe: one byte lets one of them go, on an idle CPU */
static volatile pid_t got;
static void chld(int s, siginfo_t *si, void *u) { (void)s; (void)u; got = si->si_pid; }

static long long ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000000LL + t.tv_nsec;
}

int main(void)
{
	static const char *const how[] = { "waitpid(pid)", "waitpid(-1)", "waitid(P_PID)" };
	long runs = 0, early[3] = { 0 };
	int cpus = (int)sysconf(_SC_NPROCESSORS_ONLN);
	struct sigaction a = { .sa_sigaction = chld, .sa_flags = SA_RESTART | SA_SIGINFO };
	sigaction(SIGCHLD, &a, NULL);
	for (int i = 0; i < 4; i++) {
		struct itimerspec it = { { 0, 7000 + i * 1300 }, { 0, 1000 } };
		int t = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
		if (t < 0 || timerfd_settime(t, 0, &it, NULL)) { printf("FAIL timerfd: %s\n", strerror(errno)); return 1; }
	}
	for (long long end = ns() + 8000000000LL; ns() < end; ) {
		int go[2];
		if (pipe(go)) { printf("FAIL pipe: %s\n", strerror(errno)); return 1; }
		for (int i = 0; i < BATCH; i++) {
			pid_t p = fork();
			if (p < 0) { printf("FAIL fork: %s\n", strerror(errno)); return 1; }
			if (p == 0) { char b; read(go[0], &b, 1); _exit(7); }
		}
		usleep(3000);
		for (int i = 0; i < BATCH; i++, runs++) {
			int k = runs % 4 == 1 ? 1 : runs % 4 == 3 ? 2 : 0, st = 0;
			got = 0;
			write(go[1], "", 1);
			while (!got) if (cpus == 1) sched_yield();
			pid_t p = got;
			for (long long t = ns() + runs * 37 % 4000; ns() < t; ) ;
			siginfo_t si = { 0 };
			int r = k == 2 ? (waitid(P_PID, (id_t)p, &si, WEXITED | WNOHANG) ? -1 : si.si_pid)
			               : waitpid(k ? -1 : p, &st, WNOHANG);
			if (r == p) continue;
			if (r) { printf("FAIL %s: %d, %s\n", how[k], r, strerror(errno)); return 1; }
			early[k]++;
			waitpid(p, &st, 0);
		}
		close(go[0]); close(go[1]);
	}
	int bad = 0;
	for (int k = 0; k < 3; k++)
		if (early[k]) { printf("FAIL %s after SIGCHLD said \"not yet\" %ld times in %ld runs\n", how[k], early[k], runs); bad = 1; }
	printf("%ld runs\n%s\n", runs, bad ? "FAIL" : "OK");
	return bad;
}
