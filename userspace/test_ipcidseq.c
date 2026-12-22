/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* SysV ids carry a sequence number for all three kinds, as Linux's
 * ipc_buildid: a semaphore array or message queue removed and made again
 * (the same slot) gets a new id, and the old id names nothing (EINVAL), so a
 * call with it never acts on the new object. A semop and a msgrcv asleep on
 * an object that is removed and replaced wake with EIDRM, not on the new
 * one. Shared memory is checked the same way. The *_STAT and *_STAT_ANY calls
 * take a slot or an id, the id's sequence not looked at, and give the object's
 * id back (LTP semctl09, msgctl06). Prints FAIL lines, then OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } while (0)

struct mb { long t; char c[8]; };

static void sem_case(void)
{
	int a = semget(IPC_PRIVATE, 1, 0600);
	semctl(a, 0, IPC_RMID);
	int b = semget(IPC_PRIVATE, 1, 0600);
	if (a < 0 || b < 0) { FAIL("semget: %s", strerror(errno)); return; }
	if (a == b) FAIL("sem: a removed array's id %d came back for the next one", a);
	struct sembuf up = { 0, 1, IPC_NOWAIT };
	if (semop(a, &up, 1) == 0) FAIL("sem: semop on the removed id %d changed array %d", a, b);
	else if (errno != EINVAL && errno != EIDRM) FAIL("sem: old id: %s, want EINVAL", strerror(errno));
	if (semctl(b, 0, GETVAL) != 0) FAIL("sem: the new array's value is %d", semctl(b, 0, GETVAL));
	/* asleep on b; b removed and c made in its place: EIDRM, c untouched */
	pid_t p = fork();
	if (p == 0) {
		struct sembuf down = { 0, -1, 0 };
		int r = semop(b, &down, 1);
		_exit(r < 0 && errno == EIDRM ? 0 : r == 0 ? 1 : 2);
	}
	usleep(300000);
	semctl(b, 0, IPC_RMID);
	int c = semget(IPC_PRIVATE, 1, 0600);
	struct sembuf up2 = { 0, 1, 0 };
	semop(c, &up2, 1);
	int st;
	waitpid(p, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) FAIL("sem: a sleeper on a removed array %s", WIFEXITED(st) && WEXITSTATUS(st) == 1 ? "took the new array's unit" : "did not end with EIDRM");
	if (semctl(c, 0, GETVAL) != 1) FAIL("sem: the new array lost its unit to an old id");
	semctl(c, 0, IPC_RMID);
}

static void msg_case(void)
{
	int a = msgget(IPC_PRIVATE, 0600);
	msgctl(a, IPC_RMID, NULL);
	int b = msgget(IPC_PRIVATE, 0600);
	if (a < 0 || b < 0) { FAIL("msgget: %s", strerror(errno)); return; }
	if (a == b) FAIL("msg: a removed queue's id %d came back for the next one", a);
	struct mb m = { 1, "x" };
	if (msgsnd(a, &m, sizeof m.c, IPC_NOWAIT) == 0) FAIL("msg: msgsnd on the removed id %d reached queue %d", a, b);
	pid_t p = fork();
	if (p == 0) {
		struct mb r;
		ssize_t n = msgrcv(b, &r, sizeof r.c, 0, 0);
		_exit(n < 0 && errno == EIDRM ? 0 : n >= 0 ? 1 : 2);
	}
	usleep(300000);
	msgctl(b, IPC_RMID, NULL);
	int c = msgget(IPC_PRIVATE, 0600);
	msgsnd(c, &m, sizeof m.c, 0);
	int st;
	waitpid(p, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) FAIL("msg: a sleeper on a removed queue %s", WIFEXITED(st) && WEXITSTATUS(st) == 1 ? "took the new queue's message" : "did not end with EIDRM");
	struct msqid_ds d;
	if (msgctl(c, IPC_STAT, &d) || d.msg_qnum != 1) FAIL("msg: the new queue lost its message to an old id");
	msgctl(c, IPC_RMID, NULL);
}

static void shm_case(void)
{
	int a = shmget(IPC_PRIVATE, 4096, 0600);
	shmctl(a, IPC_RMID, NULL);
	int b = shmget(IPC_PRIVATE, 4096, 0600);
	if (a == b) FAIL("shm: a removed segment's id came back");
	struct shmid_ds d;
	if (shmctl(a, IPC_STAT, &d) == 0) FAIL("shm: the removed id still names a segment");
	shmctl(b, IPC_RMID, NULL);
}

#ifndef SEM_STAT_ANY
#define SEM_STAT_ANY 20
#endif
#ifndef MSG_STAT_ANY
#define MSG_STAT_ANY 13
#endif
#ifndef SHM_STAT_ANY
#define SHM_STAT_ANY 15
#endif
#define SLOT(id) ((id) & 32767)

/* what a stat command answers for the id itself and for its slot */
static void stat_is(const char *what, int id, int by_id, int by_slot)
{
	if (by_id != id || by_slot != id) FAIL("%s: object %d, but the id gives %d and the slot %d", what, id, by_id, by_slot);
}

static void stat_case(void)
{
	/* one made and removed first, so that the sequence is not 0 */
	semctl(semget(IPC_PRIVATE, 1, 0600), 0, IPC_RMID);
	msgctl(msgget(IPC_PRIVATE, 0600), IPC_RMID, NULL);
	shmctl(shmget(IPC_PRIVATE, 4096, 0600), IPC_RMID, NULL);
	int s = semget(IPC_PRIVATE, 1, 0600), q = msgget(IPC_PRIVATE, 0600), m = shmget(IPC_PRIVATE, 4096, 0600);
	struct semid_ds sd;
	struct msqid_ds qd;
	struct shmid_ds md;
	union { int v; struct semid_ds *b; } u = { .b = &sd };
	stat_is("SEM_STAT", s, semctl(s, 0, SEM_STAT, u), semctl(SLOT(s), 0, SEM_STAT, u));
	stat_is("SEM_STAT_ANY", s, semctl(s, 0, SEM_STAT_ANY, u), semctl(SLOT(s), 0, SEM_STAT_ANY, u));
	stat_is("MSG_STAT", q, msgctl(q, MSG_STAT, &qd), msgctl(SLOT(q), MSG_STAT, &qd));
	stat_is("MSG_STAT_ANY", q, msgctl(q, MSG_STAT_ANY, &qd), msgctl(SLOT(q), MSG_STAT_ANY, &qd));
	stat_is("SHM_STAT", m, shmctl(m, SHM_STAT, &md), shmctl(SLOT(m), SHM_STAT, &md));
	stat_is("SHM_STAT_ANY", m, shmctl(m, SHM_STAT_ANY, &md), shmctl(SLOT(m), SHM_STAT_ANY, &md));
	semctl(s, 0, IPC_RMID);
	msgctl(q, IPC_RMID, NULL);
	shmctl(m, IPC_RMID, NULL);
}

int main(void)
{
	sem_case();
	msg_case();
	shm_case();
	stat_case();
	if (fails) return 1;
	puts("OK");
	return 0;
}
