/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The options of an ACK that answers data with a hole before it. The segments
 * are written by hand through AF_PACKET on lo, so the receiver gets them the way
 * it gets a network card's, and its ACKs are read off lo and taken apart. Each
 * must carry this connection's clock (RFC 7323: a peer that sees it jump ahead
 * drops every later ACK as old, and the connection stands still for good) and
 * name exactly the bytes that came (RFC 2018). At the end the holes are filled
 * and every byte must be there. Root. First failure or OK. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <linux/if_packet.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { printf("FAIL %d %s errno=%d\n", __LINE__, #c, errno); exit(1); } } while (0)
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); exit(1); } while (0)

#define TOTAL 9000
static uint8_t pattern(uint32_t i) { return (uint8_t)(i * 7 + i / 251); }

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put32(uint8_t *p, uint32_t v) { put16(p, v >> 16); put16(p + 2, v); }

static uint16_t csum(const uint8_t *b, size_t n, uint32_t acc)
{
	for (size_t i = 0; i + 1 < n; i += 2) acc += (uint32_t)(b[i] << 8 | b[i + 1]);
	if (n & 1) acc += (uint32_t)b[n - 1] << 8;
	while (acc >> 16) acc = (acc & 0xffff) + (acc >> 16);
	return (uint16_t)~acc;
}

static int wire, cport, aport;

/* What a segment says */
struct seg {
	uint32_t seq, ack, len, tsval, tsecr;
	int      ts, nsack;
	uint32_t l[4], r[4];
};

/* The next segment from port `from` within ms, taken apart; 0 if none came */
static int next_seg(int from, struct seg *g, int ms)
{
	double end = now() + ms;
	for (;;) {
		struct pollfd q = { .fd = wire, .events = POLLIN };
		int left = (int)(end - now());
		if (left < 0 || poll(&q, 1, left) != 1) return 0;
		uint8_t p[2048];
		ssize_t n = recv(wire, p, sizeof p, 0);
		if (n < 40 || p[0] != 0x45 || p[9] != 6) continue;
		const uint8_t *t = p + 20, *o = t + 20, *e = t + (t[12] >> 4) * 4;
		if ((t[0] << 8 | t[1]) != from || (t[2] << 8 | t[3]) != (from == cport ? aport : cport)) continue;
		memset(g, 0, sizeof *g);
		g->seq = get32(t + 4);
		g->ack = get32(t + 8);
		g->len = (uint32_t)((p[2] << 8 | p[3]) - (e - p));
		while (o < e && *o != 0) {
			if (*o == 1) { o++; continue; }
			if (o + 1 >= e || o[1] < 2 || o + o[1] > e) FAIL("an option of kind %d with length %d does not fit the header", o[0], o[1]);
			if (o[0] == 8 && o[1] == 10) { g->ts = 1; g->tsval = get32(o + 2); g->tsecr = get32(o + 6); }
			if (o[0] == 5) {
				if ((o[1] - 2) % 8 || o[1] > 34) FAIL("a SACK option of %d bytes", o[1]);
				for (g->nsack = 0; g->nsack < (o[1] - 2) / 8; g->nsack++) {
					g->l[g->nsack] = get32(o + 2 + g->nsack * 8);
					g->r[g->nsack] = get32(o + 6 + g->nsack * 8);
				}
			}
			o += o[1];
		}
		for (; o < e; o++) if (*o) FAIL("%d bytes of options after their end", (int)(e - o));
		return 1;
	}
}

/* len bytes of the pattern from byte `at`, as the client's segment at seq */
static void forge(uint32_t seq, uint32_t ack, uint32_t at, uint32_t len, uint32_t tsval, uint32_t tsecr)
{
	uint8_t p[2048];
	uint32_t lo = htonl(INADDR_LOOPBACK), n = 52 + len;
	memset(p, 0, sizeof p);
	p[0] = 0x45; put16(p + 2, n); p[8] = 64; p[9] = 6;
	memcpy(p + 12, &lo, 4); memcpy(p + 16, &lo, 4);
	put16(p + 10, csum(p, 20, 0));
	uint8_t *t = p + 20;
	put16(t, (uint32_t)cport); put16(t + 2, (uint32_t)aport); put32(t + 4, seq); put32(t + 8, ack);
	t[12] = 8 << 4; t[13] = 0x10; put16(t + 14, 8192);
	t[20] = t[21] = 1; t[22] = 8; t[23] = 10; put32(t + 24, tsval); put32(t + 28, tsecr);
	for (uint32_t i = 0; i < len; i++) t[32 + i] = pattern(at + i);
	uint32_t pseudo = 2 * (0x7f00 + 0x0001) + 6 + 32 + len;
	put16(t + 16, csum(t, 32 + len, pseudo));
	struct sockaddr_ll a = { .sll_family = AF_PACKET, .sll_protocol = htons(0x0800),
	                         .sll_ifindex = (int)if_nametoindex("lo"), .sll_halen = 6 };
	int s = socket(AF_PACKET, SOCK_DGRAM, htons(0x0800));
	CHECK(s >= 0);
	CHECK(sendto(s, p, n, 0, (struct sockaddr *)&a, sizeof a) == (ssize_t)n);
	close(s);
}

