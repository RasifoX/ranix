// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A program waits for the children it made. The kernel starts some of its
 * threads when a program first needs them (the timer service at the first
 * timer_create), and such a thread was that program's child: it never exits, so
 * waitpid(-1) after the last real child said 0 or slept for good, where Linux
 * says ECHILD (its kernel threads are kthreadd's). */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int childless(const char *when)
{
	errno = 0;
	pid_t r = waitpid(-1, NULL, WNOHANG);
	if (r == -1 && errno == ECHILD) return 1;
	printf("FAIL %s: waitpid(-1) gave %d, %s; expected ECHILD\n", when, (int)r, strerror(errno));
	return 0;
}

int main(void)
{
	timer_t t;
	struct sigevent ev;
	memset(&ev, 0, sizeof ev);
	ev.sigev_notify = SIGEV_NONE;
	if (!childless("at the start")) return 1;
	if (timer_create(CLOCK_MONOTONIC, &ev, &t)) { perror("FAIL timer_create"); return 1; }
	struct itimerspec it = { { 0, 0 }, { 0, 1000000 } };
	timer_settime(t, 0, &it, NULL);
	if (!childless("after the first timer")) return 1;
	pid_t c = fork();
	if (c == 0) _exit(7);
	int st = 0;
	if (waitpid(-1, &st, 0) != c || !WIFEXITED(st) || WEXITSTATUS(st) != 7) { printf("FAIL the real child: %#x\n", st); return 1; }
	if (!childless("after the real child")) return 1;
	puts("OK");
	return 0;
}
