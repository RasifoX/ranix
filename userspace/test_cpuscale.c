// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Work that has nothing in common must not wait for each other: four processes,
 * each on its own CPU and on its own objects, do the same call as fast as they
 * can, and together must get clearly further than one of them alone (0.6 of a
 * CPU's work for each; Linux reaches 0.9 to 1.1). A lock or a counter that every
 * CPU shares shows here as four CPUs doing the work of one, or less.
 *
 * What a CPU's work is, the smallest call says (getppid), run in turn with the
 * others: on a host with other guests, or with two threads of one core, four CPUs
 * do less than four times the work of one even there. A loop without calls is no
 * measure for that: two threads of a core hardly slow it down, and Linux itself was
 * at 0.62 of it on such a processor (i5-7200U, 12-29). It only says for the smallest
 * call that nothing all calls go through is shared. Needs 2 CPUs. OK. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <linux/futex.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define NMAX 4
static struct { volatile int ready, go, stop; char pad[52]; struct { volatile long n; char pad[56]; } did[NMAX]; } *S;

static int fd, pfd[2];
static char buf[4096];
static int word;

static int own_file(int me)
{
	char p[64];
	snprintf(p, sizeof p, "/tmp/cpuscale.%d", me);
	fd = open(p, O_RDWR | O_CREAT | O_TRUNC, 0600);
	unlink(p);
	return fd < 0 || write(fd, buf, sizeof buf) != sizeof buf;
}
static int own_pipe(int me) { (void)me; return pipe(pfd); }
static int none(int me) { (void)me; return 0; }

static int do_read(void)  { return pread(fd, buf, 512, 0) != 512; }
static int do_write(void) { return pwrite(fd, buf, 512, 0) != 512; }
static int do_pipe(void)  { return write(pfd[1], buf, 64) != 64 || read(pfd[0], buf, 64) != 64; }
static int do_loop(void)  { for (volatile int i = 0; i < 300; i++) { } return 0; }
static int do_call(void)  { return syscall(SYS_getppid) < 0; }
static int do_wake(void)  { return syscall(SYS_futex, &word, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0) != 0; }

static const struct { const char *name; int (*setup)(int me); int (*op)(void); } tests[] = {
	{ "read",       own_file, do_read },
	{ "write",      own_file, do_write },
	{ "pipe",       own_pipe, do_pipe },
	{ "futex wake", none,     do_wake },
	{ "smallest call", none,  do_call },
	{ "loop",       none,     do_loop },
};
#define LOOP ((int)(sizeof tests / sizeof *tests) - 1)
#define CALL (LOOP - 1)

static void child(int t, int me, const int *cpu)
{
	cpu_set_t c;
	CPU_ZERO(&c); CPU_SET(cpu[me], &c);
	sched_setaffinity(0, sizeof c, &c);
	if (tests[t].setup(me)) _exit(1);
	__atomic_add_fetch(&S->ready, 1, __ATOMIC_SEQ_CST);
	while (!S->go) { }
	long n = 0;
	while (!S->stop) { if (tests[t].op()) _exit(1); n++; }
	S->did[me].n = n;
	_exit(0);
}

/* operations per second, all n together; -1: a call failed */
static double run(int t, int n, const int *cpu)
{
	memset(S, 0, sizeof *S);
	pid_t p[NMAX];
	for (int i = 0; i < n; i++) if (!(p[i] = fork())) child(t, i, cpu);
	for (int i = 0; S->ready < n && i < 5000; i++) usleep(1000);
	struct timespec a, b;
	clock_gettime(CLOCK_MONOTONIC, &a);
	S->go = 1;
	usleep(30000);
	S->stop = 1;
	clock_gettime(CLOCK_MONOTONIC, &b);
	int bad = 0, st;
	double sum = 0;
	for (int i = 0; i < n; i++) { waitpid(p[i], &st, 0); bad |= st; sum += S->did[i].n; }
	return bad ? -1 : sum / ((b.tv_sec - a.tv_sec) + (b.tv_nsec - a.tv_nsec) * 1e-9);
}

int main(void)
{
	cpu_set_t c;
	int cpu[NMAX], n = 0, fail = 0;
	sched_getaffinity(0, sizeof c, &c);
	for (int i = 0; i < CPU_SETSIZE && n < NMAX; i++) if (CPU_ISSET(i, &c)) cpu[n++] = i;
	if (n < 2) { puts("OK (one CPU)"); return 0; }
	S = mmap(NULL, sizeof *S, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	for (int t = 0; t < LOOP; t++) {
		int ref = t == CALL ? LOOP : CALL;
		double want = t == CALL ? 0.5 : 0.6;
		/* one and all of them, the call and its measure: 8 rounds, and up to 3
		 * times as many before the verdict is no */
		double one = 0, all = 0, loop1 = 0, loopn = 0, cpus = 0;
		for (int k = 0; k < 32 && (k < 8 || k % 8 || all < want * cpus * one); k++) {
			double a = run(t, 1, cpu), b = run(t, n, cpu), c1 = run(ref, 1, cpu), cn = run(ref, n, cpu);
			if (a < 0 || b < 0) { printf("FAIL %s: a call failed\n", tests[t].name); return 1; }
			one += a; all += b; loop1 += c1; loopn += cn;
			cpus = loopn / loop1;
		}
		printf("%s: %d CPUs do %.2f times the work of one, a %s %.2f times\n", tests[t].name, n, all / one, tests[ref].name, cpus);
		if (all < want * cpus * one) { printf("FAIL %s: want at least %.2f\n", tests[t].name, want * cpus); fail = 1; }
	}
	if (!fail) puts("OK");
	return fail;
}
