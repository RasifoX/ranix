/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /proc/loadavg's last two fields, as Linux's: "running/total last". total is
 * the tasks that exist (threads included), last the pid handed out last as the
 * reader's pid namespace numbers it. Ranix printed the pid table's size as the
 * total ("1/1011" on a machine with ~150 tasks) and the reader's own pid as
 * the last. Checks: after 200 short-lived children the total still matches the
 * threads /proc lists; three new threads raise it by three; a child's pid is
 * the last one; inside a new pid namespace the last is that namespace's
 * number; eight spinning children are eight running. Prints OK. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

static int fail;
static void check(const char *n, int ok)
{
	if (!ok) { printf("  FAIL: %s\n", n); fail = 1; }
}

static int loadavg(int *running, int *total, int *last)
{
	FILE *f = fopen("/proc/loadavg", "r");
	if (!f) return -1;
	double a, b, c;
	int n = fscanf(f, "%lf %lf %lf %d/%d %d", &a, &b, &c, running, total, last);
	fclose(f);
	return n == 6 ? 0 : -1;
}

static int count_threads(void)
{
	DIR *d = opendir("/proc");
	if (!d) return -1;
	int n = 0;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
		char p[64];
		snprintf(p, sizeof p, "/proc/%s/task", e->d_name);
		DIR *t = opendir(p);
		if (!t) continue;
		struct dirent *te;
		while ((te = readdir(t))) if (te->d_name[0] >= '1' && te->d_name[0] <= '9') n++;
		closedir(t);
	}
	closedir(d);
	return n;
}

static volatile int stop_threads;
static void *idle_thread(void *a) { (void)a; while (!stop_threads) usleep(10000); return NULL; }

static void check_total(void)
{
	for (int i = 0; i < 200; i++) {
		pid_t c = fork();
		if (c == 0) _exit(0);
		if (c > 0) waitpid(c, NULL, 0);
	}
	int r, t, l, best = 1 << 30, cnt = 0;
	for (int k = 0; k < 5 && best; k++) {   /* other tasks may come and go between the two reads */
		cnt = count_threads();
		if (loadavg(&r, &t, &l)) { check("read", 0); return; }
		int d = abs(t - cnt);
		if (d < best) best = d;
	}
	int tol = cnt / 20 > 5 ? cnt / 20 : 5;
	if (best > tol) printf("  total %d, /proc lists %d threads\n", t, cnt);
	check("total is the tasks that exist", best <= tol);

	int r0, t0, l0, r1, t1, l1;
	pthread_t th[3];
	loadavg(&r0, &t0, &l0);
	for (int i = 0; i < 3; i++) pthread_create(&th[i], NULL, idle_thread, NULL);
	loadavg(&r1, &t1, &l1);
	stop_threads = 1;
	for (int i = 0; i < 3; i++) pthread_join(th[i], NULL);
	if (t1 - t0 < 3 || t1 - t0 > 3 + tol) printf("  total %d before three threads, %d after\n", t0, t1);
	check("threads count", t1 - t0 >= 3 && t1 - t0 <= 3 + tol);
}

static void check_last(void)
{
	pid_t c = fork();
	if (c == 0) { pause(); _exit(0); }
	int r, t, l;
	loadavg(&r, &t, &l);
	kill(c, SIGKILL);
	waitpid(c, NULL, 0);
	if (l < c || l > c + 20) printf("  last %d, child %d\n", l, c);
	check("last pid is the newest child", l >= c && l <= c + 20);
}

/* in a new pid namespace: its init forks once, so the last there is 2 */
static void check_pidns(void)
{
	if (unshare(CLONE_NEWPID)) {
		if (errno == EPERM) { printf("  (pid namespace: not root, skipped)\n"); return; }
		check("unshare(CLONE_NEWPID)", 0);
		return;
	}
	pid_t init = fork();
	if (init == 0) {
		pid_t g = fork();
		if (g == 0) _exit(0);
		waitpid(g, NULL, 0);
		int r, t, l;
		if (loadavg(&r, &t, &l)) _exit(3);
		if (l != 2) printf("  last in the new namespace %d, want 2\n", l);
		_exit(l == 2 ? 0 : 1);
	}
	int st = 0;
	waitpid(init, &st, 0);
	check("last pid in a pid namespace", WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

static void check_running(void)
{
	pid_t k[8];
	for (int i = 0; i < 8; i++) {
		k[i] = fork();
		if (k[i] == 0) { alarm(10); for (volatile unsigned long x = 0;; x++) ; }
	}
	int best = 0, r, t, l;
	for (int i = 0; i < 50 && best < 8; i++) {
		usleep(20000);
		if (loadavg(&r, &t, &l) == 0 && r > best) best = r;
	}
	for (int i = 0; i < 8; i++) { kill(k[i], SIGKILL); waitpid(k[i], NULL, 0); }
	if (best < 8) printf("  running at most %d with 8 spinning children\n", best);
	check("running counts every runnable task", best >= 8);
}

int main(void)
{
	check_total();
	check_last();
	check_running();
	check_pidns();   /* last: the caller's later children would be in the new namespace */
	puts(fail ? "FAIL" : "OK");
	return fail;
}
