/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A TCP peer made by hand, behind a veth pair: the kernel's sender is on tp0 (10.77.0.1),
 * the peer (10.77.0.2) is the test itself, which reads and writes whole packets on tp1. */
#pragma once
#include "nlink.h"
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <net/if_arp.h>
#include <netinet/ip.h>
#include <netinet/tcp.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>

#define MSS 1000u
static int wire = -1, card;             /* the packet socket on tp1, and tp1's number */
static unsigned char hw[6];             /* tp0's address */
static int ts_on;                       /* the peer speaks timestamps */
static unsigned tsval, tsecr = 7;       /* the sender's last clock */
static unsigned pport, sport, isn, base, mine;   /* the ports; the first byte's number; ours */
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static unsigned short sum(const unsigned char *b, int n, unsigned long s)
{
	for (int i = 0; i < n; i += 2) s += b[i] << 8 | b[i + 1];
	while (s >> 16) s = (s & 0xffff) + (s >> 16);
	return htons(~s & 0xffff);
}

/* From the peer: flags, an ACK of ack, a window, and n SACK blocks (from, to, ...) counted from base */
static void answer_tcp(int flags, unsigned ack, unsigned win, int n, const unsigned *blk, int scale, int sack)
{
	unsigned char b[100] = { 0 }, *o = b + 40;
	struct iphdr *i = (void *)b;
	struct tcphdr *t = (void *)(b + 20);
	if (flags & 2) {
		memcpy(o, "\2\4\3\350", 4); o += 4;                    /* MSS 1000 */
		if (sack) { memcpy(o, "\1\1\4\2", 4); o += 4; }
		if (scale) { memcpy(o, "\1\3\3", 3); o[3] = scale; o += 4; }
	}
	if (ts_on) {
		unsigned v[2] = { htonl(tsval), htonl(tsecr++) };
		memcpy(o, "\1\1\10\12", 4); memcpy(o + 4, v + 1, 4); memcpy(o + 8, v, 4); o += 12;
	}
	if (n) {
		memcpy(o, "\1\1\5", 3); o[3] = 2 + 8 * n; o += 4;
		for (int k = 0; k < 2 * n; k++, o += 4) { unsigned v = htonl(base + blk[k]); memcpy(o, &v, 4); }
	}
	int len = o - (b + 20);
	t->source = htons(pport); t->dest = htons(sport);
	t->seq = htonl(mine); t->ack_seq = htonl(base + ack);
	t->doff = len / 4; t->window = htons(win);
	b[33] = flags;
	i->version = 4; i->ihl = 5; i->tot_len = htons(20 + len); i->ttl = 64; i->protocol = 6;
	i->saddr = inet_addr("10.77.0.2"); i->daddr = inet_addr("10.77.0.1");
	i->check = sum(b, 20, 0);
	t->check = sum(b + 20, len, 2 * 0x0a4d + 3 + 6 + len);
	struct sockaddr_ll d = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_IP), .sll_ifindex = card, .sll_halen = 6 };
	memcpy(d.sll_addr, hw, 6);
	if (sendto(wire, b, 20 + len, 0, (void *)&d, sizeof d) != 20 + len) CHECK(0, "the peer cannot send: %s", strerror(errno));
	if (flags & 2) mine++;
}
static void ack(unsigned a, unsigned win) { answer_tcp(16, a, win, 0, 0, 0, 0); }
static void sack(unsigned a, unsigned win, unsigned l, unsigned r) { answer_tcp(16, a, win, 1, (unsigned[]){ l, r }, 0, 0); }

static int want_end;                    /* next() looks for a FIN, not for data */
/* The next data of the sender within us microseconds: its place in the stream, *len its bytes; -1: none */
static long next(int us, unsigned *len)
{
	static unsigned char b[70000];
	double end = now() + us / 1e6;
	for (;;) {
		double left = end - now();
		struct pollfd p = { wire, POLLIN, 0 };
		struct timespec w = { 0 };
		if (left > 0) { w.tv_sec = left; w.tv_nsec = (left - (long)left) * 1e9; }
		if (ppoll(&p, 1, &w, NULL) < 1) return -1;
		int n = recv(wire, b, sizeof b, MSG_DONTWAIT);
		struct iphdr *i = (void *)b;
		struct tcphdr *t = (void *)(b + 20);
		if (n < 40 || i->version != 4 || i->protocol != 6 || i->saddr != inet_addr("10.77.0.1") || ntohs(t->dest) != pport) continue;
		n = ntohs(i->tot_len) - 20 - t->doff * 4;
		sport = ntohs(t->source);
		if (t->doff >= 8 && b[40] == 1 && b[42] == 8) memcpy(&tsval, b + 44, 4), tsval = ntohl(tsval);
		if (t->syn) { isn = ntohl(t->seq); if (b[44] == 4) memcpy(&tsval, b + 48, 4), tsval = ntohl(tsval); if (len) *len = 0; return 0; }
		if (want_end ? !t->fin : n <= 0) continue;
		if (len) *len = n;
		return (long)(unsigned)(ntohl(t->seq) - base);
	}
}

