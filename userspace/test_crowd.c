/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* All CPUs busy in the kernel, in a guest whose host gives it less than its CPUs
 * (many guests on one machine). A lock handed to a CPU the host is not running
 * held up all the others: four guest CPUs on a real one forked three times a
 * second. Each kind of work is timed in one process, then in one per CPU at once:
 *   pipe    two processes pass a byte to and fro
 *   fork    fork, exit, wait
 *   file    create, write, read, remove in /tmp
 *   map     threads of one process map, touch and unmap (each a TLB flush)
 *   futex   two threads wake each other
 * FAIL when one turn took longer than 2 s, or the whole test three times as long
 * as it measures. Linux 6.1 with four guest CPUs to a real one: 0.7 s at most. How
 * the rates compare is printed, not judged: Linux's fork falls to a hundredth there.
 * Easy on a machine of its own; run it with fewer real CPUs than the guest has.
 * Argument: seconds for each measurement (1). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MOST 64
static struct shared { volatile int go, stop; volatile int ready; uint64_t n[MOST], worst[MOST]; } *sh;

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000000ull + t.tv_nsec;
}

/* one turn of each kind; ctx is the worker's own */
struct ctx { int me, a[2], b[2]; pid_t peer; pthread_t th; int w[2]; volatile int end; char path[40]; };

static void pipe_start(struct ctx *c)
{
	if (pipe(c->a) || pipe(c->b)) exit(2);
	c->peer = fork();
	if (!c->peer) {
		char x;
		prctl(PR_SET_PDEATHSIG, SIGKILL);
		close(c->a[1]); close(c->b[0]);
		while (read(c->a[0], &x, 1) == 1 && write(c->b[1], &x, 1) == 1) ;
		_exit(0);
	}
	close(c->a[0]); close(c->b[1]);
}
static void pipe_turn(struct ctx *c) { char x = 1; if (write(c->a[1], &x, 1) != 1 || read(c->b[0], &x, 1) != 1) exit(3); }
static void pipe_end(struct ctx *c) { close(c->a[1]); close(c->b[0]); waitpid(c->peer, NULL, 0); }

static void fork_turn(struct ctx *c)
{
	(void)c;
	pid_t p = fork();
	if (!p) _exit(0);
	if (p < 0 || waitpid(p, NULL, 0) != p) exit(3);
}

static void file_start(struct ctx *c) { snprintf(c->path, sizeof c->path, "/tmp/crowd.%d", (int)getpid()); }
static void file_turn(struct ctx *c)
{
	char b[512] = { 1 };
	int fd = open(c->path, O_CREAT | O_RDWR | O_EXCL, 0600);
	if (fd < 0 || write(fd, b, sizeof b) != sizeof b || pread(fd, b, sizeof b, 0) != sizeof b) exit(3);
	close(fd);
	unlink(c->path);
}

static void map_turn(struct ctx *c)
{
	(void)c;
	char *m = mmap(NULL, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED) exit(3);
	m[0] = m[8192] = 1;
	munmap(m, 16384);
}

static long futex(volatile int *w, int op, int v) { return syscall(SYS_futex, w, op, v, NULL, NULL, 0); }
static void *futex_peer(void *a)
{
	struct ctx *c = a;
	for (int seen = 0;;) {
		while (__atomic_load_n(&c->w[0], __ATOMIC_ACQUIRE) == seen) futex(&c->w[0], FUTEX_WAIT_PRIVATE, seen);
		seen++;
		if (c->end) return NULL;
		__atomic_store_n(&c->w[1], seen, __ATOMIC_RELEASE);
		futex(&c->w[1], FUTEX_WAKE_PRIVATE, 1);
	}
}
static void futex_start(struct ctx *c) { if (pthread_create(&c->th, NULL, futex_peer, c)) exit(2); }
static void futex_turn(struct ctx *c)
{
	int v = __atomic_add_fetch(&c->w[0], 1, __ATOMIC_RELEASE);
	futex(&c->w[0], FUTEX_WAKE_PRIVATE, 1);
	for (int got; (got = __atomic_load_n(&c->w[1], __ATOMIC_ACQUIRE)) != v; ) futex(&c->w[1], FUTEX_WAIT_PRIVATE, got);
}
static void futex_end(struct ctx *c)
{
	c->end = 1;
	__atomic_add_fetch(&c->w[0], 1, __ATOMIC_RELEASE);
	futex(&c->w[0], FUTEX_WAKE_PRIVATE, 1);
	pthread_join(c->th, NULL);
}

