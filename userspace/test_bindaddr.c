/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A socket's address counts beside its port, for TCP and UDP: two sockets on
 * one port with different addresses do not meet, one on an address and one on
 * all do; each hears what is for its own address and nothing else, the one
 * that names the address before the one that takes all; a connected datagram
 * socket hears its peer alone; connections that differ in our address only are
 * two connections. Last line OK, or the number of failures. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fflush(stdout); fails++; } while (0)
enum { REUSEADDR = 1, REUSEPORT = 2, V6ONLY = 4 };

static socklen_t mk(struct sockaddr_storage *ss, const char *a, int port)
{
	memset(ss, 0, sizeof *ss);
	if (strchr(a, ':')) {
		struct sockaddr_in6 *s = (void *)ss;
		s->sin6_family = AF_INET6; s->sin6_port = htons(port); inet_pton(AF_INET6, a, &s->sin6_addr);
		return sizeof *s;
	}
	struct sockaddr_in *s = (void *)ss;
	s->sin_family = AF_INET; s->sin_port = htons(port); inet_pton(AF_INET, a, &s->sin_addr);
	return sizeof *s;
}

/* a bound socket (and listening, for TCP with lst), or -errno */
static int bound(int type, const char *a, int port, int opt, int lst)
{
	struct sockaddr_storage ss;
	socklen_t l = mk(&ss, a, port);
	int s = socket(ss.ss_family, type | SOCK_CLOEXEC, 0), one = 1, e = 0;
	if (s < 0) return -errno;
	if (opt & REUSEADDR) setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, 4);
	if (opt & REUSEPORT) setsockopt(s, SOL_SOCKET, SO_REUSEPORT, &one, 4);
	if (ss.ss_family == AF_INET6) { int v = !!(opt & V6ONLY); setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, &v, 4); }
	if (bind(s, (void *)&ss, l) || (lst && listen(s, 8))) { e = errno; close(s); return -e; }
	return s;
}

static int ready(int fd, int ms) { struct pollfd p = { fd, POLLIN, 0 }; return poll(&p, 1, ms) == 1 && (p.revents & POLLIN); }

