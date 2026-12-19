/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A datagram AF_UNIX socket connect()ed to a bound name takes sendmsg with
 * several pieces, as glibc's syslog() sends to /dev/log: one datagram, the
 * pieces joined. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

int main(void)
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof a.sun_path, "/tmp/dgg.%d", (int)getpid());
	int srv = socket(AF_UNIX, SOCK_DGRAM, 0), c = socket(AF_UNIX, SOCK_DGRAM, 0);
	if (bind(srv, (void *)&a, sizeof a) || connect(c, (void *)&a, sizeof a)) { printf("FAIL bind/connect: %s\n", strerror(errno)); return 1; }
	struct iovec v[2] = { { "<13>Dec 19 tag: ", 16 }, { "hello", 5 } };
	struct msghdr m = { .msg_iov = v, .msg_iovlen = 2 };
	ssize_t n = sendmsg(c, &m, MSG_NOSIGNAL);
	char buf[64] = { 0 };
	ssize_t got = n == 21 ? recv(srv, buf, sizeof buf, MSG_DONTWAIT) : -1;
	unlink(a.sun_path);
	if (n != 21) { printf("FAIL sendmsg of two pieces: %zd (%s), want 21\n", n, n < 0 ? strerror(errno) : ""); return 1; }
	if (got != 21 || memcmp(buf, "<13>Dec 19 tag: hello", 21)) { printf("FAIL received %zd bytes \"%s\"\n", got, buf); return 1; }
	puts("OK");
	return 0;
}
