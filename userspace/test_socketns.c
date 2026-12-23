/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A socket belongs to the network namespace it was made in, wherever its user
 * goes later (network_namespaces(7)): a program that opens its sockets, then
 * moves into another namespace, or hands them to one there, goes on over the
 * network they came from. Here the first namespace has its loopback up and the
 * second has not, so whoever goes by the caller's namespace reaches nothing.
 * The namespace a socket was only used from may end before the socket does.
 * Prints OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>

static int bad;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL "); printf(__VA_ARGS__); printf(" (errno %d)\n", errno); bad++; } errno = 0; } while (0)

static int lo_up(void)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct ifreq r = { .ifr_name = "lo", .ifr_flags = IFF_UP | IFF_LOOPBACK };
	int rc = ioctl(s, SIOCSIFFLAGS, &r);
	close(s);
	return rc;
}

/* a socket of the family on its loopback address, with a port of its own; *a gets both */
static int bound(int fam, int type, struct sockaddr_storage *a, socklen_t *len)
{
	int s = socket(fam, type | SOCK_CLOEXEC, 0);
	memset(a, 0, sizeof *a);
	if (fam == AF_INET) {
		struct sockaddr_in *v4 = (void *)a;
		v4->sin_family = AF_INET;
		v4->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		*len = sizeof *v4;
	} else {
		struct sockaddr_in6 *v6 = (void *)a;
		v6->sin6_family = AF_INET6;
		v6->sin6_addr = in6addr_loopback;
		*len = sizeof *v6;
	}
	if (s < 0 || bind(s, (void *)a, *len) || getsockname(s, (void *)a, len)) return -1;
	return s;
}

/* what comes in on s within two seconds, as a string */
static const char *take(int s)
{
	static char b[64];
	struct pollfd p = { .fd = s, .events = POLLIN };
	if (poll(&p, 1, 2000) != 1) return "nothing";
	ssize_t n = recv(s, b, sizeof b - 1, 0);
	b[n > 0 ? n : 0] = 0;
	return n < 0 ? "an error" : b;
}

struct set {
	int fam, udp_in, udp_out, udp_con, tcp_in, tcp_out;
	struct sockaddr_storage u, t;
	socklen_t ul, tl;
};

static void open_set(struct set *x, int fam)
{
	memset(x, 0, sizeof *x);
	x->fam = fam;
	x->udp_in = bound(fam, SOCK_DGRAM, &x->u, &x->ul);
	x->tcp_in = bound(fam, SOCK_STREAM, &x->t, &x->tl);
	CHECK(x->udp_in >= 0 && x->tcp_in >= 0 && listen(x->tcp_in, 4) == 0, "family %d: sockets", fam);
	x->udp_out = socket(fam, SOCK_DGRAM, 0);
	x->udp_con = socket(fam, SOCK_DGRAM, 0);
	x->tcp_out = socket(fam, SOCK_STREAM, 0);
}

static void use_set(struct set *x, const char *when)
{
	const char *f = x->fam == AF_INET ? "IPv4" : "IPv6";
	const char *got;
	CHECK(sendto(x->udp_out, "one", 3, 0, (void *)&x->u, x->ul) == 3, "%s, %s: sendto", when, f);
	got = take(x->udp_in);
	CHECK(!strcmp(got, "one"), "%s, %s: sendto brought %s", when, f, got);
	CHECK(connect(x->udp_con, (void *)&x->u, x->ul) == 0, "%s, %s: connect of a datagram socket", when, f);
	CHECK(send(x->udp_con, "two", 3, 0) == 3, "%s, %s: send", when, f);
	got = take(x->udp_in);
	CHECK(!strcmp(got, "two"), "%s, %s: send brought %s", when, f, got);
	int rc = connect(x->tcp_out, (void *)&x->t, x->tl);
	CHECK(rc == 0, "%s, %s: connect of a stream", when, f);
	if (rc) return;
	int c = accept(x->tcp_in, NULL, NULL);
	CHECK(c >= 0 && send(x->tcp_out, "three", 5, 0) == 5, "%s, %s: accept and send", when, f);
	got = take(c);
	CHECK(!strcmp(got, "three"), "%s, %s: the stream brought %s", when, f, got);
	close(c);
	close(x->tcp_out);
	x->tcp_out = socket(x->fam, SOCK_STREAM, 0);   /* made where the caller is now: see below */
}

/* made in one namespace, used from the next */
static int moved(void)
{
	struct set a, b;
	CHECK(unshare(CLONE_NEWNET) == 0 && lo_up() == 0, "a namespace with its loopback up");
	open_set(&a, AF_INET);
	open_set(&b, AF_INET6);
	CHECK(unshare(CLONE_NEWNET) == 0, "the next namespace");
	use_set(&a, "after the move");
	use_set(&b, "after the move");
	/* and one made here belongs here, where nothing is up */
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	CHECK(sendto(s, "x", 1, 0, (void *)&a.u, a.ul) == -1 && errno == ENETUNREACH, "a new socket's sendto");
	CHECK(connect(a.tcp_out, (void *)&a.t, a.tl) == -1 && errno == ENETUNREACH, "a new stream's connect");
	return bad != 0;
}

/* a namespace a socket was used from ends first */
static int outlived(void)
{
	struct set a;
	CHECK(unshare(CLONE_NEWNET) == 0 && lo_up() == 0, "a namespace with its loopback up");
	open_set(&a, AF_INET);
	for (int i = 0; i < 20; i++) {
		pid_t p = fork();
		if (p == 0) {
			if (unshare(CLONE_NEWNET) || connect(a.udp_con, (void *)&a.u, a.ul)) _exit(1);
			_exit(0);
		}
		int st = -1;
		CHECK(waitpid(p, &st, 0) == p && st == 0, "connect from a namespace that ends, status 0x%x", st);
		CHECK(send(a.udp_con, "four", 4, 0) == 4, "send after that namespace ended");
		const char *got = take(a.udp_in);
		CHECK(!strcmp(got, "four"), "send after that namespace ended brought %s", got);
		if (bad) break;
	}
	return bad != 0;
}

int main(void)
{
	int (*part[])(void) = { moved, outlived };
	setvbuf(stdout, NULL, _IONBF, 0);
	for (unsigned i = 0; i < 2; i++) {
		int st = -1;
		pid_t p = fork();
		if (p == 0) { alarm(30); _exit(part[i]()); }
		if (waitpid(p, &st, 0) != p || st) { printf("FAIL part %u ended with status 0x%x\n", i, st); bad++; }
	}
	if (!bad) printf("OK\n");
	return bad != 0;
}
