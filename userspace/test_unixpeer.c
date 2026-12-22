/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Who is at the other end: accept(), getpeername(), recvfrom() and recvmsg()
 * name an AF_UNIX peer that has a name, also once it closed, and recvfrom() on
 * TCP names nobody. A datagram socket's peer is where connect() sent it, until
 * connect() with AF_UNSPEC. */
#include <errno.h>
#include <netinet/in.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define NAME_OFF offsetof(struct sockaddr_un, sun_path)

static int fails;

static void check(int ok, const char *what, long got)
{
	if (ok) return;
	printf("FAIL: %s (got %ld, errno %d %s)\n", what, got, errno, strerror(errno));
	fails++;
}

typedef struct {
	struct sockaddr_un a;
	socklen_t len;
} name_t;

/* an abstract name of this process, told apart by tag */
static name_t name_of(char tag)
{
	name_t n = { .a = { .sun_family = AF_UNIX } };
	n.len = (socklen_t)(NAME_OFF + 1 + (size_t)snprintf(n.a.sun_path + 1, sizeof(n.a.sun_path) - 1, "unixpeer.%d.%c", (int)getpid(), tag));
	return n;
}

static int bound(int type, const name_t *n)
{
	int fd = socket(AF_UNIX, type, 0);
	check(bind(fd, (const struct sockaddr *)&n->a, n->len) == 0, "bind", -1);
	return fd;
}

static void is(const struct sockaddr_un *a, socklen_t len, const name_t *want, const char *what)
{
	check(len == want->len && !memcmp(a, &want->a, len), what, len);
}

static void peer_is(int fd, const name_t *want, const char *what)
{
	struct sockaddr_un a = { 0 };
	socklen_t len = sizeof(a);
	int r = getpeername(fd, (struct sockaddr *)&a, &len);
	check(r == 0, what, r);
	is(&a, len, want, what);
}

/* n bytes (0: the end) are taken from fd, with the name they came from in *a */
static socklen_t take_n(int fd, struct sockaddr_un *a, int with_msg, int flags, long n)
{
	char c;
	struct iovec v = { &c, 1 };
	struct msghdr m = { .msg_name = a, .msg_namelen = sizeof(*a), .msg_iov = &v, .msg_iovlen = 1 };
	socklen_t len = sizeof(*a);
	memset(a, 0, sizeof(*a));
	long r = with_msg ? recvmsg(fd, &m, flags) : recvfrom(fd, &c, 1, flags, (struct sockaddr *)a, &len);
	check(r == n, with_msg ? "recvmsg" : "recvfrom", r);
	return with_msg ? m.msg_namelen : len;
}

/* one byte */
static socklen_t take(int fd, struct sockaddr_un *a, int with_msg)
{
	return take_n(fd, a, with_msg, 0, 1);
}

/* a connection between two named ends */
static void connection(int type)
{
	name_t sn = name_of('s'), cn = name_of('c');
	struct sockaddr_un a = { 0 };
	socklen_t len = sizeof(a);
	int ls = bound(type, &sn), c = bound(type, &cn);
	check(listen(ls, 1) == 0 && connect(c, (struct sockaddr *)&sn.a, sn.len) == 0, "connect", -1);
	int s = accept(ls, (struct sockaddr *)&a, &len);
	is(&a, len, &cn, "accept()'s name of a client");
	peer_is(s, &cn, "the client, to the server");
	peer_is(c, &sn, "the server, to the client");
	check(write(c, "abcd", 4) == 4, "write", -1);
	for (int i = 0; i < 2; i++) {
		len = take_n(s, &a, i, MSG_PEEK, 1);
		is(&a, len, &cn, i ? "recvmsg()'s name with MSG_PEEK" : "recvfrom()'s name with MSG_PEEK");
		len = take(s, &a, i);
		is(&a, len, &cn, i ? "recvmsg()'s name" : "recvfrom()'s name");
		if (type == SOCK_SEQPACKET) check(write(c, "x", 1) == 1, "write", -1);
	}
	close(c);
	if (type == SOCK_STREAM)
		for (int i = 0; i < 2; i++) {
			len = take(s, &a, i);
			is(&a, len, &cn, i ? "recvmsg()'s name once the client closed" : "recvfrom()'s name once the client closed");
		}
	else
		take(s, &a, 0);
	for (int i = 0; i < 2; i++) {
		len = take_n(s, &a, i, 0, 0);
		check(len == 0, i ? "the end names nobody (recvmsg)" : "the end names nobody (recvfrom)", len);
	}
	peer_is(s, &cn, "the client once it closed");
	close(s);
	close(ls);
}

