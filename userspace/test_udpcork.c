// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* UDP MSG_MORE (corking), as Linux: a send with it is held, nothing arrives,
 * and the next send without it sends one datagram of both. Through send(),
 * sendto() and sendmsg(). Ranix sent each piece at once (LTP send02: 16 bytes
 * read where one datagram of 17 was due). OK. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int rcv(int s, int want, const char *how)
{
	char b[64];
	ssize_t n = recv(s, b, sizeof b, MSG_DONTWAIT);
	if (want == 0) {
		if (n != -1 || errno != EAGAIN) { printf("FAIL %s: %zd bytes arrived while corked\n", how, n); return 1; }
		return 0;
	}
	if (n != want) { printf("FAIL %s: read %zd, want %d in one datagram\n", how, n, want); return 1; }
	return 0;
}

int main(void)
{
	int r = socket(AF_INET, SOCK_DGRAM, 0), s = socket(AF_INET, SOCK_DGRAM, 0), u = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t al = sizeof a;
	if (bind(r, (void *)&a, sizeof a) || getsockname(r, (void *)&a, &al) || connect(s, (void *)&a, sizeof a)) { puts("FAIL setup"); return 1; }
	char sixteen[16];
	memset(sixteen, 'x', sizeof sixteen);

	if (send(s, sixteen, 16, MSG_MORE) != 16) { puts("FAIL send MSG_MORE"); return 1; }
	if (rcv(r, 0, "send")) return 1;
	if (send(s, "y", 1, 0) != 1) { puts("FAIL send"); return 1; }
	if (rcv(r, 17, "send")) return 1;

	if (sendto(u, sixteen, 16, MSG_MORE, (void *)&a, sizeof a) != 16) { puts("FAIL sendto MSG_MORE"); return 1; }
	if (rcv(r, 0, "sendto")) return 1;
	if (sendto(u, "y", 1, 0, (void *)&a, sizeof a) != 1) { puts("FAIL sendto"); return 1; }
	if (rcv(r, 17, "sendto")) return 1;

	struct iovec v = { sixteen, 16 };
	struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1 };
	if (sendmsg(s, &m, MSG_MORE) != 16) { puts("FAIL sendmsg MSG_MORE"); return 1; }
	if (rcv(r, 0, "sendmsg")) return 1;
	v.iov_base = "y"; v.iov_len = 1;
	if (sendmsg(s, &m, 0) != 1) { puts("FAIL sendmsg"); return 1; }
	if (rcv(r, 17, "sendmsg")) return 1;
	puts("OK");
	return 0;
}
