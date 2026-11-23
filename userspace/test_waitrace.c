/* SPDX-License-Identifier: EUPL-1.2 */
/* Two threads waiting for the same child: exactly one reaps it, the other gets
 * ECHILD, as in Linux. Both reaped it before: the process was freed twice and
 * the process list looped (CPython's asyncio subprocess tests, whose child
 * watcher threads wait per pid, froze the machine). Also a waitpid(-1) thread
 * against a waitpid(pid) one. Prints OK. */
#include <stdio.h>
#include <errno.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/wait.h>

static pid_t child;
static int any;
static int result[2], err[2];
static pthread_barrier_t go;

static void *waiter(void *x)
{
	int i = (int)(long)x;
	pthread_barrier_wait(&go);
	int st;
	result[i] = waitpid(any && i ? -1 : child, &st, 0);
	err[i] = errno;
	return 0;
}

int main(void)
{
	for (int round = 0; round < 400; round++) {
		any = round & 1;
		child = fork();
		if (child < 0) { printf("FAIL: fork\n"); return 1; }
		if (child == 0) { if (round & 2) usleep(200); _exit(7); }
		pthread_barrier_init(&go, 0, 2);
		pthread_t t[2];
		for (long i = 0; i < 2; i++) pthread_create(&t[i], 0, waiter, (void *)i);
		pthread_join(t[0], 0);
		pthread_join(t[1], 0);
		pthread_barrier_destroy(&go);
		int got = (result[0] == child) + (result[1] == child);
		int lost = (result[0] == -1 && err[0] == ECHILD) + (result[1] == -1 && err[1] == ECHILD);
		if (got != 1 || lost != 1) {
			printf("FAIL: round %d: waiters returned %d (errno %d) and %d (errno %d), child %d\n",
			       round, result[0], err[0], result[1], err[1], child);
			return 1;
		}
	}
	printf("OK\n");
	return 0;
}
