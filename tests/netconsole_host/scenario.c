/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* kernel/net/netconsole.c against a fake device that keeps what it is handed:
 * the option read as Linux's netconsole= (defaults, broadcast, a named device,
 * malformed ones refused), each line one Ethernet/IPv4/UDP frame with a valid
 * header checksum, long lines in pieces, a busy driver's lines counted as
 * dropped, a panic sending with force and flushing its partial line.
 * NC_CMDLINE is the option's value (unset: no option); argv[1] the case. */
#include <kernel/net/net.h>
#include <kernel/net/netconsole.h>
#include <kernel/kprintf.h>

extern char *getenv(const char *);
extern int printf(const char *, ...);
extern int strcmp(const char *, const char *);
extern unsigned long strlen(const char *);
extern void *memcpy(void *, const void *, unsigned long);
extern void *memset(void *, int, unsigned long);
extern int memcmp(const void *, const void *, unsigned long);

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("netconsole: FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static int warned;
void kprintf(const char *f, ...) { if (f[0] == KLOG_TAG && f[1] == '0' + KLOG_WARN) warned++; }

const char *cmdline_get(const char *key, char *buf, size_t sz)
{
	const char *v = getenv("NC_CMDLINE");
	if (strcmp(key, "ranix.netconsole") || !v) return 0;
	size_t n = strlen(v);
	if (n >= sz) n = sz - 1;
	memcpy(buf, v, n);
	buf[n] = 0;
	return buf;
}

uint16_t inet_cksum(const void *data, size_t len)
{
	const uint8_t *p = data;
	uint32_t s = 0;
	for (size_t i = 0; i + 1 < len; i += 2) s += (uint32_t)(p[i] << 8 | p[i + 1]);
	if (len & 1) s += (uint32_t)p[len - 1] << 8;
	while (s >> 16) s = (s & 0xffff) + (s >> 16);
	uint16_t r = (uint16_t)~s;
	return (uint16_t)(r >> 8 | r << 8);   /* back in memory (network) order on a little-endian host */
}

#define MAXF 16
static uint8_t frames[MAXF][1600];
static uint32_t flen[MAXF];
static int nf, busy, forced;

static int fake_xmit(netdev_t *d, const void *f, uint32_t len, int force)
{
	(void)d;
	if (force) forced++;
	if (busy) return -1;
	if (nf < MAXF) { memcpy(frames[nf], f, len); flen[nf] = len; }
	nf++;
	return 0;
}

static netdev_t dev;
net_namespace_t init_net_ns;
static int registered;   /* dev is in the device table net_dev_in walks */
netdev_t *net_dev_in(net_namespace_t *ns, int i) { (void)ns; return registered && i == 0 ? &dev : 0; }

static void dev_init(const char *name, int can_poll)
{
	memset(&dev, 0, sizeof dev);
	memcpy(dev.name, name, strlen(name) + 1);
	static const uint8_t mac[6] = { 0x02, 0, 0, 0, 0, 0x01 };
	memcpy(dev.mac, mac, 6);
	dev.ip = 198u << 24 | 51 << 16 | 100 << 8 | 101;
	dev.poll_xmit = can_poll ? fake_xmit : 0;
}

static void say(const char *s) { while (*s) netconsole_putc(*s++, 0); }

static unsigned be16(const uint8_t *p) { return (unsigned)(p[0] << 8 | p[1]); }
static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }

/* frame k: headers right, payload as given */
static void check_frame(int k, const uint8_t *dmac, uint32_t sip, uint32_t dip, unsigned sp, unsigned dp,
                        const char *pay, uint32_t plen)
{
	const uint8_t *f = frames[k], *ip = f + 14, *u = ip + 20;
	CHECK(flen[k] == 14 + 20 + 8 + plen, "frame %d length %u, want %u", k, flen[k], 14 + 20 + 8 + plen);
	CHECK(!memcmp(f, dmac, 6) && !memcmp(f + 6, dev.mac, 6) && be16(f + 12) == 0x0800, "frame %d ethernet header", k);
	CHECK(ip[0] == 0x45 && be16(ip + 2) == 20 + 8 + plen && ip[8] == 64 && ip[9] == 17, "frame %d ip header", k);
	uint32_t s = 0;
	for (int i = 0; i < 20; i += 2) s += be16(ip + i);
	while (s >> 16) s = (s & 0xffff) + (s >> 16);
	CHECK(s == 0xffff, "frame %d ip checksum does not sum", k);
	CHECK(be32(ip + 12) == sip && be32(ip + 16) == dip, "frame %d addresses %x -> %x", k, be32(ip + 12), be32(ip + 16));
	CHECK(be16(u) == sp && be16(u + 2) == dp && be16(u + 4) == 8 + plen, "frame %d udp ports %u %u len %u",
	      k, be16(u), be16(u + 2), be16(u + 4));
	CHECK(!memcmp(u + 8, pay, plen), "frame %d payload", k);
}

static const uint8_t bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
#define IP4(a, b, c, d) ((uint32_t)(a) << 24 | (uint32_t)(b) << 16 | (uint32_t)(c) << 8 | (uint32_t)(d))

