/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Ping sockets (icmp(7): SOCK_DGRAM with IPPROTO_ICMP or IPPROTO_ICMPV6), the way
 * ping(8) works without root. The kernel puts the socket's port into the request as
 * its identifier, and the reply comes to that socket and to no other, over IPv4 and
 * over IPv6. A long message leaves and comes back whole. The last line is OK. */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int fails;
#define CHECK(ok, ...) do { if (!(ok)) { fails++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); } } while (0)

typedef struct { int v6; struct sockaddr_storage to; socklen_t tolen; const char *name; } family_t;

static int ping_open(const family_t *f)
{
	int s = socket(f->v6 ? AF_INET6 : AF_INET, SOCK_DGRAM, f->v6 ? IPPROTO_ICMPV6 : IPPROTO_ICMP);
	CHECK(s >= 0, "%s: ping socket: errno %d", f->name, errno);
	return s;
}

static int port_of(int s, const family_t *f)
{
	struct sockaddr_storage a;
	socklen_t n = sizeof(a);
	if (getsockname(s, (struct sockaddr *)&a, &n)) return -1;
	return ntohs(f->v6 ? ((struct sockaddr_in6 *)&a)->sin6_port : ((struct sockaddr_in *)&a)->sin_port);
}

/* an echo request of len bytes in all, filled from c on, with an identifier that is not ours */
static ssize_t ask(int s, const family_t *f, unsigned char *m, size_t len, unsigned char c)
{
	memset(m, 0, 8);
	m[0] = f->v6 ? 128 : 8;
	m[4] = m[5] = 1;
	m[7] = c;                                /* the sequence number */
	for (size_t i = 8; i < len; i++) m[i] = (unsigned char)(c + i);
	return sendto(s, m, len, 0, (const struct sockaddr *)&f->to, f->tolen);
}

static ssize_t hear(int s, unsigned char *m, size_t room, int ms)
{
	struct pollfd p = { .fd = s, .events = POLLIN };
	return poll(&p, 1, ms) == 1 ? recv(s, m, room, 0) : -1;
}

/* the reply to ask(c), for this socket */
static void answered(int s, const family_t *f, size_t len, unsigned char c)
{
	static unsigned char m[65536];
	ssize_t n = hear(s, m, sizeof(m), 2000);
	size_t bad = 0;
	CHECK(n == (ssize_t)len, "%s: a reply of %zd bytes to a request of %zu", f->name, n, len);
	if (n != (ssize_t)len) return;
	CHECK(m[0] == (f->v6 ? 129 : 0) && m[7] == c, "%s: type %d, number %d, not the answer to %d", f->name, m[0], m[7], c);
	CHECK((m[4] << 8 | m[5]) == port_of(s, f), "%s: identifier %d, the socket's port is %d", f->name, m[4] << 8 | m[5], port_of(s, f));
	for (size_t i = 8; i < len; i++) bad += m[i] != (unsigned char)(c + i);
	CHECK(!bad, "%s: %zu bytes of %zu came back wrong", f->name, bad, len);
}

