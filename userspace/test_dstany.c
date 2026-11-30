// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* The wildcard address as a destination is this host, as Linux: a TCP
 * connect to 0.0.0.0:port reaches a listener on the wildcard, a UDP sendto
 * 0.0.0.0:port reaches a socket bound there ("::" for IPv6 is mapped too,
 * as tcp_v6_connect; not checked here, the reference Pi drops IPv6 loopback).
 * Ranix sent the SYN to 0.0.0.0 and the connect hung (LTP connect01),
 * and the sendto was EINVAL (bind05). OK. */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

int main(void)
{
	alarm(10);   /* the old bug hung the connect */
	int l = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in a = { .sin_family = AF_INET };
	socklen_t al = sizeof a;
	if (bind(l, (void *)&a, sizeof a) || listen(l, 1) || getsockname(l, (void *)&a, &al)) { puts("FAIL listen"); return 1; }
	int c = socket(AF_INET, SOCK_STREAM, 0);
	if (connect(c, (void *)&a, sizeof a)) { printf("FAIL TCP connect to 0.0.0.0: errno %d\n", errno); return 1; }
	int s = accept(l, NULL, NULL);
	if (s < 0) { puts("FAIL accept"); return 1; }
	close(s); close(c); close(l);

	int u = socket(AF_INET, SOCK_DGRAM, 0), v = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in ua = { .sin_family = AF_INET };
	al = sizeof ua;
	if (bind(u, (void *)&ua, sizeof ua) || getsockname(u, (void *)&ua, &al)) { puts("FAIL udp bind"); return 1; }
	if (sendto(v, "hi", 2, 0, (void *)&ua, sizeof ua) != 2) { printf("FAIL UDP sendto 0.0.0.0: errno %d\n", errno); return 1; }
	char b[4];
	if (recv(u, b, sizeof b, 0) != 2) { puts("FAIL UDP datagram to 0.0.0.0 not received"); return 1; }
	close(u); close(v);

	puts("OK");
	return 0;
}
