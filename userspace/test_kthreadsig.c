/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * A kernel thread takes no signal, as on Linux, where it ignores them all:
 * kill(2), tgkill(2), pidfd_send_signal(2) and a kill of its process group say
 * 0, nothing stays pending on it, it is not stopped, and it goes on sleeping.
 * Needs root. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define PF_KTHREAD_ 0x00200000UL
#define MAXK 512

/* state, group, flags and CPU ticks of pid from /proc/PID/stat; 0 if gone */
static int stat_of(int pid, char *state, long *pgrp, unsigned long *flags, unsigned long *cpu)
{
	char path[64], b[1024];
	snprintf(path, sizeof path, "/proc/%d/stat", pid);
	FILE *f = fopen(path, "r");
	if (!f) return 0;
	size_t n = fread(b, 1, sizeof b - 1, f);
	fclose(f);
	b[n] = 0;
	char *r = strrchr(b, ')');
	unsigned long ut, st;
	if (!r || sscanf(r + 1, " %c %*d %ld %*d %*d %*d %lu %*u %*u %*u %*u %lu %lu", state, pgrp, flags, &ut, &st) != 5) return 0;
	*cpu = ut + st;
	return 1;
}

static unsigned long long pending_of(int pid)
{
	char path[64], l[256];
	unsigned long long v = 0, x;
	snprintf(path, sizeof path, "/proc/%d/status", pid);
	FILE *f = fopen(path, "r");
	while (f && fgets(l, sizeof l, f))
		if (sscanf(l, "SigPnd: %llx", &x) == 1 || sscanf(l, "ShdPnd: %llx", &x) == 1) v |= x;
	if (f) fclose(f);
	return v;
}

int main(void)
{
	static const int sigs[] = { SIGHUP, SIGTERM, SIGKILL, SIGSTOP, SIGUSR1, 40 };
	int k[MAXK], n = 0, bad = 0, me = getpid();
	unsigned long c0[MAXK], fl, c1;
	long pg;
	char st;
	DIR *d = opendir("/proc");
	for (struct dirent *e; d && (e = readdir(d)); ) {
		int pid = atoi(e->d_name);
		if (pid > 1 && pid != me && n < MAXK && stat_of(pid, &st, &pg, &fl, &c0[n]) && (fl & PF_KTHREAD_)) k[n++] = pid;
	}
	if (d) closedir(d);
	if (!n) { puts("FAIL no kernel thread found\nFAIL"); return 1; }
	for (int i = 0; i < n; i++) {
		int fd = (int)syscall(SYS_pidfd_open, k[i], 0);
		for (unsigned s = 0; s < sizeof sigs / sizeof *sigs; s++) {
			if (kill(k[i], sigs[s]) && errno != ESRCH) { printf("FAIL kill(%d, %d): %s\n", k[i], sigs[s], strerror(errno)); bad = 1; }
			if (syscall(SYS_tgkill, k[i], k[i], sigs[s]) && errno != ESRCH) { printf("FAIL tgkill(%d, %d): %s\n", k[i], sigs[s], strerror(errno)); bad = 1; }
			if (fd >= 0 && syscall(SYS_pidfd_send_signal, fd, sigs[s], NULL, 0) && errno != ESRCH) { printf("FAIL pidfd_send_signal(%d, %d): %s\n", k[i], sigs[s], strerror(errno)); bad = 1; }
			if (stat_of(k[i], &st, &pg, &fl, &c1) && pg == k[i]) kill(-k[i], sigs[s]);
		}
		if (fd >= 0) close(fd);
	}
	for (int i = 0; i < n; i++) if (!stat_of(k[i], &st, &pg, &fl, &c0[i])) k[i] = 0;
	struct timespec two = { 2, 0 };
	nanosleep(&two, NULL);
	long hz = sysconf(_SC_CLK_TCK);
	for (int i = 0; i < n; i++) {
		if (!k[i] || !stat_of(k[i], &st, &pg, &fl, &c1)) continue;
		unsigned long long p = pending_of(k[i]);
		if (p) { printf("FAIL kernel thread %d has signals pending: %#llx\n", k[i], p); bad = 1; }
		if (st == 'T') { printf("FAIL kernel thread %d stopped\n", k[i]); bad = 1; }
		if (c1 - c0[i] > (unsigned long)hz / 2) { printf("FAIL kernel thread %d ran %lu of 200 ticks after the signals\n", k[i], c1 - c0[i]); bad = 1; }
	}
	printf("%d kernel threads\n%s\n", n, bad ? "FAIL" : "OK");
	return bad;
}
