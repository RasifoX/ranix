/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* SysV shared memory ids as Linux makes them: a slot and a sequence number,
 * so a removed segment's id names nothing even when its slot is reused. The id
 * was the bare slot: LTP shm_test's threads each made, attached and removed an
 * IPC_PRIVATE segment, got the same id 0, and removed each other's ("faild to
 * rm id"). Checked: a new segment after a removal has another id; the old id
 * is EINVAL for IPC_STAT, IPC_RMID and shmat; SHM_STAT on the slot gives the
 * new id; /proc/sysvipc/shm shows the id the calls take; and 4 threads making
 * and removing segments 500 times each never touch one another's.
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <unistd.h>

static int fails;
static volatile int thread_fails;

static void *worker(void *arg)
{
	(void)arg;
	for (int i = 0; i < 500; i++) {
		int id = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
		if (id < 0) { __atomic_add_fetch(&thread_fails, 1, __ATOMIC_RELAXED); continue; }
		char *p = shmat(id, NULL, 0);
		if (p == (void *)-1) { __atomic_add_fetch(&thread_fails, 1, __ATOMIC_RELAXED); shmctl(id, IPC_RMID, NULL); continue; }
		p[0] = 1;
		shmdt(p);
		if (shmctl(id, IPC_RMID, NULL) != 0) __atomic_add_fetch(&thread_fails, 1, __ATOMIC_RELAXED);
	}
	return NULL;
}

int main(void)
{
	struct shmid_ds ds;
	int a = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
	if (a < 0) { printf("FAIL shmget: %s\nFAIL\n", strerror(errno)); return 1; }
	shmctl(a, IPC_RMID, NULL);
	int b = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);
	if (b == a) { printf("FAIL a new segment took the removed one's id %d\n", a); fails++; }
	errno = 0;
	if (shmctl(a, IPC_STAT, &ds) != -1 || errno != EINVAL) { printf("FAIL IPC_STAT with a removed id: errno %d\n", errno); fails++; }
	errno = 0;
	if (shmat(a, NULL, 0) != (void *)-1 || errno != EINVAL) { printf("FAIL shmat with a removed id: errno %d\n", errno); fails++; }
	errno = 0;
	if (shmctl(a, IPC_RMID, NULL) != -1 || errno != EINVAL) { printf("FAIL IPC_RMID with a removed id: errno %d\n", errno); fails++; }
	/* SHM_STAT takes the slot and answers with the id */
	struct shminfo info;
	int max = shmctl(0, IPC_INFO, (struct shmid_ds *)&info), found = 0;
	for (int i = 0; i <= max; i++) if (shmctl(i, SHM_STAT, &ds) == b) found = 1;
	if (!found) { printf("FAIL SHM_STAT over 0..%d never gave id %d\n", max, b); fails++; }
	FILE *f = fopen("/proc/sysvipc/shm", "r");
	char line[256]; int seen = 0;
	while (f && fgets(line, sizeof line, f)) { int k, id; if (sscanf(line, "%d %d", &k, &id) == 2 && id == b) seen = 1; }
	if (f) fclose(f);
	if (!seen) { printf("FAIL /proc/sysvipc/shm does not list id %d\n", b); fails++; }
	shmctl(b, IPC_RMID, NULL);
	pthread_t t[4];
	for (int i = 0; i < 4; i++) pthread_create(&t[i], NULL, worker, NULL);
	for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
	if (thread_fails) { printf("FAIL %d of 2000 make/attach/remove rounds in 4 threads failed\n", thread_fails); fails++; }
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
