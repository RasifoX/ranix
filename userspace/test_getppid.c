/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* getppid: the parent as the caller's own pid namespace numbers it, for a child, a thread,
 * a sibling made with CLONE_PARENT, an orphan its heir has taken, the first task of a pid
 * namespace and its children; and siblings and threads made while the parent ends. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL: " __VA_ARGS__); printf("\n"); exit(1); } while (0)
static volatile int *say;   /* shared: what the tasks below saw */

static void *thread_asks(void *a) { *(int *)a = getppid(); return NULL; }
static int wait_for(volatile int *w)
{
	for (int i = 0; i < 5000 && !*w; i++) usleep(1000);
	return *w;
}
static long clone_raw(unsigned long flags) { return syscall(SYS_clone, flags | SIGCHLD, 0, 0, 0, 0); }

static void plain(void)
{
	int me = getpid(), st;
	pid_t c = fork();
	if (!c) {
		int seen = -1;
		pthread_t t;
		if (getppid() != me) _exit(1);
		if (pthread_create(&t, NULL, thread_asks, &seen)) _exit(2);
		pthread_join(t, NULL);
		if (seen != me) _exit(3);
		pid_t s = clone_raw(CLONE_PARENT);
		if (!s) { say[0] = getppid(); _exit(0); }
		if (s < 0) _exit(4);
		say[1] = s;
		_exit(0);
	}
	if (waitpid(c, &st, 0) != c || st) FAIL("a child or its thread: status %x", st);
	if (waitpid(say[1], &st, 0) != say[1] || st) FAIL("the sibling is not ours: %d", errno);
	if (say[0] != me) FAIL("the sibling's parent is %d, want %d", say[0], me);
}

/* the parent ends while its child makes a sibling and threads; all find the heir */
static void orphans(void)
{
	int me = getpid();
	prctl(PR_SET_CHILD_SUBREAPER, 1);
	for (int round = 0; round < 200; round++) {
		say[2] = say[3] = say[4] = 0;
		pid_t c = fork();
		if (!c) {
			if (!fork()) {
				int seen = 0;
				pthread_t t;
				say[2] = 1;
				pid_t s = clone_raw(CLONE_PARENT);
				if (!s) { for (int i = 0; i < 5000 && getppid() != me; i++) usleep(200); say[3] = getppid(); _exit(0); }
				for (int i = 0; i < 5000 && getppid() != me; i++) {
					pthread_create(&t, NULL, thread_asks, &seen);
					pthread_join(t, NULL);
				}
				pthread_create(&t, NULL, thread_asks, &seen);
				pthread_join(t, NULL);
				say[4] = seen;
				_exit(0);
			}
			while (!say[2]) ;
			for (volatile int i = 0; i < round * 50; i++) ;
			_exit(0);
		}
		int n = 0;
		while (waitpid(-1, NULL, 0) > 0) n++;
		if (n != 3) FAIL("round %d: %d children to wait for, want 3", round, n);
		if (say[3] != me || say[4] != me) FAIL("round %d: orphans see %d and %d, want %d", round, say[3], say[4], me);
	}
	prctl(PR_SET_CHILD_SUBREAPER, 0);
}

static void namespaces(void)
{
	int st;
	say[5] = say[6] = say[7] = 0;
	pid_t c = clone_raw(CLONE_NEWPID);
	if (c < 0) { printf("skip: no pid namespace (%d)\n", errno); return; }
	if (!c) {
		if (getppid() != 0 || getpid() != 1) _exit(1);
		pid_t k = fork();
		if (!k) {
			if (getppid() != 1) _exit(1);
			if (!fork()) {
				if (getppid() != 2) _exit(1);
				say[5] = 1;
				for (int i = 0; i < 5000 && getppid() != 1; i++) usleep(1000);
				say[6] = getppid();
				_exit(0);
			}
			_exit(wait_for(&say[5]) ? 0 : 2);
		}
		if (waitpid(k, &st, 0) != k || st) _exit(3);
		_exit(wait(&st) > 0 && !st ? 0 : 4);
	}
	if (waitpid(c, &st, 0) != c || st) FAIL("in a pid namespace: status %x", st);
	if (say[6] != 1) FAIL("an orphan there has parent %d, want 1", say[6]);
	pid_t u = fork();
	if (!u) {   /* the child of one that unshared does not see it either */
		if (unshare(CLONE_NEWPID)) _exit(1);
		pid_t k = fork();
		if (!k) _exit(getppid() == 0 && getpid() == 1 ? 0 : 1);
		_exit(waitpid(k, &st, 0) == k && !st ? 0 : 2);
	}
	if (waitpid(u, &st, 0) != u || st) FAIL("after unshare: status %x", st);
}

int main(void)
{
	say = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (say == MAP_FAILED) FAIL("mmap");
	plain();
	orphans();
	namespaces();
	printf("OK\n");
	return 0;
}
