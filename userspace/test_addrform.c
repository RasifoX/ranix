// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* IPV6_ADDRFORM and connect(AF_UNSPEC) on TCP, as Linux (LTP connect02):
 * an IPv6 socket accepted from an IPv4 peer becomes AF_INET (getsockname says
 * so), AF_UNSPEC disconnects it (no peer after, its port given back), and it
 * can then bind, listen and accept like a fresh socket. ADDRFORM refuses a
 * listening socket (ENOTCONN), an IPv6 peer (EADDRNOTAVAIL) and any target
 * but AF_INET (EINVAL). Both were missing (ENOPROTOOPT; the disconnect was
 * taken as an IPv4 address). Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static int addrform(int fd, int v) { return setsockopt(fd, IPPROTO_IPV6, IPV6_ADDRFORM, &v, sizeof v) ? -errno : 0; }

int main(void)
{
	alarm(20);
	struct sockaddr_in6 a6 = { .sin6_family = AF_INET6, .sin6_addr = IN6ADDR_ANY_INIT };
	socklen_t l6 = sizeof a6;
	int l = socket(AF_INET6, SOCK_STREAM, 0);
	if (bind(l, (void *)&a6, sizeof a6) || listen(l, 5) || getsockname(l, (void *)&a6, &l6)) { puts("FAIL setup"); return 1; }
	CHECK(addrform(l, AF_INET) == -ENOTCONN, "ADDRFORM on a listening socket: not ENOTCONN");

	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = a6.sin6_port, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	int c = socket(AF_INET, SOCK_STREAM, 0);
	CHECK(connect(c, (void *)&to, sizeof to) == 0, "connect over IPv4: %s", strerror(errno));
	int fd = accept(l, NULL, NULL);
	CHECK(addrform(fd, AF_INET6) == -EINVAL, "ADDRFORM to AF_INET6: not EINVAL");
	int r = addrform(fd, AF_INET);
	CHECK(r == 0, "ADDRFORM to AF_INET on an IPv4-mapped peer: %d", r);
	struct sockaddr_storage ss;
	socklen_t sl = sizeof ss;
	getsockname(fd, (void *)&ss, &sl);
	CHECK(ss.ss_family == AF_INET, "getsockname after ADDRFORM: family %d, want AF_INET", ss.ss_family);

	struct sockaddr un = { .sa_family = AF_UNSPEC };
	r = connect(fd, &un, sizeof un) ? -errno : 0;
	CHECK(r == 0, "connect(AF_UNSPEC) on a connected TCP socket: %d", r);
	sl = sizeof ss;
	CHECK(getpeername(fd, (void *)&ss, &sl) == -1 && errno == ENOTCONN, "a peer left after the disconnect");
	struct sockaddr_in b4 = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_ANY) };
	r = bind(fd, (void *)&b4, sizeof b4) ? -errno : 0;
	CHECK(r == 0, "bind after the disconnect: %d", r);
	CHECK(listen(fd, 5) == 0, "listen after the disconnect: %s", strerror(errno));
	sl = sizeof b4;
	getsockname(fd, (void *)&b4, &sl);
	struct sockaddr_in to2 = { .sin_family = AF_INET, .sin_port = b4.sin_port, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	int c2 = socket(AF_INET, SOCK_STREAM, 0);
	CHECK(connect(c2, (void *)&to2, sizeof to2) == 0, "connect to the re-listened socket: %s", strerror(errno));
	int a2 = accept(fd, NULL, NULL);
	CHECK(a2 >= 0, "accept on the re-listened socket: %s", strerror(errno));

	int c6 = socket(AF_INET6, SOCK_STREAM, 0);
	struct sockaddr_in6 lo6 = { .sin6_family = AF_INET6, .sin6_port = a6.sin6_port, .sin6_addr = IN6ADDR_LOOPBACK_INIT };
	fcntl(c6, F_SETFL, O_NONBLOCK);   /* a host without IPv6 loopback skips this part */
	int cr = connect(c6, (void *)&lo6, sizeof lo6);
	struct pollfd pw = { c6, POLLOUT, 0 };
	int err = 0;
	socklen_t el = sizeof err;
	if ((cr == 0 || (errno == EINPROGRESS && poll(&pw, 1, 1000) == 1 &&
	                 !getsockopt(c6, SOL_SOCKET, SO_ERROR, &err, &el) && !err))) {
		int f6 = accept(l, NULL, NULL);
		CHECK(addrform(f6, AF_INET) == -EADDRNOTAVAIL, "ADDRFORM with an IPv6 peer: not EADDRNOTAVAIL");
		close(f6);
	}
	close(c6); close(a2); close(c2); close(fd); close(c); close(l);
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