/* nobody is named: no name, not one of zeros */
static void no_name(void)
{
	char b[4];
	struct sockaddr_un a;
	struct sockaddr_in in = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t len = sizeof(in);
	int p[2], ls = socket(AF_INET, SOCK_STREAM, 0), c = socket(AF_INET, SOCK_STREAM, 0);
	check(bind(ls, (struct sockaddr *)&in, len) == 0 && listen(ls, 1) == 0 &&
	      getsockname(ls, (struct sockaddr *)&in, &len) == 0, "a TCP listener", -1);
	check(connect(c, (struct sockaddr *)&in, sizeof(in)) == 0, "a TCP connection", -1);
	int s = accept(ls, NULL, NULL);
	check(write(s, "xy", 2) == 2, "write", -1);
	for (int i = 0; i < 2; i++) {
		len = take(c, &a, i);
		check(len == 0, "a TCP receive names nobody", len);
	}
	close(s);
	close(c);
	close(ls);

	name_t none = { .a = { .sun_family = AF_UNIX }, .len = NAME_OFF };
	check(socketpair(AF_UNIX, SOCK_STREAM, 0, p) == 0, "socketpair", -1);
	peer_is(p[0], &none, "a pair's peer has no name");
	check(write(p[1], "xy", 2) == 2, "write", -1);
	for (int i = 0; i < 2; i++) {
		len = take(p[0], &a, i);
		check(len == 0, "a pair's peer names nobody", len);
	}
	close(p[1]);
	len = sizeof(a);
	check(recvfrom(p[0], b, 1, 0, (struct sockaddr *)&a, &len) == 0 && len == 0, "the end of the stream names nobody", len);
	close(p[0]);
}

/* the sender of each datagram, not the one the socket is connected to */
static void senders(void)
{
	name_t to = name_of('t'), from = name_of('f');
	struct sockaddr_un a;
	int s = bound(SOCK_DGRAM, &to), named = bound(SOCK_DGRAM, &from), plain = socket(AF_UNIX, SOCK_DGRAM, 0);
	for (int i = 0; i < 2; i++) {
		check(sendto(named, "x", 1, 0, (struct sockaddr *)&to.a, to.len) == 1, "sendto", -1);
		is(&a, take_n(s, &a, i, MSG_PEEK, 1), &from, "a datagram's sender with MSG_PEEK");
		is(&a, take(s, &a, i), &from, "a datagram's sender");
		check(sendto(plain, "x", 1, 0, (struct sockaddr *)&to.a, to.len) == 1, "sendto", -1);
		socklen_t len = take(s, &a, i);
		check(len == 0, "a sender without a name", len);
	}
	close(plain);
	close(named);
	close(s);
}

static void datagrams(void)
{
	name_t sn = name_of('d'), other = name_of('e');
	struct sockaddr none = { .sa_family = AF_UNSPEC };
	struct sockaddr_un a;
	socklen_t len = sizeof(a);
	int s = bound(SOCK_DGRAM, &sn), o = bound(SOCK_DGRAM, &other), c = socket(AF_UNIX, SOCK_DGRAM, 0);
	int r = getpeername(c, (struct sockaddr *)&a, &len);
	check(r == -1 && errno == ENOTCONN, "a datagram socket without a peer: ENOTCONN", r);
	check(connect(c, (struct sockaddr *)&sn.a, sn.len) == 0, "connect", -1);
	peer_is(c, &sn, "a datagram socket's peer");
	check(connect(c, (struct sockaddr *)&other.a, other.len) == 0, "connect to another", -1);
	peer_is(c, &other, "a datagram socket's new peer");
	close(o);
	peer_is(c, &other, "a datagram socket's peer once that closed");
	check(connect(c, &none, sizeof(none)) == 0, "connect with AF_UNSPEC", -1);
	r = getpeername(c, (struct sockaddr *)&a, &len);
	check(r == -1 && errno == ENOTCONN, "the peer after that: ENOTCONN", r);
	r = (int)send(c, "x", 1, 0);
	check(r == -1 && errno == ENOTCONN, "send() after that: ENOTCONN", r);
	close(c);
	close(s);

	/* a stream has no such call */
	c = socket(AF_UNIX, SOCK_STREAM, 0);
	r = connect(c, &none, sizeof(none));
	check(r == -1 && errno == EINVAL, "connect of a stream with AF_UNSPEC: EINVAL", r);
	close(c);
}

int main(void)
{
	connection(SOCK_STREAM);
	connection(SOCK_SEQPACKET);
	no_name();
	senders();
	datagrams();
	printf(fails ? "FAIL (%d)\n" : "OK\n", fails);
	return fails != 0;
}
