/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A traced child stopped by a signal and then killed with SIGKILL is reported
 * by waitpid as killed by signal 9, as Linux; gdb checks exactly this at start
 * (linux_check_ptrace_features: "kill status 0 is not WIFSIGNALED"). Also
 * PTRACE_KILL on a stopped tracee. OK. */
#include <signal.h>
#include <stdio.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <unistd.h>

static int one(int use_ptrace_kill)
{
	pid_t c = fork();
	if (!c) { ptrace(PTRACE_TRACEME, 0, 0, 0); raise(SIGSTOP); _exit(0); }
	int st = 0;
	if (waitpid(c, &st, 0) != c || !WIFSTOPPED(st)) { printf("FAIL the child did not stop: %#x\n", st); return 1; }
	if (use_ptrace_kill) ptrace(PTRACE_KILL, c, 0, 0); else kill(c, SIGKILL);
	if (waitpid(c, &st, 0) != c) { puts("FAIL waitpid after the kill"); return 1; }
	if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL) {
		printf("FAIL %s: status %#x, Linux reports killed by signal 9\n", use_ptrace_kill ? "PTRACE_KILL" : "SIGKILL", st);
		return 1;
	}
	return 0;
}

/* gdb's own check: TRACEFORK set, the child forks, both stop; kill the child
 * and the grandchild with SIGKILL, each wait reports signal 9 */
static int forked(void)
{
	pid_t c = fork();
	if (!c) { ptrace(PTRACE_TRACEME, 0, 0, 0); kill(getpid(), SIGSTOP); if (fork() == 0) _exit(0); _exit(0); }
	int st = 0, bad = 0;
	waitpid(c, &st, 0);
	if (ptrace(PTRACE_SETOPTIONS, c, 0, (void *)(long)PTRACE_O_TRACEFORK) || ptrace(PTRACE_CONT, c, 0, 0)) { puts("FAIL setoptions/cont"); return 1; }
	if (waitpid(c, &st, 0) != c || st >> 8 != (SIGTRAP | (PTRACE_EVENT_FORK << 8))) { printf("FAIL no fork event stop: %#x\n", st); bad = 1; }
	unsigned long g = 0;
	ptrace(PTRACE_GETEVENTMSG, c, 0, &g);
	if (g) {
		int gs = 0;
		waitpid((pid_t)g, &gs, __WALL);   /* its first stop */
		kill((pid_t)g, SIGKILL);
		waitpid((pid_t)g, &gs, __WALL);
		if (!WIFSIGNALED(gs) || WTERMSIG(gs) != SIGKILL) { printf("FAIL the grandchild: status %#x, Linux signal 9\n", gs); bad = 1; }
	}
	kill(c, SIGKILL);
	if (waitpid(c, &st, 0) != c || !WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL) { printf("FAIL kill status %#x is not WIFSIGNALED (gdb's warning)\n", st); bad = 1; }
	return bad;
}

int main(void)
{
	int bad = one(0) | one(1) | forked();
	puts(bad ? "FAILED" : "OK");
	return bad;
}
