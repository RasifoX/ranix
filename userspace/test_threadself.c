// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* /proc/self names the process and /proc/thread-self the thread, as Linux: in a
 * second thread self reads "PID" (Ranix gave the thread's own tid) and
 * thread-self "PID/task/TID" (Ranix had none; glibc and systemd use it), and
 * thread-self/status shows that thread's Pid line. Both are listed in /proc.
 * OK. */
#define _GNU_SOURCE
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

static char err[256];

static void *run(void *a)
{
	(void)a;
	char b[64] = {0}, want[64];
	long tid = syscall(SYS_gettid);
	if (readlink("/proc/self", b, sizeof b - 1) < 0 || atoi(b) != getpid()) {
		snprintf(err, sizeof err, "FAIL /proc/self in a second thread reads '%s', want %d", b, getpid());
		return NULL;
	}
	memset(b, 0, sizeof b);
	snprintf(want, sizeof want, "%d/task/%ld", getpid(), tid);
	if (readlink("/proc/thread-self", b, sizeof b - 1) < 0 || strcmp(b, want)) {
		snprintf(err, sizeof err, "FAIL /proc/thread-self reads '%s', want '%s'", b, want);
		return NULL;
	}
	FILE *f = fopen("/proc/thread-self/status", "r");
	char l[128];
	long pid = -1;
	while (f && fgets(l, sizeof l, f)) if (sscanf(l, "Pid: %ld", &pid) == 1) break;
	if (f) fclose(f);
	if (pid != tid) snprintf(err, sizeof err, "FAIL /proc/thread-self/status Pid %ld, want %ld", pid, tid);
	return NULL;
}

int main(void)
{
	pthread_t t;
	if (pthread_create(&t, NULL, run, NULL)) { puts("FAIL pthread_create"); return 1; }
	pthread_join(t, NULL);
	if (err[0]) { puts(err); return 1; }
	DIR *d = opendir("/proc");
	struct dirent *e;
	int seen = 0;
	while (d && (e = readdir(d))) seen |= !strcmp(e->d_name, "thread-self");
	if (d) closedir(d);
	if (!seen) { puts("FAIL /proc does not list thread-self"); return 1; }
	puts("OK");
	return 0;
}
