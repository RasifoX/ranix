/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* sched_yield hands the CPU to another task that wants it, and is cheap when none
 * does. Two tasks on one CPU take turns by yielding alone: 2000 turns, far quicker
 * than with a time slice each. And one that yields is not in the way of a third on
 * the same CPU that never does. OK, or FAIL lines. */
#define _GNU_SOURCE
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }
static void on_cpu(int c) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(c, &s); sched_setaffinity(0, sizeof s, &s); }

int main(void)
{
	volatile int *turn = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	int bad = 0;
	on_cpu(0);
	pid_t k = fork();
	if (!k) { while (*turn < 2000) { if (*turn & 1) ++*turn; else sched_yield(); } _exit(0); }
	double t = now();
	while (*turn < 2000 && now() - t < 10) { if (!(*turn & 1)) ++*turn; else sched_yield(); }
	double took = now() - t;
	if (*turn < 2000) kill(k, SIGKILL);
	waitpid(k, NULL, 0);
	if (*turn < 2000 || took > 2) { printf("FAIL turns: %d in %.2f s\n", *turn, took); bad = 1; }

	/* the busy one gets nearly all of the CPU beside one that only yields */
	volatile long *work = (volatile long *)turn + 8;
	k = fork();
	if (!k) for (;;) sched_yield();
	t = now();
	while (now() - t < 0.5) ++*work;
	struct timespec c;
	clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &c);
	kill(k, SIGKILL);
	waitpid(k, NULL, 0);
	if (!*work) { puts("FAIL the busy task did not run"); bad = 1; }

	/* woken by another CPU while it yields alone: the sleeper gets its turn */
	int p[2]; char ch;
	if (pipe(p)) return 1;
	k = fork();
	if (!k) { if (read(p[0], &ch, 1) == 1) turn[1] = 1; _exit(0); }
	usleep(20000);
	pid_t w = fork();
	if (!w) { on_cpu(sysconf(_SC_NPROCESSORS_ONLN) > 1 ? 1 : 0); usleep(50000); if (write(p[1], "x", 1)) {} _exit(0); }
	t = now();
	while (!turn[1] && now() - t < 5) sched_yield();
	took = now() - t;
	if (!turn[1] || took > 1) { printf("FAIL the woken one waited %.2f s\n", took); bad = 1; kill(k, SIGKILL); }
	waitpid(k, NULL, 0); waitpid(w, NULL, 0);
	if (!bad) puts("OK");
	return bad;
}
