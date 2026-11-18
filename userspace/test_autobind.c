/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A TCP socket's own name, as Linux gives it:
 *   listen() on a socket never bound picks a free port (autobind), it does not
 *     fail; getsockname then shows 0.0.0.0 and that port, and a client reaches it
 *   bind(0.0.0.0:0) picks a port at once; a listener on the wildcard address
 *     names itself 0.0.0.0, not the address of some interface
 *   the same for AF_INET6: [::] and a port
 *   a connected socket names the address it talks from (127.0.0.1 here)
 * libslirp (QEMU's -netdev user) and test harnesses find their own port this
 * way. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int failed;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf(" (errno=%d)\n", errno); failed = 1; } } while (0)

static int name4(int s, struct sockaddr_in *a)
{
	socklen_t l = sizeof(*a);
	memset(a, 0, sizeof(*a));
	return getsockname(s, (struct sockaddr *)a, &l);
}

/* a client connects to 127.0.0.1:port and the listener accepts it */
static int reaches(int ls, unsigned short port)
{
	int c = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	int ok = connect(c, (struct sockaddr *)&to, sizeof(to)) == 0;
	if (ok) {
		struct sockaddr_in me;
		CHECK(name4(c, &me) == 0 && me.sin_addr.s_addr == htonl(INADDR_LOOPBACK) && me.sin_port,
		      "a connected client names itself %s:%u", inet_ntoa(me.sin_addr), ntohs(me.sin_port));
		int a = accept(ls, NULL, NULL);
		ok = a >= 0;
		if (a >= 0) close(a);
	}
	close(c);
	return ok;
}

int main(void)
{
	struct sockaddr_in a;

	/* listen() with no bind: a port of its own */
	int s = socket(AF_INET, SOCK_STREAM, 0);
	errno = 0;
	CHECK(listen(s, 4) == 0, "listen on a socket never bound");
	CHECK(name4(s, &a) == 0 && a.sin_port != 0 && a.sin_addr.s_addr == 0,
	      "autobound listener names itself %s:%u", inet_ntoa(a.sin_addr), ntohs(a.sin_port));
	CHECK(a.sin_port && reaches(s, ntohs(a.sin_port)), "no connection to the autobound port %u", ntohs(a.sin_port));
	close(s);

	/* bind to the wildcard, port 0 */
	s = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in any = { .sin_family = AF_INET };
	CHECK(bind(s, (struct sockaddr *)&any, sizeof(any)) == 0, "bind 0.0.0.0:0");
	CHECK(name4(s, &a) == 0 && a.sin_port != 0 && a.sin_addr.s_addr == 0,
	      "bound socket names itself %s:%u", inet_ntoa(a.sin_addr), ntohs(a.sin_port));
	CHECK(listen(s, 4) == 0, "listen after bind");
	CHECK(name4(s, &a) == 0 && a.sin_addr.s_addr == 0,
	      "wildcard listener names itself %s, not 0.0.0.0", inet_ntoa(a.sin_addr));
	CHECK(a.sin_port && reaches(s, ntohs(a.sin_port)), "no connection to the bound port %u", ntohs(a.sin_port));
	close(s);

	/* IPv6: the same, where there is IPv6 */
	s = socket(AF_INET6, SOCK_STREAM, 0);
	if (s >= 0) {
		struct sockaddr_in6 a6;
		socklen_t l = sizeof(a6);
		CHECK(listen(s, 4) == 0, "listen on an AF_INET6 socket never bound");
		memset(&a6, 0, sizeof(a6));
		CHECK(getsockname(s, (struct sockaddr *)&a6, &l) == 0 && a6.sin6_port != 0 &&
		      !memcmp(&a6.sin6_addr, &in6addr_any, sizeof(in6addr_any)),
		      "autobound AF_INET6 listener has no port or names an address");
		close(s);
	}

	/* two autobinds in a row: different ports */
	int s1 = socket(AF_INET, SOCK_STREAM, 0), s2 = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in a1, a2;
	CHECK(listen(s1, 1) == 0 && listen(s2, 1) == 0 && name4(s1, &a1) == 0 && name4(s2, &a2) == 0 &&
	      a1.sin_port && a1.sin_port != a2.sin_port, "two autobound listeners share port %u", ntohs(a1.sin_port));
	close(s1);
	close(s2);

	printf(failed ? "FAIL\n" : "OK\n");
	return failed;
}
