/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* net.ipv4.conf.NAME.{rp_filter,arp_notify,route_localnet} (the kernel's ip-sysctl
 * document): what a new device starts with, and what each does to the frames of a veth
 * whose other end is in a namespace of its own. */
#include "nlink.h"
#include <net/ethernet.h>
#include <netinet/ip.h>
#include <netinet/udp.h>
#include <netpacket/packet.h>
#include <sys/ioctl.h>

static int here, there;                 /* two network namespaces */
static const unsigned char mac_a[6] = { 2, 0, 0, 0, 0, 0xa }, mac_b[6] = { 2, 0, 0, 0, 0, 0xb };

static void in(int ns) { if (setns(ns, CLONE_NEWNET)) { printf("setns: %s\n", strerror(errno)); exit(1); } }
static int conf(const char *dev, const char *what, int v)     /* v < 0: read it; else 0 or the errno */
{
	char p[96], b[16] = "";
	snprintf(p, sizeof(p), "/proc/sys/net/ipv4/conf/%s/%s", dev, what);
	int f = open(p, v < 0 ? O_RDONLY : O_WRONLY), r = 0;
	if (f < 0) return v < 0 ? -errno : errno;
	if (v < 0) r = read(f, b, sizeof(b) - 1) > 0 ? atoi(b) : -EIO;
	else if (write(f, b, (size_t)snprintf(b, sizeof(b), "%d\n", v)) < 0) r = errno;
	close(f);
	return r;
}
static int ether(const char *dev, const unsigned char mac[6])
{
	req_t r = start(RTM_SETLINK, 0, sizeof(struct ifinfomsg));
	r.i.ifi_index = (int)if_nametoindex(dev);
	put(&r, IFLA_ADDRESS, mac, 6);
	return say(&r);
}
static int down(const char *dev)
{
	req_t r = start(RTM_SETLINK, 0, sizeof(struct ifinfomsg));
	r.i.ifi_index = (int)if_nametoindex(dev);
	r.i.ifi_change = IFF_UP;
	return say(&r);
}
static int tap(const char *dev, int proto)
{
	struct sockaddr_ll l = { .sll_family = AF_PACKET, .sll_protocol = htons(proto), .sll_ifindex = (int)if_nametoindex(dev) };
	int s = socket(AF_PACKET, SOCK_RAW, htons(proto));
	return bind(s, (void *)&l, sizeof(l)) ? -1 : s;
}
static unsigned short sum(const void *p, int n)
{
	const unsigned char *b = p;
	unsigned s = 0;
	for (int i = 0; i < n; i += 2) s += b[i] << 8 | b[i + 1];
	while (s >> 16) s = (s & 0xffff) + (s >> 16);
	return htons((unsigned short)~s);
}
/* a datagram as another machine on the wire would send it, whatever its addresses */
static void wire(int s, const char *from, const char *to, int port)
{
	struct { struct ether_header e; struct iphdr i; struct udphdr u; char d[22]; } __attribute__((packed)) p = { 0 };
	memcpy(p.e.ether_dhost, mac_a, 6); memcpy(p.e.ether_shost, mac_b, 6);
	p.e.ether_type = htons(ETHERTYPE_IP);
	p.i = (struct iphdr){ .version = 4, .ihl = 5, .ttl = 64, .protocol = IPPROTO_UDP, .tot_len = htons(sizeof(p) - sizeof(p.e)) };
	p.i.saddr = inet_addr(from); p.i.daddr = inet_addr(to);
	struct iphdr h = p.i;
	h.check = sum(&h, sizeof(h));
	p.i = h;
	p.u.source = htons(9); p.u.dest = htons(port); p.u.len = htons(sizeof(p.u) + sizeof(p.d));
	if (send(s, &p, sizeof(p), 0) != sizeof(p)) printf("send: %s\n", strerror(errno));
}
static int came(int s, int ms)
{
	char b[2048];
	struct pollfd p = { s, POLLIN, 0 };
	int n = 0;
	while (poll(&p, 1, n ? 50 : ms) == 1 && recv(s, b, sizeof(b), 0) > 0) n++;
	return n;
}

static void inherited(void)
{
	static const char *const what[] = { "rp_filter", "arp_notify", "route_localnet", "tag" };
	int e;
	for (int i = 0; i < 4; i++) {
		CHECK(!(e = make("dummy", "nd0", 0, -1)), "dummy: %d", e);
		CHECK(!(e = make("dummy", "nd2", 0, -1) | address("nd2", "10.81.0.1")), "dummy: %d", e);
		CHECK((e = conf("nd0", what[i], -1)) == 0, "%s at first: %d", what[i], e);
		CHECK(!(e = conf("default", what[i], 2)), "%s: %s", what[i], strerror(e));
		CHECK(!(e = make("dummy", "nd1", 0, -1)), "dummy: %d", e);
		CHECK((e = conf("nd1", what[i], -1)) == 2, "a new device's %s: %d", what[i], e);
		if (i < 3)     /* a tag may be written for default already, which a new device takes along */
			CHECK((e = conf("nd0", what[i], -1)) == 2, "%s of one that nobody told: %d", what[i], e);
		CHECK((e = conf("nd2", what[i], -1)) == 0, "%s of one with an address: %d", what[i], e);
		CHECK((e = conf("all", what[i], -1)) == 0, "all's %s: %d", what[i], e);
		conf("nd0", what[i], 1);
		conf("default", what[i], 0);
		CHECK((e = conf("nd0", what[i], -1)) == 1, "%s it was given is gone: %d", what[i], e);
		CHECK((e = conf("nd1", what[i], -1)) == 2, "%s it was born with is gone: %d", what[i], e);
		for (const char *n = "nd0"; n; n = !strcmp(n, "nd0") ? "nd1" : !strcmp(n, "nd1") ? "nd2" : 0) change(n, RTM_DELLINK, 0, 0, 0);
	}
}

