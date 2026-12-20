/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What an IPv4 neighbour table learns from ARP frames, as Linux's arp_process:
 * an entry is made only for a host that asks for one of our addresses, or that
 * answers a request of ours; frames with wrong lengths or operation codes, and
 * senders that cannot own an address (0.0.0.0, broadcast, multicast, our own),
 * teach nothing. Needs root and two interfaces on one segment (a veth pair, or
 * two QEMU NICs on one hub): frames are written on TX with AF_PACKET and
 * the kernel's own frames read back there; RX gets 10.199.0.1/24. Without
 * such a pair it prints "skip" and OK. argv[1] argv[2] may name TX and RX.
 * Whether an entry exists is read from what the kernel sends: a datagram to
 * a known neighbour leaves at once to its MAC, to an unknown one an ARP
 * request goes first. /proc/net/arp is checked too where it exists.
 * Prints FAIL lines, then OK or FAIL. */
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

#define NET  0x0ac70000u   /* 10.199.0.0/24 */
#define OURS (NET | 1)
#define K_REQ   1   /* an ARP request for the address */
#define K_REPLY 2   /* an ARP reply to the address */
#define K_IP    3   /* an IPv4 packet to the address */

static int tx_sock, tx_index;
static unsigned char rmac[6], tmac[6];
static int bad;

struct arp {
	uint16_t htype, ptype;
	uint8_t hlen, plen;
	uint16_t op;
	uint8_t sha[6], spa[4], tha[6], tpa[4];
} __attribute__((packed));

static long ms_now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void put_ip(uint8_t *p, uint32_t ip) { uint32_t n = htonl(ip); memcpy(p, &n, 4); }
static uint32_t get_ip(const uint8_t *p) { uint32_t n; memcpy(&n, p, 4); return ntohl(n); }
/* The hosts written on TX all speak with TX's own MAC: a NIC that drops
 * unicast to other addresses (no promiscuous mode) still gets their replies.
 * Which host was learned shows in the IPv4 destination. */
static void mac_of(uint8_t *m, int last) { (void)last; memcpy(m, tmac, 6); }

static void send_frame(const void *f, size_t len)
{
	struct sockaddr_ll to = { .sll_family = AF_PACKET, .sll_ifindex = tx_index, .sll_halen = 6 };
	if (sendto(tx_sock, f, len, 0, (struct sockaddr *)&to, sizeof to) != (ssize_t)len) {
		printf("FAIL send: errno %d\n", errno);
		bad++;
	}
}

/* An ARP frame on the wire from host `last` */
static void inject(int op, int hlen, int plen, uint32_t spa, int last, uint32_t tpa, int to_us)
{
	uint8_t f[60] = {0};
	struct arp *a = (struct arp *)(f + 14);
	if (to_us) memcpy(f, rmac, 6); else memset(f, 0xff, 6);
	mac_of(f + 6, last);
	f[12] = 0x08; f[13] = 0x06;
	a->htype = htons(1); a->ptype = htons(0x0800);
	a->hlen = (uint8_t)hlen; a->plen = (uint8_t)plen;
	a->op = htons((uint16_t)op);
	mac_of(a->sha, last);
	put_ip(a->spa, spa);
	if (to_us) memcpy(a->tha, rmac, 6);
	put_ip(a->tpa, tpa);
	send_frame(f, sizeof f);
}

static void drain(void)
{
	char b[2048];
	while (recv(tx_sock, b, sizeof b, MSG_DONTWAIT) > 0) ;
}

/* The first frame from RX within ms about ip: its kind, 0 if none. An IPv4
 * one gives its destination MAC in mac. */
