/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Lists of tasks (/proc, cgroup.procs, /proc/PID/task) read while tasks come and
 * go: a task that is there all along is in every one, and none is there twice. */
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int bad;
#define CHECK(c, ...) do { if (!(c) && bad++ < 5) { printf("FAIL: " __VA_ARGS__); printf("\n"); } } while (0)
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void *nothing(void *a) { return a; }

static void churn(double end)
{
	while (now() < end) {
		pid_t p = fork();
		if (!p) { pthread_t t; if (!pthread_create(&t, NULL, nothing, NULL)) pthread_join(t, NULL); _exit(0); }
		if (p > 0) waitpid(p, NULL, 0);
	}
	_exit(0);
}

/* how often want is in directory path */
static int in_dir(const char *path, int want)
{
	DIR *d = opendir(path);
	int n = 0;
	if (!d) return -1;
	for (struct dirent *e; (e = readdir(d)); ) if (atoi(e->d_name) == want) n++;
	closedir(d);
	return n;
}

static int in_file(const char *path, int want)
{
	static char b[1 << 17];
	int fd = open(path, O_RDONLY), n = 0;
	if (fd < 0) return -1;
	ssize_t len = 0, r;
	while ((r = read(fd, b + len, sizeof b - 1 - (size_t)len)) > 0) len += r;
	close(fd);
	b[len] = 0;
	for (char *p = strtok(b, "\n"); p; p = strtok(NULL, "\n")) if (atoi(p) == want) n++;
	return n;
}

int main(void)
{
	const char *cg = access("/sys/fs/cgroup/cgroup.procs", R_OK) == 0 ? "/sys/fs/cgroup" : "/tmp/twcg";
	if (cg[1] == 't') { mkdir(cg, 0755); if (mount("c", cg, "cgroup2", 0, NULL)) { printf("SKIP: no cgroup2\n"); return 0; } }
	char procs[64];
	snprintf(procs, sizeof procs, "%s/cgroup.procs", cg);
	int where = in_file(procs, getpid());
	double end = now() + 4;
	pid_t kid[12];
	fflush(stdout);
	for (int i = 0; i < 6; i++) if (!(kid[i] = fork())) churn(end);
	for (int i = 6; i < 12; i++) if (!(kid[i] = fork())) {
		long rounds = 0;
		int me = getpid();
		for (; now() < end; rounds++) {
			CHECK(in_dir("/proc", me) == 1, "/proc does not show me once");
			CHECK(in_dir("/proc/self/task", me) == 1, "/proc/self/task does not show me once");
			if (where == 1) CHECK(in_file(procs, me) == 1, "cgroup.procs does not show me once");
		}
		CHECK(rounds > 3, "only %ld rounds", rounds);
		fflush(stdout);
		_exit(bad != 0);
	}
	for (int i = 0; i < 12; i++) { int st = 0; waitpid(kid[i], &st, 0); if (st) bad = 1; }
	if (cg[1] == 't') { umount(cg); rmdir(cg); }
	printf(bad ? "FAIL\n" : "OK\n");
	return bad != 0;
}
