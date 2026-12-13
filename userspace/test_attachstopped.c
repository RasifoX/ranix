/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * PTRACE_ATTACH to a task already stopped by SIGSTOP (job control, no
 * tracer) reports a stop to the tracer's waitpid, as Linux's ptrace_attach
 * re-traps a stopped task. The task slept on in its job stop, no stop was
 * ever reported and the tracer waited for ever (test_execthreads stage D,
 * an attach racing the SIGCONT after a detach). FAIL lines, then OK or FAIL. */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <unistd.h>

static void on_alarm(int s) { (void)s; }

int main(void)
{
	int bad = 0;
	for (int round = 0; round < 3; round++) {
		pid_t c = fork();
		if (c == 0) { raise(SIGSTOP); for (;;) pause(); }
		int st = 0;
		if (waitpid(c, &st, WUNTRACED) != c || !WIFSTOPPED(st)) { printf("FAIL child did not stop\n"); bad = 1; kill(c, SIGKILL); break; }
		if (ptrace(PTRACE_ATTACH, c, NULL, NULL)) { printf("FAIL attach: %s\n", strerror(errno)); bad = 1; kill(c, SIGKILL); break; }
		struct sigaction sa = { .sa_handler = on_alarm };
		sigaction(SIGALRM, &sa, NULL);
		alarm(3);
		pid_t w = waitpid(c, &st, __WALL);
		alarm(0);
		if (w != c) { printf("FAIL round %d: no stop reported after attaching to a stopped task (%s)\n", round, w < 0 ? strerror(errno) : "?"); bad = 1; }
		else if (!WIFSTOPPED(st)) { printf("FAIL round %d: status 0x%x, want stopped\n", round, st); bad = 1; }
		ptrace(PTRACE_DETACH, c, NULL, NULL);
		kill(c, SIGKILL);
		while (waitpid(c, NULL, __WALL) > 0) ;
		if (bad) break;
	}
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