static int watch(uint32_t ip, int ms, uint8_t *mac)
{
	long end = ms_now() + ms;
	uint8_t b[2048];
	for (long left; (left = end - ms_now()) > 0; ) {
		struct pollfd p = { tx_sock, POLLIN, 0 };
		if (poll(&p, 1, (int)left) <= 0) continue;
		struct sockaddr_ll from;
		socklen_t fl = sizeof from;
		ssize_t n = recvfrom(tx_sock, b, sizeof b, 0, (struct sockaddr *)&from, &fl);
		if (n < 42 || from.sll_pkttype == PACKET_OUTGOING || memcmp(b + 6, rmac, 6)) continue;
		if (b[12] == 0x08 && b[13] == 0x06) {
			struct arp *a = (struct arp *)(b + 14);
			if (get_ip(a->tpa) != ip) continue;
			if (ntohs(a->op) == 1) return K_REQ;
			if (ntohs(a->op) == 2) return K_REPLY;
		} else if (b[12] == 0x08 && b[13] == 0x00 && get_ip(b + 30) == ip) {
			if (mac) memcpy(mac, b, 6);
			return K_IP;
		}
	}
	return 0;
}

static void udp_to(uint32_t ip)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(9), .sin_addr.s_addr = htonl(ip) };
	if (sendto(s, "arpcheck", 8, 0, (struct sockaddr *)&to, sizeof to) != 8) {
		printf("FAIL udp send to .%u: errno %d\n", ip & 255, errno);
		bad++;
	}
	close(s);
}

/* No entry for ip: a datagram to it asks first */
static void want_unknown(const char *what, uint32_t ip)
{
	drain();
	udp_to(ip);
	int k = watch(ip, 1500, NULL);
	if (k != K_REQ) { printf("FAIL %s: .%u %s\n", what, ip & 255, k == K_IP ? "was learned" : "no request seen"); bad++; }
}

/* An entry for ip: a datagram goes to its MAC at once */
static void want_known(const char *what, uint32_t ip, int last)
{
	uint8_t m[6], e[6];
	mac_of(e, last);
	drain();
	udp_to(ip);
	int k = watch(ip, 1500, m);
	if (k != K_IP || memcmp(m, e, 6)) { printf("FAIL %s: .%u not learned (kind %d)\n", what, ip & 255, k); bad++; }
}

/* /proc/net/arp: 1 when ip is listed as resolved, 0 not, -1 no such file */
static int proc_has(uint32_t ip)
{
	FILE *f = fopen("/proc/net/arp", "r");
	if (!f) return -1;
	char line[256], want[20];
	snprintf(want, sizeof want, "%u.%u.%u.%u ", ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255);
	int found = 0;
	while (fgets(line, sizeof line, f))
		if (!strncmp(line, want, strlen(want)) && strstr(line, " 0x2 ")) found = 1;
	fclose(f);
	return found;
}

static void want_not_listed(const char *what, uint32_t ip)
{
	if (proc_has(ip) == 1) { printf("FAIL %s: %u.%u.%u.%u in /proc/net/arp\n", what, ip >> 24, (ip >> 16) & 255, (ip >> 8) & 255, ip & 255); bad++; }
}

