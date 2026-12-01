// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* RLIMIT_CPU, as Linux: a process past its soft limit gets SIGXCPU, and at the
 * hard limit SIGKILL. Ranix stored the limit and never acted (LTP setrlimit06).
 * A child with 1 s soft, 3 s hard burns CPU: it sees SIGXCPU, keeps burning,
 * and dies of SIGKILL. A timerfd a minute away is armed first: the timer
 * service slept to it, and on Casper (LTP setrlimit06) no signal came. OK. */
#include <signal.h>
#include <sys/timerfd.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t xcpu;
static void on_xcpu(int s) { (void)s; xcpu = 1; }

int main(void)
{
	int p[2];
	if (pipe(p)) return 1;
	int tfd = timerfd_create(CLOCK_MONOTONIC, 0);
	struct itimerspec far = { .it_value = { 60, 0 } };
	if (tfd < 0 || timerfd_settime(tfd, 0, &far, NULL)) { puts("FAIL timerfd"); return 1; }
	pid_t c = fork();
	if (c == 0) {
		close(p[0]);
		signal(SIGXCPU, on_xcpu);
		struct rlimit r = { 1, 3 };
		if (setrlimit(RLIMIT_CPU, &r)) _exit(2);
		struct timespec w0, w;
		clock_gettime(CLOCK_MONOTONIC, &w0);
		int told = 0;
		for (;;) {
			if (xcpu && !told) { char x = 'x'; if (write(p[1], &x, 1) != 1) _exit(3); told = 1; }
			clock_gettime(CLOCK_MONOTONIC, &w);
			if (w.tv_sec - w0.tv_sec > 20) _exit(4);   /* never stopped */
		}
	}
	close(p[1]);
	char x;
	int got = read(p[0], &x, 1) == 1;
	int st;
	waitpid(c, &st, 0);
	if (!got) { printf("FAIL no SIGXCPU past the soft limit (status %#x)\n", st); return 1; }
	if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL) { printf("FAIL not killed at the hard limit (status %#x)\n", st); return 1; }
	puts("OK");
	return 0;
}
