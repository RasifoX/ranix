/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A router is replaced, the cable stays: its address answers with another link
 * address from now on and nobody announces it. A sender that keeps using the
 * address finds the new one within a minute, with a handful of questions, over
 * IPv4 (arp(7); RFC 1122, 2.3.2.1) and IPv6 (RFC 4861, 7.3). A neighbour that
 * stays is asked now and then and loses nothing meanwhile. A fast sender to
 * neighbours that died asks for each once a second, not once a packet. Needs root and two
 * interfaces on one segment, as test_arpcheck: the hosts live on TX, RX is ours.
 * Without such a pair it prints "skip" and OK. Takes about 35 s. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/if_ether.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netpacket/packet.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static long ms_now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int if_up(int s, const char *name)
{
	struct ifreq r;
	memset(&r, 0, sizeof r);
	snprintf(r.ifr_name, IFNAMSIZ, "%s", name);
	if (ioctl(s, SIOCGIFFLAGS, &r) < 0) return -1;
	r.ifr_flags |= IFF_UP;
	return ioctl(s, SIOCSIFFLAGS, &r);
}

static int set_addr(int s, const char *name, unsigned long req, uint32_t a)
{
	struct ifreq r;
	memset(&r, 0, sizeof r);
	snprintf(r.ifr_name, IFNAMSIZ, "%s", name);
	struct sockaddr_in *sin = (struct sockaddr_in *)&r.ifr_addr;
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = htonl(a);
	return ioctl(s, req, &r);
}

/* Does a frame written on a reach b? */
static int linked(const char *a, const char *b)
{
	int ia = (int)if_nametoindex(a), ib = (int)if_nametoindex(b);
	int sa = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL)), sb = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
	int ok = 0;
	if (sa < 0 || sb < 0) goto out;
	struct sockaddr_ll lb = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_ALL), .sll_ifindex = ib };
	if (bind(sb, (struct sockaddr *)&lb, sizeof lb) < 0) goto out;
	uint8_t f[60] = {0}, g[2048];
	memset(f, 0xff, 6);
	memcpy(f + 6, "\x02\0\x5e\x10\0\xee", 6);
	f[12] = 0x88; f[13] = 0xb5;   /* local experimental */
	unsigned tag = (unsigned)getpid() ^ (unsigned)ms_now();
	memcpy(f + 14, "arpcheck", 8);
	memcpy(f + 22, &tag, 4);
	struct sockaddr_ll to = { .sll_family = AF_PACKET, .sll_ifindex = ia, .sll_halen = 6 };
	for (int t = 0; t < 3 && !ok; t++) {
		sendto(sa, f, sizeof f, 0, (struct sockaddr *)&to, sizeof to);
		long end = ms_now() + 300;
		for (long left; !ok && (left = end - ms_now()) > 0; ) {
			struct pollfd p = { sb, POLLIN, 0 };
			if (poll(&p, 1, (int)left) <= 0) continue;
			struct sockaddr_ll from;
			socklen_t fl = sizeof from;
			ssize_t n = recvfrom(sb, g, sizeof g, 0, (struct sockaddr *)&from, &fl);
			if (n >= 26 && from.sll_pkttype != PACKET_OUTGOING && !memcmp(g + 14, f + 14, 12)) ok = 1;
		}
	}
out:
	if (sa >= 0) close(sa);
	if (sb >= 0) close(sb);
	return ok;
}

static int find_pair(int argc, char **argv, char *tx, char *rx)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	if (argc > 2 && if_nametoindex(argv[1]) && if_nametoindex(argv[2])) {
		snprintf(tx, IFNAMSIZ, "%s", argv[1]);
		snprintf(rx, IFNAMSIZ, "%s", argv[2]);
		if_up(s, tx); if_up(s, rx);
		close(s);
		return linked(tx, rx);
	}
	struct if_nameindex *l = if_nameindex(), *a, *b;
	int ok = 0;
	for (a = l; l && a->if_index && !ok; a++)
		if (strcmp(a->if_name, "lo")) if_up(s, a->if_name);
	usleep(300000);   /* carrier */
	for (a = l; l && a->if_index && !ok; a++)
		for (b = l; b->if_index && !ok; b++)
			if (a != b && strcmp(a->if_name, "lo") && strcmp(b->if_name, "lo") && linked(a->if_name, b->if_name)) {
				snprintf(tx, IFNAMSIZ, "%s", a->if_name);
				snprintf(rx, IFNAMSIZ, "%s", b->if_name);
				ok = 1;
			}
	if (l) if_freenameindex(l);
	close(s);
	return ok;
}


static int tx, bad;
static uint8_t rmac[6];
static const uint8_t mac[3][6] = { { 2, 0, 0x5e, 0x10, 1, 0xa }, { 2, 0, 0x5e, 0x10, 1, 0xb }, { 2, 0, 0x5e, 0x10, 1, 0xc } };
static const uint8_t bcast[6] = { 255, 255, 255, 255, 255, 255 };
#define NET 0x0ac60000u                  /* 10.198.0.0/24: .1 ours, .2 the router, .3 stays */
static const uint8_t v6[16] = { 0xfe, 0x80, [15] = 0x52 };   /* the router's */
static int now4, now6;                   /* who the router is: 0 the old, 1 the new */
static int asked[3], got[3][3];          /* .2, .3, IPv6: questions; packets by the link address */