static void dump(const char *path)
{
	FILE *f = fopen(path, "r");
	char line[256];
	if (!f) return;
	while (fgets(line, sizeof line, f)) printf("  %s", line);
	fclose(f);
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

int main(int argc, char **argv)
{
	char tx[IFNAMSIZ], rx[IFNAMSIZ];
	if (geteuid() != 0) { puts("skip: needs root\nOK"); return 0; }
	if (!find_pair(argc, argv, tx, rx)) { puts("skip: no two interfaces on one segment\nOK"); return 0; }
	printf("tx %s rx %s\n", tx, rx);

	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct ifreq r;
	memset(&r, 0, sizeof r);
	snprintf(r.ifr_name, IFNAMSIZ, "%s", rx);
	if (ioctl(s, SIOCGIFHWADDR, &r) < 0) { printf("FAIL SIOCGIFHWADDR: errno %d\nFAIL\n", errno); return 1; }
	memcpy(rmac, r.ifr_hwaddr.sa_data, 6);
	snprintf(r.ifr_name, IFNAMSIZ, "%s", tx);
	if (ioctl(s, SIOCGIFHWADDR, &r) < 0) { printf("FAIL SIOCGIFHWADDR: errno %d\nFAIL\n", errno); return 1; }
	memcpy(tmac, r.ifr_hwaddr.sa_data, 6);
	if (set_addr(s, rx, SIOCSIFADDR, OURS) < 0 || set_addr(s, rx, SIOCSIFNETMASK, 0xffffff00u) < 0) {
		printf("FAIL address on %s: errno %d\nFAIL\n", rx, errno);
		return 1;
	}
	tx_index = (int)if_nametoindex(tx);
	tx_sock = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
	struct sockaddr_ll lt = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_ALL), .sll_ifindex = tx_index };
	if (tx_sock < 0 || bind(tx_sock, (struct sockaddr *)&lt, sizeof lt) < 0) { printf("FAIL packet socket: errno %d\nFAIL\n", errno); return 1; }
	usleep(300000);

	/* a host asking for someone else, or answering what nobody asked */
	inject(1, 6, 4, NET | 3, 3, NET | 77, 0);
	inject(2, 6, 4, NET | 12, 12, OURS, 1);
	usleep(200000);
	want_unknown("request for another host", NET | 3);
	want_unknown("unasked reply", NET | 12);

	/* malformed: hardware or protocol length, operation */
	drain();
	inject(1, 5, 4, NET | 4, 4, OURS, 0);
	inject(1, 6, 6, NET | 5, 5, OURS, 0);
	if (watch(NET | 4, 400, NULL) == K_REPLY) { puts("FAIL hlen 5 answered"); bad++; }
	if (watch(NET | 5, 200, NULL) == K_REPLY) { puts("FAIL plen 6 answered"); bad++; }
	inject(3, 6, 4, NET | 6, 6, OURS, 1);
	usleep(200000);
	want_unknown("hlen 5", NET | 4);
	want_unknown("plen 6", NET | 5);
	want_unknown("op 3", NET | 6);

	/* our request answered */
	drain();
	udp_to(NET | 2);
	if (watch(NET | 2, 1500, NULL) != K_REQ) { puts("FAIL no request for .2"); bad++; }
	uint8_t m[6], e[6];
	mac_of(e, 2);
	drain();
	inject(2, 6, 4, NET | 2, 2, OURS, 1);
	if (watch(NET | 2, 1500, m) != K_IP || memcmp(m, e, 6)) { puts("FAIL held datagram to .2 not sent to its MAC"); bad++; }
	want_known("reply to our request", NET | 2, 2);
	if (proc_has(NET | 2) == 0) { puts("FAIL .2 not resolved in /proc/net/arp"); bad++; }

	/* a host asking for us is answered and learned */
	drain();
	inject(1, 6, 4, NET | 8, 8, OURS, 0);
	if (watch(NET | 8, 1500, NULL) != K_REPLY) { puts("FAIL request for us not answered"); bad++; }
	want_known("request for us", NET | 8, 8);

	/* an address probe (sender 0.0.0.0) is answered, nothing learned */
	drain();
	inject(1, 6, 4, 0, 10, OURS, 0);
	if (watch(0, 1500, NULL) != K_REPLY) { puts("FAIL probe for our address not answered"); bad++; }

	/* senders that cannot own the address they give */
	inject(1, 6, 4, OURS, 11, OURS, 0);          /* another host with our address */
	inject(1, 6, 4, 0xe0000005u, 13, OURS, 0);   /* multicast */
	inject(1, 6, 4, NET | 255, 14, OURS, 0);     /* the subnet's broadcast */
	usleep(300000);
	want_not_listed("our own address", OURS);
	want_not_listed("multicast sender", 0xe0000005u);
	want_not_listed("broadcast sender", NET | 255);

	if (bad) { dump("/proc/net/route"); dump("/proc/net/arp"); }
	set_addr(s, rx, SIOCSIFADDR, 0);
	close(s);
	puts(bad ? "FAIL" : "OK");
	return bad != 0;
}
