/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A Wi-Fi interface as NetworkManager and wpa_supplicant find it: the
 * generic netlink family "nl80211" with its "scan" and "mlme" groups, one
 * GET_WIPHY answer per radio with the bands, channels, commands, ciphers and
 * interface types they require, GET_INTERFACE on the interface (a station,
 * its address), a non-Wi-Fi interface refused with ENODEV, and in sysfs
 * DEVTYPE=wlan, phy80211 and wireless/ on the interface, the radio under
 * /sys/class/ieee80211, and no carrier before a network is joined.
 * With "mac80211_hwsim.radios=N" on the kernel command line it expects N
 * radios; without, a machine with no radio passes ("no radio"). With two or
 * more, the second beacons as an access point (SET_INTERFACE AP, START_AP)
 * and a scan of the first finds it (TRIGGER_SCAN, the scan events, GET_SCAN).
 * FAIL lines, then OK or FAILED n. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/genetlink.h>
#include <linux/netlink.h>
#include <linux/nl80211.h>
#include <net/if.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <signal.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

static char buf[65536];
static int fd, ev = -1;   /* requests; events (the scan group) */
static unsigned fam, seq = 100;

struct req { struct nlmsghdr h; struct genlmsghdr g; char a[256]; };

static void req_init(struct req *r, unsigned type, unsigned flags, unsigned cmd)
{
	memset(r, 0, sizeof *r);
	r->h.nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN);
	r->h.nlmsg_type = (unsigned short)type;
	r->h.nlmsg_flags = (unsigned short)(NLM_F_REQUEST | flags);
	r->h.nlmsg_seq = ++seq;
	r->g.cmd = (unsigned char)cmd;
	r->g.version = 1;
}

static void req_put(struct req *r, unsigned type, const void *d, unsigned n)
{
	struct nlattr *a = (struct nlattr *)((char *)r + NLMSG_ALIGN(r->h.nlmsg_len));
	a->nla_type = (unsigned short)type;
	a->nla_len = (unsigned short)(NLA_HDRLEN + n);
	memcpy((char *)a + NLA_HDRLEN, d, n);
	r->h.nlmsg_len = NLMSG_ALIGN(r->h.nlmsg_len) + NLA_ALIGN(a->nla_len);
}

/* the attribute type t of a list, or NULL */
static struct nlattr *attr(void *p, int len, int t)
{
	for (struct nlattr *a = p; len >= NLA_HDRLEN && a->nla_len >= NLA_HDRLEN && a->nla_len <= len;
	     len -= NLA_ALIGN(a->nla_len), a = (struct nlattr *)((char *)a + NLA_ALIGN(a->nla_len)))
		if ((a->nla_type & NLA_TYPE_MASK) == t) return a;
	return NULL;
}
#define ADATA(a) ((void *)((char *)(a) + NLA_HDRLEN))
#define ALEN(a)  ((int)(a)->nla_len - NLA_HDRLEN)
#define FOREACH(x, nest) for (struct nlattr *x = ADATA(nest); (char *)x < (char *)(nest) + (nest)->nla_len && x->nla_len >= NLA_HDRLEN; x = (struct nlattr *)((char *)x + NLA_ALIGN(x->nla_len)))

typedef void (*msg_fn)(struct nlmsghdr *h, void *ctx);

/* send r, call fn on each reply message of the family; the final error code
 * (0 for DONE or an ACK) */
static const char *step = "start";
static int talk(struct req *r, msg_fn fn, void *ctx)
{
	static char what[32];
	snprintf(what, sizeof what, "nl80211 cmd %u", r->g.cmd);
	step = what;
	if (send(fd, r, r->h.nlmsg_len, 0) < 0) return -1000;
	for (;;) {
		ssize_t n = recv(fd, buf, sizeof buf, 0);
		if (n <= 0) return -1001;
		for (struct nlmsghdr *h = (struct nlmsghdr *)buf; NLMSG_OK(h, (unsigned)n); h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_seq != r->h.nlmsg_seq) continue;
			if (h->nlmsg_type == NLMSG_DONE) return 0;
			if (h->nlmsg_type == NLMSG_ERROR) return ((struct nlmsgerr *)NLMSG_DATA(h))->error;
			if (fn) fn(h, ctx);
			if (!(h->nlmsg_flags & NLM_F_MULTI) && !(r->h.nlmsg_flags & NLM_F_ACK)) return 0;
		}
	}
}