/* connect to a:port, from s if it is given; a socket or -errno */
static int dial(int s, const char *a, int port)
{
	struct sockaddr_storage ss;
	socklen_t l = mk(&ss, a, port);
	if (s < 0) s = socket(ss.ss_family, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (connect(s, (void *)&ss, l)) { int e = errno; close(s); return -e; }
	return s;
}

/* a connection to a:port comes out of listener want, not of other */
static void reaches(const char *a, int port, int want, int other, const char *what)
{
	int c = dial(-1, a, port);
	if (c < 0) { FAIL("%s: connect to %s: %s", what, a, strerror(-c)); return; }
	if (!ready(want, 2000)) FAIL("%s: %s did not reach its listener", what, a);
	else {
		int n = accept(want, NULL, NULL);
		struct sockaddr_storage ss;
		socklen_t l = sizeof ss;
		char t[64] = "";
		getsockname(n, (void *)&ss, &l);
		inet_ntop(ss.ss_family, ss.ss_family == AF_INET ? (void *)&((struct sockaddr_in *)&ss)->sin_addr
			  : (void *)&((struct sockaddr_in6 *)&ss)->sin6_addr, t, sizeof t);
		if (!strstr(t, a)) FAIL("%s: accepted on %s, want %s", what, t, a);
		close(n);
	}
	if (other >= 0 && ready(other, 50)) { FAIL("%s: %s reached the other listener", what, a); close(accept(other, NULL, NULL)); }
	close(c);
}

static void binds(int type, int lst, const char *name)
{
	int port = 20053, a, b, r;
	if ((a = bound(type, "127.0.0.53", port, 0, lst)) < 0) { FAIL("%s bind: %s", name, strerror(-a)); return; }
	if ((b = bound(type, "127.0.0.54", port, 0, lst)) < 0) FAIL("%s: another address on the port: %s", name, strerror(-b));
	if ((r = bound(type, "127.0.0.53", port, 0, 0)) != -EADDRINUSE) { FAIL("%s: the same address twice: %d", name, r); if (r >= 0) close(r); }
	if ((r = bound(type, "0.0.0.0", port, 0, 0)) != -EADDRINUSE) { FAIL("%s: all addresses beside one: %d", name, r); if (r >= 0) close(r); }
	close(a);
	if (b >= 0) close(b);
	if ((a = bound(type, "0.0.0.0", port, 0, lst)) < 0) { FAIL("%s bind to all: %s", name, strerror(-a)); return; }
	if ((r = bound(type, "127.0.0.53", port, 0, 0)) != -EADDRINUSE) { FAIL("%s: one address beside all: %d", name, r); if (r >= 0) close(r); }
	close(a);
}

static void listeners(void)
{
	int a = bound(SOCK_STREAM, "127.0.0.53", 20153, REUSEADDR | REUSEPORT, 1), r;
	int b = bound(SOCK_STREAM, "127.0.0.54", 20153, REUSEADDR | REUSEPORT, 1);
	if (a < 0) { FAIL("listen: %d", a); return; }
	reaches("127.0.0.53", 20153, a, b, "two listeners");
	if (b >= 0) reaches("127.0.0.54", 20153, b, a, "two listeners");
	if ((r = dial(-1, "127.0.0.1", 20153)) != -ECONNREFUSED) { FAIL("an address nobody listens on: %d", r); if (r >= 0) close(r); }
	if (b >= 0) close(b);
	int w = bound(SOCK_STREAM, "0.0.0.0", 20153, REUSEADDR | REUSEPORT, 1);
	if (w < 0) FAIL("shared port on all addresses: %s", strerror(-w));
	else {
		reaches("127.0.0.53", 20153, a, w, "one and all");
		reaches("127.0.0.1", 20153, w, a, "one and all");
		close(w);
	}
	/* two connections that differ in our address only */
	if ((b = bound(SOCK_STREAM, "127.0.0.54", 20153, REUSEADDR | REUSEPORT, 1)) >= 0) {
		int c1 = bound(SOCK_STREAM, "127.0.0.9", 20160, REUSEADDR | REUSEPORT, 0);
		int c2 = bound(SOCK_STREAM, "127.0.0.9", 20160, REUSEADDR | REUSEPORT, 0);
		c1 = dial(c1, "127.0.0.53", 20153);
		c2 = dial(c2, "127.0.0.54", 20153);
		if (c1 < 0 || c2 < 0) FAIL("one end shared by two connections: %d %d", c1, c2);
		else if (!ready(a, 2000) || !ready(b, 2000)) FAIL("one end shared by two connections: not both arrive");
		else {
			int n1 = accept(a, NULL, NULL), n2 = accept(b, NULL, NULL);
			char x = 0;
			if (write(c1, "1", 1) != 1 || write(c2, "2", 1) != 1) FAIL("write");
			if (!ready(n1, 2000) || read(n1, &x, 1) != 1 || x != '1') FAIL("the first connection got %d", x);
			x = 0;
			if (!ready(n2, 2000) || read(n2, &x, 1) != 1 || x != '2') FAIL("the second connection got %d", x);
			close(n1); close(n2);
		}
		if (c1 >= 0) close(c1);
		if (c2 >= 0) close(c2);
		close(b);
	}
	close(a);
}

static void sendto_(int s, const char *a, int port, const char *what)
{
	struct sockaddr_storage ss;
	socklen_t l = mk(&ss, a, port);
	if (sendto(s, what, strlen(what), 0, (void *)&ss, l) < 0) FAIL("send to %s: %s", a, strerror(errno));
}

static void gets(int s, const char *want, const char *what)
{
	char b[32] = "";
	if (!ready(s, want ? 2000 : 100)) { if (want) FAIL("%s: nothing came", what); return; }
	int n = recv(s, b, sizeof b - 1, 0);
	if (!want) FAIL("%s: heard \"%s\"", what, b);
	else if (n < 0 || strcmp(b, want)) FAIL("%s: heard \"%s\", want \"%s\"", what, b, want);
}

static void datagrams(void)
{
	int a = bound(SOCK_DGRAM, "127.0.0.53", 20253, 0, 0), b = bound(SOCK_DGRAM, "127.0.0.54", 20253, 0, 0);
	int s = socket(AF_INET, SOCK_DGRAM, 0), t = socket(AF_INET, SOCK_DGRAM, 0);
	if (a < 0) { FAIL("udp bind"); return; }
	if (b >= 0) { sendto_(s, "127.0.0.54", 20253, "b"); gets(b, "b", "udp on .54"); }
	sendto_(s, "127.0.0.53", 20253, "a"); gets(a, "a", "udp on .53");
	sendto_(s, "127.0.0.1", 20253, "x"); gets(a, NULL, "udp on .53, for .1");
	if (b >= 0) { gets(b, NULL, "udp on .54, for .1"); close(b); }
	close(a);
	/* connected: the peer and nobody else; replies to a socket with no address of its own */
	int srv = bound(SOCK_DGRAM, "127.0.0.1", 20254, 0, 0), c = bound(SOCK_DGRAM, "127.0.0.1", 20255, 0, 0);
	struct sockaddr_storage ss;
	socklen_t l = mk(&ss, "127.0.0.1", 20254);
	if (connect(c, (void *)&ss, l)) FAIL("udp connect: %s", strerror(errno));
	sendto_(t, "127.0.0.1", 20255, "stranger"); gets(c, NULL, "connected udp, a stranger");
	sendto_(srv, "127.0.0.1", 20255, "peer"); gets(c, "peer", "connected udp, its peer");
	close(c);
	c = socket(AF_INET, SOCK_DGRAM, 0);
	if (connect(c, (void *)&ss, l) || send(c, "q", 1, 0) != 1) FAIL("udp connect: %s", strerror(errno));
	l = sizeof ss;
	char q;
	if (!ready(srv, 2000) || recvfrom(srv, &q, 1, 0, (void *)&ss, &l) != 1) FAIL("udp question");
	else if (sendto(srv, "answer", 6, 0, (void *)&ss, l) != 6) FAIL("udp answer: %s", strerror(errno));
	gets(c, "answer", "udp question and answer");
	close(c); close(srv); close(s); close(t);
}

/* a question and its answer between two sockets that name no address, over each
 * IPv4 address of the machine; and what a bound sender is seen as */
static void every_address(void)
{
	struct ifaddrs *l = NULL;
	int srv = bound(SOCK_DGRAM, "0.0.0.0", 20453, 0, 0), lst = bound(SOCK_STREAM, "0.0.0.0", 20453, 0, 1);
	getifaddrs(&l);
	for (struct ifaddrs *i = l; i; i = i->ifa_next) {
		if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_UP)) continue;
		char a[32], q;
		struct sockaddr_storage ss;
		socklen_t n = sizeof ss;
		inet_ntop(AF_INET, &((struct sockaddr_in *)i->ifa_addr)->sin_addr, a, sizeof a);
		int c = socket(AF_INET, SOCK_DGRAM, 0);
		if (connect(c, (void *)&ss, mk(&ss, a, 20453)) || send(c, "q", 1, 0) != 1) FAIL("udp to %s: %s", a, strerror(errno));
		else if (!ready(srv, 2000) || recvfrom(srv, &q, 1, 0, (void *)&ss, &n) != 1) FAIL("udp to %s: no question", a);
		else { if (sendto(srv, a, strlen(a), 0, (void *)&ss, n) < 0) FAIL("answer: %s", strerror(errno)); gets(c, a, "answer over a machine's own address"); }
		close(c);
		reaches(a, 20453, lst, -1, "a machine's own address");
	}
	freeifaddrs(l);
	close(lst);
	close(srv);
	srv = bound(SOCK_DGRAM, "127.0.0.1", 20454, 0, 0);
	int c = bound(SOCK_DGRAM, "127.0.0.77", 20455, 0, 0);
	struct sockaddr_in from = { 0 };
	socklen_t n = sizeof from;
	char q;
	sendto_(c, "127.0.0.1", 20454, "q");
	if (!ready(srv, 2000) || recvfrom(srv, &q, 1, 0, (void *)&from, &n) != 1) FAIL("from a bound sender: nothing came");
	else if (from.sin_addr.s_addr != inet_addr("127.0.0.77")) FAIL("a sender bound to 127.0.0.77 is seen as %s", inet_ntoa(from.sin_addr));
	close(c);
	close(srv);
}

