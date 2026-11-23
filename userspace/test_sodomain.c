/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* getsockopt SO_DOMAIN and SO_PROTOCOL: what a socket is, asked of its fd. A
 * program handed a socket fd (inetd, systemd socket activation, CPython's
 * socket(fileno=)) learns its family and protocol this way; both were
 * ENOPROTOOPT. The protocol is the real one even when 0 was asked for at
 * socket(). Prints OK. */
#include <netinet/in.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

static int get(int fd, int opt)
{
	int v = -1; socklen_t l = sizeof v;
	return getsockopt(fd, SOL_SOCKET, opt, &v, &l) == 0 ? v : -100;
}

int main(void)
{
	struct { int domain, type, proto, want_proto; const char *what; } c[] = {
		{ AF_INET,  SOCK_STREAM, 0,           IPPROTO_TCP, "inet stream" },
		{ AF_INET,  SOCK_DGRAM,  0,           IPPROTO_UDP, "inet dgram" },
		{ AF_INET6, SOCK_STREAM, 0,           IPPROTO_TCP, "inet6 stream" },
		{ AF_INET6, SOCK_DGRAM,  IPPROTO_UDP, IPPROTO_UDP, "inet6 dgram" },
		{ AF_UNIX,  SOCK_STREAM, 0,           0,           "unix stream" },
	};
	for (unsigned i = 0; i < sizeof c / sizeof c[0]; i++) {
		int fd = socket(c[i].domain, c[i].type, c[i].proto);
		if (fd < 0) { printf("FAIL socket %s\n", c[i].what); return 1; }
		int d = get(fd, SO_DOMAIN), p = get(fd, SO_PROTOCOL);
		if (d != c[i].domain) { printf("FAIL %s: SO_DOMAIN %d\n", c[i].what, d); return 1; }
		if (p != c[i].want_proto) { printf("FAIL %s: SO_PROTOCOL %d\n", c[i].what, p); return 1; }
		int one = 1;
		if (setsockopt(fd, SOL_SOCKET, SO_DOMAIN, &one, sizeof one) == 0) { printf("FAIL %s: SO_DOMAIN set\n", c[i].what); return 1; }
		close(fd);
	}
	puts("OK");
	return 0;
}