static const struct kind { const char *name; void (*start)(struct ctx *), (*turn)(struct ctx *), (*end)(struct ctx *); int threads; } kinds[] = {
	{ "pipe", pipe_start, pipe_turn, pipe_end, 0 }, { "fork", NULL, fork_turn, NULL, 0 }, { "file", file_start, file_turn, NULL, 0 },
	{ "map", NULL, map_turn, NULL, 1 }, { "futex", futex_start, futex_turn, futex_end, 0 },
};

static const struct kind *kind;
static void *work(void *a)
{
	struct ctx c = { .me = (int)(intptr_t)a };
	if (kind->start) kind->start(&c);
	__atomic_add_fetch(&sh->ready, 1, __ATOMIC_ACQ_REL);
	while (!sh->go) usleep(1000);
	uint64_t t = now_ns(), n = 0, worst = 0;
	while (!sh->stop) {
		kind->turn(&c);
		uint64_t u = now_ns();
		if (u - t > worst) worst = u - t;
		t = u;
		n++;
	}
	sh->n[c.me] = n; sh->worst[c.me] = worst;
	if (kind->end) kind->end(&c);
	return NULL;
}

/* turns a second of `many` workers together; *worst the longest turn, ms */
static double run(int many, double secs, long *worst)
{
	pid_t p[MOST];
	pthread_t th[MOST];
	memset(sh, 0, sizeof *sh);
	pid_t all = -1;
	if (kind->threads) {
		all = fork();
		if (!all) {
			for (long i = 0; i < many; i++) if (pthread_create(&th[i], NULL, work, (void *)i)) _exit(2);
			for (int i = 0; i < many; i++) pthread_join(th[i], NULL);
			_exit(0);
		}
	} else for (int i = 0; i < many; i++) {
		p[i] = fork();
		if (!p[i]) { work((void *)(intptr_t)i); _exit(0); }
	}
	for (int i = 0; sh->ready < many && i < 20000; i++) usleep(1000);
	uint64_t t0 = now_ns();
	sh->go = 1;
	while (now_ns() - t0 < secs * 1e9) usleep(10000);
	sh->stop = 1;
	double took = (now_ns() - t0) / 1e9;
	int s, bad = 0;
	if (kind->threads) { if (waitpid(all, &s, 0) < 0 || s) bad = 1; }
	else for (int i = 0; i < many; i++) if (waitpid(p[i], &s, 0) < 0 || s) bad = 1;
	uint64_t n = 0;
	*worst = 0;
	for (int i = 0; i < many; i++) { n += sh->n[i]; if ((long)(sh->worst[i] / 1000000) > *worst) *worst = (long)(sh->worst[i] / 1000000); }
	if (bad) { printf("FAIL: a %s worker ended badly\n", kind->name); return -1; }
	return n / took;
}

int main(int argc, char **argv)
{
	double secs = argc > 1 ? atof(argv[1]) : 1;
	if (secs <= 0) secs = 1;
	int cpus = (int)sysconf(_SC_NPROCESSORS_ONLN), fail = 0;
	if (cpus > MOST) cpus = MOST;
	setvbuf(stdout, NULL, _IONBF, 0);
	sh = mmap(NULL, sizeof *sh, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh == MAP_FAILED) { perror("FAIL: mmap"); return 1; }
	uint64_t begin = now_ns();
	unsigned nkinds = sizeof kinds / sizeof *kinds;
	for (unsigned k = 0; k < nkinds; k++) {
		long w1, wn;
		kind = &kinds[k];
		double one = run(1, secs, &w1), all = run(cpus, secs, &wn);
		if (one < 0 || all < 0) { fail = 1; continue; }
		printf("%-6s one %9.0f/s, longest %4ld ms; %d at once %9.0f/s, longest %4ld ms; %.2f times\n", kind->name, one, w1, cpus, all, wn, one > 0 ? all / one : 0);
		if (w1 > 2000 || wn > 2000) { printf("FAIL: %s: one turn took %ld ms\n", kind->name, w1 > wn ? w1 : wn); fail = 1; }
	}
	double took = (now_ns() - begin) / 1e9;
	if (took > 3 * 2 * nkinds * secs) { printf("FAIL: %.1f s for %.1f s of measurements\n", took, 2 * nkinds * secs); fail = 1; }
	puts(fail ? "FAIL" : "OK");
	return fail;
}
