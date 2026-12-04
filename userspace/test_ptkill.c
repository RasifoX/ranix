// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* PTRACE_KILL, as Linux: the tracer's request kills its tracee with SIGKILL,
 * from a signal-delivery stop and while it runs; a task it does not trace is
 * ESRCH. Ranix answered ENOSYS (LTP ptrace01). A second PTRACE_TRACEME is
 * EPERM (LTP ptrace03: it succeeded). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

int main(void)
{
	int st;
	pid_t c = fork();
	if (c == 0) { ptrace(PTRACE_TRACEME, 0, 0, 0); kill(getpid(), SIGUSR2); _exit(1); }
	if (waitpid(c, &st, 0) != c || !WIFSTOPPED(st)) FAIL("tracee did not stop");
	if (ptrace(PTRACE_KILL, c, 0, 0)) FAIL("PTRACE_KILL on a stopped tracee: %s", strerror(errno));
	if (waitpid(c, &st, 0) != c || !WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL) FAIL("stopped tracee: status %#x, Linux killed by SIGKILL", st);

	int p[2];
	if (pipe(p)) FAIL("pipe");
	c = fork();
	if (c == 0) { ptrace(PTRACE_TRACEME, 0, 0, 0); close(p[0]); if (write(p[1], "x", 1) != 1) _exit(2); for (;;) pause(); }
	char x;
	close(p[1]);
	if (read(p[0], &x, 1) != 1) FAIL("child did not start");
	usleep(20000);
	if (ptrace(PTRACE_KILL, c, 0, 0)) FAIL("PTRACE_KILL on a running tracee: %s", strerror(errno));
	if (waitpid(c, &st, 0) != c || !WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL) FAIL("running tracee: status %#x", st);

	c = fork();
	if (c == 0) {
		if (ptrace(PTRACE_TRACEME, 0, 0, 0)) _exit(2);
		errno = 0;
		_exit(ptrace(PTRACE_TRACEME, 0, 0, 0) == -1 && errno == EPERM ? 0 : 3);
	}
	if (waitpid(c, &st, 0) != c || !WIFEXITED(st) || WEXITSTATUS(st)) FAIL("second PTRACE_TRACEME: status %#x, Linux EPERM", st);

	c = fork();
	if (c == 0) { pause(); _exit(0); }
	errno = 0;
	if (ptrace(PTRACE_KILL, c, 0, 0) != -1 || errno != ESRCH) FAIL("PTRACE_KILL on an untraced child: %s, Linux ESRCH", errno ? strerror(errno) : "taken");
	kill(c, SIGKILL);
	waitpid(c, NULL, 0);
	puts("OK");
	return 0;
}
