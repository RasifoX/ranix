/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* semctl GETALL gives the values of the array its id names, as many as that
 * array has, also while arrays come and go: an array of one semaphore fills
 * two bytes of the caller's buffer, never more. Prints OK, or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/sem.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

static volatile int id = -1, stop;

static void *churn(void *p)
{
	(void)p;
	while (!stop) {
		id = semget(IPC_PRIVATE, 1, 0600);
		for (volatile int i = 0; i < 300; i++) {}
		semctl(id, 0, IPC_RMID);
		int big = semget(IPC_PRIVATE, 32, 0600);
		semctl(big, 0, IPC_RMID);
	}
	return NULL;
}

int main(void)
{
	pthread_t t;
	unsigned long over = 0, got = 0;
	time_t end = time(NULL) + 5;
	pthread_create(&t, NULL, churn, NULL);
	while (time(NULL) < end)
		for (int k = 0; k < 1000; k++) {
			unsigned short v[32];
			memset(v, 0xee, sizeof v);
			if (syscall(SYS_semctl, id, 0, GETALL, v)) continue;
			got++;
			for (int i = 1; i < 32; i++) if (v[i] != 0xeeee) { over++; break; }
		}
	stop = 1;
	pthread_join(t, NULL);
	if (!got) printf("FAIL no GETALL succeeded\n");
	else if (over) printf("FAIL %lu of %lu calls wrote past the array\n", over, got);
	else printf("OK\n");
	return !got || over;
}
