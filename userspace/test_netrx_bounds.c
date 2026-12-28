/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What the receive path accepts from the network, as Linux. Packets are
 * written by hand and sent on lo through an AF_PACKET socket (root):
 *  - IPv4 reassembly: three clean fragments make the datagram, and so does an
 *    exact repeat of one; fragments that overlap drop the datagram (Linux
 *    ip_frag_queue, RFC 5722 for IPv6); a non-final fragment counts whole
 *    8-byte blocks only, so a datagram never completes with bytes that no
 *    fragment carried; a table full of unfinished datagrams makes room for a
 *    new one (the oldest goes) instead of refusing it.
 *  - a UDP socket queues no more than its receive buffer holds: with
 *    SO_RCVBUF 16384 and 2000 unread 1400-byte datagrams most are dropped.
 *  - a TCP window scale above 14 in a SYN is taken as 14 (RFC 7323 2.3):
 *    TCP_INFO's tcpi_snd_wscale says 14.
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/if_packet.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define LO_A 0x7f000001u   /* 127.0.0.1 */
#define LO_B 0x7f000002u   /* 127.0.0.2: this machine too, so filter() keeps what is for its port from being answered */

static int bad, lo, tx;

static uint16_t csum(const void *p, int n, uint32_t sum)
{
	const uint8_t *b = p;
	for (int i = 0; i + 1 < n; i += 2) sum += (uint32_t)b[i] << 8 | b[i + 1];
	if (n & 1) sum += (uint32_t)b[n - 1] << 8;
	while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
	return (uint16_t)~sum;
}

/* one IPv4 packet on lo: frag is the 16-bit flags/offset field (host order) */
static void send_ip(uint32_t src, uint32_t dst, uint8_t proto, uint16_t id, uint16_t frag,
                    const void *pl, int plen)
{
	unsigned char f[1600];
	memset(f, 0, 34);
	f[12] = 0x08; f[13] = 0x00;
	unsigned char *ip = f + 14;
	ip[0] = 0x45;
	ip[2] = (uint8_t)((20 + plen) >> 8); ip[3] = (uint8_t)(20 + plen);
	ip[4] = (uint8_t)(id >> 8); ip[5] = (uint8_t)id;
	ip[6] = (uint8_t)(frag >> 8); ip[7] = (uint8_t)frag;
	ip[8] = 64; ip[9] = proto;
	uint32_t s = htonl(src), d = htonl(dst);
	memcpy(ip + 12, &s, 4); memcpy(ip + 16, &d, 4);
	uint16_t c = csum(ip, 20, 0);
	ip[10] = (uint8_t)(c >> 8); ip[11] = (uint8_t)c;
	memcpy(ip + 20, pl, (size_t)plen);
	struct sockaddr_ll ta = { .sll_family = AF_PACKET, .sll_ifindex = lo, .sll_halen = 6 };
	if (sendto(tx, f, (size_t)(34 + plen), 0, (struct sockaddr *)&ta, sizeof(ta)) != 34 + plen) {
		printf("FAIL send on lo: errno %d\n", errno); bad++;
	}
}

#define MF 0x2000
static unsigned char dg[64];   /* the UDP datagram being cut into fragments */

/* a UDP datagram to port of ulen bytes (header included), checksum 0 */
static void udp_dgram(uint16_t port, int ulen, char fill)
{
	memset(dg, fill, sizeof(dg));
	dg[0] = 0x9c; dg[1] = 0x40;                       /* source port 40000 */
	dg[2] = (uint8_t)(port >> 8); dg[3] = (uint8_t)port;
	dg[4] = (uint8_t)(ulen >> 8); dg[5] = (uint8_t)ulen;
	dg[6] = dg[7] = 0;
}

static void frag(uint16_t id, int off, int len, int more)
{
	send_ip(LO_A, LO_A, IPPROTO_UDP, id, (uint16_t)(off / 8 | (more ? MF : 0)), dg + off, len);
}

static int recv_one(int u, unsigned char *b, int n)
{
	return (int)recv(u, b, (size_t)n, 0);
}