static void six(void)
{
	int a = bound(SOCK_STREAM, "::", 20353, 0, 1), r;
	if (a == -EAFNOSUPPORT || a == -EADDRNOTAVAIL) { printf("no IPv6: left out\n"); return; }
	if (a < 0) { FAIL("listen on ::: %s", strerror(-a)); return; }
	reaches("127.0.0.2", 20353, a, -1, ":: hears IPv4");
	reaches("::1", 20353, a, -1, ":: hears ::1");
	if ((r = bound(SOCK_STREAM, "::1", 20353, 0, 0)) != -EADDRINUSE) { FAIL("::1 beside ::: %d", r); if (r >= 0) close(r); }
	close(a);
	if ((a = bound(SOCK_STREAM, "::1", 20354, 0, 1)) < 0) { FAIL("listen on ::1: %s", strerror(-a)); return; }
	reaches("::1", 20354, a, -1, "::1");
	if ((r = dial(-1, "127.0.0.1", 20354)) != -ECONNREFUSED) { FAIL("IPv4 to a listener on ::1: %d", r); if (r >= 0) close(r); }
	close(a);
	int u = bound(SOCK_DGRAM, "::", 20355, 0, 0), s4 = socket(AF_INET, SOCK_DGRAM, 0), s6 = socket(AF_INET6, SOCK_DGRAM, 0);
	sendto_(s4, "127.0.0.1", 20355, "four"); gets(u, "four", "udp on ::, IPv4");
	sendto_(s6, "::1", 20355, "six"); gets(u, "six", "udp on ::, IPv6");
	close(u);
	if ((u = bound(SOCK_DGRAM, "::1", 20355, 0, 0)) < 0) FAIL("udp on ::1: %s", strerror(-u));
	sendto_(s4, "127.0.0.1", 20355, "four"); gets(u, NULL, "udp on ::1, IPv4");
	sendto_(s6, "::1", 20355, "six"); gets(u, "six", "udp on ::1");
	close(u); close(s4); close(s6);
}

