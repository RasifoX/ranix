/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Secondary CPU bring-up: the CPUs the kernel calls online are exactly the ones
 * it counted at boot, each of them runs a task pinned to it, and a CPU the boot
 * CPU gave up on (it started too late) stays out and leaves no trace in the
 * lock code ("unlock without a lock", a CPU with a bad id).
 *
 * Boot with smp.ap_wait_ms=0 (the boot CPU gives each secondary up at once
 * unless it has already taken its start token) to make secondaries late: any
 * mix of up and left out must then hold the same rules. The online list must
 * be exactly the CPUs counted, numbered without a gap: a late one that went on
 * running would show up in it, or in the lock code. Without the option the test
 * checks the normal boot the same way. On a kernel without the boot line
 * "smp: N/M cpus online" (Linux) only the per-CPU run check is made. */
#define _GNU_SOURCE
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/klog.h>
#include <sys/wait.h>

static int fails;
#define FAIL(...) do { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } while (0)

/* "0-3,5" -> bitmap; returns the count */
static int parse_list(const char *s, unsigned char *set, int max)
{
	int n = 0;
	while (*s && *s != '\n') {
		char *e;
		long a = strtol(s, &e, 10), b = a;
		if (e == s) break;
		if (*e == '-') b = strtol(e + 1, &e, 10);
		for (long i = a; i <= b && i < max; i++)
			if (i >= 0 && !set[i]) { set[i] = 1; n++; }
		s = *e == ',' ? e + 1 : e;
	}
	return n;
}

static int read_file(const char *p, char *buf, size_t n)
{
	FILE *f = fopen(p, "r");
	if (!f) return -1;
	size_t r = fread(buf, 1, n - 1, f);
	buf[r] = 0;
	fclose(f);
	return (int)r;
}

/* a child pinned to cpu must find itself running there */
static int runs_on(int cpu)
{
	pid_t p = fork();
	if (p == 0) {
		cpu_set_t s;
		CPU_ZERO(&s);
		CPU_SET(cpu, &s);
		if (sched_setaffinity(0, sizeof(s), &s)) _exit(2);
		for (int i = 0; i < 1000; i++) {
			if (sched_getcpu() != cpu) _exit(3);
			sched_yield();
		}
		_exit(0);
	}
	int st = 0;
	if (p < 0 || waitpid(p, &st, 0) != p) return 0;
	return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

int main(void)
{
	enum { MAXC = 1024 };
	static unsigned char online[MAXC];
	static char buf[1 << 20];
	char line[4096];

	if (read_file("/sys/devices/system/cpu/online", line, sizeof(line)) <= 0) {
		printf("FAIL: no /sys/devices/system/cpu/online\n");
		return 1;
	}
	int non = parse_list(line, online, MAXC);
	if (non < 1 || !online[0]) FAIL("online list '%s' lacks cpu 0", line);

	for (int c = 0; c < MAXC; c++)
		if (online[c] && !runs_on(c)) FAIL("cpu%d is online but a task pinned there does not run there", c);

	int n = klogctl(3, buf, sizeof(buf) - 1);   /* SYSLOG_ACTION_READ_ALL */
	if (n < 0) {
		printf("no kernel log: run check only\n%s\n", fails ? "FAIL" : "OK");
		return fails != 0;
	}
	buf[n] = 0;

	int up = -1, total = -1, left = 0;
	for (char *l = buf; l && *l; ) {
		char *e = strchr(l, '\n');
		if (e) *e = 0;
		const char *m;
		if ((m = strstr(l, "smp: ")) && sscanf(m, "smp: %d/%d cpus online", &up, &total) == 2)
			;
		if ((m = strstr(l, "smp: cpu")) && (strstr(m, "left out") || strstr(m, "timed out")))
			left++;   /* "cpu slot N ... left out"; "cpuN timed out" before 0.9.5 */
		if (strstr(l, "unlock without a lock") || strstr(l, "spinlock deadlock") ||
		    strstr(l, "held by cpu-1"))
			FAIL("lock trouble in the kernel log: %s", l);
		l = e ? e + 1 : NULL;
	}

	if (up < 0) {
		printf("no smp boot line: run check only\n%s\n", fails ? "FAIL" : "OK");
		return fails != 0;
	}
	if (up != non) FAIL("boot counted %d cpus, online lists %d", up, non);
	if (up + left != total) FAIL("%d up + %d left out != %d present", up, left, total);
	for (int c = 0; c < up && c < MAXC; c++)
		if (!online[c]) FAIL("cpu ids have a gap: cpu%d is not online but %d are", c, up);

	printf("%d/%d up, %d left out\n%s\n", up, total, left, fails ? "FAIL" : "OK");
	return fails != 0;
}
