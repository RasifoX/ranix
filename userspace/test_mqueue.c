/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* POSIX message-queue blocking round-trip: the parent blocks in mq_receive
 * (empty queue) until the child sends, exercising the kernel's event-driven
 * recv wait + the sender's wake. */
#include <errno.h>
#include <stdio.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <mqueue.h>

int main(void)
{
	mq_unlink("/rxt");
	struct mq_attr a = { 0 };
	a.mq_maxmsg  = 4;
	a.mq_msgsize = 64;
	mqd_t q = mq_open("/rxt", O_CREAT | O_RDWR, 0600, &a);
	if (q < 0) { printf("FAIL open errno=%d\n", errno); return 1; }

	pid_t pid = fork();
	if (pid == 0) {
		usleep(50000);                 /* let the parent block first */
		mq_send(q, "hello", 5, 0);
		_exit(0);
	}

	char buf[64];
	ssize_t n = mq_receive(q, buf, sizeof(buf), NULL);
	int first = n == 5 ? memcmp(buf, "hello", 5) : 1;
	waitpid(pid, NULL, 0);

	/* a length is unsigned: a huge one is too long to send, and room enough to receive */
	static const size_t huge[] = { 65, (size_t)1 << (sizeof(size_t) * 8 - 1), (size_t)-1, (size_t)-64 };
	int bad = 0;
	for (int i = 0; i < 4; i++) {
		errno = 0;
		if (syscall(SYS_mq_timedsend, q, "x", huge[i], 0, NULL) != -1 || errno != EMSGSIZE) bad++;
		char got[64] = "";
		if (mq_send(q, "again", 5, 0) || syscall(SYS_mq_timedreceive, q, i ? got : buf, i ? huge[i] : 64, NULL, NULL) != 5) bad++;
	}
	if (bad) printf("FAIL: %d of the huge lengths\n", bad);
	mq_close(q);
	mq_unlink("/rxt");

	puts(n == 5 && !bad && first == 0 ? "OK" : "FAIL");
	return 0;
}
