/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A SIGCONT that comes while the task is taking its SIGSTOP is not lost: after
 * stop and continue, however close, the task runs. With "ptrace" the stop is one
 * a tracer that has just let go had asked for. And a tracer that was shown another
 * signal and lets go with SIGSTOP in its place does stop the task. */
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

/* 0: *n moves within 3 s */
static int moves(volatile unsigned long *n)
{
	unsigned long was = *n;
	for (double end = now() + 3; now() < end; ) { if (*n != was) return 0; usleep(20); }
	return 1;
}

static int pair(int traced, double end)
{
	volatile unsigned long *n = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	unsigned long rounds = 0;
	int lost = 0;
	pid_t c = fork();
	if (!c) for (;;) ++*n;
	moves(n);
	for (; now() < end && !lost; rounds++) {
		kill(c, SIGSTOP);
		if (traced) {
			int st;
			waitpid(c, &st, WUNTRACED);
			if (ptrace(PTRACE_ATTACH, c, 0, 0)) { printf("FAIL: attach\n"); lost = 1; break; }
			for (volatile unsigned i = 0; i < rounds % 1500; i++) { }
			ptrace(PTRACE_DETACH, c, 0, 0);
		}
		for (volatile unsigned i = 0; i < rounds % 997; i++) { }
		kill(c, SIGCONT);
		lost = moves(n);
	}
	if (lost) printf("FAIL: stopped for good after %lu rounds%s\n", rounds, traced ? ", traced" : "");
	fflush(stdout);
	kill(c, SIGKILL);
	waitpid(c, NULL, 0);
	return lost;
}

/* let go with SIGSTOP in place of the signal shown: stopped, but not when a
 * SIGCONT came while the tracer looked at it */
static int let_go(int cont)
{
	volatile unsigned long *n = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	int st, shown, runs;
	pid_t c = fork();
	if (!c) { ptrace(PTRACE_TRACEME, 0, 0, 0); raise(SIGUSR1); for (;;) ++*n; }
	shown = waitpid(c, &st, 0) == c && WIFSTOPPED(st) && WSTOPSIG(st) == SIGUSR1;
	if (cont) kill(c, SIGCONT);
	ptrace(PTRACE_DETACH, c, 0, SIGSTOP);
	usleep(50000);
	unsigned long was = *n;
	usleep(100000);
	runs = *n != was;
	if (!shown || runs != cont) printf("FAIL: let go with SIGSTOP%s, it %s\n", cont ? " after a SIGCONT" : "", runs ? "runs" : "is stopped");
	kill(c, SIGKILL);
	waitpid(c, NULL, 0);
	return !shown || runs != cont;
}

int main(void)
{
	int bad = let_go(0) | let_go(1), st;
	setvbuf(stdout, NULL, _IOLBF, 512);
	double end = now() + 4;
	fflush(stdout);
	for (int i = 0; i < 6; i++) if (!fork()) { _exit(pair(i & 1, end)); }
	while (wait(&st) > 0) if (st) bad = 1;
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
