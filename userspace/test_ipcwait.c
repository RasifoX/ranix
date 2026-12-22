/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A SysV semop or msgrcv asleep has what it waited for from the moment another
 * task makes it possible, not from when it next runs: a barrier lowered to 0 and
 * removed at once lets every waiter through (dbench starts its clients so), a
 * unit given to a sleeper cannot be taken by a later semop, and a message sent
 * to a sleeping receiver is its own though the queue goes or another asks first.
 * One still waiting when the object goes gets EIDRM, a sender on a full queue
 * too, and one that a msgrcv makes room for sends. OK, or what differs. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/wait.h>
#include <unistd.h>

#define KIDS 6

struct msg { long type; char text[16]; };
static int bad;

static void check(int ok, const char *what, long got)
{
	if (ok) return;
	printf("FAIL %s (%ld)\n", what, got);
	bad = 1;
}

static int op(int id, int n, int flags)
{
	struct sembuf b = { 0, (short)n, (short)flags };
	return semop(id, &b, 1);
}

/* n children, each doing one op, all asleep in it when this returns */
static int waiters(int id, int n, int how)
{
	for (int i = 0; i < n; i++)
		if (!fork()) { alarm(20); _exit(op(id, how, 0) ? errno : 0); }
	for (int t = 0; t < 1000 && semctl(id, 0, how ? GETNCNT : GETZCNT) != n; t++) usleep(5000);
	return semctl(id, 0, how ? GETNCNT : GETZCNT) == n;
}

/* how many of the n children ended with this status */
static int ended(int n, int status)
{
	int st, hit = 0;
	while (n--) if (wait(&st) > 0) hit += st == status << 8;
	return hit;
}

static int sem(int value)
{
	int id = semget(IPC_PRIVATE, 1, 0600);
	if (semctl(id, 0, SETVAL, value)) check(0, "semget", errno);
	return id;
}

static void asleep(pid_t p)
{
	char path[32], c = 0;
	snprintf(path, sizeof(path), "/proc/%d/stat", p);
	for (int t = 0; t < 1000 && c != 'S'; t++) {
		usleep(5000);
		FILE *f = fopen(path, "r");
		if (!f) return;
		if (fscanf(f, "%*d (%*[^)]) %c", &c) != 1) c = 0;
		fclose(f);
	}
}

/* a child in msgrcv(type), for up to room bytes; it exits with the text's first letter, or errno */
static pid_t receiver(int q, long type, size_t room)
{
	pid_t p = fork();
	if (!p) {
		struct msg m;
		alarm(20);
		_exit(msgrcv(q, &m, room, type, 0) < 0 ? errno : m.text[0]);
	}
	asleep(p);
	return p;
}

/* a child in msgsnd on a full queue; it exits with errno, 0 when sent */
static pid_t sender(int q)
{
	pid_t p = fork();
	if (!p) {
		struct msg m = { 3, "c" };
		alarm(20);
		_exit(msgsnd(q, &m, sizeof(m.text), 0) ? errno : 0);
	}
	asleep(p);
	return p;
}

static void exits(pid_t p, int want, const char *what)
{
	int st;
	waitpid(p, &st, 0);
	check(st == want << 8, what, st);
}

int main(void)
{
	int id = sem(1), r;
	check(waiters(id, KIDS, 0), "children at the barrier", 0);
	r = op(id, -1, 0) | semctl(id, 0, IPC_RMID);
	check(!r, "barrier lowered and removed", errno);
	r = ended(KIDS, 0);
	check(r == KIDS, "let through a barrier lowered, then removed", r);

	id = sem(1);
	waiters(id, KIDS, 0);
	semctl(id, 0, SETVAL, 0);
	semctl(id, 0, IPC_RMID);
	r = ended(KIDS, 0);
	check(r == KIDS, "let through by SETVAL, then removed", r);

	id = sem(0);
	waiters(id, 2, -1);
	op(id, 1, 0);
	r = op(id, -1, IPC_NOWAIT);
	check(r == -1 && errno == EAGAIN, "a sleeper's unit taken by a later semop", r);
	check(semctl(id, 0, GETNCNT) == 1, "GETNCNT with one served", semctl(id, 0, GETNCNT));
	semctl(id, 0, IPC_RMID);
	int st, ok = 0, gone = 0;
	while (wait(&st) > 0) { ok += st == 0; gone += st == EIDRM << 8; }
	check(ok == 1 && gone == 1, "one served, one EIDRM", ok * 10 + gone);

	/* what an exit gives back (SEM_UNDO) goes to the sleeper too */
	id = sem(1);
	int go[2];
	char c;
	pid_t holder = -1;
	if (pipe(go) == 0 && !(holder = fork())) { op(id, -1, SEM_UNDO); close(go[1]); _exit(read(go[0], &c, 1) != 1); }
	while (semctl(id, 0, GETVAL)) usleep(1000);
	waiters(id, 1, -1);
	check(write(go[1], "x", 1) == 1, "write", errno);
	exits(holder, 0, "the holder");
	semctl(id, 0, IPC_RMID);
	check(ended(1, 0) == 1, "a unit given back at exit", 0);

	int q = msgget(IPC_PRIVATE, 0600);
	struct msg a = { 1, "a" }, b = { 2, "b" }, m;
	pid_t p = receiver(q, 2, sizeof(m.text)), s = receiver(q, 0, 0), t = receiver(q, 1, sizeof(m.text)), u = receiver(q, 7, 1);
	check(!msgsnd(q, &a, 2, 0), "msgsnd", errno);   /* s is first in line for it, with no room */
	r = (int)msgrcv(q, &m, sizeof(m.text), 0, IPC_NOWAIT);
	check(r == -1 && errno == ENOMSG, "a sleeper's message taken by a later msgrcv", r);
	msgsnd(q, &b, 2, 0);
	msgctl(q, IPC_RMID, 0);
	exits(p, 'b', "the message sent before the queue went");
	exits(s, E2BIG, "the receiver without room");
	exits(t, 'a', "the receiver after it");
	exits(u, EIDRM, "the receiver of a type never sent");

	q = msgget(IPC_PRIVATE, 0600);
	struct msqid_ds ds;
	check(!msgctl(q, IPC_STAT, &ds), "IPC_STAT", errno);
	ds.msg_qbytes = sizeof(m.text);   /* room for one */
	check(!msgctl(q, IPC_SET, &ds), "IPC_SET", errno);
	check(!msgsnd(q, &a, sizeof(a.text), 0), "msgsnd", errno);
	p = sender(q);
	check(msgrcv(q, &m, sizeof(m.text), 1, 0) == sizeof(m.text), "msgrcv", errno);
	exits(p, 0, "a sender given room");
	p = sender(q);
	msgctl(q, IPC_RMID, 0);
	exits(p, EIDRM, "a sender when the queue goes");
	if (!bad) puts("OK");
	return bad;
}
