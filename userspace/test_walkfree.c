/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* An inode is freed by one owner. What a path walk found is let go at the end
 * of the call and by the last close of a file made from it, and the filesystem
 * lets go of it when its name is removed; here these come together on several
 * CPUs, for names a filesystem keeps (tmpfs: FIFOs, files, directories,
 * symlinks) and for ones it makes anew for every walk (procfs). A run that ends
 * is a pass. argv[1]: seconds a part (2); argv[2]: the parts, p and t. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PR_RANIX_TEST_HOOK 0x52580020   /* 64: 200 ms at a call's end, between letting an inode go and freeing it */

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static volatile int stop;
static const char *const gen[] = { "/proc/self/status", "/proc/self/stat", "/proc/self/fdinfo", "/proc/self/maps" };

static void *closer(void *a)
{
	(void)a;
	while (!stop) for (int fd = 3; fd < 7; fd++) close(fd);
	return NULL;
}

static void *opener(void *a)
{
	for (long i = (long)a; !stop; i++) { int r = open(gen[i & 3], O_RDONLY); (void)r; }
	return NULL;
}

static int part_proc(double secs)
{
	pthread_t t[4];
	for (int i = 0; i < 4; i++)
		if (pthread_create(&t[i], NULL, i < 2 ? opener : closer, (void *)(long)i)) return 1;
	double end = now() + secs;
	while (now() < end) usleep(10000);
	stop = 1;
	for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
	return 0;
}

static int make(int kind, const char *p)
{
	if (kind == 0) return mkfifo(p, 0644);
	if (kind == 1) { int fd = open(p, O_CREAT | O_EXCL | O_WRONLY, 0644); if (fd < 0) return -1; close(fd); return 0; }
	if (kind == 2) return mkdir(p, 0755);
	return symlink("target", p);
}

/* A maker for each directory, and lookers on all of them: names that change all
 * the time keep the walks out of the dentry cache. */
static int part_tmpfs(const char *dir, double secs)
{
	enum { MAKERS = 3, LOOKERS = 9 };
	pid_t m[MAKERS], l[LOOKERS];
	double end = now() + secs;
	int bad = 0;
	for (int i = 0; i < MAKERS; i++) if (!(m[i] = fork())) {
		char p[128];
		snprintf(p, sizeof p, "%s/x%d", dir, i);
		for (long n = 0; now() < end; n++) {
			int kind = n & 15 ? 0 : (n >> 4) & 3;   /* mostly a FIFO: its pipe is freed with it */
			if (make(kind, p)) { printf("FAIL make kind %d errno=%d\n", kind, errno); fflush(stdout); _exit(1); }
			if (kind == 2 ? rmdir(p) : unlink(p)) { printf("FAIL remove kind %d errno=%d\n", kind, errno); fflush(stdout); _exit(1); }
		}
		_exit(0);
	}
	for (int i = 0; i < LOOKERS; i++) if (!(l[i] = fork())) {
		char p[128];
		struct stat st;
		snprintf(p, sizeof p, "%s/x%d", dir, i % MAKERS);
		/* a test kernel holds some at their call's end, long enough for the name's
		 * inode to go and its memory to be another's */
		if (i >= MAKERS && i % 2) prctl(PR_RANIX_TEST_HOOK, 64, 0, 0, 0);
		for (;;) {
			stat(p, &st);
			lstat(p, &st);
			int fd = i < MAKERS ? open(p, O_RDONLY | O_NONBLOCK) : -1;
			if (fd >= 0) close(fd);
		}
	}
	int st;
	for (int i = 0; i < MAKERS; i++) { waitpid(m[i], &st, 0); bad |= st != 0; }
	for (int i = 0; i < LOOKERS; i++) { kill(l[i], SIGKILL); waitpid(l[i], NULL, 0); }
	return bad;
}

int main(int argc, char **argv)
{
	double secs = argc > 1 && atof(argv[1]) > 0 ? atof(argv[1]) : 2.0;
	const char *part = argc > 2 ? argv[2] : "pt";
	char dir[64];
	int bad = 0;
	if (strchr(part, 'p')) {
		pid_t c = fork();   /* its own descriptors: the closers close all of 3..6 */
		if (!c) { for (int fd = 3; fd < 7; fd++) close(fd); _exit(part_proc(secs)); }
		int st = 0;
		waitpid(c, &st, 0);
		if (st) { printf("FAIL proc part status=%x\n", st); bad = 1; }
	}
	if (strchr(part, 't')) {
		snprintf(dir, sizeof dir, "/tmp/walkfree.%d", (int)getpid());
		if (mkdir(dir, 0755) || mount("tmpfs", dir, "tmpfs", 0, NULL)) { printf("FAIL setup errno=%d\n", errno); return 1; }
		bad |= part_tmpfs(dir, secs);
		umount(dir);
		rmdir(dir);
	}
	puts(bad ? "FAIL" : "OK");
	return bad;
}
