// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* clone(CLONE_VM | CLONE_VFORK) on a stack of its own, as Linux: the child
 * shares the parent's memory (a write it makes is the parent's) and the parent
 * sleeps until it exits or execs; an exec in the child leaves the parent's
 * memory whole; posix_spawn (musl's is built on this) runs and is waitable.
 * Ranix made it a fork and the child's write was lost (LTP clone05). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

extern char **environ;
static volatile int done;
static char marker[64] = "parent";

static int child_exit(void *a)
{
	(void)a;
	for (int i = 0; i < 20; i++) { sched_yield(); usleep(1000); }
	done = 1;
	_exit(0);
}

static int child_exec(void *a)
{
	char *argv[] = { (char *)a, NULL };
	execve((char *)a, argv, environ);
	_exit(127);
}

int main(int argc, char **argv)
{
	(void)argc;
	size_t sz = 256 << 10;
	char *stack = malloc(sz);
	if (!stack) FAIL("malloc");
	pid_t c = clone(child_exit, stack + sz, CLONE_VM | CLONE_VFORK | SIGCHLD, NULL);
	if (c < 0) FAIL("clone: %s", strerror(errno));
	if (done != 1) FAIL("the child's write is not the parent's (or the parent did not wait): done=%d", done);
	int st;
	if (waitpid(c, &st, 0) != c || !WIFEXITED(st) || WEXITSTATUS(st)) FAIL("child status %#x", st);

	const char *t = access("/bin/true", X_OK) == 0 ? "/bin/true" : argv[0];
	c = clone(child_exec, stack + sz, CLONE_VM | CLONE_VFORK | SIGCHLD, (void *)t);
	if (c < 0) FAIL("clone for exec: %s", strerror(errno));
	if (strcmp(marker, "parent")) FAIL("the parent's memory changed across the child's exec");
	if (t != argv[0] && (waitpid(c, &st, 0) != c || !WIFEXITED(st) || WEXITSTATUS(st))) FAIL("exec child status %#x", st);
	if (t == argv[0]) waitpid(c, &st, 0);

	if (t != argv[0]) {
		pid_t sp;
		char *av[] = { (char *)t, NULL };
		if (posix_spawn(&sp, t, NULL, NULL, av, environ)) FAIL("posix_spawn");
		if (waitpid(sp, &st, 0) != sp || !WIFEXITED(st) || WEXITSTATUS(st)) FAIL("posix_spawn child status %#x", st);
		errno = 0;
		char *bad[] = { "/nonexistent/x", NULL };
		if (posix_spawn(&sp, bad[0], NULL, NULL, bad, environ) == 0) {
			waitpid(sp, &st, 0);
			if (!WIFEXITED(st) || WEXITSTATUS(st) != 127) FAIL("posix_spawn of a missing file: status %#x", st);
		}
	}
	puts("OK");
	return 0;
}