static int dead4[256], dead6;             /* questions for those that do not answer */

static void out(const void *f, size_t n, int idx)
{
	struct sockaddr_ll to = { .sll_family = AF_PACKET, .sll_ifindex = idx, .sll_halen = 6 };
	if (sendto(tx, f, n, 0, (struct sockaddr *)&to, sizeof to) != (ssize_t)n) { printf("FAIL send: errno %d\n", errno); bad++; }
}

static void on_arp(const uint8_t *b, int idx)
{
	static const uint8_t reply[8] = { 0, 1, 8, 0, 6, 4, 0, 2 };
	int who = b[41] == 2 ? now4 : b[41] == 3 || (b[41] == 4 && !dead4[4]) ? 2 : -1;
	if (b[21] != 1 || b[38] != 10 || b[39] != 198) return;
	if (b[41] > 3) dead4[b[41]]++; else if (who >= 0) asked[b[41] - 2]++;
	if (who < 0) return;
	if (memcmp(b, bcast, 6) && memcmp(b, mac[who], 6)) return;   /* asked at the one that is gone */
	uint8_t f[60] = { 0 };
	memcpy(f, b + 6, 6); memcpy(f + 6, mac[who], 6); f[12] = 8; f[13] = 6;
	memcpy(f + 14, reply, 8);
	memcpy(f + 22, mac[who], 6); memcpy(f + 28, b + 38, 4);
	memcpy(f + 32, b + 22, 10);
	out(f, sizeof f, idx);
}

static void on_ns(const uint8_t *b, int idx)
{
	if (b[77] == 0x53) { if (dead6++) return; }   /* answers once, then it is dead */
	else asked[2]++;
	if (!(b[0] & 1) && memcmp(b, mac[now6], 6)) return;
	uint8_t f[86] = { 0 };
	memcpy(f, b + 6, 6); memcpy(f + 6, mac[now6], 6); f[12] = 0x86; f[13] = 0xdd;
	f[14] = 0x60; f[19] = 32; f[20] = 58; f[21] = 255;
	memcpy(f + 22, b + 62, 16); memcpy(f + 38, b + 22, 16);
	f[54] = 136; f[58] = 0x60; memcpy(f + 62, b + 62, 16);
	f[78] = 2; f[79] = 1; memcpy(f + 80, mac[now6], 6);
	unsigned c = 32 + 58;
	for (int i = 22; i < 86; i += 2) c += (unsigned)(f[i] << 8 | f[i + 1]);
	while (c >> 16) c = (c & 0xffff) + (c >> 16);
	c = ~c; f[56] = (uint8_t)(c >> 8); f[57] = (uint8_t)c;
	out(f, sizeof f, idx);
}

static void count(int what, const uint8_t *to)
{
	for (int i = 0; i < 3; i++) if (!memcmp(to, mac[i], 6)) got[what][i]++;
}

static void air(int ms, int idx)
{
	uint8_t b[2048];
	long end = ms_now() + ms;
	for (long left; (left = end - ms_now()) > 0; ) {
		struct pollfd p = { tx, POLLIN, 0 };
		if (poll(&p, 1, (int)left) <= 0) continue;
		struct sockaddr_ll from;
		socklen_t fl = sizeof from;
		ssize_t n = recvfrom(tx, b, sizeof b, 0, (struct sockaddr *)&from, &fl);
		if (n < 42 || from.sll_pkttype == PACKET_OUTGOING || memcmp(b + 6, rmac, 6)) continue;
		if (b[12] == 8 && b[13] == 6) on_arp(b, idx);
		else if (b[12] == 8 && !b[13] && b[30] == 10 && b[31] == 198 && (b[33] == 2 || b[33] == 3)) count(b[33] - 2, b);
		else if (n >= 78 && b[12] == 0x86 && b[13] == 0xdd && b[20] == 58 && b[54] == 135 && !memcmp(b + 62, v6, 15)) on_ns(b, idx);
		else if (n >= 54 && b[12] == 0x86 && b[13] == 0xdd && b[20] == 17 && !memcmp(b + 38, v6, 16)) count(2, b);
	}
}