int main(int argc, char **argv)
{
	const char *c = argc > 1 ? argv[1] : "";
	uint64_t sent, dropped;
	if (!strcmp(c, "full")) {   /* everything given */
		static const uint8_t m[6] = { 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff };
		dev_init("eth0", 1);
		netconsole_attach(&dev);
		say("hello\n");
		CHECK(nf == 1, "%d frames for one line", nf);
		check_frame(0, m, IP4(10, 1, 2, 3), IP4(203, 0, 113, 7), 7000, 7001, "hello\n", 6);
		static char big[3001];
		for (int i = 0; i < 2999; i++) big[i] = (char)('a' + i % 26);
		big[2999] = '\n';
		say(big);   /* 1024 + 1024 + 952 */
		CHECK(nf == 4, "%d frames after a 3000-byte line", nf);
		if (nf == 4) {
			check_frame(1, m, IP4(10, 1, 2, 3), IP4(203, 0, 113, 7), 7000, 7001, big, 1024);
			check_frame(3, m, IP4(10, 1, 2, 3), IP4(203, 0, 113, 7), 7000, 7001, big + 2048, 952);
		}
		CHECK(!forced, "a send outside a panic forced");
	} else if (!strcmp(c, "defaults")) {   /* ports, broadcast, the device's address, any device */
		dev_init("wlan0", 1);
		netconsole_attach(&dev);
		say("x\n");
		CHECK(nf == 1, "%d frames", nf);
		if (nf) check_frame(0, bcast, dev.ip, IP4(10, 0, 0, 9), 6665, 6666, "x\n", 2);
	} else if (!strcmp(c, "otherdev")) {   /* named eth1: eth0 is not it, then eth1 is */
		dev_init("eth0", 1);
		netconsole_attach(&dev);
		say("lost\n");
		CHECK(nf == 0, "a line went out through eth0");
		dev_init("eth1", 1);
		netconsole_attach(&dev);
		say("kept\n");
		CHECK(nf == 1, "%d frames through eth1", nf);
	} else if (!strcmp(c, "nopoll")) {   /* a driver that cannot send polled is passed over */
		dev_init("eth0", 0);
		netconsole_attach(&dev);
		say("y\n");
		CHECK(nf == 0, "a frame from a device without poll_xmit");
	} else if (!strcmp(c, "busy")) {   /* a busy driver: dropped and counted */
		dev_init("eth0", 1);
		netconsole_attach(&dev);
		busy = 1;
		say("a\nb\n");
		netconsole_stats(&sent, &dropped);
		CHECK(sent == 0 && dropped == 2, "sent %lu dropped %lu", (unsigned long)sent, (unsigned long)dropped);
		busy = 0;
		say("c\n");
		netconsole_stats(&sent, &dropped);
		CHECK(sent == 1 && dropped == 2 && nf == 1, "after: sent %lu frames %d", (unsigned long)sent, nf);
	} else if (!strcmp(c, "panic")) {   /* force, and the partial line flushed */
		dev_init("eth0", 1);
		netconsole_attach(&dev);
		const char *s = "Kernel panic";
		while (*s) netconsole_putc(*s++, 1);
		CHECK(nf == 0, "a partial line went out early");
		netconsole_flush(1);
		CHECK(nf == 1 && forced == 1, "flush: %d frames, %d forced", nf, forced);
		if (nf) check_frame(0, bcast, dev.ip, IP4(10, 0, 0, 9), 6665, 6666, "Kernel panic", 12);
	} else if (!strcmp(c, "runtime")) {   /* no boot option; set, shown, changed, off */
		dev_init("eth0", 1);
		registered = 1;
		netconsole_attach(&dev);
		say("before\n");
		CHECK(nf == 0, "a frame before it was set");
		CHECK(netconsole_configure("@/,@1.2.3") == -22, "a malformed setting taken");
		CHECK(netconsole_configure("@/eth9,@10.0.0.9/") == -19, "no eth9: not ENODEV");
		CHECK(netconsole_configure("@/,@10.0.0.9/") == 0, "set");
		say("one\n");
		CHECK(nf == 1, "%d frames after set", nf);
		if (nf == 1) check_frame(0, bcast, dev.ip, IP4(10, 0, 0, 9), 6665, 6666, "one\n", 4);
		char o[200];
		int n = netconsole_show(o, sizeof o);
		o[n] = 0;
		CHECK(!strcmp(o, "eth0 -> 10.0.0.9:6666 sent 1 dropped 0\n"), "show: '%s'", o);
		CHECK(netconsole_configure("7@/eth0,8@10.0.0.10/") == 0, "change");
		say("two\n");
		CHECK(nf == 2, "%d frames after change", nf);
		if (nf == 2) check_frame(1, bcast, dev.ip, IP4(10, 0, 0, 10), 7, 8, "two\n", 4);
		CHECK(netconsole_configure("off") == 0, "off");
		say("three\n");
		CHECK(nf == 2, "a frame after off");
		n = netconsole_show(o, sizeof o);
		o[n] = 0;
		CHECK(!strcmp(o, "off\n"), "show after off: '%s'", o);
	} else if (!strcmp(c, "off")) {   /* no option, or a malformed one: nothing goes out */
		dev_init("eth0", 1);
		netconsole_attach(&dev);
		say("z\n");
		CHECK(nf == 0, "a frame with the option '%s'", getenv("NC_CMDLINE") ? getenv("NC_CMDLINE") : "(none)");
		CHECK(warned == (getenv("NC_CMDLINE") ? 1 : 0), "warned %d times for '%s'", warned,
		      getenv("NC_CMDLINE") ? getenv("NC_CMDLINE") : "(none)");
	} else {
		printf("netconsole: FAIL unknown case %s\n", c);
		return 2;
	}
	return fails ? 1 : 0;
}
