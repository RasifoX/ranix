// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* SysV semaphores' SEM_UNDO, as Linux: what a process did with SEM_UNDO is
 * undone when it exits, killed or not (Ranix kept nothing: a child's +3 stayed,
 * and a process killed holding a semaphore left it taken for good). SETVAL
 * clears the adjustment; the undo is clamped to 0..32767; threads share one
 * list, applied when the process ends, not when a thread does; a fork does not
 * inherit it; unshare(CLONE_SYSVSEM) applies it at once. More ops in one call
 * than SEMOPM is E2BIG (Ranix: EINVAL, LTP semop02). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <sys/ipc.h>
#include <sys/sem.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); semctl(id, 0, IPC_RMID); return 1; } while (0)

static int id;
static int op(int n, int flg) { struct sembuf b = { 0, (short)n, (short)flg }; return semop(id, &b, 1); }
static int val(void) { return semctl(id, 0, GETVAL); }
static void setv(int v) { semctl(id, 0, SETVAL, v); }
static int child(int (*fn)(void)) { pid_t p = fork(); if (!p) _exit(fn()); int st; waitpid(p, &st, 0); return WIFEXITED(st) ? WEXITSTATUS(st) : 100 + WTERMSIG(st); }

static int up3(void) { return op(3, SEM_UNDO) ? 1 : 0; }
static int clampme(void) { return op(-1, SEM_UNDO) ? 1 : 0; }
static void *th(void *a) { (void)a; op(1, SEM_UNDO); return NULL; }
static int threads(void)
{
	pthread_t t;
	if (pthread_create(&t, NULL, th, NULL)) return 2;
	pthread_join(t, NULL);
	return val() == 1 ? 0 : 3;   /* the thread is gone, the process is not: still 1 */
}
static int nofork(void)
{
	if (op(2, SEM_UNDO)) return 1;
	pid_t p = fork();
	if (!p) _exit(0);
	waitpid(p, NULL, 0);
	return val() == 2 ? 0 : 4;   /* the child had no list to apply */
}
static int unsh(void)
{
	if (op(4, SEM_UNDO)) return 1;
	if (unshare(CLONE_SYSVSEM)) return 5;
	return val() == 0 ? 0 : 6;
}

int main(void)
{
	id = semget(IPC_PRIVATE, 1, 0600);
	if (id < 0) { printf("FAIL semget: %d\n", errno); return 1; }
	int r;
	setv(0);
	if ((r = child(up3)) || val() != 0) FAIL("a child's SEM_UNDO +3 left %d after its exit (status %d), want 0", val(), r);
	/* killed holding it */
	setv(5);
	int pp[2];
	if (pipe(pp)) FAIL("pipe");
	pid_t k = fork();
	if (!k) { op(-1, SEM_UNDO); char c = 1; if (write(pp[1], &c, 1) < 0) {} pause(); _exit(0); }
	char c;
	if (read(pp[0], &c, 1) != 1) FAIL("read");
	if (val() != 4) FAIL("the child did not take one (%d)", val());
	kill(k, SIGKILL);
	waitpid(k, NULL, 0);
	if (val() != 5) FAIL("a child killed holding the semaphore left %d, want 5", val());
	/* SETVAL clears the adjustment */
	k = fork();
	if (!k) { op(2, SEM_UNDO); char d = 1; if (write(pp[1], &d, 1) < 0) {} pause(); _exit(0); }
	if (read(pp[0], &c, 1) != 1) FAIL("read");
	setv(7);
	kill(k, SIGKILL);
	waitpid(k, NULL, 0);
	if (val() != 7) FAIL("after SETVAL 7 the child's undo still applied: %d", val());
	/* clamped at 32767 */
	setv(1);
	k = fork();
	if (!k) { op(-1, SEM_UNDO); char d = 1; if (write(pp[1], &d, 1) < 0) {} pause(); _exit(0); }
	if (read(pp[0], &c, 1) != 1) FAIL("read");
	if (op(32767, 0)) FAIL("raising to 32767: %d", errno);
	kill(k, SIGKILL);
	waitpid(k, NULL, 0);
	if (val() != 32767) FAIL("the undo past 32767 left %d, want 32767 (clamped)", val());
	(void)clampme;
	/* threads share the list; it applies when the process ends */
	setv(0);
	if ((r = child(threads))) FAIL("threads: status %d (3: a thread's exit applied the group's undo)", r);
	if (val() != 0) FAIL("after the process with the thread ended: %d, want 0", val());
	/* a fork does not inherit it */
	setv(0);
	if ((r = child(nofork))) FAIL("fork: status %d (4: the forked child applied its parent's undo)", r);
	if (val() != 0) FAIL("after the parent ended: %d, want 0", val());
	/* unshare(CLONE_SYSVSEM) applies it now */
	setv(0);
	if ((r = child(unsh))) FAIL("unshare(CLONE_SYSVSEM): status %d (6: not applied)", r);
	if (val() != 0) FAIL("after unshare and exit: %d, want 0", val());
	static struct sembuf many[1000];
	errno = 0;
	if (semop(id, many, 1000) != -1 || errno != E2BIG) FAIL("semop with 1000 ops: errno %d, want E2BIG", errno);
	semctl(id, 0, IPC_RMID);
	puts("OK");
	return 0;
}
