/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A child that somebody else traces ends while its parent waits for it. The tracer
 * hears of the end first; the parent then gets it, whole, and at no moment is told
 * that it has no such child. ptrace(2): "a tracee's exit is reported to the tracer,
 * and only then to its real parent"; wait(2): ECHILD is for no unwaited-for child. */
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c) && fails++ < 5) { printf("FAIL " __VA_ARGS__); putchar('\n'); fflush(stdout); } } while (0)

static int tracer_of(pid_t kid, int any)
{
	int s;
	struct rusage ru;
	if (ptrace(PTRACE_ATTACH, kid, 0, 0)) return 2;
	if (waitpid(kid, &s, 0) != kid || !WIFSTOPPED(s)) return 3;
	if (kill(kid, SIGKILL)) return 4;
	if (wait4(any ? -1 : kid, &s, 0, &ru) != kid || !WIFSIGNALED(s)) return 5;
	return waitpid(-1, &s, WNOHANG) == -1 && errno == ECHILD ? 0 : 6;
}

int main(int argc, char **argv)
{
	int n = argc > 2 ? atoi(argv[2]) : 1200, lost = 0;
	alarm(50);
	for (int i = 0; i < n; i++) {
		int st = 0, how = i & 7;         /* bit 0: the parent waits for any child; 1: the tracer does; 2: the parent asks again and again */
		pid_t kid = fork();
		if (!kid) for (;;) pause();
		pid_t tr = fork();
		if (!tr) _exit(tracer_of(kid, how & 2));
		for (int left = 2; left; ) {
			pid_t r = waitpid(how & 1 ? -1 : kid, &st, how & 4 ? WNOHANG : 0);
			if (!r) continue;
			if (r == kid) CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL, "round %d: the child: %#x", i, st);
			else if (r == tr) CHECK(!st, "round %d: the tracer: %#x", i, st);
			else { lost++; usleep(1000); continue; }      /* "no child", though it is there */
			left--;
			if (!(how & 1)) {
				CHECK(waitpid(tr, &st, 0) == tr && !st, "round %d: the tracer: %#x", i, st);
				left--;
			}
		}
		CHECK(wait(&st) == -1 && errno == ECHILD, "round %d: a child too many", i);
	}
	CHECK(!lost, "%d of %d waits heard of no child", lost, n);
	puts(fails ? "FAILED" : "OK");
	return fails != 0;
}
