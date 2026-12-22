// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* What the peer of a TCP socket hears when it is closed. All was read: the end of the
 * stream, 0. Something was left unread, or SO_LINGER had no time: a reset, for data was
 * lost (RFC 2525, 2.17). It was the end of the stream in every case, so a client whose
 * request a server had thrown away took it for served. A reset connection leaves no
 * TIME_WAIT behind: its port can be bound again. And what was held back for one
 * connection is gone with it. Prints OK or FAIL lines; passes on Linux 6.1. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
static const char *what, *net;
#define IS(expr, want) do { long got = (expr), exp = (want); if (got != exp) { printf("FAIL %s, %s: line %d, %s is %ld, not %ld\n", what, net, __LINE__, #expr, got, exp); fails++; } } while (0)

static int family;
static union { struct sockaddr sa; struct sockaddr_in v4; struct sockaddr_in6 v6; } at;   /* of end B */
static void joined(int s[2])
{
	int ls = socket(family, SOCK_STREAM | SOCK_CLOEXEC, 0);
	socklen_t l = family == AF_INET ? sizeof at.v4 : sizeof at.v6;
	memset(&at, 0, sizeof at);
	at.sa.sa_family = (sa_family_t)family;
	if (family == AF_INET) at.v4.sin_addr.s_addr = htonl(INADDR_LOOPBACK); else at.v6.sin6_addr = in6addr_loopback;
	s[0] = socket(family, SOCK_STREAM | SOCK_CLOEXEC, 0);
	s[1] = socket(family, SOCK_STREAM | SOCK_CLOEXEC, 0);
	/* B connects, so that its port is its own and not the listener's */
	if (bind(ls, &at.sa, l) || listen(ls, 1) || getsockname(ls, &at.sa, &l) || connect(s[1], &at.sa, l)) { perror("connection"); exit(1); }
	close(s[0]);
	if ((s[0] = accept4(ls, NULL, NULL, SOCK_CLOEXEC)) < 0 || getsockname(s[1], &at.sa, &l)) { perror("accept"); exit(1); }
	close(ls);
}

/* until n bytes wait to be read at s */
static void arrived(int s, int n) { char b[64]; for (int i = 0; i < 5000 && recv(s, b, sizeof b, MSG_PEEK | MSG_DONTWAIT) < n; i++) usleep(1000); }
static void linger(int s, int on, int secs) { struct linger l = { on, secs }; if (setsockopt(s, SOL_SOCKET, SO_LINGER, &l, sizeof l)) perror("SO_LINGER"); }
static int pending(int s) { int e = -1; socklen_t l = sizeof e; getsockopt(s, SOL_SOCKET, SO_ERROR, &e, &l); return e; }
static int next(int s) { char c; ssize_t n = read(s, &c, 1); return n < 0 ? -errno : (int)n; }

/* until the peer's end, or an error, is there at s */
static int ended(int s)
{
	struct pollfd p = { s, POLLIN | POLLRDHUP, 0 };
	for (int i = 0; i < 5000 && !(p.revents & (POLLRDHUP | POLLERR)); i++) { poll(&p, 1, 1); if (!(p.revents & (POLLRDHUP | POLLERR))) usleep(1000); }
	return p.revents;
}

/* What A, the peer, finds after B is gone: `data` bytes B had sent, then `end` once, and 0 from then on. */
static void hears(int a, int data, int end)
{
	IS(!!(ended(a) & POLLERR), end == -ECONNRESET);
	for (int i = 0; i < data; i++) IS(next(a), 1);
	IS(next(a), end);
	IS(next(a), 0);
	IS(pending(a), 0);
}

static int rebind(void)   /* B's port, without SO_REUSEADDR */
{
	int s = socket(family, SOCK_STREAM | SOCK_CLOEXEC, 0);
	int r = bind(s, &at.sa, family == AF_INET ? sizeof at.v4 : sizeof at.v6) ? errno : 0;
	close(s);
	return r;
}

