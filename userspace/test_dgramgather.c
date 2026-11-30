// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A UDP message sent in pieces (sendmsg with several iovecs) is one datagram,
 * as Linux; Ranix sent one datagram per piece, so "one"+"two" arrived as "one"
 * then "two" (LTP sendmmsg01). sendmsg/sendmmsg to a bad fd is EBADF even for
 * an empty message; Ranix returned 0 and 1 (sendmmsg02). OK. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

int main(void)
{
	int r = socket(AF_INET, SOCK_DGRAM, 0), s = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t al = sizeof a;
	if (r < 0 || s < 0 || bind(r, (void *)&a, sizeof a) || getsockname(r, (void *)&a, &al) ||
	    connect(s, (void *)&a, sizeof a)) { puts("FAIL setup"); return 1; }
	struct iovec v[2] = { { "one", 3 }, { "two", 3 } };
	struct msghdr m = { .msg_iov = v, .msg_iovlen = 2 };
	if (sendmsg(s, &m, 0) != 6) { puts("FAIL sendmsg"); return 1; }
	char b[16] = { 0 };
	long k = recv(r, b, sizeof b, 0);
	if (k != 6 || memcmp(b, "onetwo", 6)) { printf("FAIL one datagram of two pieces: got %ld [%.*s]\n", k, (int)(k > 0 ? k : 0), b); return 1; }

	struct mmsghdr mm[2];
	struct iovec p1[2] = { { "one", 3 }, { "two", 3 } }, p2 = { "three", 5 };
	memset(mm, 0, sizeof mm);
	mm[0].msg_hdr.msg_iov = p1; mm[0].msg_hdr.msg_iovlen = 2;
	mm[1].msg_hdr.msg_iov = &p2; mm[1].msg_hdr.msg_iovlen = 1;
	if (sendmmsg(s, mm, 2, 0) != 2 || mm[0].msg_len != 6 || mm[1].msg_len != 5) { puts("FAIL sendmmsg"); return 1; }
	char c1[16] = { 0 }, c2[16] = { 0 };
	struct iovec q1 = { c1, sizeof c1 }, q2 = { c2, sizeof c2 };
	struct mmsghdr rm[2];
	memset(rm, 0, sizeof rm);
	rm[0].msg_hdr.msg_iov = &q1; rm[0].msg_hdr.msg_iovlen = 1;
	rm[1].msg_hdr.msg_iov = &q2; rm[1].msg_hdr.msg_iovlen = 1;
	struct timespec t = { 1, 0 };
	int got = recvmmsg(r, rm, 2, 0, &t);
	if (got != 2 || strcmp(c1, "onetwo") || strcmp(c2, "three")) { printf("FAIL recvmmsg %d [%s] [%s]\n", got, c1, c2); return 1; }

	struct msghdr e = { 0 };
	if (sendmsg(-1, &e, 0) != -1 || errno != EBADF) { printf("FAIL empty sendmsg to fd -1: errno %d\n", errno); return 1; }
	struct mmsghdr em;
	memset(&em, 0, sizeof em);
	if (sendmmsg(-1, &em, 1, 0) != -1 || errno != EBADF) { printf("FAIL sendmmsg to fd -1: errno %d\n", errno); return 1; }
	puts("OK");
	return 0;
}
