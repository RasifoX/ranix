/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * A message sent with plain write() or send() on a unix datagram socketpair
 * carries the sender's credentials to a receiver that set SO_PASSCRED, as on
 * Linux, the same as one sent with sendmsg(). eudev's workers report "done"
 * with write(); udevd ignored every report without a PID, thought its workers
 * busy forever, and Void's boot waited out "udevadm settle" (120 s). Their
 * message is an empty struct: a write of 0 bytes is still one (empty)
 * datagram, as on Linux.
 * FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static int bad;
static void check(int fd, pid_t want, const char *how, ssize_t len)
{
	char b[8];
	union { struct cmsghdr h; char c[CMSG_SPACE(sizeof(struct ucred))]; } u;
	struct iovec v = { b, sizeof b };
	struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = &u, .msg_controllen = sizeof u };
	ssize_t got = recvmsg(fd, &m, MSG_DONTWAIT);
	if (got != len) { printf("FAIL %s: got %zd want %zd\n", how, got, len); bad = 1; return; }
	struct cmsghdr *c = CMSG_FIRSTHDR(&m);
	if (!c || c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_CREDENTIALS) { printf("FAIL %s: no credentials\n", how); bad = 1; return; }
	struct ucred cr;
	memcpy(&cr, CMSG_DATA(c), sizeof cr);
	if (cr.pid != want || cr.uid != getuid()) { printf("FAIL %s: pid %d want %d\n", how, (int)cr.pid, (int)want); bad = 1; }
}

int main(void)
{
	int sv[2], on = 1;
	if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, sv)) { printf("FAIL socketpair\nFAIL\n"); return 1; }
	setsockopt(sv[0], SOL_SOCKET, SO_PASSCRED, &on, sizeof on);
	pid_t c = fork();
	if (c == 0) {
		if (write(sv[1], "w", 1) != 1) _exit(1);
		if (send(sv[1], "s", 1, 0) != 1) _exit(1);
		if (write(sv[1], "", 0) != 0) _exit(1);   /* eudev's empty worker message */
		if (send(sv[1], "", 0, 0) != 0) _exit(1);
		_exit(0);
	}
	waitpid(c, NULL, 0);
	check(sv[0], c, "write", 1);
	check(sv[0], c, "send", 1);
	check(sv[0], c, "write of 0 bytes", 0);
	check(sv[0], c, "send of 0 bytes", 0);
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
