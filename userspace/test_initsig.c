/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A pid namespace's init is not killed by a signal it leaves at SIG_DFL, as on
 * Linux (SIGNAL_UNKILLABLE). On the modem a Ctrl-C at the console killed
 * init=/bin/sh and the kernel panicked. In a new pid namespace, its nr 1:
 * - kill(1, SIGTERM), SIGINT, SIGUSR1, SIGHUP from inside: it lives on;
 * - raise(SIGTSTP): it does not stop;
 * - kill(1, SIGKILL) from inside: ignored too;
 * - a handler it installs still runs;
 * and from the parent's namespace SIGKILL ends it. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile int got;
static void on_usr2(int s) { (void)s; got++; }

static int as_init(void)
{
	if (getpid() != 1) return 10;
	int sigs[] = { SIGTERM, SIGINT, SIGUSR1, SIGHUP, SIGQUIT, SIGKILL };
	for (unsigned i = 0; i < sizeof sigs / sizeof sigs[0]; i++)
		if (kill(1, sigs[i]) != 0) return 20 + (int)i;
	raise(SIGTSTP);
	signal(SIGUSR2, on_usr2);
	kill(1, SIGUSR2);
	if (got != 1) return 30;
	return 0;
}

static pid_t spawn_ns(int (*fn)(void))
{
	long pid = syscall(SYS_clone, CLONE_NEWPID | SIGCHLD, 0, 0, 0, 0);
	if (pid == 0) _exit(fn());
	return (pid_t)pid;
}

static int wait_forever(void) { for (;;) pause(); return 0; }

int main(void)
{
	int fails = 0, st;
	pid_t c = spawn_ns(as_init);
	if (c < 0) { printf("FAIL clone(CLONE_NEWPID)\n"); return 1; }
	if (waitpid(c, &st, WUNTRACED) != c || !WIFEXITED(st) || WEXITSTATUS(st)) {
		printf("FAIL init of a pid namespace: status %#x (exit %d, signal %d, stopped %d)\n", st,
		       WIFEXITED(st) ? WEXITSTATUS(st) : -1, WIFSIGNALED(st) ? WTERMSIG(st) : 0, WIFSTOPPED(st));
		if (WIFSTOPPED(st)) { kill(c, SIGKILL); waitpid(c, &st, 0); }
		fails++;
	}
	c = spawn_ns(wait_forever);
	usleep(100000);
	kill(c, SIGKILL);   /* from outside: it dies */
	if (waitpid(c, &st, 0) != c || !WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL) {
		printf("FAIL SIGKILL from the parent namespace: status %#x\n", st);
		fails++;
	}
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
