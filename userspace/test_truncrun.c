/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A file shrinks, by ftruncate or by an O_TRUNC open, while another process
 * with a single thread keeps using its mapping without ever entering the
 * kernel: its next access is SIGBUS at once, not when it happens to be switched
 * out. One reads and one writes. The page it had is given to somebody else
 * meanwhile, so a store that still landed there would be seen. Then processes
 * that map the file come and go while it shrinks and grows. OK, or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PG 4096UL

static int fails;
#define CHECK(c, ...) do { if (!(c)) { int e_ = errno; printf("FAIL: "); printf(__VA_ARGS__); \
	printf(" (errno %d)\n", e_); fails++; } } while (0)

static void pin(int cpu) { cpu_set_t s; CPU_ZERO(&s); CPU_SET(cpu, &s); sched_setaffinity(0, sizeof s, &s); }

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void on_bus(int sig) { (void)sig; _exit(7); }   /* the right end */

/* how: 0 ftruncate, 1 open(O_TRUNC). wr: the user stores instead of loading */
static void one(int how, int wr, int ncpu)
{
	char path[] = "/tmp/truncrun.XXXXXX";
	int fd = mkstemp(path);
	char b[PG];
	memset(b, 'x', sizeof b);
	CHECK(fd >= 0 && write(fd, b, PG) == (ssize_t)PG && write(fd, b, PG) == (ssize_t)PG, "the file");
	volatile uint32_t *turns = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	fflush(stdout);
	pid_t c = fork();
	if (c == 0) {
		if (ncpu > 1) pin(1);
		signal(SIGBUS, on_bus);
		volatile uint32_t *m = mmap(NULL, 2 * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		if (m == MAP_FAILED) _exit(9);
		uint32_t sum = 0;
		for (uint32_t n = 1; ; n++) {
			if (wr) m[PG / 4 + 3] = 0xBAD00000u + (n & 0xFFFF); else sum += m[PG / 4 + 3];
			*turns = n | (sum & 0x80000000u) | 1;
		}
	}
	if (ncpu > 1) pin(0);
	while (!*turns) sched_yield();
	usleep(2000);
	if (how) { int t = open(path, O_RDWR | O_TRUNC); CHECK(t >= 0, "open O_TRUNC"); close(t); }
	else CHECK(ftruncate(fd, 0) == 0, "ftruncate");
	/* take what was given back, and look whether it stays ours */
	size_t len = 64 * PG;
	volatile uint32_t *f = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	for (size_t i = 0; i < len / 4; i++) f[i] = 0x600D600D;
	int s = 0, r = 0;
	for (double end = now() + 2; now() < end && !(r = waitpid(c, &s, WNOHANG)); )
		for (size_t i = 0; i < len / 4; i++) if (f[i] != 0x600D600D) { CHECK(0, "a store landed in a page that was given back"); i = len; }
	CHECK(r == c && WIFEXITED(s) && WEXITSTATUS(s) == 7, "%s, %s: the process went on using the page (status %x)",
	      how ? "O_TRUNC" : "ftruncate", wr ? "writing" : "reading", r == c ? (unsigned)s : 0xffffffffu);
	if (r != c) { kill(c, SIGKILL); waitpid(c, &s, 0); }
	munmap((void *)f, len);
	munmap((void *)turns, PG);
	close(fd);
	unlink(path);
}

static void on_bus_fine(int sig) { (void)sig; _exit(0); }

/* maps the file, uses it and ends, again and again, until the parent says so */
static void comes_and_goes(int fd, volatile int *stop)
{
	while (!*stop) {
		pid_t c = fork();
		if (c == 0) {
			signal(SIGBUS, on_bus_fine);
			volatile char *m = mmap(NULL, 8 * PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
			if (m == MAP_FAILED) _exit(9);
			for (int i = 0; i < 8; i++) m[i * PG]++;
			_exit(0);
		}
		int s = 0;
		if (c < 0 || waitpid(c, &s, 0) != c || s) _exit(8);
	}
	_exit(0);
}

static void exits(double secs)
{
	char path[] = "/tmp/truncrun.XXXXXX";
	int fd = mkstemp(path), n = 3;
	volatile int *stop = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	pid_t c[3];
	CHECK(fd >= 0 && ftruncate(fd, 8 * PG) == 0, "the second file");
	fflush(stdout);
	for (int i = 0; i < n; i++) if ((c[i] = fork()) == 0) comes_and_goes(fd, stop);
	for (double end = now() + secs; now() < end; ) {
		CHECK(ftruncate(fd, PG) == 0, "shrink");
		CHECK(ftruncate(fd, 8 * PG) == 0, "grow");
		if (fails) break;
	}
	*stop = 1;
	for (int i = 0; i < n; i++) {
		int s = 0;
		CHECK(waitpid(c[i], &s, 0) == c[i] && s == 0, "a process that maps the file ended with status %x", (unsigned)s);
	}
	munmap((void *)stop, PG);
	close(fd);
	unlink(path);
}

int main(void)
{
	int ncpu = (int)sysconf(_SC_NPROCESSORS_ONLN);
	for (int i = 0; i < 8 && !fails; i++) one(i & 1, (i >> 1) & 1, ncpu);
	if (!fails) exits(2);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
