/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Masquerade (source NAT to an outgoing link's own address), as Linux's
 * iptables -t nat -A POSTROUTING -o DEV -j MASQUERADE does for a home router.
 *
 * "nat masquerade DEV" (the firewall control line) marks DEV; "nat off DEV"
 * clears it. A forwarded TCP, UDP or ICMP echo packet leaving a marked device
 * from another address gets that device's address and a port (ICMP: echo id)
 * of its own from the map; a packet arriving on the device for a mapped port
 * from the same remote end is turned back to the inside host and forwarded.
 * Checksums are computed again. Entries idle past their time (TCP 2 h, UDP
 * and ICMP 5 min) are reused first; the map is per boot, not per namespace
 * (devices are). Fragments are passed as they are. */
#include <kernel/net/nat.h>
#include <kernel/net/ip.h>
#include <kernel/net/tcp.h>
#include <kernel/net/udp.h>
#include <kernel/net/icmp.h>
#include <kernel/lib/string.h>
#include <kernel/sync.h>
#include <kernel/time.h>
#include <kernel/board.h>
#include <kernel/errno.h>

#define NAT_MAX      512
#define NAT_PORT_LO  40000          /* below the local ephemeral range (49152..) */
#define NAT_PORT_N   (49152 - NAT_PORT_LO)
#define NAT_MASQ_MAX 4
#define IFNAMSIZ_NAT 16

typedef struct {
	uint8_t   used, proto;
	uint32_t  in_ip, remote_ip;     /* host order */
	uint16_t  in_port, remote_port, out_port;
	netdev_t *out;
	uint64_t  last;
} nat_ent_t;

static nat_ent_t nat[NAT_MAX];
static netdev_t *masq[NAT_MASQ_MAX];
static spinlock_t nat_lock = SPINLOCK_INIT;
static uint16_t next_port;

static int is_masq(const netdev_t *d)
{
	for (int i = 0; i < NAT_MASQ_MAX; i++) if (masq[i] == d) return 1;
	return 0;
}

int nat_ctl(netdev_t *dev, int on)
{
	uint64_t f = spin_lock_irq(&nat_lock);
	int r = -ENOSPC;
	for (int i = 0; i < NAT_MASQ_MAX; i++) if (masq[i] == dev) { if (!on) masq[i] = NULL; r = 0; }
	if (on && r) for (int i = 0; i < NAT_MASQ_MAX; i++) if (!masq[i]) { masq[i] = dev; r = 0; break; }
	if (!on) { for (int i = 0; i < NAT_MAX; i++) if (nat[i].out == dev) nat[i].used = 0; r = 0; }
	spin_unlock_irq(&nat_lock, f);
	return r;
}

static uint64_t idle_limit(uint8_t proto)
{
	return (proto == IP_PROTO_TCP ? 7200ull : 300ull) * TIMER_HZ;
}

/* the TCP/UDP ports or the ICMP echo id: where they sit in the payload */
static int l4_ports(uint8_t proto, uint8_t *l4, uint32_t len, uint16_t **sp, uint16_t **dp)
{
	if ((proto == IP_PROTO_TCP && len >= 20) || (proto == IP_PROTO_UDP && len >= 8)) {
		*sp = (uint16_t *)l4; *dp = (uint16_t *)(l4 + 2); return 0;
	}
	if (proto == IP_PROTO_ICMP && len >= 8 && (l4[0] == ICMP_ECHO_REQUEST || l4[0] == ICMP_ECHO_REPLY)) {
		*sp = *dp = (uint16_t *)(l4 + 4); return 0;
	}
	return -1;
}

/* the L4 checksum over the rewritten packet */
static void l4_csum(ip_hdr_t *iph, uint8_t *l4, uint32_t len)
{
	if (iph->proto == IP_PROTO_ICMP) {
		uint16_t *c = (uint16_t *)(l4 + 2);
		*c = 0; *c = inet_cksum(l4, len);
		return;
	}
	uint16_t *c = (uint16_t *)(l4 + (iph->proto == IP_PROTO_TCP ? 16 : 6));
	if (iph->proto == IP_PROTO_UDP && *c == 0) return;          /* no checksum: stays none */
	uint16_t pseudo[6];
	memcpy(&pseudo[0], &iph->src, 4);
	memcpy(&pseudo[2], &iph->dst, 4);
	pseudo[4] = htons(iph->proto);
	pseudo[5] = htons((uint16_t)len);
	*c = 0;
	uint16_t v = inet_csum_fold(inet_csum_add(inet_csum_add(0, pseudo, sizeof pseudo), l4, len));
	*c = (iph->proto == IP_PROTO_UDP && v == 0) ? 0xffff : v;
}

static void ip_csum(ip_hdr_t *iph)
{
	iph->checksum = 0;
	iph->checksum = inet_cksum(iph, (iph->ver_ihl & 0x0f) * 4u);
}

static int port_taken(uint8_t proto, netdev_t *out, uint16_t p)
{
	for (int i = 0; i < NAT_MAX; i++)
		if (nat[i].used && nat[i].proto == proto && nat[i].out == out && nat[i].out_port == p) return 1;
	return 0;
}

/* a forwarded packet about to leave out: masquerade it. 0 done or nothing to
 * do, -1 drop (no room) */
int nat_out(netdev_t *out, skb_t *skb)
{
	ip_hdr_t *iph = (ip_hdr_t *)skb->data;
	if (!is_masq(out) || !out->ip || ntohl(iph->src) == out->ip) return 0;
	if (ntohs(iph->frag_off) & 0x3fff) return 0;                 /* a fragment */
	uint32_t hl = (iph->ver_ihl & 0x0f) * 4u, len = skb->len - hl;
	uint8_t *l4 = skb->data + hl;
	uint16_t *sp, *dp;
	if (l4_ports(iph->proto, l4, len, &sp, &dp)) return 0;
	uint32_t src = ntohl(iph->src), dst = ntohl(iph->dst);
	uint16_t sport = ntohs(*sp), dport = iph->proto == IP_PROTO_ICMP ? 0 : ntohs(*dp);
	uint64_t now = kernel_ticks, f = spin_lock_irq(&nat_lock);
	nat_ent_t *e = NULL, *spare = NULL;
	for (int i = 0; i < NAT_MAX; i++) {
		nat_ent_t *n = &nat[i];
		if (n->used && now - n->last > idle_limit(n->proto)) n->used = 0;
		if (!n->used) { if (!spare) spare = n; continue; }
		if (n->proto == iph->proto && n->out == out && n->in_ip == src && n->in_port == sport &&
		    n->remote_ip == dst && n->remote_port == dport) { e = n; break; }
	}
	if (!e) {
		if (!spare) { spin_unlock_irq(&nat_lock, f); return -1; }
		uint16_t p = 0;
		for (int t = 0; t < NAT_PORT_N; t++) {
			uint16_t c = (uint16_t)(NAT_PORT_LO + (next_port++ % NAT_PORT_N));
			if (!port_taken(iph->proto, out, c)) { p = c; break; }
		}
		if (!p) { spin_unlock_irq(&nat_lock, f); return -1; }
		e = spare;
		*e = (nat_ent_t){1, iph->proto, src, dst, sport, dport, p, out, now};
	}
	e->last = now;
	uint16_t op = e->out_port;
	spin_unlock_irq(&nat_lock, f);
	iph->src = htonl(out->ip);
	*sp = htons(op);
	l4_csum(iph, l4, len);
	ip_csum(iph);
	return 0;
}

/* a packet arriving on dev for its own address: an answer to a masqueraded
 * flow is turned back to the inside host (1: forward it now), else 0 */
int nat_in(netdev_t *dev, skb_t *skb)
{
	ip_hdr_t *iph = (ip_hdr_t *)skb->data;
	if (!is_masq(dev) || ntohl(iph->dst) != dev->ip || (ntohs(iph->frag_off) & 0x3fff)) return 0;
	uint32_t hl = (iph->ver_ihl & 0x0f) * 4u, len = skb->len - hl;
	uint8_t *l4 = skb->data + hl;
	uint16_t *sp, *dp;
	if (l4_ports(iph->proto, l4, len, &sp, &dp)) return 0;
	uint32_t rsrc = ntohl(iph->src);
	uint16_t rport = iph->proto == IP_PROTO_ICMP ? 0 : ntohs(*sp), to = ntohs(*dp);
	uint64_t f = spin_lock_irq(&nat_lock);
	nat_ent_t *e = NULL;
	for (int i = 0; i < NAT_MAX && !e; i++) {
		nat_ent_t *n = &nat[i];
		if (n->used && n->proto == iph->proto && n->out == dev && n->out_port == to &&
		    n->remote_ip == rsrc && n->remote_port == rport) e = n;
	}
	if (!e) { spin_unlock_irq(&nat_lock, f); return 0; }
	e->last = kernel_ticks;
	uint32_t in_ip = e->in_ip;
	uint16_t in_port = e->in_port;
	spin_unlock_irq(&nat_lock, f);
	iph->dst = htonl(in_ip);
	*dp = htons(in_port);
	l4_csum(iph, l4, len);
	ip_csum(iph);
	return 1;
}

/* the firewall control line "nat masquerade DEV" or "nat off DEV" */
int nat_ctl_line(const char *line, size_t len)
{
	char w[3][IFNAMSIZ_NAT];
	int n = 0;
	size_t i = 0;
	while (n < 3 && i < len) {
		while (i < len && (line[i] == ' ' || line[i] == '\t' || line[i] == '\n')) i++;
		size_t k = 0;
		while (i < len && line[i] != ' ' && line[i] != '\t' && line[i] != '\n' && line[i]) {
			if (k + 1 < IFNAMSIZ_NAT) w[n][k++] = line[i];
			i++;
		}
		if (!k) break;
		w[n++][k] = 0;
	}
	if (n != 3 || strcmp(w[0], "nat")) return -EINVAL;
	int on = !strcmp(w[1], "masquerade") ? 1 : !strcmp(w[1], "off") ? 0 : -1;
	if (on < 0) return -EINVAL;
	netdev_t *d;
	for (int j = 0; (d = net_dev_in(current_net_ns(), j)); j++)
		if (!strcmp(d->name, w[2])) return nat_ctl(d, on);
	return -ENODEV;
}
