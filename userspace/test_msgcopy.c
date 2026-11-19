/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* SysV message queues as LTP's msg tests use them. MSG_COPY never waits:
 * without IPC_NOWAIT it is EINVAL, at once (Ranix waited for ever; the queue
 * the killed msgrcv03 left made every later msg test EEXIST); with it, the
 * msgtyp-th message comes back and stays in the queue. /proc/sys/kernel/msgmni
 * is writable and bounds msgget (ENOSPC past it), and threads-max is there.
 * Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <unistd.h>

#ifndef MSG_COPY
#define MSG_COPY 040000
#endif

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

struct m { long type; char text[16]; };

static void timeout(int s) { (void)s; printf("FAIL msgrcv(MSG_COPY) without IPC_NOWAIT waited\n"); _exit(1); }

static long rd(const char *p)
{
	char b[32] = {0};
	int fd = open(p, O_RDONLY);
	if (fd < 0) return -1;
	ssize_t n = read(fd, b, sizeof b - 1);
	close(fd);
	return n > 0 ? atol(b) : -1;
}

static int wr(const char *p, long v)
{
	char b[32];
	int fd = open(p, O_WRONLY);
	if (fd < 0) return -1;
	int n = snprintf(b, sizeof b, "%ld\n", v);
	int r = write(fd, b, (size_t)n) == n ? 0 : -1;
	close(fd);
	return r;
}

int main(void)
{
	int q = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
	if (q < 0) { printf("FAIL msgget: %s\n", strerror(errno)); return 1; }
	struct m a = { 1, "first" }, b = { 2, "second" }, got;
	msgsnd(q, &a, sizeof a.text, 0);
	msgsnd(q, &b, sizeof b.text, 0);
	signal(SIGALRM, timeout);
	alarm(3);
	CHECK(msgrcv(q, &got, sizeof got.text, 0, MSG_COPY) < 0 && errno == EINVAL,
	      "MSG_COPY without IPC_NOWAIT: want EINVAL, got %s", strerror(errno));
	alarm(0);
	memset(&got, 0, sizeof got);
	CHECK(msgrcv(q, &got, sizeof got.text, 1, MSG_COPY | IPC_NOWAIT) == sizeof got.text && got.type == 2 &&
	      !strcmp(got.text, "second"), "MSG_COPY 1: type %ld text %s", got.type, got.text);
	CHECK(msgrcv(q, &got, sizeof got.text, 5, MSG_COPY | IPC_NOWAIT) < 0 && errno == ENOMSG,
	      "MSG_COPY past the end: want ENOMSG, got %s", strerror(errno));
	struct msqid_ds ds;
	CHECK(msgctl(q, IPC_STAT, &ds) == 0 && ds.msg_qnum == 2, "MSG_COPY took messages out: %lu left", (unsigned long)ds.msg_qnum);
	msgctl(q, IPC_RMID, NULL);

	/* queues others left count too, as msgget03 counts them: one more than there are */
	long old = rd("/proc/sys/kernel/msgmni"), inuse = 0;
	CHECK(old > 0, "msgmni unreadable");
	FILE *sv = fopen("/proc/sysvipc/msg", "r");
	char line[256];
	while (sv && fgets(line, sizeof line, sv)) inuse++;
	if (sv) fclose(sv);
	inuse = inuse > 0 ? inuse - 1 : 0;                     /* the header line */
	CHECK(wr("/proc/sys/kernel/msgmni", inuse + 1) == 0, "msgmni not writable: %s", strerror(errno));
	CHECK(rd("/proc/sys/kernel/msgmni") == inuse + 1, "msgmni reads %ld after writing %ld", rd("/proc/sys/kernel/msgmni"), inuse + 1);
	int q1 = msgget(IPC_PRIVATE, IPC_CREAT | 0600), q2 = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
	CHECK(q1 >= 0 && q2 < 0 && errno == ENOSPC, "msgmni %ld: msgget %d then %d (%s), want one and ENOSPC", inuse + 1, q1, q2, strerror(errno));
	if (q1 >= 0) msgctl(q1, IPC_RMID, NULL);
	if (q2 >= 0) msgctl(q2, IPC_RMID, NULL);
	if (old > 0) wr("/proc/sys/kernel/msgmni", old);
	CHECK(rd("/proc/sys/kernel/threads-max") > 0, "no /proc/sys/kernel/threads-max");
	if (!fails) printf("OK\n");
	return fails != 0;
}
