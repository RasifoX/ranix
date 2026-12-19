/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A SIGCHLD handled on the way out of wait4 must not change what wait4
 * returns: a child's pid, 0 or an error, never another number. dash's
 * "cmd & wait" and gdb saw 61 (wait4's own syscall number) and 1 returned,
 * with a made-up status. With and without SA_RESTART, as Linux. OK. */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile int got;
static void h(int s) { (void)s; got++; }

static int run(int flags)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = h;
	sa.sa_flags = flags;
	sigaction(SIGCHLD, &sa, NULL);
	for (int i = 0; i < 300; i++) {
		pid_t c = fork();
		if (!c) _exit(7);
		for (;;) {
			int st = 0;
			pid_t r = waitpid(-1, &st, WNOHANG);
			if (r == 0 || (r < 0 && errno == EINTR)) continue;
			if (r != c) { printf("FAIL waitpid gave %d (child %d, status %#x)%s\n", (int)r, (int)c, st, flags ? " with SA_RESTART" : ""); return 1; }
			if (!WIFEXITED(st) || WEXITSTATUS(st) != 7) { printf("FAIL status %#x for the child\n", st); return 1; }
			break;
		}
	}
	return 0;
}

int main(void)
{
	int bad = run(0) | run(SA_RESTART);
	puts(bad ? "FAILED" : "OK");
	return bad;
}