static void try_family(const family_t *f)
{
	static unsigned char m[70000];
	int a = ping_open(f), b = ping_open(f);
	if (a < 0 || b < 0) return;
	/* two at once: each hears its own answer, once */
	CHECK(ask(a, f, m, 64, 10) == 64, "%s: send: errno %d", f->name, errno);
	CHECK(ask(b, f, m, 64, 20) == 64, "%s: send: errno %d", f->name, errno);
	CHECK(port_of(a, f) > 0 && port_of(a, f) != port_of(b, f), "%s: ports %d and %d", f->name, port_of(a, f), port_of(b, f));
	answered(b, f, 64, 20);
	answered(a, f, 64, 10);
	CHECK(hear(a, m, sizeof(m), 100) < 0 && hear(b, m, sizeof(m), 0) < 0, "%s: more than one answer", f->name);
	/* more than a frame holds, and the most there can be */
	const size_t most = f->v6 ? 65535 : 65515, lens[] = { 8, 1500, 4008, 20000, 65507, most };
	for (unsigned i = 0; i < sizeof(lens) / sizeof(lens[0]); i++) {
		ssize_t n = ask(a, f, m, lens[i], (unsigned char)(30 + i));
		CHECK(n == (ssize_t)lens[i], "%s: %zd of %zu bytes sent, errno %d", f->name, n, lens[i], errno);
		if (n == (ssize_t)lens[i]) answered(a, f, lens[i], (unsigned char)(30 + i));
	}
	CHECK(ask(a, f, m, most + 1, 40) == -1 && errno == EMSGSIZE, "%s: too long: errno %d, not EMSGSIZE", f->name, errno);
	/* nothing but a request for an echo */
	memset(m, 0, 64);
	m[0] = f->v6 ? 129 : 0;
	CHECK(sendto(a, m, 64, 0, (const struct sockaddr *)&f->to, f->tolen) == -1 && errno == EINVAL, "%s: a reply sent: errno %d, not EINVAL", f->name, errno);
	/* the port asked for is the identifier */
	close(b);
	b = ping_open(f);
	struct sockaddr_storage at = f->to;
	*(f->v6 ? &((struct sockaddr_in6 *)&at)->sin6_port : &((struct sockaddr_in *)&at)->sin_port) = htons(4711);
	CHECK(!bind(b, (struct sockaddr *)&at, f->tolen), "%s: bind: errno %d", f->name, errno);
	CHECK(port_of(b, f) == 4711 && ask(b, f, m, 100, 50) == 100, "%s: port %d, errno %d", f->name, port_of(b, f), errno);
	answered(b, f, 100, 50);
	close(a);
	close(b);
}

/* a datagram is sent whole or not at all: its first 65487 bytes went out over IPv6 */
static void longest_udp6(const family_t *f)
{
	static unsigned char m[65536], got[65536];
	struct sockaddr_in6 at = *(const struct sockaddr_in6 *)&f->to;
	socklen_t n = sizeof(at);
	int in = socket(AF_INET6, SOCK_DGRAM, 0), out = socket(AF_INET6, SOCK_DGRAM, 0);
	for (size_t i = 0; i < sizeof(m); i++) m[i] = (unsigned char)(i * 7 >> 3);
	CHECK(!bind(in, (struct sockaddr *)&at, n) && !getsockname(in, (struct sockaddr *)&at, &n), "UDP: bind: errno %d", errno);
	CHECK(sendto(out, m, 65527, 0, (struct sockaddr *)&at, n) == 65527, "UDP: 65527 bytes: errno %d", errno);
	CHECK(hear(in, got, sizeof(got), 2000) == 65527 && !memcmp(m, got, 65527), "UDP: 65527 bytes did not arrive as they were");
	CHECK(sendto(out, m, 65528, 0, (struct sockaddr *)&at, n) == -1 && errno == EMSGSIZE, "UDP: 65528 bytes: errno %d, not EMSGSIZE", errno);
	close(in);
	close(out);
}

int main(void)
{
	family_t v4 = { .name = "IPv4", .tolen = sizeof(struct sockaddr_in) }, v6 = { .v6 = 1, .name = "IPv6", .tolen = sizeof(struct sockaddr_in6) };
	*(struct sockaddr_in *)&v4.to = (struct sockaddr_in){ .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	*(struct sockaddr_in6 *)&v6.to = (struct sockaddr_in6){ .sin6_family = AF_INET6, .sin6_addr = in6addr_loopback };
	/* Linux lets nobody have one until an administrator says who may */
	FILE *f = fopen("/proc/sys/net/ipv4/ping_group_range", "w");
	if (f) { fputs("0 2147483647\n", f); fclose(f); }
	try_family(&v4);
	try_family(&v6);
	longest_udp6(&v6);
	if (fails) printf("FAILED %d\n", fails);
	else puts("OK");
	return fails != 0;
}
