// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A parent that ignores SIGCHLD leaves no zombie, as Linux: the child is gone
 * (kill(pid, 0) ESRCH) without a wait, wait finds no child (ECHILD), and its
 * peak memory is not the parent's RUSAGE_CHILDREN. With a handler and
 * SA_NOCLDWAIT the handler runs and the child is gone the same way. Ranix kept
 * the zombie, and LTP getrusage03 polled for it until its timeout. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static volatile int handled;
static void on_chld(int s) { (void)s; handled++; }

static int gone(pid_t c)
{
	for (int i = 0; i < 400; i++) {   /* 2 s */
		if (kill(c, 0) == -1 && errno == ESRCH) return 1;
		usleep(5000);
	}
	return 0;
}

static pid_t spawn(size_t mb)
{
	pid_t c = fork();
	if (c == 0) {
		char *p = malloc(mb << 20);
		if (p) memset(p, 1, mb << 20);
		_exit(0);
	}
	return c;
}

int main(void)
{
	struct rusage before, after;
	getrusage(RUSAGE_CHILDREN, &before);
	signal(SIGCHLD, SIG_IGN);
	pid_t c = spawn(40);
	if (c < 0) FAIL("fork");
	if (!gone(c)) FAIL("SIG_IGN: the child stays (a zombie), Linux frees it");
	errno = 0;
	if (waitpid(-1, NULL, WNOHANG) != -1 || errno != ECHILD) FAIL("SIG_IGN: wait found a child: %s, Linux ECHILD", strerror(errno));
	getrusage(RUSAGE_CHILDREN, &after);
	if (after.ru_maxrss > before.ru_maxrss + 20480) FAIL("SIG_IGN: the child's %ld KB counted as the parent's children", after.ru_maxrss);

	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_chld;
	sa.sa_flags = SA_NOCLDWAIT;
	sigaction(SIGCHLD, &sa, NULL);
	c = spawn(1);
	if (!gone(c)) FAIL("SA_NOCLDWAIT: the child stays");
	for (int i = 0; i < 100 && !handled; i++) usleep(5000);
	if (!handled) FAIL("SA_NOCLDWAIT: the handler did not run");
	errno = 0;
	if (waitpid(-1, NULL, WNOHANG) != -1 || errno != ECHILD) FAIL("SA_NOCLDWAIT: wait found a child: %s", strerror(errno));

	signal(SIGCHLD, SIG_DFL);
	c = spawn(1);
	int st;
	if (waitpid(c, &st, 0) != c || !WIFEXITED(st)) FAIL("SIG_DFL: the child was not waitable");
	puts("OK");
	return 0;
}
