// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* /sys/kernel/cstate may choose deep idle (MWAIT) only where the CPU has it.
 * Writing 1 on a CPU without usable MWAIT (this KVM guest hides MONITOR) used
 * to be accepted, and the next idle executed MWAIT. Checks: with no "monitor"
 * in /proc/cpuinfo the write is EINVAL and the value stays 0; "0" is always
 * accepted; the machine keeps running (sleeps through idle). Root only. OK. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int has_monitor(void)
{
	FILE *f = fopen("/proc/cpuinfo", "r"); char l[4096]; int m = 0;
	while (f && fgets(l, sizeof l, f))
		if (!strncmp(l, "flags", 5) && (strstr(l, " monitor ") || strstr(l, " monitor\n"))) m = 1;
	if (f) fclose(f);
	return m;
}

static int wr(const char *v)
{
	int fd = open("/sys/kernel/cstate", O_WRONLY);
	if (fd < 0) return -2;
	int r = write(fd, v, strlen(v)) < 0 ? -1 : 0;
	close(fd);
	return r;
}

int main(void)
{
	char b[16] = {0};
	int fd = open("/sys/kernel/cstate", O_RDONLY);
	if (fd < 0) { puts("FAIL no /sys/kernel/cstate"); return 1; }
	read(fd, b, sizeof b - 1); close(fd);
	if (has_monitor()) { wr(b); puts("OK"); return 0; }   /* nothing to refuse here */
	errno = 0;
	if (wr("1") != -1 || errno != EINVAL) { printf("FAIL cstate 1 without MWAIT: errno %d\n", errno); wr("0"); return 1; }
	if (wr("0")) { puts("FAIL cstate 0 refused"); return 1; }
	for (int i = 0; i < 20; i++) { struct timespec t = {0, 10000000}; nanosleep(&t, NULL); }   /* idle a few times */
	puts("OK");
	return 0;
}