static void *gattrs(struct nlmsghdr *h, int *len)
{
	*len = (int)h->nlmsg_len - NLMSG_LENGTH(GENL_HDRLEN);
	return (char *)NLMSG_DATA(h) + GENL_HDRLEN;
}

struct family { unsigned id; int scan, mlme; };
static void family_msg(struct nlmsghdr *h, void *ctx)
{
	struct family *f = ctx;
	int len;
	void *p = gattrs(h, &len);
	struct nlattr *id = attr(p, len, CTRL_ATTR_FAMILY_ID), *g = attr(p, len, CTRL_ATTR_MCAST_GROUPS);
	if (id) f->id = *(unsigned short *)ADATA(id);
	if (!g) return;
	FOREACH(e, g) {
		struct nlattr *nm = attr(ADATA(e), ALEN(e), CTRL_ATTR_MCAST_GRP_NAME);
		struct nlattr *gid = attr(ADATA(e), ALEN(e), CTRL_ATTR_MCAST_GRP_ID);
		if (!nm || !gid) continue;
		if (!strcmp(ADATA(nm), "scan")) f->scan = (int)*(unsigned *)ADATA(gid);
		if (!strcmp(ADATA(nm), "mlme")) f->mlme = (int)*(unsigned *)ADATA(gid);
	}
}

struct phy { int n, idx[8], ok_bands, ok_cmds, ok_cipher, ok_sta, ok_ssids; char name[8][16]; };
static void wiphy_msg(struct nlmsghdr *h, void *ctx)
{
	struct phy *ph = ctx;
	int len, freqs = 0, scan = 0, join = 0;
	void *p = gattrs(h, &len);
	struct nlattr *w = attr(p, len, NL80211_ATTR_WIPHY), *nm = attr(p, len, NL80211_ATTR_WIPHY_NAME);
	if (!w || !nm || ph->n >= 8) { CHECK(0, "GET_WIPHY reply without WIPHY or WIPHY_NAME"); return; }
	ph->idx[ph->n] = (int)*(unsigned *)ADATA(w);
	snprintf(ph->name[ph->n], 16, "%s", (char *)ADATA(nm));
	ph->n++;
	struct nlattr *b = attr(p, len, NL80211_ATTR_WIPHY_BANDS);
	if (b) FOREACH(band, b) {
		struct nlattr *fr = attr(ADATA(band), ALEN(band), NL80211_BAND_ATTR_FREQS);
		if (fr) FOREACH(f, fr) if (attr(ADATA(f), ALEN(f), NL80211_FREQUENCY_ATTR_FREQ)) freqs++;
	}
	ph->ok_bands += freqs > 0;
	struct nlattr *c = attr(p, len, NL80211_ATTR_SUPPORTED_COMMANDS);
	if (c) FOREACH(x, c) {
		unsigned v = *(unsigned *)ADATA(x);
		scan |= v == NL80211_CMD_TRIGGER_SCAN;
		join |= v == NL80211_CMD_CONNECT || v == NL80211_CMD_AUTHENTICATE;
	}
	ph->ok_cmds += scan && join;
	struct nlattr *cs = attr(p, len, NL80211_ATTR_CIPHER_SUITES);
	for (int i = 0; cs && i + 4 <= ALEN(cs); i += 4)
		if (*(unsigned *)((char *)ADATA(cs) + i) == 0x000fac04) { ph->ok_cipher++; break; }   /* CCMP */
	struct nlattr *it = attr(p, len, NL80211_ATTR_SUPPORTED_IFTYPES);
	ph->ok_sta += it && attr(ADATA(it), ALEN(it), NL80211_IFTYPE_STATION) != NULL;
	struct nlattr *ss = attr(p, len, NL80211_ATTR_MAX_NUM_SCAN_SSIDS);
	ph->ok_ssids += ss && *(unsigned char *)ADATA(ss) > 0;
}

