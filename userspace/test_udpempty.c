/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * A UDP datagram without data is one like any other (udp(7)): send, sendto,
 * sendmsg and write of 0 bytes give 0 and it arrives, between its neighbours,
 * with the sender's name. Over IPv4 and IPv6. Ranix said ENOMEM.
 * FAIL lines, then OK or FAIL. */
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

static int bad;
#define FAIL(...) (printf("FAIL " __VA_ARGS__), puts(""), bad = 1)

static void get(const char *v, const char *how, int s, ssize_t want, int port)
{
	char b[16];
	struct sockaddr_storage from;
	socklen_t fl = sizeof from;
	struct pollfd p = { s, POLLIN, 0 };
	memset(&from, 0, sizeof from);
	if (poll(&p, 1, 2000) != 1) { FAIL("%s %s: nothing arrived", v, how); return; }
	ssize_t n = recvfrom(s, b, sizeof b, MSG_DONTWAIT, (struct sockaddr *)&from, &fl);
	int at = ntohs(from.ss_family == AF_INET ? ((struct sockaddr_in *)&from)->sin_port : ((struct sockaddr_in6 *)&from)->sin6_port);
	if (n != want) FAIL("%s %s: %zd bytes read, not %zd (%s)", v, how, n, want, n < 0 ? strerror(errno) : "");
	else if (at != port) FAIL("%s %s: from port %d, not %d", v, how, at, port);
}

static void family(const char *v, int af)
{
	struct sockaddr_in a4 = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	struct sockaddr_in6 a6 = { .sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT };
	struct sockaddr_storage me;
	void *a = af == AF_INET ? (void *)&a4 : (void *)&a6;
	socklen_t al = af == AF_INET ? sizeof a4 : sizeof a6, ml = sizeof me;
	int r = socket(af, SOCK_DGRAM, 0), s = socket(af, SOCK_DGRAM, 0);
	if (r < 0 || s < 0 || bind(r, a, al) || getsockname(r, a, &al) || connect(s, a, al) || getsockname(s, (void *)&me, &ml)) {
		FAIL("%s: setup: %s", v, strerror(errno));
		return;
	}
	int port = ntohs(af == AF_INET ? ((struct sockaddr_in *)&me)->sin_port : ((struct sockaddr_in6 *)&me)->sin6_port);
	struct iovec io = { NULL, 0 };
	struct msghdr m = { .msg_iov = &io, .msg_iovlen = 1 }, none = { 0 };
	ssize_t n;
	if ((n = send(s, "a", 1, 0)) != 1) FAIL("%s send of 1: %zd", v, n);
	if ((n = send(s, "", 0, 0)) != 0) FAIL("%s send: %zd %s", v, n, strerror(errno));
	if ((n = sendto(s, NULL, 0, 0, a, al)) != 0) FAIL("%s sendto: %zd %s", v, n, strerror(errno));
	if ((n = sendmsg(s, &m, 0)) != 0) FAIL("%s sendmsg, an empty piece: %zd %s", v, n, strerror(errno));
	if ((n = sendmsg(s, &none, 0)) != 0) FAIL("%s sendmsg, no pieces: %zd %s", v, n, strerror(errno));
	if ((n = send(s, "bc", 2, 0)) != 2) FAIL("%s send of 2: %zd", v, n);
	if (!bad) {
		get(v, "the one before", r, 1, port);
		get(v, "send", r, 0, port);
		get(v, "sendto", r, 0, port);
		get(v, "sendmsg", r, 0, port);
		get(v, "sendmsg without pieces", r, 0, port);
		get(v, "the one after", r, 2, port);
	}
	close(r);
	close(s);
}

int main(void)
{
	family("IPv4", AF_INET);
	family("IPv6", AF_INET6);
	puts(bad ? "FAIL" : "OK");
	return bad;
}
