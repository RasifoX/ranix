/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Many programs crash at once in one directory, each writing its core over the one
 * before it, while others make and remove files there: the machine lives, every one
 * dies of its own signal, and the directory can be emptied afterwards.
 *   test_corestorm [seconds (3)] */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PATTERN "/proc/sys/kernel/core_pattern"

static volatile int *volatile nowhere;   /* no page there */

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static int pattern(const char *set, char *was, int n)
{
	int fd = open(PATTERN, was ? O_RDONLY : O_WRONLY);
	if (fd < 0) return -1;
	int r = was ? (int)read(fd, was, n - 1) : (int)write(fd, set, strlen(set));
	if (was) was[r > 0 ? r : 0] = 0;
	close(fd);
	return r > 0 ? 0 : -1;
}

static void crash(double end, volatile long *n)
{
	while (now() < end) {
		pid_t p = fork();
		if (p < 0) _exit(1);
		if (!p) { *nowhere = 1; _exit(9); }
		int st;
		if (waitpid(p, &st, 0) != p || !WIFSIGNALED(st) || WTERMSIG(st) != SIGSEGV) _exit(2);
		__atomic_add_fetch(n, 1, __ATOMIC_RELAXED);
	}
	_exit(0);
}

static void names(double end, int me)
{
	char a[32];
	for (int i = 0; now() < end; i++) {
		snprintf(a, sizeof a, "f%d.%d", me, i & 7);
		int fd = open(a, O_CREAT | O_WRONLY, 0600);
		if (fd < 0) _exit(1);
		close(fd);
		unlink(a);
		unlink("core");
	}
	_exit(0);
}

int main(int argc, char **argv)
{
	double secs = argc > 1 ? atof(argv[1]) : 3;
	int cpus = (int)sysconf(_SC_NPROCESSORS_ONLN), bad = 0, st;
	int crashers = cpus < 2 ? 2 : cpus > 16 ? 16 : cpus, others = crashers / 2;
	char was[256], dir[] = "/tmp/corestormXXXXXX";
	volatile long *n = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	struct rlimit core;
	getrlimit(RLIMIT_CORE, &core);
	core.rlim_cur = core.rlim_max;
	if (n == MAP_FAILED || !mkdtemp(dir) || chdir(dir) || setrlimit(RLIMIT_CORE, &core)) { perror("setup"); return 1; }
	int own = pattern(NULL, was, sizeof was) == 0 && pattern("core", NULL, 0) == 0;
	double end = now() + secs;
	for (int i = 0; i < crashers + others; i++) {
		pid_t p = fork();
		if (p < 0) { perror("fork"); return 1; }
		if (!p) { if (i < crashers) crash(end, n); else names(end, i); }
	}
	while (wait(&st) > 0) if (st) { printf("FAIL: a worker ended with %x\n", st); bad = 1; }
	if (own) pattern(was, NULL, 0);
	unlink("core");
	if (chdir("/") || rmdir(dir)) { printf("FAIL: the directory is not empty: %s\n", strerror(errno)); bad = 1; }
	printf("%ld programs crashed in %.0f s\n", *n, secs);
	puts(bad ? "FAIL" : "OK");
	return bad;
}
