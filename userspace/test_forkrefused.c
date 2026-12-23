/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A clone() that is refused takes nothing from its caller: what the child would have
 * shared (descriptors, memory, the SEM_UNDO list) stays whole and in use. Refused by
 * pids.max, the last check of all, when the child already has its shares. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ipc.h>
#include <sys/mount.h>
#include <sys/sem.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL " __VA_ARGS__); printf(" (errno %d)\n", errno); fflush(stdout); } } while (0)

static int put(const char *dir, const char *file, const char *v)
{
	char p[300];
	snprintf(p, sizeof p, "%s/%s", dir, file);
	int fd = open(p, O_WRONLY);
	if (fd < 0) return -1;
	int r = write(fd, v, strlen(v)) == (ssize_t)strlen(v) ? 0 : -1;
	close(fd);
	return r;
}

/* the cgroup tree, at a place of this test's own */
static const char *tree(void)
{
	static char own[] = "/tmp/forkrefusedXXXXXX";
	if (!mkdtemp(own)) return NULL;
	if (mount("none", own, "cgroup2", 0, NULL) == 0) return own;
	rmdir(own);
	return NULL;
}

static void *idle(void *a) { return a; }

/* The descriptors of the caller after n refused clones with these flags */
static void refused(const char *what, unsigned long flags, int n)
{
	int p[2], extra[8];
	char c = 0;
	if (pipe(p)) { CHECK(0, "%s: pipe", what); return; }
	for (int i = 0; i < 8; i++) extra[i] = open("/dev/null", O_RDWR);
	int bad = 0, made = 0;
	for (int i = 0; i < n && !bad; i++) {
		static char stack[65536] __attribute__((aligned(16)));
		long r = syscall(SYS_clone, flags, flags & CLONE_VM ? stack + sizeof stack : NULL, 0, 0, 0);
		if (r == 0) _exit(0);
		if (r > 0) { made++; waitpid((pid_t)r, NULL, __WALL); continue; }
		if (errno != EAGAIN) { CHECK(0, "%s: refused with another error", what); break; }
		/* the numbers are open, the files behind them work */
		bad = write(p[1], "x", 1) != 1 || read(p[0], &c, 1) != 1 || c != 'x';
		for (int k = 0; k < 8 && !bad; k++) bad = write(extra[k], "y", 1) != 1;
		/* and a new one is a new one */
		int fd = open("/dev/zero", O_RDONLY);
		if (fd < 0 || read(fd, &c, 1) != 1 || c) bad = 1;
		c = 'x';
		if (fd >= 0) close(fd);
	}
	CHECK(!made, "%s: %d clones past pids.max", what, made);
	CHECK(!bad, "%s: the caller's descriptors are gone", what);
	for (int i = 0; i < 8; i++) if (close(extra[i])) { CHECK(0, "%s: close", what); break; }
	close(p[0]);
	close(p[1]);
}

static int inside(int sem)
{
	refused("CLONE_FILES", CLONE_FILES | SIGCHLD, 50);
	refused("nothing shared", SIGCHLD, 50);
	refused("CLONE_FILES|FS|SYSVSEM", CLONE_FILES | CLONE_FS | CLONE_SYSVSEM | SIGCHLD, 50);
	refused("CLONE_FILES|VM", CLONE_FILES | CLONE_VM | SIGCHLD, 50);
	refused("CLONE_FILES|VM|SIGHAND", CLONE_FILES | CLONE_VM | CLONE_SIGHAND | SIGCHLD, 50);
	/* a thread that never started has no hold on the group's SEM_UNDO list: it is
	 * applied when this process ends */
	struct sembuf up = { 0, 1, SEM_UNDO };
	CHECK(semop(sem, &up, 1) == 0, "semop");
	for (int i = 0; i < 10; i++) {
		pthread_t t;
		int e = pthread_create(&t, NULL, idle, NULL);
		CHECK(e == EAGAIN, "a thread past pids.max: %d", e);
		if (!e) pthread_join(t, NULL);
	}
	fflush(stdout);
	return fails != 0;
}

int main(void)
{
	const char *t = tree();
	if (!t) { puts("SKIP no cgroup tree"); return 0; }
	char cg[200];
	snprintf(cg, sizeof cg, "%s/forkrefused%d", t, (int)getpid());
	put(t, "cgroup.subtree_control", "+pids");
	if (mkdir(cg, 0755)) { printf("FAIL mkdir %s (errno %d)\n", cg, errno); return 1; }
	CHECK(put(cg, "pids.max", "1") == 0, "pids.max");
	int sem = semget(IPC_PRIVATE, 1, 0600);
	CHECK(sem >= 0, "semget");
	pid_t p = fork();
	if (p == 0) {
		if (put(cg, "cgroup.procs", "0")) { printf("FAIL cgroup.procs (errno %d)\n", errno); fflush(stdout); _exit(2); }
		_exit(inside(sem));
	}
	int st = -1;
	waitpid(p, &st, 0);
	CHECK(st == 0, "the refused one ended with %x", st);
	int v = semctl(sem, 0, GETVAL);
	CHECK(v == 0, "SEM_UNDO was not applied: %d", v);
	semctl(sem, 0, IPC_RMID);
	for (int i = 0; i < 50 && rmdir(cg); i++) usleep(20000);
	umount(t);
	rmdir(t);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
