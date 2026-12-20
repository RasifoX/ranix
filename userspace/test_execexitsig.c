/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A child's clone-chosen exit signal reaches its parent only while the parent
 * runs the program that made it. Once the parent has exec'd, the child's end
 * is told with SIGCHLD (Linux do_notify_parent, parent_exec_id). Checked both
 * ways: a parent that did not exec gets SIGUSR1, one that did gets SIGCHLD and
 * survives (SIGUSR1's default action would end it). */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

static char stk[65536];
static int kid(void *x) { (void)x; usleep(300000); return 0; }
static volatile sig_atomic_t got_usr1, got_chld;
static void on_usr1(int s) { (void)s; got_usr1 = 1; }
static void on_chld(int s) { (void)s; got_chld = 1; }

static int wait_kid(void)
{
	for (int i = 0; i < 300 && !got_usr1 && !got_chld; i++) usleep(10000);
	return waitpid(-1, NULL, __WALL);
}

int main(int argc, char **argv)
{
	if (argc > 2 && !strcmp(argv[1], "after-exec")) {
		/* the child made before the exec is still running */
		signal(SIGCHLD, on_chld);
		wait_kid();
		if (got_usr1 || !got_chld) { printf("FAIL after-exec usr1=%d chld=%d\n", got_usr1, got_chld); return 1; }
		printf("OK\n");
		return 0;
	}
	/* the same program: the chosen signal arrives */
	signal(SIGUSR1, on_usr1);
	signal(SIGCHLD, on_chld);
	if (clone(kid, stk + sizeof stk, SIGUSR1, 0) < 0) { printf("FAIL clone errno=%d\n", errno); return 1; }
	wait_kid();
	if (!got_usr1 || got_chld) { printf("FAIL same-image usr1=%d chld=%d\n", got_usr1, got_chld); return 1; }
	/* then across an exec, in a child so a stray SIGUSR1 ends only it */
	pid_t p = fork();
	if (p == 0) {
		signal(SIGUSR1, SIG_DFL);
		if (clone(kid, stk + sizeof stk, SIGUSR1, 0) < 0) _exit(2);
		execl("/proc/self/exe", argv[0], "after-exec", "x", (char *)0);
		_exit(3);
	}
	int st = 0;
	waitpid(p, &st, 0);
	if (WIFSIGNALED(st)) { printf("FAIL exec-ed parent killed by signal %d\n", WTERMSIG(st)); return 1; }
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { printf("FAIL exec-ed parent status=%x\n", st); return 1; }
	return 0;   /* the exec'd image printed OK */
}
