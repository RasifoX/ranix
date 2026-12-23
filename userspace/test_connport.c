/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The port a connecting TCP socket gets for itself. It is never one that another
 * socket is bound to, not the listener's own either; and no two connections have
 * the same two ends: with the ports named by bind, the second is EADDRNOTAVAIL,
 * and once the first only waits for the end of its TIME_WAIT, the next takes its
 * place after a while. Whatever the answer is, it is there at once. IPv4 and IPv6.
 * Prints OK. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

static int bad, family;
static const char *ip;

static void want(const char *what, long got, long is)
{
	if (got == is) return;
	printf("FAIL %s, %s: %ld, not %ld\n", ip, what, got, is);
	bad = 1;
}

union addr { struct sockaddr a; struct sockaddr_in v4; struct sockaddr_in6 v6; };

static socklen_t here(union addr *u, int port)
{
	memset(u, 0, sizeof *u);
	u->a.sa_family = (sa_family_t)family;
	if (family == AF_INET) { u->v4.sin_addr.s_addr = htonl(INADDR_LOOPBACK); u->v4.sin_port = htons((uint16_t)port); return sizeof u->v4; }
	u->v6.sin6_addr = in6addr_loopback;
	u->v6.sin6_port = htons((uint16_t)port);
	return sizeof u->v6;
}

static int port_of(int s)
{
	union addr u;
	socklen_t len = sizeof u;
	if (getsockname(s, &u.a, &len)) return -1;
	return ntohs(family == AF_INET ? u.v4.sin_port : u.v6.sin6_port);
}

/* a socket on port (0: not bound), or -errno */
static int on(int port, int flags)
{
	union addr u;
	socklen_t len = here(&u, port);
	int one = 1, s = socket(family, SOCK_STREAM | flags, 0);
	setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	if (port && bind(s, &u.a, len)) { int e = errno; close(s); return -e; }
	return s;
}

static int listener(int port)
{
	union addr u;
	socklen_t len = here(&u, port);
	int s = socket(family, SOCK_STREAM, 0);
	if (bind(s, &u.a, len) || listen(s, 16)) { close(s); return -1; }
	return s;
}

/* s connects to port here: 0, or -errno; -ETIME without an answer in three seconds */
static int reach(int s, int port)
{
	union addr u;
	socklen_t len = here(&u, port), el = sizeof(int);
	int e = 0;
	fcntl(s, F_SETFL, O_NONBLOCK);
	if (connect(s, &u.a, len) == 0) return 0;
	if (errno != EINPROGRESS) return -errno;
	struct pollfd p = { .fd = s, .events = POLLOUT };
	if (poll(&p, 1, 3000) != 1) return -ETIME;
	getsockopt(s, SOL_SOCKET, SO_ERROR, &e, &el);
	return -e;
}

/* what c says arrives at the end l accepts; that end, or -1 */
static int talks(const char *what, int c, int l)
{
	char x = 0;
	struct pollfd p = { .fd = l, .events = POLLIN };
	int s = poll(&p, 1, 3000) == 1 ? accept(l, NULL, NULL) : -1;
	if (s < 0) { want(what, -ETIME, 0); return -1; }
	p.fd = s;
	want(what, send(c, "y", 1, MSG_NOSIGNAL), 1);
	want(what, poll(&p, 1, 3000) == 1 && recv(s, &x, 1, 0) == 1 ? x : 0, 'y');
	return s;
}

/* a socket bound to port that had a connection to l and gave it up again: the
 * port is still its own */
static int left_bound(int port, int l)
{
	struct sockaddr none = { .sa_family = AF_UNSPEC };
	int s = on(port, 0);
	if (s < 0) return -1;
	want("a connection from a bound port", reach(s, port_of(l)), 0);
	int end = talks("its byte", s, l);
	want("connect to no address", connect(s, &none, sizeof none), 0);
	if (end >= 0) close(end);
	return s;
}

/* the ports ahead of the next connection's have a listener, every fourth a socket
 * that is only bound, and each connection goes to the listener on the port that
 * would be its own turn */
static void not_the_bound(void)
{
	enum { N = 48 };
	int on_port[N], l = listener(0), first, last;
	int c = on(0, 0);
	want("a first connection", reach(c, port_of(l)), 0);
	close(accept(l, NULL, NULL));
	first = 1 + port_of(c);
	last = first - 1;
	close(c);
	for (int i = 0; i < N; i++)
		on_port[i] = first + i > 65535 ? -1 : i % 4 == 3 ? left_bound(first + i, l) : listener(first + i);
	for (int i = 0; i < N && !bad; i++) {
		int at = last + 1 - first;   /* whose turn it is */
		int to = at >= 0 && at < N && at % 4 != 3 && on_port[at] >= 0 ? on_port[at] : l;
		c = on(0, 0);
		want("connect to a listener on the next port", reach(c, port_of(to)), 0);
		last = port_of(c);
		for (int k = 0; k < N; k++)
			if (on_port[k] >= 0 && last == first + k) want("a port another socket is bound to", last, 0);
		int s = bad ? -1 : talks("a byte over it", c, to);
		if (s >= 0) close(s);
		close(c);
	}
	for (int i = 0; i < N; i++) if (on_port[i] >= 0) close(on_port[i]);
	close(l);
}

static void same_ends(void)
{
	int l = listener(0), l2 = listener(0), to = port_of(l), a, b, sa, sb, r;
	a = on(0, 0);   /* a port that is free */
	want("a connection", reach(a, to), 0);
	int port = port_of(a);
	sa = talks("its byte", a, l);
	close(a); close(sa);
	port = port > 65000 ? port - 500 : port + 300;
	while ((a = on(port, 0)) < 0) port--;
	want("a connection from a named port", reach(a, to), 0);
	sa = talks("its byte", a, l);

	b = on(port, 0);
	want("the port again, with SO_REUSEADDR", b < 0 ? b : 0, 0);
	want("a second connection with the same two ends", reach(b, to), -EADDRNOTAVAIL);
	close(b);
	b = on(port, 0);
	want("the same port to another listener", reach(b, port_of(l2)), 0);
	sb = talks("a byte to the other listener", b, l2);
	want("the first still speaks", send(a, "z", 1, MSG_NOSIGNAL), 1);
	char x = 0;
	want("and is heard", recv(sa, &x, 1, 0) == 1 ? x : 0, 'z');
	close(b); close(sb);

	/* the client closes first, so it is the one that waits */
	close(a);
	usleep(50000);
	close(sa);
	usleep(50000);
	b = on(port, 0);
	r = reach(b, to);
	if (r != 0) want("the ends of one in TIME_WAIT", r, -EADDRNOTAVAIL);
	else if ((sb = talks("a byte over the ends of one in TIME_WAIT", b, l)) >= 0) close(sb);
	close(b);
	if (r != 0) {
		usleep(2200000);
		b = on(port, 0);
		want("the ends of one in TIME_WAIT, two seconds later", reach(b, to), 0);
		if ((sb = talks("a byte over them", b, l)) >= 0) close(sb);
		close(b);
	}
	close(l); close(l2);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	for (int i = 0; i < 2; i++) {
		family = i ? AF_INET6 : AF_INET;
		ip = i ? "IPv6" : "IPv4";
		int l = listener(0);
		if (l < 0) { printf("%s: no loopback address, left out\n", ip); continue; }
		close(l);
		not_the_bound();
		same_ends();
	}
	if (!bad) printf("OK\n");
	return bad;
}
