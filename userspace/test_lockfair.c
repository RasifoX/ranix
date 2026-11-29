// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A kernel lock goes to who waited, not to whoever comes back first. On the
 * Nitro (29a) fjord-sys flushed ext2 to a slow USB stick, taking the fs lock
 * again right after each release, and the desktop's open() never got it: the
 * screen froze for good. Here one task writes and fsyncs a file in a loop for
 * 3 s on CPU 0 while one task per CPU (up to 4) opens and closes a second file
 * of the same fs: every open must finish within 1 s, and each must manage many.
 * Usage: test_lockfair DIR (an ext2 mount); LOCKFAIR_STRICT=1: under 100 ms, 200
 * each (tests/slowusbboot.sh). OK. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static void pin(int cpu)
{
	cpu_set_t s;
	CPU_ZERO(&s);
	CPU_SET(cpu, &s);
	sched_setaffinity(0, sizeof s, &s);
}

/* opens and closes fb for 2.5 s; the worst wait, in us, through the pipe */
static void opener(const char *fb, int cpu, int out)
{
	pin(cpu);
	double worst = 0, wo = 0, t0 = now();
	long n = 0;
	while (now() - t0 < 2.5) {
		double s = now();
		int b = open(fb, O_RDONLY);
		if (b < 0) _exit(1);
		double o = now() - s;
		close(b);
		double d = now() - s;
		if (o > wo) wo = o;
		if (d > worst) worst = d;
		n++;
		usleep(1000);
	}
	long r[3] = {(long)(worst * 1e6), n, (long)(wo * 1e6)};
	if (write(out, r, sizeof r) != sizeof r) _exit(1);
	_exit(0);
}

int main(int argc, char **argv)
{
	if (argc < 2) { puts("FAIL usage: test_lockfair DIR"); return 1; }
	char fa[256], fb[256];
	snprintf(fa, sizeof fa, "%s/lockfair-a", argv[1]);
	snprintf(fb, sizeof fb, "%s/lockfair-b", argv[1]);
	int fd = open(fb, O_CREAT | O_WRONLY | O_TRUNC, 0644);
	if (fd < 0) { puts("FAIL create"); return 1; }
	close(fd);
	long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
	if (ncpu < 1) ncpu = 1;
	pid_t w = fork();
	if (w == 0) {                      /* the writer: on CPU 0, taking the fs lock again and again */
		pin(0);
		static char buf[65536];
		int a = open(fa, O_CREAT | O_WRONLY | O_TRUNC, 0644);
		if (a < 0) _exit(1);
		double end = now() + 3;
		for (unsigned i = 0; now() < end; i++) {
			memset(buf, (int)i, sizeof buf);
			if (pwrite(a, buf, sizeof buf, (off_t)(i % 64) * sizeof buf) < 0) _exit(1);
			fsync(a);
		}
		_exit(0);
	}
	usleep(100000);                    /* the writer is under way */
	int p[2];
	if (pipe(p)) { puts("FAIL pipe"); return 1; }
	int nop = 0;
	for (long c = 0; c < ncpu && nop < 4; c++, nop++)   /* openers on every CPU, the writer's too */
		if (fork() == 0) opener(fb, (int)c, p[1]);
	long worst = 0, wopen = 0, n = 0, least = -1;
	for (int i = 0; i < nop; i++) {
		long r[3];
		if (read(p[0], r, sizeof r) != sizeof r) { puts("FAIL opener died"); kill(w, SIGKILL); return 1; }
		if (r[0] > worst) worst = r[0];
		if (r[2] > wopen) wopen = r[2];
		if (least < 0 || r[1] < least) least = r[1];
		n += r[1];
	}
	while (wait(0) > 0) ;
	unlink(fa);
	unlink(fb);
	/* LOCKFAIR_STRICT (tests/slowusbboot.sh, a throttled USB stick): what a desktop
	 * needs, not merely no starvation */
	int strict = getenv("LOCKFAIR_STRICT") != NULL;
	if (worst > (strict ? 100000 : 1000000) || least < (strict ? 200 : 50)) {
		printf("FAIL worst open+close %ld ms (open %ld), fewest %ld in 2.5 s beside a writer (%d openers)\n", worst / 1000, wopen / 1000, least, nop);
		return 1;
	}
	printf("worst open+close %.1f ms (open %.1f), %ld opens, %d openers\nOK\n", worst / 1000.0, wopen / 1000.0, n, nop);
	return 0;
}
