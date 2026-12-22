/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A machine that has handed out every pid once is as fast as a fresh one.
 * Measures, forks until the pids start again from the low numbers, measures
 * again with the same few processes alive:
 *   1. a read of /proc/self/status (it counts the group's threads),
 *   2. a listing of /proc,
 *   3. the longest time the kernel takes CPU 0 away from a spinning thread:
 *      the least of six windows of 600 ms, each long enough for the watchdogs'
 *      look at every task.
 * Prints the numbers, then OK or FAIL. Root, for kernel.pid_max. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000000000ull + t.tv_nsec;
}

static long status_ns(void)
{
	char b[4096];
	long best = -1;
	for (int i = 0; i < 300; i++) {
		uint64_t t = now_ns();
		int fd = open("/proc/self/status", O_RDONLY);
		if (fd < 0 || read(fd, b, sizeof b) <= 0) return -1;
		close(fd);
		long d = (long)(now_ns() - t);
		if (best < 0 || d < best) best = d;
	}
	return best;
}

static long list_ns(void)
{
	long best = -1;
	for (int i = 0; i < 40; i++) {
		uint64_t t = now_ns();
		DIR *d = opendir("/proc");
		if (!d) return -1;
		while (readdir(d)) { }
		closedir(d);
		long e = (long)(now_ns() - t);
		if (best < 0 || e < best) best = e;
	}
	return best;
}

static long gap_ns(void)
{
	cpu_set_t was, one;
	sched_getaffinity(0, sizeof was, &was);
	CPU_ZERO(&one);
	CPU_SET(0, &one);
	sched_setaffinity(0, sizeof one, &one);
	long best = -1;
	for (int w = 0; w < 6; w++) {
		uint64_t t0 = now_ns(), t = t0, n, worst = 0;
		while ((n = now_ns()) - t0 < 600000000) {
			if (n - t > worst) worst = n - t;
			t = n;
		}
		if (best < 0 || (long)worst < best) best = (long)worst;
	}
	sched_setaffinity(0, sizeof was, &was);
	return best;
}

static int pid_max(int set)
{
	char b[32] = "";
	int fd = open("/proc/sys/kernel/pid_max", set ? O_WRONLY : O_RDONLY);
	if (fd < 0) return -1;
	int n = set ? (int)write(fd, b, (size_t)snprintf(b, sizeof b, "%d", set)) : (int)read(fd, b, sizeof b - 1);
	close(fd);
	return n > 0 ? atoi(b) : -1;
}

int main(void)
{
	int was = pid_max(0), fails = 0;
	if (was > 32768 && pid_max(32768) < 0) { printf("SKIP: kernel.pid_max is %d and may not be set\nOK\n", was); return 0; }
	long s0 = status_ns(), l0 = list_ns(), g0 = gap_ns();
	uint64_t t = now_ns();
	int prev = 0, n = 0, pid = 0;
	for (; n < 70000; n++, prev = pid) {
		pid = vfork();
		if (pid == 0) _exit(0);
		if (pid < 0) { printf("FAIL: fork %d: %s\n", n, strerror(errno)); return 1; }
		if (waitpid(pid, NULL, 0) != pid) { printf("FAIL: waitpid: %s\n", strerror(errno)); return 1; }
		if (pid < prev) break;
	}
	double forks = (double)(now_ns() - t) / 1e9;
	long s1 = status_ns(), l1 = list_ns(), g1 = gap_ns();
	if (was > 32768) pid_max(was);
	printf("pids from %d to %d again after %d forks in %.1f s\n", prev, pid, n, forks);
	printf("/proc/self/status %ld -> %ld ns, listing /proc %ld -> %ld us, longest gap %ld -> %ld us\n",
	       s0, s1, l0 / 1000, l1 / 1000, g0 / 1000, g1 / 1000);
	if (pid >= prev) { printf("FAIL: the pids never started again\n"); fails++; }
	if (s0 < 0 || l0 < 0) { printf("FAIL: /proc cannot be read\n"); fails++; }
	if (s1 > 2 * s0 + 8000)   { printf("FAIL: /proc/self/status is slower after the pids went round\n"); fails++; }
	if (l1 > 2 * l0 + 200000) { printf("FAIL: listing /proc is slower after the pids went round\n"); fails++; }
	if (g1 > 2 * g0 + 300000) { printf("FAIL: the kernel holds the CPU longer after the pids went round\n"); fails++; }
	printf(fails ? "FAIL\n" : "OK\n");
	return fails != 0;
}