struct iface { int seen; unsigned type, wiphy; char name[IFNAMSIZ]; unsigned char mac[6]; };
static void iface_msg(struct nlmsghdr *h, void *ctx)
{
	struct iface *i = ctx;
	int len;
	void *p = gattrs(h, &len);
	struct nlattr *t = attr(p, len, NL80211_ATTR_IFTYPE), *w = attr(p, len, NL80211_ATTR_WIPHY);
	struct nlattr *n = attr(p, len, NL80211_ATTR_IFNAME), *m = attr(p, len, NL80211_ATTR_MAC);
	i->seen++;
	if (t) i->type = *(unsigned *)ADATA(t);
	if (w) i->wiphy = *(unsigned *)ADATA(w);
	if (n) snprintf(i->name, sizeof i->name, "%s", (char *)ADATA(n));
	if (m && ALEN(m) == 6) memcpy(i->mac, ADATA(m), 6);
}

static void on_alarm(int sig)
{
	(void)sig;
	printf("FAIL no answer in: %s\nFAILED\n", step);
	_exit(1);
}

static int file_has(const char *path, const char *want)
{
	step = path;
	char b[512];
	int f = open(path, O_RDONLY);
	if (f < 0) return 0;
	ssize_t n = read(f, b, sizeof b - 1);
	close(f);
	if (n < 0) return 0;
	b[n] = 0;
	return strstr(b, want) != NULL;
}

static int expected_radios(void)
{
	char b[1024];
	int f = open("/proc/cmdline", O_RDONLY);
	ssize_t n = f >= 0 ? read(f, b, sizeof b - 1) : -1;
	if (f >= 0) close(f);
	if (n <= 0) return 0;
	b[n] = 0;
	char *p = strstr(b, "mac80211_hwsim.radios=");
	return p ? atoi(p + 22) : 0;
}

/* the interface: sysfs and GET_INTERFACE agree with the radio */
static void check_iface(const char *ifn, int phyidx, const char *phyname)
{
	char path[128], want[64];
	unsigned ifx = if_nametoindex(ifn);
	CHECK(ifx > 0, "%s has no index", ifn);
	snprintf(path, sizeof path, "/sys/class/net/%s/uevent", ifn);
	CHECK(file_has(path, "DEVTYPE=wlan\n"), "%s: no DEVTYPE=wlan", path);
	snprintf(path, sizeof path, "/sys/class/net/%s/phy80211/name", ifn);
	snprintf(want, sizeof want, "%s\n", phyname);
	CHECK(file_has(path, want), "%s is not %s", path, phyname);
	struct stat st;
	snprintf(path, sizeof path, "/sys/class/net/%s/wireless", ifn);
	step = path;
	CHECK(stat(path, &st) == 0 && S_ISDIR(st.st_mode), "%s is not a directory", path);
	snprintf(path, sizeof path, "/sys/class/net/%s/operstate", ifn);
	CHECK(file_has(path, "down"), "%s: a carrier before joining a network", path);

	struct req r;
	struct iface i = { 0 };
	req_init(&r, fam, NLM_F_ACK, NL80211_CMD_GET_INTERFACE);
	req_put(&r, NL80211_ATTR_IFINDEX, &ifx, 4);
	int e = talk(&r, iface_msg, &i);
	CHECK(e == 0 && i.seen == 1, "GET_INTERFACE %s: %d, %d replies", ifn, e, i.seen);
	CHECK(i.type == NL80211_IFTYPE_STATION, "%s iftype %u", ifn, i.type);
	CHECK((int)i.wiphy == phyidx, "%s wiphy %u, want %d", ifn, i.wiphy, phyidx);
	CHECK(!strcmp(i.name, ifn), "%s IFNAME %s", ifn, i.name);
	struct ifreq ir = { 0 };
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	snprintf(ir.ifr_name, IFNAMSIZ, "%s", ifn);
	CHECK(s >= 0 && ioctl(s, SIOCGIFHWADDR, &ir) == 0 && !memcmp(ir.ifr_hwaddr.sa_data, i.mac, 6),
	      "%s: NL80211_ATTR_MAC is not the interface's address", ifn);
	if (s >= 0) close(s);

	unsigned sta = NL80211_IFTYPE_STATION;
	req_init(&r, fam, NLM_F_ACK, NL80211_CMD_SET_INTERFACE);
	req_put(&r, NL80211_ATTR_IFINDEX, &ifx, 4);
	req_put(&r, NL80211_ATTR_IFTYPE, &sta, 4);
	CHECK((e = talk(&r, NULL, NULL)) == 0, "SET_INTERFACE %s station: %d", ifn, e);
}

