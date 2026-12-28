/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A program that has not left its CPU since its exec reads a mapped file on and on, and
 * another truncates the file: the page is gone for it at once (SIGBUS), not read on out
 * of the CPU's TLB. Prints OK or FAIL. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ROUNDS 200
#define FAIL(...) do { printf("FAIL: " __VA_ARGS__); printf("\n"); return 1; } while (0)
enum { READING, SEEN, STOP };   /* words of the page both have */
enum { BUS = 2, READ_ON = 3 };

static volatile int *both;

static void on_bus(int s) { (void)s; both[SEEN] = BUS; _exit(0); }

static void pin(int cpu)
{
	cpu_set_t s;
	CPU_ZERO(&s);
	CPU_SET(cpu, &s);
	sched_setaffinity(0, sizeof s, &s);
}

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static volatile int *map(const char *path)
{
	int f = open(path, O_RDWR);
	void *m = f < 0 ? MAP_FAILED : mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, f, 0);
	return m == MAP_FAILED ? NULL : m;
}

static int reader(const char *shared, const char *data)
{
	both = map(shared);
	volatile int *d = map(data);
	if (!both || !d) return 1;
	signal(SIGBUS, on_bus);
	(void)d[0];
	both[READING] = 1;
	while (!both[STOP]) (void)d[0];
	both[SEEN] = READ_ON;
	return 0;
}

int main(int argc, char **argv)
{
	char shared[64], data[64];
	if (argc == 4 && !strcmp(argv[1], "reader")) return reader(argv[2], argv[3]);
	int cpus = (int)sysconf(_SC_NPROCESSORS_ONLN), stale = 0;
	if (cpus < 2) { puts("OK"); return 0; }   /* nobody else's TLB */
	snprintf(shared, sizeof shared, "/tmp/exectrunc.%d.s", (int)getpid());
	snprintf(data, sizeof data, "/tmp/exectrunc.%d.d", (int)getpid());
	int s = open(shared, O_CREAT | O_RDWR | O_TRUNC, 0600), d = open(data, O_CREAT | O_RDWR | O_TRUNC, 0600);
	if (s < 0 || d < 0 || ftruncate(s, 4096) || !(both = map(shared))) FAIL("files");
	pin(0);
	for (int r = 0; r < ROUNDS; r++) {
		memset((void *)both, 0, 64);
		if (ftruncate(d, 4096)) FAIL("ftruncate");
		pid_t p = fork();
		if (!p) {
			pin(1 + r % (cpus - 1));
			usleep(1000);
			execl("/proc/self/exe", argv[0], "reader", shared, data, (char *)NULL);
			_exit(9);
		}
		double t = now();
		while (!both[READING] && now() - t < 10) usleep(50);
		if (!both[READING]) FAIL("round %d: the reader did not start", r);
		if (ftruncate(d, 0)) FAIL("ftruncate");
		t = now();
		while (!both[SEEN] && now() - t < 0.02) ;
		both[STOP] = 1;
		waitpid(p, NULL, 0);
		stale += both[SEEN] == READ_ON;
	}
	unlink(shared);
	unlink(data);
	/* a reader whose CPU the host took away for 20 ms may see STOP first */
	if (stale > ROUNDS / 50) FAIL("%d of %d read a page that was taken away", stale, ROUNDS);
	puts("OK");
	return 0;
}
