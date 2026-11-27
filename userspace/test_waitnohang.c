/* SPDX-License-Identifier: EUPL-1.2 */
/* Once SIGCHLD has arrived, the child is waitable: waitpid(WNOHANG) returns it,
 * never 0. Ranix sent SIGCHLD from task_exit while the child was still on its
 * way off the CPU (PROC_DEAD) and turned it waitable (PROC_ZOMBIE) only in the
 * next schedule; a WNOHANG wait in between said "nothing yet". busybox ash's
 * wait does exactly that: clear its flag, WNOHANG, sigsuspend until the flag:
 * the SIGCHLD had come already, so the shell slept for good (tty-pgrp failed
 * about 1 run in 75, its shell hung in "sleep 0 & wait" with a zombie child).
 * Usage: test_waitnohang. Prints OK. */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/wait.h>

static volatile sig_atomic_t got;
static void on_chld(int s) { (void)s; got = 1; }

int main(void)
{
	struct sigaction sa = { .sa_handler = on_chld };
	sigemptyset(&sa.sa_mask);
	sigaction(SIGCHLD, &sa, NULL);
	int early = 0;
	for (int i = 0; i < 20000; i++) {
		got = 0;
		pid_t c = fork();
		if (c < 0) { perror("FAIL: fork"); return 1; }
		if (c == 0) _exit(7);
		/* as ash does: poll with WNOHANG; the SIGCHLD lands on the way back
		 * from one of these calls. Seen before a call, the child is waitable
		 * in that call. */
		int st = 0;
		pid_t w;
		for (;;) {
			int seen = got;
			w = waitpid(-1, &st, WNOHANG);
			if (w != 0) break;
			if (seen) { early++; w = waitpid(c, &st, 0); break; }
		}
		if (w != c || !WIFEXITED(st) || WEXITSTATUS(st) != 7) {
			printf("FAIL: run %d: waitpid %d status %x\n", i, (int)w, st);
			return 1;
		}
	}
	if (early) { printf("FAIL: %d of 20000 WNOHANG waits after SIGCHLD found nothing\n", early); return 1; }
	printf("OK\n");
	return 0;
}
