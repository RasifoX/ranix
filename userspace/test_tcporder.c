/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * A loopback connection whose segments come out of order, put in by a packet socket:
 * window: an old ACK that said "no room" comes after a newer one: a send still arrives;
 * fin: a FIN comes before the data ahead of it: the data is read, then the end;
 * storm: each end has bytes the other never sent, so each takes the other's ACK for an
 *   old one: connections of another network namespace go on, and the program ends.
 * The packets are made in a user and network namespace of an ordinary user's own.
 * Prints "OK tcporder" or what was wrong.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef struct { int a, b, port_a, port_b; unsigned seq, ack; } conn_t;   /* seq, ack: what a sends next, what it has */
static int bad;
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void wrong(const char *what, double v) { bad = 1; printf("FAIL tcporder: %s %.3f errno %d\n", what, v, errno); }

static int pair(conn_t *c)
{
	struct sockaddr_in s = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t n = sizeof s;
	int l = socket(AF_INET, SOCK_STREAM, 0);
	if (bind(l, (void *)&s, n) || listen(l, 8) || getsockname(l, (void *)&s, &n)) return -1;
	c->port_b = ntohs(s.sin_port);
	c->a = socket(AF_INET, SOCK_STREAM, 0);
	if (connect(c->a, (void *)&s, sizeof s) || (c->b = accept(l, NULL, NULL)) < 0) return -1;
	getsockname(c->a, (void *)&s, &n);
	c->port_a = ntohs(s.sin_port);
	close(l);
	return 0;
}

/* One byte from a to b, and with it the numbers of the connection */
static int learn(conn_t *c)
{
	unsigned char p[2048];
	int pk = socket(AF_PACKET, SOCK_DGRAM, htons(ETH_P_ALL)), found = 0;
	struct pollfd f = { pk, POLLIN, 0 };
	if (pk < 0) return -1;
	send(c->a, "x", 1, 0);
	while (!found && poll(&f, 1, 1000) > 0) {
		int m = recv(pk, p, sizeof p, 0);
		struct iphdr *i = (void *)p;
		struct tcphdr *t = (void *)(p + i->ihl * 4);
		if (ntohs(t->source) != c->port_a || m - i->ihl * 4 - t->doff * 4 != 1) continue;
		c->seq = ntohl(t->seq) + 1;
		c->ack = ntohl(t->ack_seq);
		found = 1;
	}
	close(pk);
	char x;
	return found && recv(c->b, &x, 1, 0) == 1 ? 0 : -1;
}

static unsigned short sum(const unsigned char *b, int n, unsigned long s)
{
	for (int i = 0; i < n; i += 2) s += b[i] << 8 | b[i + 1];
	while (s >> 16) s = (s & 0xffff) + (s >> 16);
	return htons(~s & 0xffff);
}

static void forge(int from, int to, unsigned seq, unsigned ack, int fin, int wnd, int len)   /* len: even */
{
	unsigned char b[64] = { 0 };
	struct iphdr *i = (void *)b;
	struct tcphdr *t = (void *)(b + 20);
	int pk = socket(AF_PACKET, SOCK_DGRAM, 0), n = 20 + len;
	struct sockaddr_ll d = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_IP), .sll_ifindex = if_nametoindex("lo"), .sll_halen = 6 };
	t->source = htons(from); t->dest = htons(to);
	t->seq = htonl(seq); t->ack_seq = htonl(ack);
	t->doff = 5; t->ack = 1; t->fin = fin; t->window = htons(wnd);
	t->check = sum(b + 20, n, 2 * (0x7f00 + 1) + 6 + n);
	i->version = 4; i->ihl = 5; i->tot_len = htons(20 + n); i->ttl = 64; i->protocol = 6;
	i->saddr = i->daddr = htonl(INADDR_LOOPBACK);
	i->check = sum(b, 20, 0);
	if (sendto(pk, b, 20 + n, 0, (void *)&d, sizeof d) != 20 + n) wrong("sendto", n);
	close(pk);
	usleep(30000);
}

static int waits(int fd, int ms) { struct pollfd f = { fd, POLLIN, 0 }; return poll(&f, 1, ms) == 1; }

static void window(void)
{
	conn_t c;
	char x[8];
	if (pair(&c) || learn(&c)) { wrong("window: a connection", 0); return; }
	usleep(60000);
	forge(c.port_b, c.port_a, c.ack, c.seq - 1, 0, 0, 0);   /* before the byte: no room */
	double t = now();
	send(c.a, "y", 1, 0);
	if (!waits(c.b, 2000) || recv(c.b, x, 8, 0) != 1 || now() - t > 0.1) wrong("window: the send took", now() - t);
	close(c.a); close(c.b);
}

static void fin(void)
{
	conn_t c;
	char x[8];
	if (pair(&c) || learn(&c)) { wrong("fin: a connection", 0); return; }
	forge(c.port_a, c.port_b, c.seq + 4, c.ack, 1, 500, 0);
	if (waits(c.b, 50)) wrong("fin: it ended before its data", 0);
	send(c.a, "data", 4, 0);
	if (!waits(c.b, 1000) || recv(c.b, x, 8, 0) != 4) wrong("fin: the data", 0);
	if (!waits(c.b, 100) || recv(c.b, x, 8, 0) != 0) wrong("fin: no end behind the data", 0);
	close(c.a); close(c.b);
}

static int user(int go)
{
	struct ifreq q = { .ifr_name = "lo" };
	conn_t c;
	if (setgid(1000) || setuid(1000) || unshare(CLONE_NEWUSER | CLONE_NEWNET)) { wrong("a namespace of a user's own", 0); return 1; }
	q.ifr_flags = IFF_UP;
	if (ioctl(socket(AF_INET, SOCK_DGRAM, 0), SIOCSIFFLAGS, &q)) wrong("lo up", 0);
	window();
	fin();
	if (pair(&c) || learn(&c)) { wrong("storm: a connection", 0); return 1; }
	usleep(100000);
	forge(c.port_a, c.port_b, c.seq, c.ack, 0, 500, 10);
	forge(c.port_b, c.port_a, c.ack, c.seq, 0, 500, 10);
	if (write(go, "g", 1) != 1) wrong("write", 0);
	sleep(3);
	return bad;
}

static int echo(void)
{
	conn_t c;
	char x;
	if (pair(&c)) return 1;
	return send(c.a, "y", 1, 0) != 1 || recv(c.b, &x, 1, 0) != 1;
}

static int ends(pid_t p, double secs, int *st)
{
	for (double t = now(); now() - t < secs; usleep(10000)) if (waitpid(p, st, WNOHANG) == p) return 1;
	return 0;
}

int main(void)
{
	int go[2], st = -1;
	char x;
	setvbuf(stdout, NULL, _IONBF, 0);
	if (pipe(go)) return 1;
	pid_t p = fork();
	if (!p) { close(go[0]); _exit(user(go[1])); }
	close(go[1]);
	if (read(go[0], &x, 1) == 1) {
		for (int i = 0; i < 3; i++) {
			pid_t c = fork();
			if (!c) _exit(echo());
			st = -1;
			if (!ends(c, 3, &st) || st) wrong("storm: a connection of another namespace", st);
		}
	}
	st = -1;
	if (!ends(p, 8, &st) || st) wrong("the user's program", st);
	if (!bad) printf("OK tcporder\n");
	return bad;
}
