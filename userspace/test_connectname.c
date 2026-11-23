/* SPDX-License-Identifier: EUPL-1.2 */
/* connect() as Linux has it: to a unix socket path that does not exist is
 * ENOENT (refused is for a name with nobody listening; asyncio's
 * test_create_unix_connection_pathlike tells them apart), and a UDP socket
 * has its port once connected, so getsockname names the port its datagrams
 * leave from. An unconnected UDP socket has no peer (getpeername ENOTCONN;
 * asyncio took a 0.0.0.0:0 answer for a connection and replied with send())
 * and send() without an address is EDESTADDRREQ. recvfrom on IPv6 names the
 * datagram's source port, and SO_REUSEADDR does not let a second socket bind
 * a port a TCP socket listens on (EADDRINUSE). Prints OK. */
#include <stdio.h>
#include <errno.h>
#include <unistd.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/un.h>

int main(void)
{
	struct sockaddr_un u = { .sun_family = AF_UNIX, .sun_path = "/tmp/cn_missing.sock" };
	unlink(u.sun_path);
	int us = socket(AF_UNIX, SOCK_STREAM, 0);
	if (connect(us, (void *)&u, sizeof u) != -1 || errno != ENOENT) { printf("FAIL: unix connect to a missing path errno %d, want ENOENT\n", errno); return 1; }
	/* a plain file by that name: refused, as Linux */
	FILE *f = fopen(u.sun_path, "w"); if (f) fclose(f);
	int us2 = socket(AF_UNIX, SOCK_STREAM, 0);
	if (connect(us2, (void *)&u, sizeof u) != -1 || errno != ECONNREFUSED) { printf("FAIL: unix connect to a plain file errno %d, want ECONNREFUSED\n", errno); return 1; }
	unlink(u.sun_path);

	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in a = { .sin_family = AF_INET };
	inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
	socklen_t al = sizeof a;
	if (bind(s, (void *)&a, sizeof a) || getsockname(s, (void *)&a, &al)) { printf("FAIL: bind\n"); return 1; }
	struct sockaddr_in pn; socklen_t pl = sizeof pn;
	if (getpeername(s, (void *)&pn, &pl) != -1 || errno != ENOTCONN) { printf("FAIL: getpeername on unconnected UDP errno %d, want ENOTCONN\n", errno); return 1; }
	if (send(s, "x", 1, 0) != -1 || errno != EDESTADDRREQ) { printf("FAIL: send on unconnected UDP errno %d, want EDESTADDRREQ\n", errno); return 1; }
	int c = socket(AF_INET, SOCK_DGRAM, 0);
	if (connect(c, (void *)&a, sizeof a)) { printf("FAIL: udp connect\n"); return 1; }
	struct sockaddr_in cn; socklen_t cl = sizeof cn;
	getsockname(c, (void *)&cn, &cl);
	if (!cn.sin_port) { printf("FAIL: connected UDP socket reports port 0\n"); return 1; }
	send(c, "x", 1, 0);
	char b[4]; struct sockaddr_in from; socklen_t fl = sizeof from;
	if (recvfrom(s, b, sizeof b, 0, (void *)&from, &fl) != 1) { printf("FAIL: recv\n"); return 1; }
	pl = sizeof pn;
	if (getpeername(c, (void *)&pn, &pl) || pn.sin_port != a.sin_port) { printf("FAIL: getpeername on connected UDP\n"); return 1; }
	if (from.sin_port != cn.sin_port) { printf("FAIL: datagram from port %d, getsockname said %d\n", ntohs(from.sin_port), ntohs(cn.sin_port)); return 1; }
	/* IPv6: the sender's port, not 0 */
	int s6 = socket(AF_INET6, SOCK_DGRAM, 0);
	struct sockaddr_in6 a6 = { .sin6_family = AF_INET6 };
	inet_pton(AF_INET6, "::1", &a6.sin6_addr);
	socklen_t a6l = sizeof a6;
	if (s6 >= 0 && bind(s6, (void *)&a6, sizeof a6) == 0) {
		getsockname(s6, (void *)&a6, &a6l);
		int c6 = socket(AF_INET6, SOCK_DGRAM, 0);
		connect(c6, (void *)&a6, sizeof a6);
		struct sockaddr_in6 c6n; socklen_t c6l = sizeof c6n;
		getsockname(c6, (void *)&c6n, &c6l);
		send(c6, "y", 1, 0);
		struct sockaddr_in6 f6; socklen_t f6l = sizeof f6;
		if (recvfrom(s6, b, sizeof b, 0, (void *)&f6, &f6l) != 1) { printf("FAIL: recv6\n"); return 1; }
		if (!f6.sin6_port || f6.sin6_port != c6n.sin6_port) { printf("FAIL: IPv6 datagram from port %d, sender is on %d\n", ntohs(f6.sin6_port), ntohs(c6n.sin6_port)); return 1; }
	}

	/* SO_REUSEADDR on both does not share a listening port */
	int one = 1;
	int l1 = socket(AF_INET, SOCK_STREAM, 0), l2 = socket(AF_INET, SOCK_STREAM, 0);
	setsockopt(l1, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	setsockopt(l2, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	struct sockaddr_in la = { .sin_family = AF_INET };
	socklen_t lal = sizeof la;
	if (bind(l1, (void *)&la, sizeof la) || listen(l1, 4) || getsockname(l1, (void *)&la, &lal)) { printf("FAIL: listen\n"); return 1; }
	if (bind(l2, (void *)&la, sizeof la) != -1 || errno != EADDRINUSE) { printf("FAIL: second bind on a listening port errno %d, want EADDRINUSE\n", errno); return 1; }
	printf("OK\n");
	return 0;
}
