// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* SysV message queues as Linux's: an 8000-byte message (kernel.msgmax 8192;
 * Ranix took 1 KB at most), two receivers asleep on one queue both woken with
 * their messages (Ranix kept one waiter per queue and forgot the other), 100
 * queues at once (Ranix had 16), a sleeping receiver leaving with EIDRM when
 * the queue is removed, msg_qbytes bounding the number of messages as well as
 * their bytes, and msgrcv with a buffer far past msgmax. Removes its queues. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fflush(stdout); goto out; } while (0)

struct big { long mtype; char text[100000]; };
static struct big b;

static pid_t child_rcv(int q, long type)
{
	pid_t c = fork();
	if (c == 0) {
		alarm(10);
		struct big *m = malloc(sizeof *m);
		ssize_t n = m ? msgrcv(q, m, sizeof m->text, type, 0) : -1;
		_exit(n == 16 && m->mtype == type ? 0 : 1);
	}
	return c;
}

int main(void)
{
	int rc = 1, q = -1, q2 = -1, made = 0, ids[100];
	q = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
	if (q < 0) FAIL("msgget: %s", strerror(errno));
	b.mtype = 1;
	memset(b.text, 'x', 8000);
	if (msgsnd(q, &b, 8000, 0)) FAIL("an 8000-byte message: %s (Linux's msgmax is 8192)", strerror(errno));
	ssize_t n = msgrcv(q, &b, sizeof b.text, 0, 0);
	if (n != 8000 || b.text[7999] != 'x') FAIL("receiving it with a 100000-byte buffer: %zd", n);

	/* two sleepers on one queue */
	pid_t c1 = child_rcv(q, 1), c2 = child_rcv(q, 2);
	usleep(300000);
	b.mtype = 2; if (msgsnd(q, &b, 16, 0)) FAIL("send 2");
	b.mtype = 1; if (msgsnd(q, &b, 16, 0)) FAIL("send 1");
	int s1, s2;
	waitpid(c1, &s1, 0); waitpid(c2, &s2, 0);
	int bad1 = !WIFEXITED(s1) || WEXITSTATUS(s1), bad2 = !WIFEXITED(s2) || WEXITSTATUS(s2);
	if (bad1 || bad2) FAIL("of two receivers asleep on one queue, %s did not get its message", bad1 && bad2 ? "neither" : "one");

	/* msg_qbytes counts messages too */
	struct msqid_ds ds;
	if (msgctl(q, IPC_STAT, &ds)) FAIL("IPC_STAT");
	ds.msg_qbytes = 10;
	if (msgctl(q, IPC_SET, &ds)) FAIL("IPC_SET qbytes 10: %s", strerror(errno));
	b.mtype = 3;
	for (int i = 0; i < 10; i++) if (msgsnd(q, &b, 0, IPC_NOWAIT)) FAIL("empty message %d under qbytes 10: %s", i + 1, strerror(errno));
	if (msgsnd(q, &b, 0, IPC_NOWAIT) == 0 || errno != EAGAIN) FAIL("an 11th message under qbytes 10 was not EAGAIN (Linux counts messages against it)");

	/* a sleeper sees the queue go */
	q2 = msgget(IPC_PRIVATE, IPC_CREAT | 0600);
	pid_t c = fork();
	if (c == 0) { alarm(10); _exit(msgrcv(q2, &b, 16, 9, 0) < 0 && errno == EIDRM ? 0 : 1); }
	usleep(300000);
	msgctl(q2, IPC_RMID, NULL);
	q2 = -1;
	int st;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) FAIL("a receiver asleep on a removed queue did not leave with EIDRM");

	/* many queues */
	for (made = 0; made < 100; made++) if ((ids[made] = msgget(IPC_PRIVATE, IPC_CREAT | 0600)) < 0) break;
	if (made < 100) FAIL("queue %d: %s", made + 1, strerror(errno));
	rc = 0;
	puts("OK");
out:
	for (int i = 0; i < made; i++) msgctl(ids[i], IPC_RMID, NULL);
	if (q >= 0) msgctl(q, IPC_RMID, NULL);
	if (q2 >= 0) msgctl(q2, IPC_RMID, NULL);
	return rc;
}
