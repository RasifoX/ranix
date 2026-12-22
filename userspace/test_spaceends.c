/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Many processes that share a removed SysV segment end at the same time, and nothing
 * is left of it. The end of an address space counts what still maps the segment, over
 * all address spaces, and may hold the last reference of the one it is at: that one
 * ended inside the first, the next inside that, all on one kernel stack (seen by the
 * reviewer, not met in a run). 12 rounds of 64 processes, each with four segments
 * attached that were removed right after shmget, as fio's jobs have them, all killed
 * at once. OK, or FAIL with what is left. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <unistd.h>

#define ROUNDS 12
#define PROCS  64
#define SEGS   4
#define SIZE   (256 << 10)

static int segments(void)   /* how many there are in the system; -1: not known */
{
	char line[400];
	int n = -1;
	FILE *f = fopen("/proc/sysvipc/shm", "r");
	if (!f) return -1;
	while (fgets(line, sizeof line, f)) n++;
	fclose(f);
	return n;
}

int main(void)
{
	int before = segments();
	setvbuf(stdout, NULL, _IONBF, 0);
	for (int r = 0; r < ROUNDS; r++) {
		char *at[SEGS];
		for (int s = 0; s < SEGS; s++) {
			int id = shmget(IPC_PRIVATE, SIZE, IPC_CREAT | 0600);
			at[s] = id < 0 ? (void *)-1 : shmat(id, NULL, 0);
			if (id >= 0) shmctl(id, IPC_RMID, NULL);
			if (at[s] == (void *)-1) { printf("FAIL: segment %d: %s\n", s, strerror(errno)); return 1; }
			memset(at[s], r, SIZE);
		}
		int up[2], started = 0, st;
		char c;
		pid_t kid[PROCS];
		if (pipe(up)) return 1;
		for (int i = 0; i < PROCS; i++) {
			if ((kid[i] = fork()) < 0) { printf("FAIL: fork %d: %s\n", i, strerror(errno)); return 1; }
			if (kid[i]) continue;
			for (int s = 0; s < SEGS; s++) at[s][i * 4096 % SIZE] = 1;
			if (write(up[1], "+", 1) != 1) _exit(1);
			for (;;) pause();
		}
		close(up[1]);
		while (started < PROCS && read(up[0], &c, 1) == 1) started++;
		close(up[0]);
		for (int s = 0; s < SEGS; s++) shmdt(at[s]);   /* theirs alone now */
		for (int i = 0; i < PROCS; i++) kill(kid[i], SIGKILL);
		for (int i = 0; i < PROCS; i++)
			if (waitpid(kid[i], &st, 0) != kid[i] || !WIFSIGNALED(st)) { printf("FAIL: round %d, process %d: status %#x\n", r, i, st); return 1; }
	}
	int after = segments();
	for (int i = 0; i < 100 && after > before; i++) { usleep(20000); after = segments(); }
	if (before >= 0 && after > before) { printf("FAIL: %d segments left, %d before\n", after, before); return 1; }
	puts("OK");
	return 0;
}
