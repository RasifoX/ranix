/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* While a task waits for the one CPU it is bound to, the CPUs with nothing to do
 * sleep: they cannot take it, and must not go and look again at every tick. Counted
 * in the timer interrupts of the idle CPUs (LOC in /proc/interrupts), which a CPU
 * that has found nothing for a while takes at a tenth of the rate or not at all.
 * And a task that may move does not wait behind the bound ones: an idle CPU takes
 * it. Linux passes. Needs three CPUs, with fewer it only says OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL: " __VA_ARGS__); putchar('\n'); stop_all(); exit(1); } while (0)
#define NCPU 1024
#define NBOUND 3

static pid_t kids[NBOUND + 2];
static int nkids;
static volatile int *where;      /* by child: the CPU it was last seen on, -1: not yet */

static void stop_all(void)
{
	for (int i = 0; i < nkids; i++) kill(kids[i], SIGKILL);
	while (nkids) waitpid(kids[--nkids], NULL, 0);
}

static int bind_to(pid_t pid, int cpu)
{
	cpu_set_t one;
	CPU_ZERO(&one);
	CPU_SET(cpu, &one);
	return sched_setaffinity(pid, sizeof one, &one);
}

static void loop_on(int cpu)
{
	int me = nkids;
	where[me] = -1;
	pid_t p = fork();
	if (p < 0) FAIL("fork: %s", strerror(errno));
	if (!p) {
		if (bind_to(0, cpu)) _exit(1);
		for (;;) where[me] = sched_getcpu();
	}
	kids[nkids++] = p;
}

/* LOC of every CPU; returns how many columns there are */
static int timer_ints(long *n)
{
	char *line = NULL, *p;
	size_t cap = 0;
	int cols = 0;
	FILE *f = fopen("/proc/interrupts", "r");
	if (!f) FAIL("/proc/interrupts");
	while (!cols && getline(&line, &cap, f) > 0) {
		p = strtok(line, " \t\n");
		if (!p || strcmp(p, "LOC:")) continue;
		while (cols < NCPU && (p = strtok(NULL, " \t\n")) && *p >= '0' && *p <= '9') n[cols++] = atol(p);
	}
	free(line);
	fclose(f);
	return cols;
}

/* Hundredths of a second each CPU has had nothing to do for, so far */
static void idle_time(long *n)
{
	char line[512];
	FILE *f = fopen("/proc/stat", "r");
	if (!f) FAIL("/proc/stat");
	while (fgets(line, sizeof line, f)) {
		int cpu;
		long idle, io;
		if (sscanf(line, "cpu%d %*d %*d %*d %ld %ld", &cpu, &idle, &io) == 3 && cpu >= 0 && cpu < NCPU) n[cpu] = idle + io;
	}
	fclose(f);
}

int main(void)
{
	static long was[NCPU], now[NCPU], idle0[NCPU], idle1[NCPU];
	cpu_set_t all;
	int cpus = 0, busy = -1;
	setbuf(stdout, NULL);
	if (sched_getaffinity(0, sizeof all, &all)) FAIL("sched_getaffinity");
	for (int i = 0; i < CPU_SETSIZE; i++) if (CPU_ISSET(i, &all)) { cpus++; busy = i; }
	if (cpus < 3) { puts("OK"); return 0; }
	where = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (where == MAP_FAILED) FAIL("mmap");

	/* tasks for one CPU, all but one of them waiting for it */
	for (int i = 0; i < NBOUND; i++) loop_on(busy);
	usleep(100000);
	int cols = timer_ints(was);
	struct timespec a, b;
	idle_time(idle0);
	clock_gettime(CLOCK_MONOTONIC, &a);
	usleep(500000);
	timer_ints(now);
	idle_time(idle1);
	clock_gettime(CLOCK_MONOTONIC, &b);
	double s = (double)(b.tv_sec - a.tv_sec) + (double)(b.tv_nsec - a.tv_nsec) / 1e9;
	long sum = 0, idle = 0;
	for (int i = 1; i < cols; i++)      /* CPU 0 keeps the time */
		if (i != busy && (double)(idle1[i] - idle0[i]) > 90 * s) { sum += now[i] - was[i]; idle++; }
	if (cols < 3) FAIL("no LOC line for %d CPUs", cpus);
	double rate = idle ? (double)sum / (double)idle / s : 0;
	fprintf(stderr, "%ld idle CPUs, %.0f timer interrupts a second each\n", idle, rate);
	if (rate > 500) FAIL("a task waits for CPU %d: %ld idle CPUs take %.0f timer interrupts a second each", busy, idle, rate);

	/* one that may move, behind the bound ones */
	int me = nkids;
	loop_on(busy);
	for (int i = 0; i < 200 && where[me] != busy; i++) usleep(10000);
	if (where[me] != busy) FAIL("the last of %d tasks did not run on CPU %d", nkids, busy);
	if (sched_setaffinity(kids[me], sizeof all, &all)) FAIL("widen the affinity: %s", strerror(errno));
	for (int i = 0; i < 200 && where[me] == busy; i++) usleep(10000);
	if (where[me] == busy) FAIL("it may run anywhere, but waits on CPU %d with %d others", busy, nkids - 1);
	stop_all();
	puts("OK");
	return 0;
}