static void filter(int w, int u)
{
	static const struct { int all, dev, stray, other; } t[] = {   /* does it come: from nowhere, from behind nd1 */
		{ 0, 0, 1, 1 }, { 0, 1, 0, 0 }, { 1, 0, 0, 0 }, { 0, 2, 0, 1 }, { 1, 2, 0, 1 }, { 2, 0, 0, 1 }, { 2, 1, 0, 1 },
	};
	int e;
	make("dummy", "nd1", 0, -1); address("nd1", "10.99.0.1"); change("nd1", RTM_SETLINK, 0, 0, 1);
	for (unsigned i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
		conf("all", "rp_filter", t[i].all); conf("na", "rp_filter", t[i].dev);
		wire(w, "10.80.0.2", "10.80.0.1", 7100);
		CHECK((e = came(u, 500)) == 1, "all %d, its own %d: a neighbour's: %d", t[i].all, t[i].dev, e);
		wire(w, "10.98.0.9", "10.80.0.1", 7100);
		CHECK((e = came(u, 200)) == t[i].stray, "all %d, its own %d: from nowhere: %d", t[i].all, t[i].dev, e);
		wire(w, "10.99.0.9", "10.80.0.1", 7100);
		CHECK((e = came(u, 200)) == t[i].other, "all %d, its own %d: another device's: %d", t[i].all, t[i].dev, e);
	}
	conf("all", "rp_filter", 0); conf("na", "rp_filter", 0);
}

static void localnet(int w, int u)
{
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(7101), .sin_addr.s_addr = inet_addr("10.80.0.2") };
	int e, s = udp("127.0.0.1", 7102);
	in(there); int far = udp("10.80.0.2", 7101); in(here);
	for (int on = 0; on < 4; on++) {     /* off, its own, all, off */
		conf("na", "route_localnet", on == 1); conf("all", "route_localnet", on == 2);
		int yes = on == 1 || on == 2;
		wire(w, "10.80.0.2", "127.0.0.1", 7100);
		CHECK((e = came(u, 200)) == yes, "round %d: to 127.0.0.1 from the wire: %d", on, e);
		wire(w, "10.80.0.2", "127.0.0.1", 7102);
		CHECK((e = came(s, 200)) == yes, "round %d: to a socket of 127.0.0.1: %d", on, e);
		wire(w, "127.0.0.9", "10.80.0.1", 7100);
		CHECK((e = came(u, 200)) == yes, "round %d: from 127.0.0.9: %d", on, e);
		e = sendto(s, "x", 1, 0, (void *)&to, sizeof(to)) < 0 ? errno : 0;
		CHECK(e == (yes ? 0 : EINVAL), "round %d: out from 127.0.0.1: %d", on, e);
	}
	close(s); close(far);
	conf("all", "route_localnet", 0);
}

static void notify(void)
{
	int e, t = tap("na", ETHERTYPE_ARP);
	static const unsigned char other[6] = { 2, 0, 0, 0, 0, 0xc };
	for (int on = 0; on < 3; on++) {     /* off, its own, all */
		in(there);
		CHECK(!(e = down("nb")), "down: %d", e);
		conf("nb", "arp_notify", on == 1); conf("all", "arp_notify", on == 2);
		in(here); came(t, 100); in(there);
		CHECK(!(e = change("nb", RTM_SETLINK, 0, 0, 1)), "up: %d", e);
		in(here);
		unsigned char b[128] = { 0 };
		struct pollfd p = { t, POLLIN, 0 };
		int got = poll(&p, 1, 400) == 1 && recv(t, b, sizeof(b), 0) >= 42;
		CHECK(got == (on > 0), "round %d: said when it came up: %d", on, got);
		static const unsigned char ip[4] = { 10, 80, 0, 2 };
		if (got) CHECK(b[0] == 0xff && b[21] == 1 && !memcmp(b + 28, ip, 4) && !memcmp(b + 38, ip, 4), "not a gratuitous request: %d", b[21]);
		came(t, 100);
		in(there);
		CHECK(!(e = ether("nb", on & 1 ? other : mac_b)), "its address: %d", e);
		in(here);
		got = came(t, 400);
		CHECK((got > 0) == (on > 0), "round %d: said with another address: %d", on, got);
	}
	close(t);
}

int main(void)
{
	int e;
	if (unshare(CLONE_NEWNET)) return 1;
	there = open("/proc/self/ns/net", O_RDONLY);
	if (unshare(CLONE_NEWNET)) return 1;
	here = open("/proc/self/ns/net", O_RDONLY);
	inherited();
	CHECK(!(e = make("veth", "na", "nb", there)), "veth: %d", e);
	change("lo", RTM_SETLINK, 0, 0, 1);
	CHECK(!(e = ether("na", mac_a) | address("na", "10.80.0.1") | change("na", RTM_SETLINK, 0, 0, 1)), "na: %d", e);
	in(there);
	CHECK(!(e = ether("nb", mac_b) | address("nb", "10.80.0.2") | change("nb", RTM_SETLINK, 0, 0, 1)), "nb: %d", e);
	int w = tap("nb", ETHERTYPE_LOOPBACK);
	in(here);
	int u = udp("0.0.0.0", 7100);
	CHECK(w >= 0 && u >= 0, "no sockets");
	usleep(100000);
	filter(w, u);
	localnet(w, u);
	notify();
	if (!bad) printf("OK test_netconf\n");
	return bad != 0;
}