int main(int argc, char **argv)
{
	char a[IFNAMSIZ], b[IFNAMSIZ];
	if (geteuid() != 0) { puts("skip: needs root\nOK"); return 0; }
	if (!find_pair(argc, argv, a, b)) { puts("skip: no two interfaces on one segment\nOK"); return 0; }
	int s = socket(AF_INET, SOCK_DGRAM, 0), s6 = socket(AF_INET6, SOCK_DGRAM, 0), idx = (int)if_nametoindex(a);
	struct ifreq r = { 0 };
	snprintf(r.ifr_name, IFNAMSIZ, "%s", b);
	if (ioctl(s, SIOCGIFHWADDR, &r) < 0) { puts("FAIL SIOCGIFHWADDR"); return 1; }
	memcpy(rmac, r.ifr_hwaddr.sa_data, 6);
	if (set_addr(s, b, SIOCSIFADDR, NET | 1) || set_addr(s, b, SIOCSIFNETMASK, 0xffffff00u)) { puts("FAIL no address"); return 1; }
	tx = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
	struct sockaddr_ll l = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_ALL), .sll_ifindex = idx };
	struct packet_mreq pm = { .mr_ifindex = idx, .mr_type = PACKET_MR_PROMISC };
	if (tx < 0 || bind(tx, (struct sockaddr *)&l, sizeof l)) { puts("FAIL packet socket"); return 1; }
	setsockopt(tx, SOL_PACKET, PACKET_ADD_MEMBERSHIP, &pm, sizeof pm);

	struct sockaddr_in to[2], gone = { .sin_family = AF_INET, .sin_port = htons(9), .sin_addr.s_addr = htonl(NET | 4) };
	struct sockaddr_in6 to6 = { .sin6_family = AF_INET6, .sin6_port = htons(9), .sin6_scope_id = if_nametoindex(b) };
	memcpy(&to6.sin6_addr, v6, 16);
	struct sockaddr_in6 gone6 = to6;
	gone6.sin6_addr.s6_addr[15] = 0x53;
	for (int i = 0; i < 2; i++) to[i] = (struct sockaddr_in){ .sin_family = AF_INET, .sin_port = htons(9), .sin_addr.s_addr = htonl(NET | (unsigned)(2 + i)) };
	int sent = 0, sent6 = 0, q4 = 0, q6 = 0;
	long t4 = 0, t6 = 0, d4 = 0, d6 = 0, t0 = ms_now();
	while (ms_now() - t0 < 65000 && !(d4 && d6 && ms_now() - t0 > 33000)) {
		sendto(s, "x", 1, 0, (struct sockaddr *)&to[0], sizeof to[0]);
		sent += sendto(s, "x", 1, 0, (struct sockaddr *)&to[1], sizeof to[1]) == 1;
		sent6 += sendto(s6, "x", 1, 0, (struct sockaddr *)&to6, sizeof to6) == 1;
		sendto(s, "x", 1, 0, (struct sockaddr *)&gone, sizeof gone);
		sendto(s6, "x", 1, 0, (struct sockaddr *)&gone6, sizeof gone6);
		air(200, idx);
		if (!now4 && got[0][0]) { now4 = 1; q4 = asked[0]; t4 = ms_now(); }
		if (!now6 && got[2][0]) { now6 = 1; q6 = asked[2]; t6 = ms_now(); }
		if (!d4 && got[0][1]) d4 = ms_now();
		if (!d6 && got[2][1]) d6 = ms_now();
	}
	printf("IPv4: %ld ms, %d questions; IPv6: %ld ms, %d; the one that stays: %d of %d, %d questions\n",
	       d4 ? d4 - t4 : -1, asked[0] - q4, d6 ? d6 - t6 : -1, asked[2] - q6, got[1][2], sent, asked[1]);
	if (!now4) { puts("FAIL the router was never reached"); bad++; }
	else if (!d4) { puts("FAIL the new router is not found"); bad++; }
	if (sent6 && !now6) { puts("FAIL IPv6: the router was never reached"); bad++; }
	else if (sent6 && !d6) { puts("FAIL IPv6: the new router is not found"); bad++; }
	if (asked[0] - q4 > 8 || asked[2] - q6 > 8) { puts("FAIL a flood of questions"); bad++; }
	if (got[1][2] < sent - 1) { puts("FAIL packets to the one that stays are lost"); bad++; }
	if (asked[1] > 4) { puts("FAIL the one that stays is asked too often"); bad++; }

	/* three seconds at full speed to .4 and its IPv6 like, dead since the start,
	 * and to a dozen that never were */
	air(1200, idx);
	memset(dead4, 0, sizeof dead4); dead4[4] = 1; dead6 = 1;
	int rounds = 0, worst = 0;
	for (t0 = ms_now(); ms_now() - t0 < 3000; rounds++) {
		sendto(s6, "x", 1, 0, (struct sockaddr *)&gone6, sizeof gone6);
		for (unsigned i = 0; i < 13; i++) {
			gone.sin_addr.s_addr = htonl(NET | (i ? 19 + i : 4));
			sendto(s, "x", 1, 0, (struct sockaddr *)&gone, sizeof gone);
		}
		air(2, idx);
	}
	for (int i = 4; i < 32; i++) if (dead4[i] > worst) worst = dead4[i];
	printf("the dead, %d packets to each in 3 s: IPv4 .4 %d questions, the most for one %d; IPv6 %d\n", rounds, dead4[4] - 1, worst, dead6 - 1);
	if (worst > 6 || dead6 - 1 > 6) { puts("FAIL a question for every packet to a dead neighbour"); bad++; }
	set_addr(s, b, SIOCSIFADDR, 0);
	puts(bad ? "FAIL" : "OK");
	return bad != 0;
}
