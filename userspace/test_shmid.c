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
 * and removing segments 500 times each never touch one another's. And as
 * Linux do_shm_rmid: an attached segment IPC_RMID'd stays (SHM_DEST, key
 * IPC_PRIVATE, IPC_RMID again 0, its key free for a new one) until its last
 * attachment goes, by shmdt or by exit; 4 threads sharing one key, each
 * attaching and removing it, as LTP shm_test, never get EINVAL.
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
static volatile int thread_fails;

static volatile int shared_fails;

static void *shared_worker(void *arg)
{
	(void)arg;
	for (int i = 0; i < 300; i++) {
		int id = shmget(0x5e6d0001, 8192, IPC_CREAT | 0600);
		if (id < 0) { __atomic_add_fetch(&shared_fails, 1, __ATOMIC_RELAXED); continue; }
		char *p = shmat(id, NULL, 0);
		if (p == (void *)-1) {
			if (errno != EINVAL && errno != EIDRM) __atomic_add_fetch(&shared_fails, 1, __ATOMIC_RELAXED);
			continue;   /* removed and gone between the two calls: a fresh id next round */
		}
		p[0] = 1;
		if (shmctl(id, IPC_RMID, NULL) != 0) __atomic_add_fetch(&shared_fails, 1, __ATOMIC_RELAXED);
		shmdt(p);
	}
	return NULL;
}

static void dest_tests(void)
{
	struct shmid_ds ds;
	key_t key = 0x5e6d0002;
	int id = shmget(key, 4096, IPC_CREAT | IPC_EXCL | 0600);
	char *p = id < 0 ? (void *)-1 : shmat(id, NULL, 0);
	if (p == (void *)-1) { printf("FAIL dest setup: %s\n", strerror(errno)); fails++; return; }
	p[0] = 42;
	if (shmctl(id, IPC_RMID, NULL) != 0) { printf("FAIL IPC_RMID of an attached segment: %s\n", strerror(errno)); fails++; }
	if (shmctl(id, IPC_STAT, &ds) != 0) { printf("FAIL IPC_STAT after IPC_RMID while attached: %s\n", strerror(errno)); fails++; }
	else if (!(ds.shm_perm.mode & 01000) || ds.shm_perm.__key != 0 || ds.shm_nattch != 1) {
		printf("FAIL removed attached segment: mode %o key %d nattch %lu, want SHM_DEST, 0, 1\n",
		       ds.shm_perm.mode, ds.shm_perm.__key, (unsigned long)ds.shm_nattch); fails++;
	}
	if (shmctl(id, IPC_RMID, NULL) != 0) { printf("FAIL IPC_RMID again while attached: %s\n", strerror(errno)); fails++; }
	errno = 0;
	if (shmget(key, 4096, 0600) != -1 || errno != ENOENT) { printf("FAIL the removed segment's key still finds it: errno %d\n", errno); fails++; }
	int other = shmget(key, 4096, IPC_CREAT | IPC_EXCL | 0600);
	if (other < 0 || other == id) { printf("FAIL the key is not free for a new segment: %d\n", other); fails++; }
	if (other >= 0) shmctl(other, IPC_RMID, NULL);
	if (p[0] != 42) { printf("FAIL the attachment lost its bytes\n"); fails++; }
	/* a child attached too: the parent's detach leaves it, the child's exit ends it */
	pid_t c = fork();
	if (c == 0) { usleep(200000); _exit(p[0] == 42 ? 0 : 1); }
	shmdt(p);
	if (shmctl(id, IPC_STAT, &ds) != 0 || ds.shm_nattch != 1) { printf("FAIL with the child still attached: %s nattch %lu\n", strerror(errno), (unsigned long)ds.shm_nattch); fails++; }
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { printf("FAIL the child read the wrong bytes\n"); fails++; }
	errno = 0;
	if (shmctl(id, IPC_STAT, &ds) != -1 || errno != EINVAL) { printf("FAIL the segment outlived its last attachment: errno %d\n", errno); fails++; }
	FILE *f = fopen("/proc/sysvipc/shm", "r");
	char line[256]; int seen = 0;
	while (f && fgets(line, sizeof line, f)) { int k, i2; if (sscanf(line, "%d %d", &k, &i2) == 2 && i2 == id) seen = 1; }
	if (f) fclose(f);
	if (seen) { printf("FAIL /proc/sysvipc/shm still lists the gone segment %d\n", id); fails++; }
}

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
	dest_tests();
	for (int i = 0; i < 4; i++) pthread_create(&t[i], NULL, shared_worker, NULL);
	for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
	if (shared_fails) { printf("FAIL %d of 1200 rounds on a key 4 threads share failed\n", shared_fails); fails++; }
	int left = shmget(0x5e6d0001, 0, 0);
	if (left >= 0) shmctl(left, IPC_RMID, NULL);
	if (thread_fails) { printf("FAIL %d of 2000 make/attach/remove rounds in 4 threads failed\n", thread_fails); fails++; }
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