__attribute__((unused)) static long next_end(int us) { want_end = 1; long q = next(us, NULL); want_end = 0; return q; }

/* tp0 and tp1. 0: there is no veth here */
static int peer_up(void)
{
	int k = open("/bin/veth.ko", O_RDONLY), e;     /* for a Linux guest where it is a module */
	if (k >= 0) { syscall(SYS_finit_module, k, "", 0); close(k); }
	if (unshare(CLONE_NEWNET)) { CHECK(0, "unshare: %s", strerror(errno)); return 0; }
	if ((e = make("veth", "tp0", "tp1", -1))) { CHECK(0, "veth: %s", strerror(e)); return 0; }
	CHECK(!(e = address("tp0", "10.77.0.1")), "address: %s", strerror(e));
	CHECK(!(e = change("tp0", RTM_SETLINK, 0, 0, 1)) && !(e = change("tp1", RTM_SETLINK, 0, 0, 1)), "up: %s", strerror(e));
	k = socket(AF_INET, SOCK_DGRAM, 0);
	struct ifreq q = { 0 };
	strcpy(q.ifr_name, "tp0");
	CHECK(!ioctl(k, SIOCGIFHWADDR, &q), "address of the card: %s", strerror(errno));
	memcpy(hw, q.ifr_hwaddr.sa_data, 6);
	struct arpreq r = { .arp_flags = ATF_PERM | ATF_COM, .arp_dev = "tp0" };
	struct sockaddr_in *p = (void *)&r.arp_pa;
	p->sin_family = AF_INET; p->sin_addr.s_addr = inet_addr("10.77.0.2");
	r.arp_ha.sa_family = ARPHRD_ETHER; memcpy(r.arp_ha.sa_data, "\2\0\0\0\0\2", 6);
	CHECK(!ioctl(k, SIOCSARP, &r), "neighbour: %s", strerror(errno));
	close(k);
	card = if_nametoindex("tp1");
	wire = socket(AF_PACKET, SOCK_DGRAM, htons(ETH_P_IP));
	struct sockaddr_ll l = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_IP), .sll_ifindex = card };
	CHECK(wire >= 0 && !bind(wire, (void *)&l, sizeof l), "packet socket: %s", strerror(errno));
	int big = 8 << 20;
	setsockopt(wire, SOL_SOCKET, SO_RCVBUFFORCE, &big, sizeof big);
	return !bad;
}

/* s (-1: a new one) is connected to the peer's next port. The window is of the SYN-ACK. */
static int peer_connect(int s, unsigned win, int scale, int sacks)
{
	int one = 1;
	pport = pport ? pport + 1 : 5000;
	mine = 5000;
	if (s < 0) s = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
	struct sockaddr_in p = { .sin_family = AF_INET, .sin_port = htons(pport), .sin_addr.s_addr = inet_addr("10.77.0.2") };
	if (connect(s, (void *)&p, sizeof p) && errno != EINPROGRESS) CHECK(0, "connect: %s", strerror(errno));
	long q = next(3000000, 0);
	CHECK(q == 0, "no SYN");
	base = isn + 1;
	answer_tcp(18, 0, win, 0, 0, scale, sacks);
	struct pollfd w = { s, POLLOUT, 0 };
	CHECK(poll(&w, 1, 1000) == 1 && (w.revents & POLLOUT), "not connected");
	return s;
}
/* segs segments from the program; it waits for room as long as it takes the peer's word to arrive */
static void feed(int s, int segs)
{
	char d[MSS] = { 0 };
	for (int i = 0; i < segs; i++) {
		struct pollfd w = { s, POLLOUT, 0 };
		if (poll(&w, 1, 2000) != 1 || send(s, d, MSS, 0) != MSS) CHECK(0, "send %d of %d: %s", i, segs, strerror(errno));
	}
}
static struct tcp_info info(int s) { struct tcp_info t = { 0 }; socklen_t n = sizeof t; getsockopt(s, IPPROTO_TCP, TCP_INFO, &t, &n); return t; }
