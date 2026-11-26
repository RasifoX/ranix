/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ipc(2): SysV IPC through the one multiplexed call, as musl reaches it on mips
 * o32 (and as i386 and arm32 have it). Ranix had no case for it, so msgget,
 * semget and shmget all came back ENOSYS on the modem. Through SYS_ipc: a
 * message queue (send, receive in the new and the old form), a semaphore (get,
 * op, ctl through the union's address), shared memory (get, attach with the
 * address returned through the third argument, detach). On mips also
 * cacheflush(2) and the indirect syscall(4000, n, ...). Where the ABI has no
 * SYS_ipc there is nothing to check. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/syscall.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

int main(void)
{
#ifdef SYS_ipc
	enum { SEMOP = 1, SEMGET = 2, SEMCTL = 3, MSGSND = 11, MSGRCV = 12, MSGGET = 13, MSGCTL = 14,
	       SHMAT = 21, SHMDT = 22, SHMGET = 23, SHMCTL = 24 };
	struct { long type; char text[8]; } m = { 7, "ranix" }, r;
	long q = syscall(SYS_ipc, MSGGET, IPC_PRIVATE, IPC_CREAT | 0600, 0, 0, 0);
	CHECK(q >= 0, "msgget: %s", strerror(errno));
	if (q >= 0) {
		CHECK(syscall(SYS_ipc, MSGSND, q, sizeof(m.text), 0, &m, 0) == 0, "msgsnd: %s", strerror(errno));
		memset(&r, 0, sizeof r);
		long n = syscall(SYS_ipc, MSGRCV | (1 << 16), q, sizeof(r.text), 0, &r, 7);
		CHECK(n == (long)sizeof(r.text) && r.type == 7 && !strcmp(r.text, "ranix"), "msgrcv: %ld %s", n, strerror(errno));
		CHECK(syscall(SYS_ipc, MSGSND, q, sizeof(m.text), 0, &m, 0) == 0, "msgsnd 2");
		struct { void *msgp; long msgtyp; } k = { &r, 0 };
		memset(&r, 0, sizeof r);
		n = syscall(SYS_ipc, MSGRCV, q, sizeof(r.text), 0, &k, 0);   /* version 0: the kludge */
		CHECK(n == (long)sizeof(r.text) && r.type == 7, "msgrcv, old form: %ld %s", n, strerror(errno));
		CHECK(syscall(SYS_ipc, MSGCTL, q, IPC_RMID, 0, 0, 0) == 0, "msgctl IPC_RMID: %s", strerror(errno));
	}
	long s = syscall(SYS_ipc, SEMGET, IPC_PRIVATE, 1, IPC_CREAT | 0600, 0, 0);
	CHECK(s >= 0, "semget: %s", strerror(errno));
	if (s >= 0) {
		unsigned long val = 3;   /* union semun: setval */
		CHECK(syscall(SYS_ipc, SEMCTL, s, 0, 16 /* SETVAL */, &val, 0) == 0, "semctl SETVAL: %s", strerror(errno));
		struct { unsigned short num; short op, flg; } op = { 0, -1, 0 };
		CHECK(syscall(SYS_ipc, SEMOP, s, 1, 0, &op, 0) == 0, "semop: %s", strerror(errno));
		unsigned long none = 0;
		long v = syscall(SYS_ipc, SEMCTL, s, 0, 12 /* GETVAL */, &none, 0);
		CHECK(v == 2, "semctl GETVAL: %ld, want 2", v);
		syscall(SYS_ipc, SEMCTL, s, 0, IPC_RMID, &none, 0);
	}
	long h = syscall(SYS_ipc, SHMGET, IPC_PRIVATE, 8192, IPC_CREAT | 0600, 0, 0);
	CHECK(h >= 0, "shmget: %s", strerror(errno));
	if (h >= 0) {
		unsigned long at = 0;
		long rr = syscall(SYS_ipc, SHMAT, h, 0, &at, 0, 0);
		CHECK(rr == 0 && at, "shmat: %ld at %#lx (%s)", rr, at, strerror(errno));
		if (rr == 0 && at) {
			strcpy((char *)at, "shm");
			CHECK(!strcmp((char *)at, "shm"), "shm store");
			CHECK(syscall(SYS_ipc, SHMDT, 0, 0, 0, (void *)at, 0) == 0, "shmdt: %s", strerror(errno));
		}
		syscall(SYS_ipc, SHMCTL, h, IPC_RMID, 0, 0, 0);
	}
#endif
#if defined(__mips__) && defined(SYS_cacheflush)
	static char code[64];
	CHECK(syscall(SYS_cacheflush, code, sizeof code, 3 /* BCACHE */) == 0, "cacheflush: %s", strerror(errno));
	CHECK(syscall(SYS_syscall, SYS_getpid) == getpid(), "syscall(4000, getpid): %s", strerror(errno));
#endif
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