/* the interface of radio phyidx, from the dump */
static void iface_of(int phyidx, char *out)
{
	struct req r;
	struct iface i = { 0 };
	req_init(&r, fam, NLM_F_DUMP, NL80211_CMD_GET_INTERFACE);
	req_put(&r, NL80211_ATTR_WIPHY, &phyidx, 4);
	talk(&r, iface_msg, &i);
	snprintf(out, IFNAMSIZ, "%s", i.name);
}

static void check_radios(int want)
{
	struct req r;
	struct phy ph = { 0 };
	req_init(&r, fam, NLM_F_DUMP, NL80211_CMD_GET_WIPHY);
	req_put(&r, NL80211_ATTR_SPLIT_WIPHY_DUMP, NULL, 0);
	int e = talk(&r, wiphy_msg, &ph);
	CHECK(e == 0, "GET_WIPHY dump: %d", e);
	CHECK(ph.n == want, "%d radios, want %d", ph.n, want);
	CHECK(ph.ok_bands == ph.n, "%d of %d radios with channels", ph.ok_bands, ph.n);
	CHECK(ph.ok_cmds == ph.n, "%d of %d radios with TRIGGER_SCAN and CONNECT/AUTHENTICATE", ph.ok_cmds, ph.n);
	CHECK(ph.ok_cipher == ph.n, "%d of %d radios with CCMP", ph.ok_cipher, ph.n);
	CHECK(ph.ok_sta == ph.n, "%d of %d radios that are stations", ph.ok_sta, ph.n);
	CHECK(ph.ok_ssids == ph.n, "%d of %d radios with MAX_NUM_SCAN_SSIDS", ph.ok_ssids, ph.n);
	for (int k = 0; k < ph.n; k++) {
		char ifn[IFNAMSIZ], path[128];
		iface_of(ph.idx[k], ifn);
		CHECK(ifn[0], "%s has no interface", ph.name[k]);
		snprintf(path, sizeof path, "/sys/class/ieee80211/%s/name", ph.name[k]);
		CHECK(file_has(path, ph.name[k]), "%s", path);
		if (!ifn[0]) continue;
		check_iface(ifn, ph.idx[k], ph.name[k]);
		/* NetworkManager's request: GET_WIPHY by interface, no dump */
		struct phy one = { 0 };
		unsigned ifx = if_nametoindex(ifn);
		req_init(&r, fam, 0, NL80211_CMD_GET_WIPHY);
		req_put(&r, NL80211_ATTR_IFINDEX, &ifx, 4);
		e = talk(&r, wiphy_msg, &one);
		CHECK(e == 0 && one.n == 1 && one.idx[0] == ph.idx[k] && one.ok_bands == 1,
		      "GET_WIPHY by %s: %d, %d replies", ifn, e, one.n);
	}
	unsigned lo = if_nametoindex("lo");
	req_init(&r, fam, NLM_F_ACK, NL80211_CMD_GET_INTERFACE);
	req_put(&r, NL80211_ATTR_IFINDEX, &lo, 4);
	CHECK((e = talk(&r, NULL, NULL)) == -ENODEV, "GET_INTERFACE lo: %d, want %d", e, -ENODEV);
	CHECK(access("/sys/class/net/lo/phy80211", F_OK) != 0, "lo has phy80211");
}

/* the next event of the scan group naming ifindex: its command, 0 on timeout */
static int scan_event(unsigned ifx, int ms)
{
	struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
	setsockopt(ev, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	for (;;) {
		ssize_t n = recv(ev, buf, sizeof buf, 0);
		if (n <= 0) return 0;
		for (struct nlmsghdr *h = (struct nlmsghdr *)buf; NLMSG_OK(h, (unsigned)n); h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_type != fam) continue;
			int len;
			void *p = gattrs(h, &len);
			struct nlattr *i = attr(p, len, NL80211_ATTR_IFINDEX);
			if (i && *(unsigned *)ADATA(i) == ifx) return ((struct genlmsghdr *)NLMSG_DATA(h))->cmd;
		}
	}
}