static void reassembly(void)
{
	const uint16_t port = 12371;
	int u = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(LO_A) };
	if (u < 0 || bind(u, (struct sockaddr *)&a, sizeof(a))) { puts("FAIL udp bind"); bad++; return; }
	struct timeval tv = { 0, 400000 };
	setsockopt(u, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	unsigned char b[128];

	/* clean: [0,16) [16,32) [32,40) */
	udp_dgram(port, 40, 'k');
	frag(0x5101, 0, 16, 1); frag(0x5101, 16, 16, 1); frag(0x5101, 32, 8, 0);
	int n = recv_one(u, b, sizeof(b));
	if (n != 32 || memcmp(b, dg + 8, 32)) { printf("FAIL three clean fragments gave %d bytes, not the datagram\n", n); bad++; return; }

	/* an exact repeat of a fragment is ignored: [0,16) twice, [16,24) */
	udp_dgram(port, 24, 'r');
	frag(0x5102, 0, 16, 1); frag(0x5102, 0, 16, 1); frag(0x5102, 16, 8, 0);
	n = recv_one(u, b, sizeof(b));
	if (n != 16 || memcmp(b, dg + 8, 16)) { printf("FAIL a repeated fragment: got %d bytes, not the datagram\n", n); bad++; }

	/* overlap: [0,16) then [8,24) then [24,32): the datagram is dropped */
	udp_dgram(port, 32, 'A');
	frag(0x5103, 0, 16, 1);
	memset(dg + 8, 'B', 16);
	frag(0x5103, 8, 16, 1);
	frag(0x5103, 24, 8, 0);
	n = recv_one(u, b, sizeof(b));
	if (n >= 0) { printf("FAIL overlapping fragments were reassembled into %d bytes\n", n); bad++; }

	/* a non-final fragment of 9 bytes counts as 8: [0,9) + [16,24) leave
	 * [8,16) missing, so nothing completes; [8,16) then completes it */
	udp_dgram(port, 24, 'X');
	memset(dg + 16, 'Z', 8);
	frag(0x5104, 0, 9, 1);
	frag(0x5104, 16, 8, 0);
	n = recv_one(u, b, sizeof(b));
	if (n >= 0) {
		int unsent = 0;
		for (int i = 1; i < 8 && i < n; i++) if (b[i] != 'X') unsent++;
		printf("FAIL a datagram completed with a hole: %d bytes, %d no fragment carried\n", n, unsent); bad++;
	}
	memset(dg + 8, 'M', 8);
	frag(0x5104, 8, 8, 1);
	n = recv_one(u, b, sizeof(b));
	if (n != 16 || memcmp(b, "MMMMMMMMZZZZZZZZ", 16)) { printf("FAIL filling the hole gave %d bytes, not the datagram\n", n); bad++; }

	/* nine datagrams left unfinished, then a whole one: still received */
	udp_dgram(port, 40, 'q');
	for (int i = 0; i < 9; i++) frag((uint16_t)(0x5200 + i), 0, 16, 1);
	udp_dgram(port, 40, 'w');
	frag(0x5110, 0, 16, 1); frag(0x5110, 16, 16, 1); frag(0x5110, 32, 8, 0);
	n = recv_one(u, b, sizeof(b));
	if (n != 32 || memcmp(b, dg + 8, 32)) { printf("FAIL with the reassembly table full a new datagram was lost (%d)\n", n); bad++; }
	close(u);
}

static void udp_rcvbuf(void)
{
	const uint16_t port = 12372;
	int r = socket(AF_INET, SOCK_DGRAM, 0), s = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(LO_A) };
	int rb = 16384;
	if (r < 0 || s < 0 || bind(r, (struct sockaddr *)&a, sizeof(a))) { puts("FAIL udp bind"); bad++; return; }
	setsockopt(r, SOL_SOCKET, SO_RCVBUF, &rb, sizeof(rb));
	static char m[1400];
	memset(m, 'u', sizeof(m));
	for (int i = 0; i < 2000; i++)
		sendto(s, m, sizeof(m), 0, (struct sockaddr *)&a, sizeof(a));
	int n = 0;
	while (recv(r, m, sizeof(m), MSG_DONTWAIT) == (ssize_t)sizeof(m)) n++;
	if (n < 1 || n > 100) { printf("FAIL SO_RCVBUF 16384 queued %d of 2000 unread 1400-byte datagrams\n", n); bad++; }
	close(r); close(s);
}

static uint16_t tcp_csum(uint32_t src, uint32_t dst, const unsigned char *t, int n)
{
	uint32_t sum = (src >> 16) + (src & 0xffff) + (dst >> 16) + (dst & 0xffff) + IPPROTO_TCP + (uint32_t)n;
	return csum(t, n, sum);
}

