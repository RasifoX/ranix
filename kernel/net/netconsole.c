// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/*
 * netconsole, as Linux's (Documentation/networking/netconsole.rst): every line
 * the kernel logs also leaves as one UDP datagram, so a machine whose RAM does
 * not survive a reset (no pstore) still leaves its last words on another one.
 *
 *   ranix.netconsole=[SRCPORT]@[SRCIP]/[DEV],[DSTPORT]@DSTIP/[DSTMAC]
 *
 * Linux's syntax and defaults: source port 6665, the device's own address,
 * destination port 6666, the broadcast MAC; with no DEV, the first device
 * that can send polled. Receive with "nc -lu 6666" or socat.
 *
 * Lines go out through the driver's poll_xmit, not through the stack: no
 * allocation, no sleeping, no ARP, interrupts off. That is what lets it run
 * under the log's lock and in a panic. Outside a panic the driver's lock is
 * only tried: a line meeting a busy transmitter (or a driver logging from
 * inside its own send) is dropped and counted, never waited for. In a panic
 * the lock is not taken at all: the other CPUs are stopped.
 */
#include <kernel/net/eth.h>
#include <kernel/net/ip.h>
#include <kernel/net/net.h>
#include <kernel/net/netconsole.h>
#include <kernel/cmdline.h>
#include <kernel/errno.h>
#include <kernel/kprintf.h>
#include <kernel/lib/string.h>

#define NC_SRC_PORT 6665
#define NC_DST_PORT 6666
#define NC_PAYLOAD  1024   /* a longer line goes out in pieces */

static struct {
	int      parsed, enabled;
	char     dev[8];
	uint32_t src_ip, dst_ip;           /* host order; src 0: the device's */
	uint16_t src_port, dst_port;
	uint8_t  dst_mac[ETH_ALEN];
	netdev_t *nd;
	uint16_t ip_id;
	char     line[NC_PAYLOAD];
	uint32_t len;
	uint64_t sent, dropped;
} nc;

static uint8_t nc_frame[sizeof(eth_hdr_t) + sizeof(ip_hdr_t) + 8 + NC_PAYLOAD];

/* "a.b.c.d" up to end; 0 on a malformed one */
static int parse_ip(const char *s, const char *end, uint32_t *ip)
{
	uint32_t v = 0, part = 0;
	int dots = 0, digits = 0;
	for (; s < end; s++) {
		if (*s == '.') {
			if (!digits || part > 255) return 0;
			v = v << 8 | part; part = 0; digits = 0; dots++;
		} else if (*s >= '0' && *s <= '9') {
			part = part * 10 + (uint32_t)(*s - '0'); digits++;
			if (digits > 3) return 0;
		} else {
			return 0;
		}
	}
	if (dots != 3 || !digits || part > 255) return 0;
	*ip = v << 8 | part;
	return 1;
}