int main(void)
{
	int one = 1, ls = socket(AF_INET, SOCK_STREAM, 0), c = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in sa = { .sin_family = AF_INET };
	socklen_t sl = sizeof sa;
	struct ifreq up = { .ifr_name = "lo" };
	if (ioctl(ls, SIOCGIFFLAGS, &up) == 0 && !(up.ifr_flags & IFF_UP)) {    /* a network namespace of its own */
		up.ifr_flags |= IFF_UP;
		CHECK(ioctl(ls, SIOCSIFFLAGS, &up) == 0);
	}
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	CHECK(bind(ls, (struct sockaddr *)&sa, sizeof sa) == 0 && listen(ls, 1) == 0);
	CHECK(getsockname(ls, (struct sockaddr *)&sa, &sl) == 0);
	aport = ntohs(sa.sin_port);
	wire = socket(AF_PACKET, SOCK_DGRAM, htons(0x0800));
	CHECK(wire >= 0);
	struct sockaddr_ll w = { .sll_family = AF_PACKET, .sll_protocol = htons(0x0800), .sll_ifindex = (int)if_nametoindex("lo") };
	CHECK(bind(wire, (struct sockaddr *)&w, sizeof w) == 0);
	CHECK(connect(c, (struct sockaddr *)&sa, sizeof sa) == 0);
	int a = accept(ls, NULL, NULL);
	CHECK(a >= 0);
	sl = sizeof sa;
	CHECK(getsockname(c, (struct sockaddr *)&sa, &sl) == 0);
	cport = ntohs(sa.sin_port);

	/* one real segment and its ACK: the sequence numbers and both clocks */
	struct seg g, k;
	uint8_t b[TOTAL];
	for (uint32_t i = 0; i < TOTAL; i++) b[i] = pattern(i);
	usleep(100000);
	while (next_seg(cport, &g, 0) || next_seg(aport, &k, 0)) ;
	CHECK(write(c, b, 100) == 100);
	do if (!next_seg(cport, &g, 2000)) FAIL("the client's segment is not on lo"); while (g.len != 100);
	uint32_t base = g.seq;
	CHECK(write(a, "k", 1) == 1);                        /* carries the ACK at once */
	do if (!next_seg(aport, &k, 2000)) FAIL("no ACK of the first segment"); while (k.ack != base + 100);
	double t0 = now();
	if (!g.ts || !k.ts) FAIL("no timestamps on the connection");
	uint32_t peer = k.seq + k.len, clock = k.tsval;

	/* data with holes before it, each piece answered at once by an ACK that names it */
	static const struct { uint32_t at, len; } piece[] = { { 1100, 500 }, { 1600, 300 }, { 3000, 1000 }, { 5000, 1 } };
	uint32_t l[8], r[8];
	int nb = 0;
	for (size_t i = 0; i < sizeof piece / sizeof *piece; i++) {
		usleep(30000);
		while (next_seg(aport, &k, 0)) ;
		forge(base + piece[i].at, peer, piece[i].at, piece[i].len, g.tsval, clock);
		uint32_t from = base + piece[i].at, to = from + piece[i].len;
		if (nb && r[nb - 1] == from) r[nb - 1] = to;     /* grown at its end */
		else { l[nb] = from; r[nb] = to; nb++; }
		if (!next_seg(aport, &k, 2000)) FAIL("piece %zu: no ACK", i);
		int32_t ahead = (int32_t)(k.tsval - clock);
		if (!k.ts || ahead < 0 || ahead > now() - t0 + 1000)
			FAIL("piece %zu: the ACK's clock went from %u to %u in %.0f ms", i, clock, k.tsval, now() - t0);
		if (k.ack != base + 100) FAIL("piece %zu: ACK of %u bytes with a hole at 100", i, k.ack - base);
		if (k.nsack != nb) FAIL("piece %zu: %d SACK blocks for %d", i, k.nsack, nb);
		for (int j = 0; j < nb; j++) {
			int hit = 0;
			for (int m = 0; m < k.nsack; m++) hit += k.l[m] == l[j] && k.r[m] == r[j];
			if (hit != 1) FAIL("piece %zu: bytes %u to %u came and are not reported (first block: %u to %u)", i, l[j] - base, r[j] - base, k.l[0] - base, k.r[0] - base);
		}
	}

	/* the client's own data fills the holes */
	CHECK(write(c, b + 100, TOTAL - 100) == TOTAL - 100);
	uint8_t got[TOTAL];
	for (size_t o = 0; o < TOTAL; ) {
		struct pollfd q = { .fd = a, .events = POLLIN };
		if (poll(&q, 1, 5000) != 1) FAIL("the stream stands still at byte %zu", o);
		ssize_t n = read(a, got + o, TOTAL - o);
		CHECK(n > 0);
		o += (size_t)n;
	}
	for (uint32_t i = 0; i < TOTAL; i++) if (got[i] != b[i]) FAIL("byte %u is %u, not %u", i, got[i], b[i]);
	puts("OK");
	return 0;
}
