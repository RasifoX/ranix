/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* fcntl record locks are the process's, whichever thread took them: another
 * thread of the same process takes an overlapping lock freely, a thread that
 * exits leaves them in place, and another process still sees the conflict.
 * SQLite works from worker threads; per-thread ownership gave VS Code
 * "SQLITE_BUSY: database is locked" against itself.
 * Any close of the file ends them, also one that comes while another thread is
 * taking the lock through that descriptor, and the close exec does. So does the
 * end of the process, with all its threads at once. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>

static int fd;

static int lk(int f, int type)
{
	struct flock l = {0};
	l.l_type = type; l.l_whence = SEEK_SET; l.l_start = 0; l.l_len = 100;
	return fcntl(f, F_SETLK, &l);
}

static void *th(void *a)
{
	(void)a;
	return (void *)(long)lk(fd, F_WRLCK);
}

static int other_process_blocked(const char *path)
{
	pid_t c = fork();
	if (c == 0) {
		int f = open(path, O_RDWR);
		_exit(lk(f, F_WRLCK) == -1 ? 0 : 1);
	}
	int st;
	waitpid(c, &st, 0);
	return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

/* does the process hold a lock on the file? asked for the open file p, which is another owner */
static int held(int p)
{
	struct flock l = {0};
	l.l_type = F_WRLCK; l.l_whence = SEEK_SET;
	return fcntl(p, F_OFD_GETLK, &l) == 0 && l.l_type != F_UNLCK;
}

/* The two meet in user space, a little later each round: a wakeup would hide the race. */
static volatile int turn, done;
static void *closer(void *a)
{
	(void)a;
	int alone = sysconf(_SC_NPROCESSORS_ONLN) < 2;
	for (int i = 1; i <= 20000; i++) {
		while (__atomic_load_n(&turn, __ATOMIC_ACQUIRE) != i)
			if (alone) sched_yield();
		close(fd);
		__atomic_store_n(&done, i, __ATOMIC_RELEASE);
	}
	return NULL;
}

static int close_race(const char *path)
{
	int p = open(path, O_RDWR), left = 0;
	pthread_t t;
	pthread_create(&t, NULL, closer, NULL);
	for (int i = 1; i <= 20000; i++) {
		fd = open(path, O_RDWR);
		__atomic_store_n(&turn, i, __ATOMIC_RELEASE);
		for (volatile int d = i % 400; d > 0; d--) ;
		lk(fd, F_WRLCK);
		while (__atomic_load_n(&done, __ATOMIC_ACQUIRE) != i) sched_yield();
		if (held(p)) { left++; lk(p, F_UNLCK); }
	}
	pthread_join(t, NULL);
	close(p);
	return left;
}

static void *sleeper(void *a) { (void)a; for (;;) pause(); return NULL; }

/* n more threads, a lock, and the end: is it still held when the process has been waited for? */
static int left_by_exit(const char *path, int p, int n)
{
	int left = 0;
	for (int i = 0; i < 50; i++) {
		pid_t c = fork();
		if (c == 0) {
			pthread_t t;
			int f = open(path, O_RDWR);
			for (int k = 0; k < n; k++) pthread_create(&t, NULL, sleeper, NULL);
			_exit(lk(f, F_WRLCK) != 0);
		}
		int st;
		if (waitpid(c, &st, 0) != c || st != 0) return left ? left : -1;   /* one left behind keeps the next child out */
		left += held(p);
	}
	return left;
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "after-exec")) {
		printf(held(atoi(argv[2])) ? "FAIL a lock outlived the close at exec\n" : "OK\n");
		return 0;
	}
	char path[] = "/tmp/lockthreadXXXXXX";
	fd = mkstemp(path);
	if (fd < 0) { printf("FAIL mkstemp\n"); return 0; }
	if (lk(fd, F_WRLCK) != 0) { printf("FAIL main lock\n"); return 0; }
	pthread_t t;
	void *r;
	pthread_create(&t, NULL, th, NULL);
	pthread_join(t, &r);
	if ((long)r != 0) { printf("FAIL thread blocked by own process\n"); unlink(path); return 0; }
	if (!other_process_blocked(path)) { printf("FAIL other process got the lock after thread exit\n"); unlink(path); return 0; }
	close(fd);
	int left = close_race(path), p = open(path, O_RDWR);
	int one = left_by_exit(path, p, 0), four = left_by_exit(path, p, 3);
	fd = open(path, O_RDWR | O_CLOEXEC);
	unlink(path);
	if (left) { printf("FAIL %d of 20000 locks outlived the close of their descriptor\n", left); return 0; }
	if (one || four) { printf("FAIL locks that outlived their process: %d of one thread, %d of four\n", one, four); return 0; }
	if (lk(fd, F_WRLCK) != 0 || !held(p)) { printf("FAIL lock before exec\n"); return 0; }
	char n[12];
	snprintf(n, sizeof n, "%d", p);
	execl("/proc/self/exe", argv[0], "after-exec", n, (char *)NULL);
	printf("FAIL exec\n");
	return 0;
}
