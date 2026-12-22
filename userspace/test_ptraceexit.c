/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* PTRACE_O_TRACEEXIT: a tracee stops once more on its way out, with its exit
 * status as the event message and its memory still readable: on exit, on a
 * fatal signal, on SIGKILL, and each thread of an exit_group. strace prints
 * "exit_group(0) = ?" from it. PTRACE_O_EXITKILL: the tracer gone, the tracee is
 * killed. An option bit nobody defined is EINVAL. OK, or what differs. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef PTRACE_O_EXITKILL
#define PTRACE_O_EXITKILL (1 << 20)
#endif
#define EXIT_EVENT (SIGTRAP | PTRACE_EVENT_EXIT << 8)

static int bad;
static volatile long word = 0x1234;

static void check(int ok, const char *what, long got)
{
	if (ok) return;
	printf("FAIL %s (%#lx)\n", what, got);
	bad = 1;
}

static void *thread_main(void *a) { (void)a; for (;;) pause(); return NULL; }

/* a child stopped by SIGSTOP; then: raise sig, or start a thread, or just exit */
static pid_t traced(int sig, int thread)
{
	int st;
	pid_t p = fork();
	if (!p) {
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		raise(SIGSTOP);
		pthread_t t;
		if (thread) pthread_create(&t, NULL, thread_main, NULL);
		if (sig) raise(sig);
		_exit(7);
	}
	waitpid(p, &st, 0);
	return p;
}

static void set(pid_t p, long opts, const char *what) { check(!ptrace(PTRACE_SETOPTIONS, p, 0, opts), what, errno); }

/* p's next stop is the exit event with status want; then it ends with want */
static void leaves(pid_t p, int want, const char *what)
{
	int st = 0;
	unsigned long msg = 0;
	siginfo_t si = { 0 };
	waitpid(p, &st, __WALL);
	check(WIFSTOPPED(st) && st >> 8 == EXIT_EVENT, what, st);
	if (WIFSTOPPED(st)) {
		ptrace(PTRACE_GETEVENTMSG, p, 0, &msg);
		check((int)msg == want, "the message is not the status", (long)msg);
		ptrace(PTRACE_GETSIGINFO, p, 0, &si);
		check(si.si_signo == SIGTRAP && si.si_code == EXIT_EVENT && si.si_pid == p, "the event's siginfo", si.si_code);
		errno = 0;
		check(ptrace(PTRACE_PEEKDATA, p, &word, 0) == 0x1234 && !errno, "memory gone at the event", errno);
		ptrace(PTRACE_CONT, p, 0, 0);
		waitpid(p, &st, __WALL);
	}
	check(st == want, "the end after the event", st);
}

static void group(void)
{
	int st = 0, events = 0, ends = 0;
	pid_t p = traced(0, 1), w;
	set(p, PTRACE_O_TRACEEXIT | PTRACE_O_TRACECLONE, "SETOPTIONS with clone");
	ptrace(PTRACE_CONT, p, 0, 0);
	while ((w = waitpid(-1, &st, __WALL)) > 0) {
		if (!WIFSTOPPED(st)) { ends++; continue; }
		events += st >> 8 == EXIT_EVENT;
		ptrace(PTRACE_CONT, w, 0, 0);
	}
	check(events == 2 && ends == 2, "exit_group with two threads: events << 4 | ends", events << 4 | ends);
}

static void exitkill(void)
{
	int fd[2], st;
	if (pipe(fd)) return;
	pid_t m = fork();
	if (!m) {
		pid_t c = fork();
		if (!c) {
			ptrace(PTRACE_TRACEME, 0, 0, 0);
			raise(SIGSTOP);
			alarm(5);
			for (;;) pause();
		}
		waitpid(c, &st, 0);
		if (ptrace(PTRACE_SETOPTIONS, c, 0, PTRACE_O_EXITKILL)) _exit(1);
		ptrace(PTRACE_CONT, c, 0, 0);
		_exit(0);
	}
	close(fd[1]);
	waitpid(m, &st, 0);
	check(!st, "PTRACE_O_EXITKILL refused", st);
	struct pollfd pf = { .fd = fd[0] };
	check(poll(&pf, 1, 3000) == 1, "PTRACE_O_EXITKILL: the tracee outlived its tracer", 0);
	close(fd[0]);
}

int main(void)
{
	int st;
	pid_t p = traced(0, 0);
	errno = 0;
	check(ptrace(PTRACE_SETOPTIONS, p, 0, 1L << 30) == -1 && errno == EINVAL, "an unknown option is not EINVAL", errno);
	set(p, PTRACE_O_TRACEEXIT, "SETOPTIONS");
	ptrace(PTRACE_CONT, p, 0, 0);
	leaves(p, 7 << 8, "exit: no event");

	p = traced(SIGTERM, 0);
	set(p, PTRACE_O_TRACEEXIT, "SETOPTIONS");
	ptrace(PTRACE_CONT, p, 0, 0);
	waitpid(p, &st, 0);                       /* the signal-delivery stop */
	ptrace(PTRACE_CONT, p, 0, SIGTERM);
	leaves(p, SIGTERM, "a fatal signal: no event");

	p = traced(0, 0);
	set(p, PTRACE_O_TRACEEXIT, "SETOPTIONS");
	kill(p, SIGKILL);
	leaves(p, SIGKILL, "SIGKILL: no event");

	group();
	exitkill();
	if (!bad) puts("OK");
	return bad;
}