static void all(void)
{
	int s[2], st;
	char b[64];

	what = "all read";
	joined(s); IS(write(s[0], "hello", 5), 5); arrived(s[1], 5); IS(read(s[1], b, 64), 5); IS(write(s[1], "by", 2), 2);
	close(s[1]); hears(s[0], 2, 0); close(s[0]);

	what = "nothing sent";
	joined(s); close(s[1]); hears(s[0], 0, 0); close(s[0]);

	what = "all read, SO_LINGER with a time";
	joined(s); linger(s[1], 1, 5); IS(write(s[1], "by", 2), 2); close(s[1]); hears(s[0], 2, 0); close(s[0]);

	what = "unread";
	joined(s); IS(write(s[0], "hello", 5), 5); arrived(s[1], 5);
	close(s[1]); hears(s[0], 0, -ECONNRESET); IS(rebind(), 0); close(s[0]);

	what = "unread, with an answer sent";
	joined(s); IS(write(s[0], "hello", 5), 5); arrived(s[1], 5); IS(write(s[1], "by", 2), 2); arrived(s[0], 2);
	close(s[1]); hears(s[0], 2, -ECONNRESET); close(s[0]);

	what = "partly read";
	joined(s); IS(write(s[0], "hello", 5), 5); arrived(s[1], 5); IS(read(s[1], b, 4), 4);
	close(s[1]); hears(s[0], 0, -ECONNRESET); close(s[0]);

	what = "only peeked at";
	joined(s); IS(write(s[0], "hello", 5), 5); arrived(s[1], 5); IS(recv(s[1], b, 64, MSG_PEEK), 5);
	close(s[1]); hears(s[0], 0, -ECONNRESET); close(s[0]);

	what = "unread, after the peer's end";
	joined(s); IS(write(s[0], "hello", 5), 5); shutdown(s[0], SHUT_WR); arrived(s[1], 5);
	close(s[1]); hears(s[0], 0, -ECONNRESET); close(s[0]);

	what = "unread, after its own end";   /* the peer had the end of the stream: a reset is no error of its reads */
	joined(s); shutdown(s[1], SHUT_WR); IS(next(s[0]), 0); IS(write(s[0], "hello", 5), 5); arrived(s[1], 5);
	close(s[1]);
	for (int i = 0; i < 5000 && !(st = pending(s[0])); i++) usleep(1000);
	IS(st, EPIPE); IS(next(s[0]), 0); IS(write(s[0], "x", 1) < 0 ? errno : 0, EPIPE); close(s[0]);

	what = "unread, after both ends";   /* nobody waits any more: no reset */
	joined(s); shutdown(s[1], SHUT_WR); IS(next(s[0]), 0); IS(write(s[0], "hello", 5), 5); shutdown(s[0], SHUT_WR); ended(s[1]);
	close(s[1]); usleep(20000); IS(pending(s[0]), 0); IS(next(s[0]), 0); close(s[0]);

	what = "SO_LINGER without a time";
	joined(s); linger(s[1], 1, 0); close(s[1]); hears(s[0], 0, -ECONNRESET); IS(rebind(), 0); close(s[0]);

	what = "SO_LINGER without a time, with data sent";
	joined(s); linger(s[1], 1, 0); IS(write(s[1], "by", 2), 2); arrived(s[0], 2);
	close(s[1]); hears(s[0], 2, -ECONNRESET); close(s[0]);

	what = "SO_LINGER set and taken back";
	joined(s); linger(s[1], 1, 0); linger(s[1], 0, 0); close(s[1]); hears(s[0], 0, 0); close(s[0]);

	what = "unread, one of two descriptors";   /* the socket lives on with the other */
	joined(s); IS(write(s[0], "hello", 5), 5); arrived(s[1], 5); int d = dup(s[1]);
	close(s[1]); IS(read(d, b, 64), 5); IS(write(d, "by", 2), 2); close(d); hears(s[0], 2, 0); close(s[0]);

	what = "unread, its program killed";
	joined(s); IS(write(s[0], "hello", 5), 5); arrived(s[1], 5);
	pid_t p = fork();
	if (!p) { close(s[0]); for (;;) pause(); }
	close(s[1]); kill(p, SIGKILL); waitpid(p, &st, 0);
	hears(s[0], 0, -ECONNRESET); close(s[0]);
}

/* Bytes held back for one connection (TCP_CORK, MSG_MORE) are not for the next one's peer. */
static void held(int more)
{
	int s[2], a, ls = socket(family, SOCK_STREAM | SOCK_CLOEXEC, 0), one = 1, none = 0;
	socklen_t l = family == AF_INET ? sizeof at.v4 : sizeof at.v6;
	struct sockaddr un = { .sa_family = AF_UNSPEC };
	char b[16] = "";

	what = more ? "MSG_MORE, then another peer" : "TCP_CORK, then another peer";
	joined(s);
	if (!more) setsockopt(s[1], IPPROTO_TCP, TCP_CORK, &one, sizeof one);
	IS(send(s[1], "old", 3, more ? MSG_MORE : 0), 3);
	IS(connect(s[1], &un, sizeof un), 0);
	hears(s[0], 0, -ECONNRESET);
	if (family == AF_INET) at.v4.sin_port = 0; else at.v6.sin6_port = 0;
	if (bind(ls, &at.sa, l) || listen(ls, 1) || getsockname(ls, &at.sa, &l) || connect(s[1], &at.sa, l) || (a = accept4(ls, NULL, NULL, SOCK_CLOEXEC)) < 0) { perror("another peer"); exit(1); }
	IS(send(s[1], "new", 3, 0), 3);
	if (!more) setsockopt(s[1], IPPROTO_TCP, TCP_CORK, &none, sizeof none);
	shutdown(s[1], SHUT_WR);
	IS(recv(a, b, sizeof b, MSG_WAITALL), 3);
	IS(strcmp(b, "new"), 0);
	close(a); close(ls); close(s[0]); close(s[1]);
}

int main(void)
{
	alarm(60);
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGPIPE, SIG_IGN);
	family = AF_INET, net = "IPv4"; all(); held(0); held(1);
	family = AF_INET6, net = "IPv6"; all(); held(0); held(1);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
