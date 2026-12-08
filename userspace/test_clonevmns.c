/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* clone(CLONE_VM | CLONE_NEW*) makes a process that shares the memory and has
 * namespaces of its own, as Linux allows; Ranix refused it with EINVAL (LTP
 * clone09 took that for "CONFIG_NET_NS disabled"). With CLONE_NEWNET the child's
 * /proc/self/ns/net differs and what it writes in memory reaches the parent; with
 * CLONE_NEWUTS its hostname stays its own. Still refused: a thread with a new
 * namespace (Ranix keeps threads in one), CLONE_NEWUSER | CLONE_FS (Linux). OK. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <signal.h>
#include <unistd.h>
#include <errno.h>
#include <sys/wait.h>

static volatile int shared_mark;
static char child_ns[64], child_host[64];
static int fails;

static void check(const char *what, int ok)
{
	if (!ok) { printf("FAIL %s (errno %d)\n", what, errno); fails++; }
}

static int net_child(void *a)
{
	(void)a;
	ssize_t n = readlink("/proc/self/ns/net", child_ns, sizeof(child_ns) - 1);
	if (n > 0) child_ns[n] = '\0';
	shared_mark = 42;                      /* the parent sees it: one memory */
	return 0;
}

static int uts_child(void *a)
{
	(void)a;
	sethostname("clonevmns-child", 15);
	gethostname(child_host, sizeof(child_host));
	return 0;
}

static int nothing(void *a) { (void)a; return 0; }

static int run(int (*fn)(void *), int flags)
{
	char *st = malloc(1 << 16);
	if (!st) return -1;
	int pid = clone(fn, st + (1 << 16), flags, NULL);
	if (pid > 0) waitpid(pid, NULL, __WALL);
	return pid;
}

int main(void)
{
	char mine[64] = {0}, host0[64] = {0}, host1[64] = {0};
	readlink("/proc/self/ns/net", mine, sizeof(mine) - 1);
	gethostname(host0, sizeof(host0));

	check("clone(CLONE_NEWNET | CLONE_VM) runs", run(net_child, CLONE_NEWNET | CLONE_VM | SIGCHLD) > 0);
	check("the child is in another network namespace", child_ns[0] && strcmp(child_ns, mine) != 0);
	check("and shares the memory", shared_mark == 42);

	check("clone(CLONE_NEWUTS | CLONE_VM) runs", run(uts_child, CLONE_NEWUTS | CLONE_VM | SIGCHLD) > 0);
	gethostname(host1, sizeof(host1));
	check("its hostname was its own", strcmp(child_host, "clonevmns-child") == 0 && strcmp(host0, host1) == 0);

	errno = 0;
	check("a thread with a new namespace: EINVAL",
	      run(nothing, CLONE_NEWNET | CLONE_VM | CLONE_THREAD | CLONE_SIGHAND) < 0 && errno == EINVAL);
	errno = 0;
	check("CLONE_NEWUSER | CLONE_FS: EINVAL", run(nothing, CLONE_NEWUSER | CLONE_FS | SIGCHLD) < 0 && errno == EINVAL);

	puts(fails ? "FAIL" : "OK");
	return 0;
}
