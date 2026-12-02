// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* /proc/PID/task/TID is a thread's own dir, as Linux: it has the per-thread
 * files but no task/ of its own. Ranix gave it one, so task/TID/task/TID/...
 * went on without end, and a walk of /proc (LTP proc01) descended until a path
 * overflowed. Checked by lookup and by readdir, for the leader and a second
 * thread. OK. */
#define _GNU_SOURCE
#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static volatile pid_t other;
static void *run(void *a) { other = (pid_t)syscall(SYS_gettid); for (;;) pause(); return a; }

static int check(pid_t tid)
{
	char p[128];
	struct stat st;
	snprintf(p, sizeof p, "/proc/self/task/%d", tid);
	if (stat(p, &st) || !S_ISDIR(st.st_mode)) FAIL("%s is not a directory", p);
	snprintf(p, sizeof p, "/proc/self/task/%d/status", tid);
	if (stat(p, &st)) FAIL("%s missing", p);
	snprintf(p, sizeof p, "/proc/self/task/%d/task", tid);
	if (stat(p, &st) == 0) FAIL("%s exists: a thread's dir has no task/", p);
	snprintf(p, sizeof p, "/proc/self/task/%d", tid);
	DIR *d = opendir(p);
	if (!d) FAIL("opendir %s", p);
	struct dirent *e;
	int has_task = 0, has_status = 0;
	while ((e = readdir(d))) {
		has_task |= !strcmp(e->d_name, "task");
		has_status |= !strcmp(e->d_name, "status");
	}
	closedir(d);
	if (has_task) FAIL("readdir of %s lists task", p);
	if (!has_status) FAIL("readdir of %s does not list status", p);
	return 0;
}

int main(void)
{
	pthread_t th;
	if (pthread_create(&th, NULL, run, NULL)) FAIL("pthread_create");
	while (!other) usleep(1000);
	struct stat st;
	if (stat("/proc/self/task", &st) || !S_ISDIR(st.st_mode)) FAIL("/proc/self/task missing");
	if (check(getpid()) || check(other)) return 1;
	puts("OK");
	return 0;
}
