/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The leak scan names a process that only grows (Ranix vm.leak_scan): with a
 * scan a second, a child that takes 3 MB more each second shows VmGrowthScans
 * of 8 or more and VmGrowthKB of 16 MB or more in its /proc status and is named
 * in the kernel log; a child that holds still shows 0 and is not named. Root
 * (it sets the sysctl, and puts 60 back). Prints FAIL lines, then OK or FAIL.
 * Under 512 MB (the 57 MB modem) the steps are 2 MB and the still child holds
 * 1 MB: 3 MB a second plus 8 MB still took 38 MB before the kernel had seen 16 MB
 * of growth, and the test was killed for memory, not the kernel at fault. */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/klog.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static void put(const char *path, const char *v)
{
	FILE *f = fopen(path, "w");
	if (f) { fputs(v, f); fclose(f); }
}

static long status_val(pid_t pid, const char *key)
{
	char path[64], line[256];
	snprintf(path, sizeof path, "/proc/%d/status", (int)pid);
	FILE *f = fopen(path, "r");
	long v = -1;
	while (f && fgets(line, sizeof line, f))
		if (!strncmp(line, key, strlen(key))) v = strtol(line + strlen(key), NULL, 10);
	if (f) fclose(f);
	return v;
}

static long meminfo_mb(void)
{
	FILE *f = fopen("/proc/meminfo", "r");
	char l[128];
	long kb = -1;
	while (f && fgets(l, sizeof l, f))
		if (!strncmp(l, "MemTotal:", 9)) kb = atol(l + 9);
	if (f) fclose(f);
	return kb / 1024;
}

int main(void)
{
	long mem = meminfo_mb();
	int small = (mem > 0 && mem < 512) || getenv("LEAKSCAN_SMALL");   /* the env: that path on a big machine */
	size_t step = (small ? 2u : 3u) << 20, hold = (small ? 1u : 8u) << 20;
	put("/proc/sys/vm/leak_scan", "1");
	pid_t grower = fork();
	if (grower == 0) {
		for (int i = 0; i < 40; i++) {
			char *m = mmap(NULL, step, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			if (m != MAP_FAILED) memset(m, 1, step);   /* touched: it counts */
			sleep(1);
		}
		_exit(0);
	}
	pid_t still = fork();
	if (still == 0) {
		char *m = mmap(NULL, hold, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (m != MAP_FAILED) memset(m, 1, hold);
		for (;;) pause();
	}
	long gs = 0, gk = 0;
	for (int t = 0; t < 30; t++) {
		sleep(1);
		gs = status_val(grower, "VmGrowthScans:");
		gk = status_val(grower, "VmGrowthKB:");
		if (gs >= 8 && gk >= 16384) break;
	}
	long ss = status_val(still, "VmGrowthScans:");
	CHECK(gs >= 8 && gk >= 16384, "grower: VmGrowthScans %ld VmGrowthKB %ld", gs, gk);
	fprintf(stderr, "grower %d scans %ld kb %ld\n", (int)grower, gs, gk);
	CHECK(ss == 0, "a process holding still: VmGrowthScans %ld", ss);
	sleep(2);
	int cap = klogctl(10 /* SYSLOG_ACTION_SIZE_BUFFER */, NULL, 0);   /* all of it: a long run fills it */
	if (cap < (1 << 16)) cap = 1 << 16;
	char *log = malloc((size_t)cap + 1);
	int n = log ? klogctl(3 /* SYSLOG_ACTION_READ_ALL */, log, cap) : 0;
	if (n < 0) n = 0;
	if (log) log[n] = '\0';
	else log = "";
	char want[64], notwant[64];
	snprintf(want, sizeof want, "pid %d (", (int)grower);
	snprintf(notwant, sizeof notwant, "pid %d (", (int)still);
	CHECK(strstr(log, want) && strstr(log, "a leak?"), "the kernel log does not name pid %d", (int)grower);
	CHECK(!strstr(log, notwant), "the kernel log names the still pid %d", (int)still);
	kill(grower, SIGKILL); kill(still, SIGKILL);
	waitpid(grower, NULL, 0); waitpid(still, NULL, 0);
	put("/proc/sys/vm/leak_scan", "60");
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