static int hexval(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

/* "aa:bb:cc:dd:ee:ff" exactly */
static int parse_mac(const char *s, const char *end, uint8_t *mac)
{
	if (end - s != 17) return 0;
	for (int i = 0; i < ETH_ALEN; i++, s += 3) {
		int h = hexval(s[0]), l = hexval(s[1]);
		if (h < 0 || l < 0 || (i < 5 && s[2] != ':')) return 0;
		mac[i] = (uint8_t)(h << 4 | l);
	}
	return 1;
}

static uint16_t parse_port(const char *s, const char *end, uint16_t dflt)
{
	if (s == end) return dflt;
	uint32_t v = 0;
	for (; s < end; s++) {
		if (*s < '0' || *s > '9') return 0;
		v = v * 10 + (uint32_t)(*s - '0');
		if (v > 65535) return 0;
	}
	return (uint16_t)v;
}

/* one side, "[PORT]@[IP]/[TAIL]": the TAIL is DEV on the source, MAC on the
 * destination. need_ip: the destination's address is not optional. */
static int parse_side(const char *s, const char *end, uint16_t *port, uint16_t dport,
                      uint32_t *ip, int need_ip, const char **tail)
{
	const char *at = s, *sl;
	while (at < end && *at != '@') at++;
	if (at == end) return 0;
	*port = parse_port(s, at, dport);
	if (!*port) return 0;
	for (sl = at + 1; sl < end && *sl != '/'; sl++) {}
	if (sl == end) return 0;
	if (sl > at + 1) { if (!parse_ip(at + 1, sl, ip)) return 0; }
	else if (need_ip) return 0;
	*tail = sl + 1;
	return 1;
}

typedef struct {
	char     dev[8];
	uint32_t src_ip, dst_ip;
	uint16_t src_port, dst_port;
	uint8_t  dst_mac[ETH_ALEN];
} nc_cfg_t;

/* the option's text into c; 0, or -EINVAL for anything malformed */
static int nc_parse_into(const char *opt, nc_cfg_t *c)
{
	const char *s = opt, *end = opt + strlen(opt), *comma = s, *tail;
	memset(c, 0, sizeof(*c));
	while (comma < end && *comma != ',') comma++;
	if (comma == end) return -EINVAL;
	if (!parse_side(s, comma, &c->src_port, NC_SRC_PORT, &c->src_ip, 0, &tail)) return -EINVAL;
	size_t dl = (size_t)(comma - tail);
	if (dl >= sizeof(c->dev)) return -EINVAL;
	memcpy(c->dev, tail, dl);
	c->dev[dl] = '\0';
	if (!parse_side(comma + 1, end, &c->dst_port, NC_DST_PORT, &c->dst_ip, 1, &tail)) return -EINVAL;
	if (tail == end) memset(c->dst_mac, 0xff, ETH_ALEN);   /* broadcast, as Linux */
	else if (!parse_mac(tail, end, c->dst_mac)) return -EINVAL;
	return 0;
}

static void nc_use(const nc_cfg_t *c)
{
	memcpy(nc.dev, c->dev, sizeof(nc.dev));
	nc.src_ip = c->src_ip; nc.dst_ip = c->dst_ip;
	nc.src_port = c->src_port; nc.dst_port = c->dst_port;
	memcpy(nc.dst_mac, c->dst_mac, ETH_ALEN);
}

/* the boot option, once; a malformed one leaves netconsole off, said once */
static void nc_parse(void)
{
	char opt[128];
	nc_cfg_t c;
	nc.parsed = 1;
	if (!cmdline_get("ranix.netconsole", opt, sizeof(opt))) return;
	if (nc_parse_into(opt, &c)) {
		kprintf(KERN_WARN "netconsole: cannot read ranix.netconsole=%s, off\n", opt);
		return;
	}
	nc_use(&c);
	nc.enabled = 1;
}

void netconsole_attach(netdev_t *dev)
{
	if (!nc.parsed) nc_parse();
	if (!nc.enabled || nc.nd || !dev->poll_xmit) return;
	if (nc.dev[0] && strcmp(dev->name, nc.dev)) return;
	__atomic_store_n(&nc.nd, dev, __ATOMIC_RELEASE);
	kprintf(KERN_INFO "netconsole: %s to %u.%u.%u.%u:%u\n", dev->name,
	        (nc.dst_ip >> 24) & 0xff, (nc.dst_ip >> 16) & 0xff, (nc.dst_ip >> 8) & 0xff,
	        nc.dst_ip & 0xff, nc.dst_port);
}

/* /proc/sys/kernel/ranix_netconsole: the boot option's text set on a running
 * system (a machine whose boot line cannot be changed safely), "off" to stop.
 * Sending stops first, so no line goes out half old, half new. */
int netconsole_configure(const char *opt)
{
	nc_cfg_t c;
	int off = !strcmp(opt, "off");
	if (!off && nc_parse_into(opt, &c)) return -EINVAL;
	if (!nc.parsed) nc_parse();
	__atomic_store_n(&nc.nd, (netdev_t *)0, __ATOMIC_RELEASE);
	nc.enabled = 0;
	if (off) return 0;
	nc_use(&c);
	nc.enabled = 1;
	netdev_t *d;
	for (int i = 0; (d = net_dev_in(&init_net_ns, i)) && !nc.nd; i++) netconsole_attach(d);
	return nc.nd ? 0 : -ENODEV;
}

static int put_dec(char *o, uint64_t v)
{
	char t[20];
	int n = 0, k = 0;
	do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
	while (n) o[k++] = t[--n];
	return k;
}

/* what it does now: "off", or "eth0 -> 10.0.0.9:6666 sent N dropped M" */
int netconsole_show(char *o, int sz)
{
	netdev_t *nd = __atomic_load_n(&nc.nd, __ATOMIC_ACQUIRE);
	if (sz < 128) return 0;
	int n = 0;
	if (!nd) { memcpy(o, "off\n", 4); return 4; }
	size_t l = strlen(nd->name);
	memcpy(o, nd->name, l); n += (int)l;
	memcpy(o + n, " -> ", 4); n += 4;
	for (int i = 3; i >= 0; i--) {
		n += put_dec(o + n, (nc.dst_ip >> (8 * i)) & 0xff);
		o[n++] = i ? '.' : ':';
	}
	n += put_dec(o + n, nc.dst_port);
	memcpy(o + n, " sent ", 6); n += 6;
	n += put_dec(o + n, nc.sent);
	memcpy(o + n, " dropped ", 9); n += 9;
	n += put_dec(o + n, nc.dropped);
	o[n++] = '\n';
	return n;
}

/* the buffered line as one Ethernet/IPv4/UDP frame (UDP checksum 0: none,
 * which IPv4 allows) */
static void nc_send(int panic)
{
	netdev_t *nd = __atomic_load_n(&nc.nd, __ATOMIC_ACQUIRE);
	uint32_t n = nc.len;
	nc.len = 0;
	if (!nd || !n) return;
	eth_hdr_t *eh = (eth_hdr_t *)nc_frame;
	ip_hdr_t *ih = (ip_hdr_t *)(eh + 1);
	uint8_t *uh = (uint8_t *)(ih + 1);
	memcpy(eh->dst, nc.dst_mac, ETH_ALEN);
	memcpy(eh->src, nd->mac, ETH_ALEN);
	eh->type = htons(ETH_P_IP);
	uint16_t ulen = (uint16_t)(8 + n);
	ih->ver_ihl  = 0x45;
	ih->tos      = 0;
	ih->tot_len  = htons((uint16_t)(sizeof(ip_hdr_t) + ulen));
	ih->id       = htons(nc.ip_id++);
	ih->frag_off = htons(0x4000);   /* DF */
	ih->ttl      = 64;
	ih->proto    = IP_PROTO_UDP;
	ih->checksum = 0;
	ih->src      = htonl(nc.src_ip ? nc.src_ip : nd->ip);
	ih->dst      = htonl(nc.dst_ip);
	ih->checksum = inet_cksum(ih, sizeof(ip_hdr_t));
	uh[0] = (uint8_t)(nc.src_port >> 8); uh[1] = (uint8_t)nc.src_port;
	uh[2] = (uint8_t)(nc.dst_port >> 8); uh[3] = (uint8_t)nc.dst_port;
	uh[4] = (uint8_t)(ulen >> 8);        uh[5] = (uint8_t)ulen;
	uh[6] = uh[7] = 0;
	memcpy(uh + 8, nc.line, n);
	uint32_t flen = (uint32_t)(sizeof(eth_hdr_t) + sizeof(ip_hdr_t)) + ulen;
	if (nd->poll_xmit(nd, nc_frame, flen, panic) == 0) nc.sent++;
	else nc.dropped++;
}

/* Called for every byte the log takes, under the log's lock (or alone, in a
 * panic): a line leaves at its newline, or when the buffer is full. */
void netconsole_putc(char c, int panic)
{
	if (!__atomic_load_n(&nc.nd, __ATOMIC_ACQUIRE)) return;
	nc.line[nc.len++] = c;
	if (c == '\n' || nc.len == NC_PAYLOAD) nc_send(panic);
}

/* a panic's last partial line */
void netconsole_flush(int panic)
{
	if (nc.len) nc_send(panic);
}

void netconsole_stats(uint64_t *sent, uint64_t *dropped)
{
	*sent = nc.sent;
	*dropped = nc.dropped;
}