struct found { const unsigned char *bssid; int seen, ssid_ok, freq_ok, signal_ok; };
static void bss_msg(struct nlmsghdr *h, void *ctx)
{
	struct found *f = ctx;
	int len;
	void *p = gattrs(h, &len);
	struct nlattr *b = attr(p, len, NL80211_ATTR_BSS);
	if (!b) return;
	struct nlattr *id = attr(ADATA(b), ALEN(b), NL80211_BSS_BSSID);
	if (!id || memcmp(ADATA(id), f->bssid, 6)) return;
	f->seen++;
	struct nlattr *ie = attr(ADATA(b), ALEN(b), NL80211_BSS_INFORMATION_ELEMENTS);
	struct nlattr *fr = attr(ADATA(b), ALEN(b), NL80211_BSS_FREQUENCY);
	struct nlattr *sg = attr(ADATA(b), ALEN(b), NL80211_BSS_SIGNAL_MBM);
	f->ssid_ok = ie && ALEN(ie) >= 12 && !memcmp(ADATA(ie), "\0\x0aranix-test", 12);
	f->freq_ok = fr && *(unsigned *)ADATA(fr) == 2412;
	f->signal_ok = sg && (int)*(unsigned *)ADATA(sg) < 0;
}

/* radio 1 beacons as an access point ("ranix-test" on 2412 MHz); a scan of
 * radio 0 hears it: TRIGGER_SCAN, NEW_SCAN_RESULTS, then GET_SCAN has it */
