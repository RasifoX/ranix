/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What a fork, a thread, an exit and a wait cost does not depend on how many
 * other processes sleep: with 1500 of them each may take four times as long as
 * with none, no more. And who belongs to whom stays right with that many about:
 * waits by pid, by group and for any child find each child once; orphans go to
 * the subreaper; a tracer waits for a tracee that is not its child, whose parent
 * reaps it after. wait(2), ptrace(2), prctl(2). Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define IDLE 1500
static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static double us(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e6 + t.tv_nsec / 1e3;
}

static void *nothing(void *a) { return a; }

/* the best of a few rounds, a process (or a thread) made, ended and collected */
static double cost(int thread)
{
	double best = 1e18;
	for (int r = 0; r < 10; r++) {
		double t = us();
		for (int i = 0; i < 50; i++) {
			if (thread) {
				pthread_t h;
				if (pthread_create(&h, NULL, nothing, NULL)) return -1;
				pthread_join(h, NULL);
			} else {
				pid_t p = fork();
				if (!p) _exit(0);
				if (waitpid(p, NULL, 0) != p) return -1;
			}
		}
		t = (us() - t) / 50;
		if (t < best) best = t;
	}
	return best;
}

static pid_t child(int code)
{
	pid_t p = fork();
	if (!p) { if (code < 0) for (;;) pause(); _exit(code); }
	return p;
}

int main(void)
{
	static pid_t idle[IDLE];
	double f0 = cost(0), t0 = cost(1);
	int n = 0;
	while (n < IDLE && (idle[n] = child(-1)) > 0) n++;
	CHECK(n == IDLE, "only %d processes: %s", n, strerror(errno));
	double f1 = cost(0), t1 = cost(1);
	printf("fork, exit, wait: %.1f us alone, %.1f us beside %d; a thread: %.1f, %.1f us\n", f0, f1, n, t0, t1);
	CHECK(f0 > 0 && f1 < 4 * f0 + 50, "a process costs more beside sleeping ones: %.1f us, alone %.1f", f1, f0);
	CHECK(t0 > 0 && t1 < 4 * t0 + 50, "a thread costs more beside sleeping processes: %.1f us, alone %.1f", t1, t0);

	/* by pid, by group, any: each once */
	int st;
	pid_t a = child(11), b = child(12), c = child(13);
	setpgid(b, b);
	CHECK(waitpid(-b, &st, 0) == b && WEXITSTATUS(st) == 12, "wait for a group");
	CHECK(waitpid(c, &st, 0) == c && WEXITSTATUS(st) == 13, "wait for a pid");
	CHECK(waitpid(-1, &st, 0) == a && WEXITSTATUS(st) == 11, "wait for any");
	CHECK(waitpid(-1, &st, WNOHANG) == 0, "a child was found twice");
	CHECK(waitpid(a, &st, WNOHANG) == -1 && errno == ECHILD, "a reaped child is still there");

	/* 40 orphans, some that have ended already, come here */
	prctl(PR_SET_CHILD_SUBREAPER, 1);
	pid_t mid = fork();
	if (!mid) {
		for (int i = 0; i < 40; i++) if (!fork()) { if (i & 1) usleep(20000); _exit(7); }
		usleep(5000);
		_exit(0);
	}
	CHECK(waitpid(mid, &st, 0) == mid, "the middle process");
	int got = 0;
	while (got < 40 && waitpid(-1, &st, 0) > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 7) got++;
	CHECK(got == 40 && waitpid(-1, &st, WNOHANG) == 0, "%d of 40 orphans came to the subreaper", got);

	/* a sibling traces our child: it hears of the end, and so do we, after it */
	pid_t kid = child(-1);
	pid_t tr = fork();
	if (!tr) {
		int s;
		if (ptrace(PTRACE_ATTACH, kid, 0, 0)) _exit(2);
		if (waitpid(kid, &s, 0) != kid || !WIFSTOPPED(s)) _exit(3);
		if (kill(kid, SIGKILL)) _exit(4);
		if (waitpid(-1, &s, 0) != kid || !WIFSIGNALED(s)) _exit(5);
		_exit(waitpid(-1, &s, WNOHANG) == -1 && errno == ECHILD ? 0 : 6);
	}
	CHECK(waitpid(kid, &st, 0) == kid && WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL, "a traced child: %#x", st);
	CHECK(waitpid(tr, &st, 0) == tr && WIFEXITED(st) && !WEXITSTATUS(st), "its tracer: %#x", st);

	/* a tracer that dies lets its tracee run */
	int up[2];
	if (pipe(up)) return 1;
	kid = fork();
	if (!kid) { for (;;) { usleep(1000); if (write(up[1], "x", 1) != 1) _exit(1); } }
	tr = fork();
	if (!tr) {
		int s;
		_exit(ptrace(PTRACE_ATTACH, kid, 0, 0) || waitpid(kid, &s, 0) != kid);
	}
	CHECK(waitpid(tr, &st, 0) == tr && !st, "the second tracer: %#x", st);
	char buf[65536];
	kill(kid, SIGCONT);
	while (read(up[0], buf, sizeof buf) == sizeof buf) ;
	CHECK(read(up[0], buf, 1) == 1, "a tracee whose tracer died does not run");
	kill(kid, SIGKILL);
	CHECK(waitpid(kid, &st, 0) == kid, "that tracee is still ours");

	for (int i = 0; i < n; i++) kill(idle[i], SIGKILL);
	for (int i = 0; i < n; i++) if (wait(&st) <= 0) { CHECK(0, "%d of %d reaped", i, n); break; }
	CHECK(wait(&st) == -1 && errno == ECHILD, "a child too many");
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
