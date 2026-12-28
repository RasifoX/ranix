/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A datagram socket that connect() gave a port hears its peer before it has sent anything
 * itself; disconnected it loses that port, and one it was bound to it keeps. */
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static int bad;
#define CHECK(c, m) do { if (!(c)) { bad++; puts("FAIL " m); } } while (0)

static int hears(int from, int s, const struct sockaddr_in *to)
{
	char b[8] = "";
	sendto(from, "hello", 5, 0, (const void *)to, sizeof *to);
	return recv(s, b, sizeof b, 0) == 5 && !memcmp(b, "hello", 5);
}

int main(void)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) }, me, none = { .sin_family = AF_UNSPEC };
	struct timeval t = { 0, 300000 };
	socklen_t l = sizeof a;
	int peer = socket(AF_INET, SOCK_DGRAM, 0), s = socket(AF_INET, SOCK_DGRAM, 0), b = socket(AF_INET, SOCK_DGRAM, 0);
	struct ifreq r = { .ifr_name = "lo" };
	ioctl(s, SIOCGIFFLAGS, &r);
	r.ifr_flags |= IFF_UP;
	ioctl(s, SIOCSIFFLAGS, &r);
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t);
	setsockopt(b, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t);
	CHECK(!bind(peer, (void *)&a, l) && !getsockname(peer, (void *)&a, &l), "bind");
	CHECK(!connect(s, (void *)&a, l) && !getsockname(s, (void *)&me, &l) && me.sin_port, "connect gives a port");
	CHECK(hears(peer, s, &me), "the peer speaks first");
	CHECK(!connect(s, (void *)&none, sizeof none), "disconnect");
	CHECK(!hears(peer, s, &me), "the port was given back");
	CHECK(!connect(s, (void *)&a, l) && !getsockname(s, (void *)&me, &l) && hears(peer, s, &me), "connected again");
	me.sin_port = 0;
	CHECK(!bind(b, (void *)&me, l) && !getsockname(b, (void *)&me, &l) && hears(peer, b, &me), "bound");
	close(peer); close(s); close(b);
	puts(bad ? "FAIL" : "OK");
	return bad != 0;
}
