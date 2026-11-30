// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Send and receive errors as Linux: a send on a TCP socket never connected is
 * EPIPE and raises SIGPIPE (not with MSG_NOSIGNAL); a UDP datagram over 65507
 * bytes is EMSGSIZE; MSG_OOB on UDP is EOPNOTSUPP; a msghdr with more than
 * 1024 iovecs is EMSGSIZE and a negative name length EINVAL. Ranix said
 * ENOTCONN without a signal, sent the clipped datagram, took MSG_OOB, and said
 * EINVAL for the iovecs (LTP sendto01, sendmsg01, recvmsg01). OK. */
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

static volatile int pipes;
static void on_pipe(int s) { (void)s; pipes++; }

int main(void)
{
	signal(SIGPIPE, on_pipe);
	int t = socket(AF_INET, SOCK_STREAM, 0);
	if (send(t, "x", 1, 0) != -1 || errno != EPIPE) { printf("FAIL send on an unconnected TCP socket: errno %d, want EPIPE\n", errno); return 1; }
	if (pipes != 1) { printf("FAIL SIGPIPE raised %d times, want 1\n", pipes); return 1; }
	if (send(t, "x", 1, MSG_NOSIGNAL) != -1 || errno != EPIPE || pipes != 1) { puts("FAIL MSG_NOSIGNAL still raised SIGPIPE"); return 1; }
	close(t);

	int u = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(9), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	size_t big = 65508;
	char *b = calloc(1, big);
	if (sendto(u, b, big, 0, (void *)&a, sizeof a) != -1 || errno != EMSGSIZE) { printf("FAIL UDP datagram of %zu bytes: errno %d, want EMSGSIZE\n", big, errno); return 1; }
	if (sendto(u, "x", 1, MSG_OOB, (void *)&a, sizeof a) != -1 || errno != EOPNOTSUPP) { printf("FAIL UDP MSG_OOB: errno %d, want EOPNOTSUPP\n", errno); return 1; }
	close(u);

	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) { puts("FAIL socketpair"); return 1; }
	struct iovec v = { b, 1 };
	struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1025 };
	if (recvmsg(sv[0], &m, MSG_DONTWAIT) != -1 || errno != EMSGSIZE) { printf("FAIL recvmsg 1025 iovecs: errno %d, want EMSGSIZE\n", errno); return 1; }
	if (sendmsg(sv[0], &m, 0) != -1 || errno != EMSGSIZE) { printf("FAIL sendmsg 1025 iovecs: errno %d, want EMSGSIZE\n", errno); return 1; }
	struct sockaddr_in nm;
	struct msghdr m2 = { .msg_name = &nm, .msg_namelen = (socklen_t)-1, .msg_iov = &v, .msg_iovlen = 1 };
	if (recvmsg(sv[0], &m2, MSG_DONTWAIT) != -1 || errno != EINVAL) { printf("FAIL recvmsg negative name length: errno %d, want EINVAL\n", errno); return 1; }
	free(b);
	puts("OK");
	return 0;
}