/* connect picks an address for a socket that named none; taking the peer back
 * takes that address back too, but not one that bind named */
static void disconnected(int family)
{
	int six_ = family == AF_INET6;
	const char *one = six_ ? "::1" : "127.0.0.1";
	int s = bound(SOCK_DGRAM, six_ ? "::" : "0.0.0.0", 20653, 0, 0), tx = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_storage ss;
	struct sockaddr un = { .sa_family = AF_UNSPEC };
	socklen_t l = mk(&ss, one, 20654);
	if (s < 0) { close(tx); return; }
	if (connect(s, (void *)&ss, l) || connect(s, &un, sizeof un)) FAIL("connect and back: %s", strerror(errno));
	sendto_(tx, "127.0.0.9", 20653, "after"); gets(s, "after", six_ ? "disconnected udp6" : "disconnected udp");
	close(s);
	if (!six_ && (s = bound(SOCK_DGRAM, "127.0.0.53", 20653, 0, 0)) >= 0) {
		if (connect(s, (void *)&ss, l) || connect(s, &un, sizeof un)) FAIL("connect and back: %s", strerror(errno));
		sendto_(tx, "127.0.0.9", 20653, "x"); gets(s, NULL, "disconnected udp that named .53");
		sendto_(tx, "127.0.0.53", 20653, "mine"); gets(s, "mine", "disconnected udp that named .53");
		close(s);
	}
	close(tx);
}

/* 127/8 never leaves the machine as a source; without a network there is no
 * route, which is as good */
static void loopback_out(void)
{
	int s = bound(SOCK_DGRAM, "127.0.0.1", 0, 0, 0);
	struct sockaddr_storage ss;
	socklen_t l = mk(&ss, "192.0.2.1", 9);
	if (sendto(s, "x", 1, 0, (void *)&ss, l) != -1 || (errno != EINVAL && errno != ENETUNREACH))
		FAIL("127.0.0.1 to another machine: %s", strerror(errno));
	close(s);
}

int main(void)
{
	alarm(25);   /* a connect that nobody answers */
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct ifreq f = { .ifr_name = "lo", .ifr_flags = IFF_UP };
	if (ioctl(s, SIOCSIFFLAGS, &f)) FAIL("lo up: %s", strerror(errno));
	close(s);
	binds(SOCK_STREAM, 1, "tcp");
	binds(SOCK_DGRAM, 0, "udp");
	listeners();
	datagrams();
	every_address();
	six();
	disconnected(AF_INET);
	disconnected(AF_INET6);
	loopback_out();
	if (fails) printf("FAILED %d\n", fails); else printf("OK\n");
	return fails != 0;
}