static void check_scan(const char *sta, const char *ap)
{
	unsigned sx = if_nametoindex(sta), ax = if_nametoindex(ap), t = NL80211_IFTYPE_AP;
	unsigned char amac[6];
	struct ifreq ir = { 0 };
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	snprintf(ir.ifr_name, IFNAMSIZ, "%s", ap);
	CHECK(s >= 0 && ioctl(s, SIOCGIFHWADDR, &ir) == 0, "%s address", ap);
	memcpy(amac, ir.ifr_hwaddr.sa_data, 6);
	if (s >= 0) close(s);
	struct req r;
	int e;
	req_init(&r, fam, NLM_F_ACK, NL80211_CMD_SET_INTERFACE);
	req_put(&r, NL80211_ATTR_IFINDEX, &ax, 4);
	req_put(&r, NL80211_ATTR_IFTYPE, &t, 4);
	CHECK((e = talk(&r, NULL, NULL)) == 0, "SET_INTERFACE %s AP: %d", ap, e);
	/* beacon: header to everyone from amac, fixed fields (interval 10 TU, ESS), SSID, rates, channel 1 */
	unsigned char head[24 + 12 + 12 + 6 + 3] = { 0x80, 0, 0, 0, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	memcpy(head + 10, amac, 6);
	memcpy(head + 16, amac, 6);
	head[32] = 10; head[34] = 0x01;
	memcpy(head + 36, "\0\x0aranix-test", 12);
	memcpy(head + 48, "\x01\x04\x82\x84\x8b\x96", 6);
	memcpy(head + 54, "\x03\x01\x01", 3);
	unsigned ival = 10, dtim = 1, freq = 2412;
	req_init(&r, fam, NLM_F_ACK, NL80211_CMD_START_AP);
	req_put(&r, NL80211_ATTR_IFINDEX, &ax, 4);
	req_put(&r, NL80211_ATTR_BEACON_HEAD, head, sizeof head);
	req_put(&r, NL80211_ATTR_BEACON_TAIL, NULL, 0);
	req_put(&r, NL80211_ATTR_BEACON_INTERVAL, &ival, 4);
	req_put(&r, NL80211_ATTR_DTIM_PERIOD, &dtim, 4);
	req_put(&r, NL80211_ATTR_SSID, "ranix-test", 10);
	req_put(&r, NL80211_ATTR_WIPHY_FREQ, &freq, 4);
	CHECK((e = talk(&r, NULL, NULL)) == 0, "START_AP %s: %d", ap, e);

	unsigned bad = 2000;
	struct { struct nlattr a; unsigned v; } fl = { { 8, 0 }, bad };
	req_init(&r, fam, NLM_F_ACK, NL80211_CMD_TRIGGER_SCAN);
	req_put(&r, NL80211_ATTR_IFINDEX, &sx, 4);
	req_put(&r, NL80211_ATTR_SCAN_FREQUENCIES, &fl, sizeof fl);
	CHECK((e = talk(&r, NULL, NULL)) == -EINVAL, "TRIGGER_SCAN on 2000 MHz: %d, want %d", e, -EINVAL);

	struct nlattr wild = { 4, 0 };   /* one SSID, empty: the wildcard */
	fl.v = 2412;
	req_init(&r, fam, NLM_F_ACK, NL80211_CMD_TRIGGER_SCAN);
	req_put(&r, NL80211_ATTR_IFINDEX, &sx, 4);
	req_put(&r, NL80211_ATTR_SCAN_FREQUENCIES, &fl, sizeof fl);
	req_put(&r, NL80211_ATTR_SCAN_SSIDS, &wild, sizeof wild);
	CHECK((e = talk(&r, NULL, NULL)) == 0, "TRIGGER_SCAN %s: %d", sta, e);
	CHECK((e = talk(&r, NULL, NULL)) == -EBUSY || e == 0, "a second TRIGGER_SCAN: %d", e);
	int c1 = scan_event(sx, 3000), c2 = c1 == NL80211_CMD_TRIGGER_SCAN ? scan_event(sx, 5000) : 0;
	CHECK(c1 == NL80211_CMD_TRIGGER_SCAN, "first scan event %d, want TRIGGER_SCAN", c1);
	CHECK(c2 == NL80211_CMD_NEW_SCAN_RESULTS, "second scan event %d, want NEW_SCAN_RESULTS", c2);
	while (scan_event(sx, 300)) ;   /* a second scan's events, if it ran */

	struct found f = { amac };
	req_init(&r, fam, NLM_F_DUMP, NL80211_CMD_GET_SCAN);
	req_put(&r, NL80211_ATTR_IFINDEX, &sx, 4);
	CHECK((e = talk(&r, bss_msg, &f)) == 0, "GET_SCAN: %d", e);
	CHECK(f.seen == 1, "the access point %d times in the scan results", f.seen);
	CHECK(f.ssid_ok && f.freq_ok && f.signal_ok, "its entry: ssid %d freq %d signal %d", f.ssid_ok, f.freq_ok, f.signal_ok);

	req_init(&r, fam, NLM_F_ACK, NL80211_CMD_STOP_AP);
	req_put(&r, NL80211_ATTR_IFINDEX, &ax, 4);
	CHECK((e = talk(&r, NULL, NULL)) == 0, "STOP_AP: %d", e);
	t = NL80211_IFTYPE_STATION;
	req_init(&r, fam, NLM_F_ACK, NL80211_CMD_SET_INTERFACE);
	req_put(&r, NL80211_ATTR_IFINDEX, &ax, 4);
	req_put(&r, NL80211_ATTR_IFTYPE, &t, 4);
	CHECK((e = talk(&r, NULL, NULL)) == 0, "SET_INTERFACE %s station: %d", ap, e);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	signal(SIGALRM, on_alarm);
	alarm(20);
	int want = expected_radios();
	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
	CHECK(fd >= 0, "NETLINK_GENERIC socket");
	if (fd < 0) { printf("FAILED %d\n", fails); return 1; }
	struct req r;
	struct family f = { 0 };
	req_init(&r, GENL_ID_CTRL, 0, CTRL_CMD_GETFAMILY);
	req_put(&r, CTRL_ATTR_FAMILY_NAME, "nl80211", 8);
	int e = talk(&r, family_msg, &f);
	if (e == -ENOENT && !want) {
		CHECK(access("/sys/class/ieee80211/phy0", F_OK) != 0, "a radio but no nl80211");
		if (!fails) { puts("no radio"); puts("OK"); return 0; }
	}
	CHECK(e == 0 && f.id >= 16, "nl80211 family: %d id %u", e, f.id);
	CHECK(f.scan > 0 && f.mlme > 0, "multicast groups scan %d mlme %d", f.scan, f.mlme);
	ev = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
	CHECK(f.scan <= 0 || setsockopt(ev, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, &f.scan, 4) == 0, "join scan group");
	fam = f.id;
	if (!fam) { printf("FAILED %d\n", fails); return 1; }

	req_init(&r, fam, 0, NL80211_CMD_GET_PROTOCOL_FEATURES);
	CHECK((e = talk(&r, NULL, NULL)) == 0, "GET_PROTOCOL_FEATURES: %d", e);
	check_radios(want);
	if (want >= 2) {
		char a[IFNAMSIZ], b[IFNAMSIZ];
		iface_of(0, a);
		iface_of(1, b);
		check_scan(a, b);
	}
	if (fails) { printf("FAILED %d\n", fails); return 1; }
	printf("%d radios\nOK\n", want);
	return 0;
}
