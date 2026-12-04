// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* sysinfo's load averages are /proc/loadavg's, in 1/65536ths: Ranix left them
 * 0 (LTP sysinfo01: "loadavg: 0.00 0.00 0.00, expected ~0.12"). Spins until
 * /proc/loadavg's first is at least 0.10 (at most 20 s), then compares. OK. */
#define _GNU_SOURCE
#include <stdio.h>
#include <sys/sysinfo.h>
#include <time.h>

static int proc_load(double l[3])
{
	FILE *f = fopen("/proc/loadavg", "r");
	if (!f) return -1;
	int n = fscanf(f, "%lf %lf %lf", &l[0], &l[1], &l[2]);
	fclose(f);
	return n == 3 ? 0 : -1;
}

int main(void)
{
	double l[3];
	time_t end = time(NULL) + 20;
	volatile unsigned long spin = 0;
	while (proc_load(l) == 0 && l[0] < 0.10 && time(NULL) < end)
		for (int i = 0; i < 1000000; i++) spin++;
	if (proc_load(l)) { puts("FAIL /proc/loadavg"); return 1; }
	if (l[0] < 0.10) { printf("FAIL /proc/loadavg stayed %.2f under a busy loop\n", l[0]); return 1; }
	struct sysinfo si;
	if (sysinfo(&si)) { puts("FAIL sysinfo"); return 1; }
	for (int i = 0; i < 3; i++) {
		double s = si.loads[i] / 65536.0;
		double d = s > l[i] ? s - l[i] : l[i] - s;
		if (d > 0.03 + l[i] / 10) { printf("FAIL sysinfo load %d %.2f, /proc/loadavg %.2f\n", i, s, l[i]); return 1; }
	}
	puts("OK");
	return 0;
}