static void send_tcp(uint16_t sport, uint16_t dport, uint32_t seq, uint32_t ack, uint8_t flags,
                     const unsigned char *opt, int olen)
{
	unsigned char t[60];
	memset(t, 0, sizeof(t));
	t[0] = (uint8_t)(sport >> 8); t[1] = (uint8_t)sport;
	t[2] = (uint8_t)(dport >> 8); t[3] = (uint8_t)dport;
	uint32_t s = htonl(seq), k = htonl(ack);
	memcpy(t + 4, &s, 4); memcpy(t + 8, &k, 4);
	t[12] = (uint8_t)(((20 + olen) / 4) << 4);
	t[13] = flags;
	t[14] = 0x04; t[15] = 0x00;   /* window 1024 */
	memcpy(t + 20, opt, (size_t)olen);
	uint16_t c = tcp_csum(LO_B, LO_A, t, 20 + olen);
	t[16] = (uint8_t)(c >> 8); t[17] = (uint8_t)c;
	send_ip(LO_B, LO_A, IPPROTO_TCP, 0x6000, 0, t, 20 + olen);
}

/* One rule of the packet filter (kernel/net/netfilter.c). The peer of the
 * handshake is this test, not a socket: without the rule the SYN-ACK would meet
 * no socket at 127.0.0.2 and a reset, rightly, end the connection. */
static void filter(int fd, const char *rule)
{
	if (setsockopt(fd, 0x52414e58 /* SOL_RANIX_FILTER */, 1 /* NF_RULE */, rule, (socklen_t)strlen(rule))) {
		printf("FAIL filter \"%s\": errno %d\n", rule, errno); bad++;
	}
}

static void wscale(void)
{
	const uint16_t port = 12373, cport = 40101;
	int l = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(LO_A) };
	if (l < 0 || bind(l, (struct sockaddr *)&a, sizeof(a)) || listen(l, 4)) { puts("FAIL tcp listen"); bad++; return; }
	int cap = socket(AF_PACKET, SOCK_DGRAM, htons(ETH_P_IP));
	struct sockaddr_ll cb = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_IP), .sll_ifindex = lo };
	struct timeval tv = { 1, 0 };
	if (cap < 0 || bind(cap, (struct sockaddr *)&cb, sizeof(cb))) { puts("FAIL capture socket"); bad++; return; }
	setsockopt(cap, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

	static const unsigned char opt[8] = { 2, 4, 0x05, 0xb4, 1, 3, 3, 40 };   /* MSS 1460, NOP, WS 40 */
	send_tcp(cport, port, 1000, 0, 0x02, opt, 8);
	uint32_t isn = 0;
	int seen = 0;
	for (int i = 0; i < 64 && !seen; i++) {
		unsigned char b[2048];
		ssize_t n = recv(cap, b, sizeof(b), 0);
		if (n < 0) break;
		if (n < 40 || b[9] != IPPROTO_TCP) continue;
		unsigned char *t = b + (b[0] & 15) * 4;
		if ((t[0] << 8 | t[1]) != port || (t[2] << 8 | t[3]) != cport || (t[13] & 0x12) != 0x12) continue;
		isn = (uint32_t)t[4] << 24 | (uint32_t)t[5] << 16 | (uint32_t)t[6] << 8 | t[7];
		seen = 1;
	}
	close(cap);
	if (!seen) { puts("FAIL no SYN-ACK for a SYN sent on lo"); bad++; close(l); return; }
	send_tcp(cport, port, 1001, isn + 1, 0x10, NULL, 0);
	struct pollfd p = { .fd = l, .events = POLLIN };
	if (poll(&p, 1, 2000) != 1) { puts("FAIL the handshake did not complete"); bad++; close(l); return; }
	int c = accept(l, NULL, NULL);
	struct tcp_info ti;
	socklen_t tl = sizeof(ti);
	memset(&ti, 0, sizeof(ti));
	if (c < 0 || getsockopt(c, IPPROTO_TCP, TCP_INFO, &ti, &tl)) { printf("FAIL accept/TCP_INFO: errno %d\n", errno); bad++; }
	else if (ti.tcpi_snd_wscale != 14) { printf("FAIL window scale 40 in a SYN taken as %u, not 14\n", ti.tcpi_snd_wscale); bad++; }
	if (c >= 0) close(c);
	close(l);
}

int main(void)
{
	lo = (int)if_nametoindex("lo");
	tx = socket(AF_PACKET, SOCK_RAW, 0);
	if (lo <= 0 || tx < 0) { printf("FAIL AF_PACKET on lo: errno %d\n", errno); puts("FAIL"); return 1; }
	reassembly();
	udp_rcvbuf();
	int fw = socket(AF_INET, SOCK_RAW, IPPROTO_RAW);
	filter(fw, "in drop tcp dport 40101 lo");
	wscale();
	filter(fw, "flush");
	close(fw);
	puts(bad ? "FAIL" : "OK");
	return bad != 0;
}
