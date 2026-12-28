/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Joining a Wi-Fi network, with hostile neighbours. Needs a kernel started with
 * "mac80211_hwsim.radios=2"; without radios it passes ("no radio").
 *
 * First this program is the air (genl family MAC80211_HWSIM): every frame the
 * station's radio sends comes here and any bytes can be put into its ear. So it is
 * an access point of its own and checks, on an open network and on one with CCMP
 * keys: the steps of a join and what the frames say, data both ways, what may
 * pass before the port is open, packet numbers that never repeat, also when a key
 * is installed again, and that these change nothing: elements cut short, lengths
 * beyond the frame, answers nobody asked for, replays, duplicates, forged and
 * clear frames, fragments and aggregates that do not belong together.
 * The AES-CCM here is another implementation than the kernel's.
 * Then the second radio is an access point through nl80211, as hostapd does it,
 * and both sides are the kernel's. FAIL lines, then OK or FAILED n. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/genetlink.h>
#include <linux/if_packet.h>
#include <linux/netlink.h>
#include <linux/nl80211.h>
#include <net/if.h>
#include <net/if_arp.h>
#include <netinet/in.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef unsigned char u8;
static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

/* ── AES-128-CCM, the plain way ── */
static u8 sb[256];
static u8 xt(u8 a) { return (u8)(a << 1 ^ (a >> 7) * 0x1b); }
static void sb_init(void)
{
	u8 p = 1, q = 1;
	do {
		p = (u8)(p ^ xt(p));
		q ^= q << 1; q ^= q << 2; q ^= q << 4; if (q & 0x80) q ^= 0x09;
		u8 x = q; for (int i = 1; i < 5; i++) x ^= (u8)(q << i | q >> (8 - i));
		sb[p] = x ^ 0x63;
	} while (p != 1);
	sb[0] = 0x63;
}
static void aes(const u8 key[16], u8 s[16])
{
	u8 k[16], t[16], rc = 1;
	memcpy(k, key, 16);
	for (int i = 0; i < 16; i++) s[i] ^= k[i];
	for (int r = 1; r <= 10; r++) {
		for (int i = 0; i < 16; i++) t[i] = sb[s[(i + 4 * (i % 4)) % 16]];
		for (int c = 0; c < 4; c++) for (int i = 0; i < 4; i++) {
			u8 *a = t + 4 * c;
			s[4 * c + i] = r == 10 ? a[i] : xt(a[i] ^ a[(i + 1) % 4]) ^ a[(i + 1) % 4] ^ a[(i + 2) % 4] ^ a[(i + 3) % 4];
		}
		for (int i = 0; i < 4; i++) k[i] ^= sb[k[12 + (i + 1) % 4]];
		k[0] ^= rc; rc = xt(rc);
		for (int i = 4; i < 16; i++) k[i] ^= k[i - 4];
		for (int i = 0; i < 16; i++) s[i] ^= k[i];
	}
}
/* the frame f (header hl, no CCMP header yet) of len bytes, sealed into out: its length */
static void ccm_parts(const u8 *f, int hl, uint64_t pn, int n, u8 b0[16], u8 aad[32])
{
	int qos = f[0] & 0x80;
	memset(aad, 0, 32);
	aad[1] = (u8)(qos ? 24 : 22);
	aad[2] = f[0] & 0x8f; aad[3] = (f[1] & 0xc7) | 0x40;
	if (qos) aad[3] &= 0x7f;
	memcpy(aad + 4, f + 4, 18);
	aad[22] = f[22] & 15;
	if (qos) aad[24] = f[24] & 15;
	b0[0] = 0x59; b0[1] = qos ? f[24] & 15 : 0;
	memcpy(b0 + 2, f + 10, 6);
	for (int i = 0; i < 6; i++) b0[8 + i] = (u8)(pn >> (40 - 8 * i));
	b0[14] = (u8)(n >> 8); b0[15] = (u8)n;
	(void)hl;
}
static void ccm(const u8 *tk, const u8 *f, int hl, uint64_t pn, u8 *d, int n, u8 mic[8], int seal)
{
	u8 b0[16], aad[32], x[16], c[16], s0[16];
	ccm_parts(f, hl, pn, n, b0, aad);
	memcpy(x, b0, 16); aes(tk, x);
	for (int o = 0; o < 32; o += 16) { for (int i = 0; i < 16; i++) x[i] ^= aad[o + i]; aes(tk, x); }
	memcpy(s0, b0, 16); s0[0] = 1; s0[14] = s0[15] = 0; aes(tk, s0);
	for (int o = 0, k = 1; o < n; o += 16, k++) {
		int m = n - o < 16 ? n - o : 16;
		memcpy(c, b0, 16); c[0] = 1; c[14] = (u8)(k >> 8); c[15] = (u8)k; aes(tk, c);
		for (int i = 0; i < m; i++) { u8 in = d[o + i]; d[o + i] = in ^ c[i]; x[i] ^= seal ? in : d[o + i]; }
		aes(tk, x);
	}
	for (int i = 0; i < 8; i++) mic[i] = x[i] ^ s0[i];
}

/* ── netlink ── */
static char buf[65536];
static int fd, ev, air = -1;
static unsigned fam, simfam, seq = 100, sx, ax;
static u8 smac[6], amac[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
static const char *step = "start";
#define ADATA(a) ((void *)((char *)(a) + NLA_HDRLEN))
#define ALEN(a)  ((int)(a)->nla_len - NLA_HDRLEN)

struct req { struct nlmsghdr h; struct genlmsghdr g; char a[8192]; };
static struct req R;
static void put(int type, const void *d, int n)
{
	struct nlattr *a = (struct nlattr *)((char *)&R + NLMSG_ALIGN(R.h.nlmsg_len));
	a->nla_type = (unsigned short)type;
	a->nla_len = (unsigned short)(NLA_HDRLEN + n);
	if (n) memcpy((char *)a + NLA_HDRLEN, d, (size_t)n);
	R.h.nlmsg_len = NLMSG_ALIGN(R.h.nlmsg_len) + NLA_ALIGN(a->nla_len);
}
static void put32(int type, unsigned v) { put(type, &v, 4); }
static void begin(unsigned family, unsigned flags, unsigned cmd, unsigned ifx)
{
	memset(&R, 0, sizeof R.h + sizeof R.g);
	R.h.nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN);
	R.h.nlmsg_type = (unsigned short)family;
	R.h.nlmsg_flags = (unsigned short)(NLM_F_REQUEST | flags);
	R.h.nlmsg_seq = ++seq;
	R.g.cmd = (u8)cmd;
	R.g.version = 1;
	if (ifx) put32(NL80211_ATTR_IFINDEX, ifx);
}
static struct nlattr *attr(void *p, int len, int t)
{
	for (struct nlattr *a = p; len >= NLA_HDRLEN && a->nla_len >= NLA_HDRLEN && a->nla_len <= len;
	     len -= NLA_ALIGN(a->nla_len), a = (struct nlattr *)((char *)a + NLA_ALIGN(a->nla_len)))
		if ((a->nla_type & NLA_TYPE_MASK) == t) return a;
	return NULL;
}
static void *gattrs(struct nlmsghdr *h, int *len)
{
	*len = (int)h->nlmsg_len - NLMSG_LENGTH(GENL_HDRLEN);
	return (char *)NLMSG_DATA(h) + GENL_HDRLEN;
}
/* send R with an ACK on s; the first reply's attributes stay in buf (rep, replen) */
static void *rep;
static int replen;
static int talk_on(int s)
{
	R.h.nlmsg_flags |= NLM_F_ACK;
	rep = NULL;
	if (send(s, &R, R.h.nlmsg_len, 0) < 0) return -1000;
	static char keep[65536];
	for (;;) {
		ssize_t n = recv(s, buf, sizeof buf, 0);
		if (n <= 0) return -1001;
		for (struct nlmsghdr *h = (struct nlmsghdr *)buf; NLMSG_OK(h, (unsigned)n); h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_seq != R.h.nlmsg_seq) continue;
			if (h->nlmsg_type == NLMSG_DONE) return 0;
			if (h->nlmsg_type == NLMSG_ERROR) return ((struct nlmsgerr *)NLMSG_DATA(h))->error;
			void *p = gattrs(h, &replen);
			memcpy(keep, p, (size_t)replen);
			rep = keep;
		}
	}
}
static int talk(void) { return talk_on(fd); }

static int wait_in(int f, int ms) { struct pollfd p = { f, POLLIN, 0 }; return poll(&p, 1, ms) > 0; }

/* the next event of command cmd for ifindex (others are skipped): 1, its attributes in *p; 0 on timeout */
static int event(int s, unsigned cmd, unsigned ifx, int ms, void **p, int *len)
{
	static char b[16384];
	struct timespec a, now;
	clock_gettime(CLOCK_MONOTONIC, &a);
	for (;;) {
		clock_gettime(CLOCK_MONOTONIC, &now);
		int left = ms - (int)((now.tv_sec - a.tv_sec) * 1000 + (now.tv_nsec - a.tv_nsec) / 1000000);
		if (left < 0 || !wait_in(s, left)) return 0;
		ssize_t n = recv(s, b, sizeof b, 0);
		struct nlmsghdr *h = (struct nlmsghdr *)b;
		if (n <= 0 || !NLMSG_OK(h, (unsigned)n) || h->nlmsg_type != fam) continue;
		*p = gattrs(h, len);
		struct nlattr *i = attr(*p, *len, NL80211_ATTR_IFINDEX);
		if (((struct genlmsghdr *)NLMSG_DATA(h))->cmd == cmd && i && *(unsigned *)ADATA(i) == ifx) return 1;
	}
}
static void drain(int s) { while (wait_in(s, 0)) recv(s, buf, sizeof buf, 0); }

/* ── the air ── */
static u8 heard[4096];
/* the next frame the station's radio sends whose first byte is fc (-1: any): its length, 0 on timeout */
static int listen_for(int fc, int ms)
{
	struct timespec a, now;
	clock_gettime(CLOCK_MONOTONIC, &a);
	for (;;) {
		clock_gettime(CLOCK_MONOTONIC, &now);
		int left = ms - (int)((now.tv_sec - a.tv_sec) * 1000 + (now.tv_nsec - a.tv_nsec) / 1000000);
		if (left < 0 || !wait_in(air, left)) return 0;
		ssize_t n = recv(air, buf, sizeof buf, 0);
		struct nlmsghdr *h = (struct nlmsghdr *)buf;
		if (n <= 0 || !NLMSG_OK(h, (unsigned)n) || h->nlmsg_type != simfam) continue;
		int len;
		void *p = gattrs(h, &len);
		struct nlattr *f = attr(p, len, 3), *t = attr(p, len, 2);
		if (!f || !t || memcmp(ADATA(t), smac, 6) || ALEN(f) > (int)sizeof heard) continue;
		memcpy(heard, ADATA(f), (size_t)ALEN(f));
		if (fc < 0 || heard[0] == fc) return ALEN(f);
	}
}
static int beacon(u8 *f, int secure);
static int secure_now;
static void say(const void *f, int n)
{
	begin(simfam, 0, 2, 0);
	put(1, smac, 6);
	put(3, f, n);
	put32(6, (unsigned)-40);
	put32(19, 2412);
	int e = talk_on(air);
	/* the station gives up a network it does not hear for 3 s */
	static struct timespec last;
	struct timespec now;
	clock_gettime(CLOCK_MONOTONIC, &now);
	if (now.tv_sec != last.tv_sec) { u8 b[512]; last = now; say(b, beacon(b, secure_now)); }
	if (e) CHECK(0, "the simulator refuses a frame of %d bytes: %d", n, e);
}

static unsigned aseq;
static unsigned bseq;
static int hdr(u8 *f, int fc, const u8 *a1, const u8 *a2, const u8 *a3)
{
	memset(f, 0, 24);
	f[0] = (u8)fc;
	memcpy(f + 4, a1, 6); memcpy(f + 10, a2, 6); memcpy(f + 16, a3, 6);
	unsigned *q = fc == 0x80 ? &bseq : &aseq;
	*q = (*q + 1) & 4095;
	f[22] = (u8)(*q << 4); f[23] = (u8)(*q >> 4);
	return 24;
}
static const u8 bc[6] = { 255, 255, 255, 255, 255, 255 };
static const u8 rsn[] = { 48, 20, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 4, 1, 0, 0, 15, 172, 2, 0, 0 };
static const u8 wmm[] = { 221, 24, 0, 0x50, 0xf2, 2, 1, 1, 0, 0, 3, 0xa4, 0, 0, 0x27, 0xa4, 0, 0, 0x42, 0x43, 94, 0, 0x62, 0x32, 47, 0 };
static int beacon(u8 *f, int secure)
{
	int n = hdr(f, 0x80, bc, amac, amac);
	memset(f + n, 0, 8); n += 8;
	f[n++] = 100; f[n++] = 0; f[n++] = secure ? 0x11 : 0x01; f[n++] = 0x04;
	memcpy(f + n, "\0\x05lanes\x01\x08\x82\x84\x8b\x96\x0c\x12\x18\x24\x03\x01\x01\x05\x04\0\x02\0\0\x32\x04\x30\x48\x60\x6c", 32); n += 32;
	if (secure) { memcpy(f + n, rsn, sizeof rsn); n += (int)sizeof rsn; }
	memcpy(f + n, wmm, sizeof wmm);
	return n + (int)sizeof wmm;
}

/* data from the access point to a1; fc1 more flags; tid -1: no QoS. key NULL: clear */
static int data(u8 *f, const u8 *a1, const u8 *sa, int tid, int fc1, int frag, const u8 *key, int kid, uint64_t pn, const void *p, int n)
{
	int hl = hdr(f, tid < 0 ? 0x08 : 0x88, a1, amac, sa);
	f[1] = (u8)(0x02 | fc1 | (key ? 0x40 : 0));
	f[22] |= (u8)frag;
	if (tid >= 0) { f[24] = (u8)tid; f[25] = 0; hl = 26; }
	if (!key) { memcpy(f + hl, p, (size_t)n); return hl + n; }
	u8 *c = f + hl;
	c[0] = (u8)pn; c[1] = (u8)(pn >> 8); c[2] = 0; c[3] = (u8)(0x20 | kid << 6);
	for (int i = 0; i < 4; i++) c[4 + i] = (u8)(pn >> (16 + 8 * i));
	memcpy(c + 8, p, (size_t)n);
	ccm(key, f, hl, pn, c + 8, n, c + 8 + n, 1);
	return hl + 8 + n + 8;
}

/* the frame in heard, protected with key: its packet number and its clear body in *body, *n; 0: wrong */
static uint64_t unseal(const u8 *key, int len, u8 **body, int *n)
{
	int hl = heard[0] & 0x80 ? 26 : 24;
	u8 *c = heard + hl, mic[8];
	if (!(heard[1] & 0x40) || len < hl + 16 || !(c[3] & 0x20)) return 0;
	uint64_t pn = c[0] | (uint64_t)c[1] << 8 | (uint64_t)c[4] << 16 | (uint64_t)c[5] << 24 | (uint64_t)c[6] << 32 | (uint64_t)c[7] << 40;
	*n = len - hl - 16;
	*body = c + 8;
	ccm(key, heard, hl, pn, c + 8, *n, mic, 0);
	return memcmp(mic, c + 8 + *n, 8) ? 0 : pn;
}

/* ── the wire side ── */
#define ETH_T 0x88b5   /* IEEE's local experimental type */
static int wire, pae;
static u8 got[4096];
static int raw_open(unsigned ifx, int type)
{
	int s = socket(AF_PACKET, SOCK_RAW, htons(type));
	struct sockaddr_ll a = { .sll_family = AF_PACKET, .sll_protocol = htons((unsigned short)type), .sll_ifindex = (int)ifx };
	CHECK(s >= 0 && bind(s, (void *)&a, sizeof a) == 0, "packet socket %x: %s", type, strerror(errno));
	return s;
}
static int raw_send(int s, const u8 *da, const u8 *sa, int type, const void *p, int n)
{
	u8 e[2048];
	memcpy(e, da, 6); memcpy(e + 6, sa, 6); e[12] = (u8)(type >> 8); e[13] = (u8)type;
	memcpy(e + 14, p, (size_t)n);
	return (int)send(s, e, (size_t)n + 14, 0);
}
/* 1 if a frame with exactly this payload arrives on s, 0 when nothing comes, -1 another one */
static int arrives(int s, const void *p, int n, int ms)
{
	for (;;) {
		if (!wait_in(s, ms)) return 0;
		struct sockaddr_ll a; socklen_t al = sizeof a;
		ssize_t k = recvfrom(s, got, sizeof got, 0, (void *)&a, &al);
		if (a.sll_pkttype == PACKET_OUTGOING) continue;
		return k == n + 14 && !memcmp(got + 14, p, (size_t)n) ? 1 : -1;
	}
}
#define LLC(t) "\xaa\xaa\x03\0\0\0" t
#define LT LLC("\x88\xb5")
#define LP LLC("\x88\x8e")

static int state_is(const char *ifn, const char *want)
{
	char p[96], b[32] = { 0 };
	snprintf(p, sizeof p, "/sys/class/net/%s/operstate", ifn);
	int f = open(p, O_RDONLY);
	if (f >= 0) { if (read(f, b, sizeof b - 1) < 0) b[0] = 0; close(f); }
	return !strncmp(b, want, strlen(want));
}
static char sname[16], aname[16];

/* ── steps ── */
static void do_scan(int secure)
{
	u8 b[512];
	void *p;
	int len, n = beacon(b, secure);
	step = "scan";
	struct { struct nlattr a; unsigned v; } fl = { { 8, 0 }, 2412 };
	begin(fam, 0, NL80211_CMD_TRIGGER_SCAN, sx);
	put(NL80211_ATTR_SCAN_FREQUENCIES, &fl, sizeof fl);
	put32(NL80211_ATTR_SCAN_FLAGS, NL80211_SCAN_FLAG_FLUSH);
	int e = talk();
	CHECK(e == 0, "TRIGGER_SCAN: %d", e);
	usleep(10000);
	/* first the broken ones: each length short of the whole, with the element that is cut */
	for (int k = 0; k < n; k++) if (k < 36 || !(k % 3)) { u8 c[512]; memcpy(c, b, (size_t)k); if (k >= 16) c[15] ^= 1, c[21] ^= 1; say(c, k); }
	say(b, n);
	CHECK(event(ev, NL80211_CMD_NEW_SCAN_RESULTS, sx, 3000, &p, &len), "no NEW_SCAN_RESULTS");
}
static int auth_req(void)
{
	begin(fam, 0, NL80211_CMD_AUTHENTICATE, sx);
	put(NL80211_ATTR_MAC, amac, 6);
	put32(NL80211_ATTR_WIPHY_FREQ, 2412);
	put(NL80211_ATTR_SSID, "lanes", 5);
	put32(NL80211_ATTR_AUTH_TYPE, NL80211_AUTHTYPE_OPEN_SYSTEM);
	return talk();
}
static int assoc_resp(u8 *f, int status, int aid)
{
	int n = hdr(f, 0x10, smac, amac, amac);
	f[n++] = 1; f[n++] = 4; f[n++] = (u8)status; f[n++] = 0; f[n++] = (u8)aid; f[n++] = (u8)(aid >> 8 | 0xc0);
	memcpy(f + n, "\x01\x08\x82\x84\x8b\x96\x0c\x12\x18\x24\x32\x04\x30\x48\x60\x6c", 16); n += 16;
	memcpy(f + n, wmm, sizeof wmm);
	return n + (int)sizeof wmm;
}
/* the whole join; noisy: with wrong answers in between, which must change nothing */
static int join(int secure, int noisy)
{
	u8 f[512], g[512];
	void *p;
	int len, n, e;
	step = secure ? "secure join" : "open join";
	secure_now = secure;
	drain(ev); drain(air);
	if (noisy) { n = assoc_resp(f, 0, 1); say(f, n); }     /* nobody asked */
	e = auth_req();
	CHECK(e == 0, "AUTHENTICATE: %d", e);
	n = listen_for(0xb0, 1000);
	CHECK(n == 30 && !memcmp(heard + 4, amac, 6) && !memcmp(heard + 10, smac, 6) && !memcmp(heard + 16, amac, 6) &&
	      !memcmp(heard + 24, "\0\0\x01\0\0\0", 6), "authentication frame: %d bytes", n);
	n = hdr(f, 0xb0, smac, amac, amac);
	memcpy(f + n, "\0\0\x02\0\0\0", 6); n += 6;
	if (noisy) {
		for (int k = 10; k < n; k++) say(f, k);                                     /* cut short */
		memcpy(g, f, (size_t)n); g[26] = 1; say(g, n);                              /* wrong step */
		memcpy(g, f, (size_t)n); g[24] = 1; say(g, n);                              /* wrong algorithm */
		memcpy(g, f, (size_t)n); g[15] ^= 1; say(g, n);                             /* another sender */
		memcpy(g, f, (size_t)n); g[9] ^= 1; say(g, n);                              /* to another */
		memcpy(g, f, (size_t)n); g[n] = 16; g[n + 1] = 40; say(g, n + 2);           /* an element beyond the end */
		n = assoc_resp(g, 0, 1); say(g, n);                                         /* too early */
		n = 30;
		CHECK(!event(ev, NL80211_CMD_AUTHENTICATE, sx, 60, &p, &len), "a broken authentication answer was taken");
	}
	say(f, n);
	e = event(ev, NL80211_CMD_AUTHENTICATE, sx, 1000, &p, &len);
	struct nlattr *fr = e ? attr(p, len, NL80211_ATTR_FRAME) : NULL;
	CHECK(fr && ALEN(fr) == n && !memcmp(ADATA(fr), f, (size_t)n), "AUTHENTICATE event: %d, frame %p", e, (void *)fr);

	begin(fam, 0, NL80211_CMD_ASSOCIATE, sx);
	put(NL80211_ATTR_MAC, amac, 6);
	put32(NL80211_ATTR_WIPHY_FREQ, 2412);
	put(NL80211_ATTR_SSID, "lanes", 5);
	if (secure) {
		put(NL80211_ATTR_IE, rsn, sizeof rsn);
		put32(NL80211_ATTR_CIPHER_SUITES_PAIRWISE, 0x000fac04);
		put32(NL80211_ATTR_CIPHER_SUITE_GROUP, 0x000fac04);
		put(NL80211_ATTR_CONTROL_PORT, NULL, 0);
	}
	e = talk();
	CHECK(e == 0, "ASSOCIATE: %d", e);
	n = listen_for(0x00, 1000);
	CHECK(n > 28 + 7 && (heard[24] & 1) && !!(heard[24] & 0x10) == secure && !memcmp(heard + 28, "\0\x05lanes", 7), "association request: %d bytes", n);
	CHECK(!secure || memmem(heard + 28, (size_t)(n - 28), rsn, sizeof rsn), "the request lacks the RSN element");
	CHECK(memmem(heard + 28, (size_t)(n - 28), "\xdd\x07\0\x50\xf2\x02\0\x01\0", 9) != NULL, "the request lacks WMM");
	n = assoc_resp(f, 0, 1);
	if (noisy) {
		for (int k = 20; k < n; k++) if (k != 30 && k != 40 && k != 46) say(f, k);   /* 30, 40, 46: whole elements */
		memcpy(g, f, (size_t)n); g[15] ^= 1; say(g, n);
		memcpy(g, f, (size_t)n); g[0] = 0x30; say(g, n);                            /* to a reassociation */
		memcpy(g, f, (size_t)n); g[31] = 255; say(g, n);
		CHECK(!event(ev, NL80211_CMD_ASSOCIATE, sx, 60, &p, &len), "a broken association answer was taken");
	}
	say(f, n);
	e = event(ev, NL80211_CMD_ASSOCIATE, sx, 1000, &p, &len);
	CHECK(e && attr(p, len, NL80211_ATTR_FRAME), "no ASSOCIATE event");
	CHECK(state_is(sname, "up"), "no carrier after the join");
	drain(wire); drain(pae); drain(air);
	return e;
}
/* a neighbour of the station's; op SIOCSARP, SIOCGARP or SIOCDARP */
static int neighbour(int op, unsigned ip, int flags)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct arpreq q = { .arp_flags = ATF_COM | flags };
	struct sockaddr_in *in = (void *)&q.arp_pa;
	in->sin_family = AF_INET;
	in->sin_addr.s_addr = htonl(ip);
	q.arp_ha.sa_family = ARPHRD_ETHER;
	memcpy(q.arp_ha.sa_data, amac, 6);
	strcpy(q.arp_dev, sname);
	int r = ioctl(s, (unsigned long)op, &q);
	close(s);
	return r;
}
static void leave(int by_ap)
{
	void *p;
	int len, e;
	step = "leave";
	CHECK(!neighbour(SIOCSARP, 0x0a4d0038, 0) && !neighbour(SIOCSARP, 0x0a4d0039, ATF_PERM), "SIOCSARP: %s", strerror(errno));
	CHECK(!neighbour(SIOCGARP, 0x0a4d0038, 0), "a neighbour is gone before the network is");
	if (by_ap) {
		u8 f[32];
		int n = hdr(f, 0xc0, smac, amac, amac);
		f[n] = 7; f[n + 1] = 0;
		for (int k = 10; k < n + 2; k++) say(f, k);
		f[15] ^= 1; say(f, n + 2); f[15] ^= 1;
		CHECK(!event(ev, NL80211_CMD_DEAUTHENTICATE, sx, 60, &p, &len), "a broken deauthentication was taken");
		say(f, n + 2);
	} else {
		unsigned short why = 3;
		begin(fam, 0, NL80211_CMD_DEAUTHENTICATE, sx);
		put(NL80211_ATTR_MAC, amac, 6);
		put(NL80211_ATTR_REASON_CODE, &why, 2);
		CHECK((e = talk()) == 0, "DEAUTHENTICATE: %d", e);
		CHECK(listen_for(0xc0, 1000) == 26 && heard[24] == 3, "no deauthentication frame");
	}
	CHECK(event(ev, NL80211_CMD_DEAUTHENTICATE, sx, 1000, &p, &len), "no DEAUTHENTICATE event");
	CHECK(state_is(sname, "down"), "a carrier after leaving");
	/* the next network may have another host at the address: arp(7) */
	CHECK(neighbour(SIOCGARP, 0x0a4d0038, 0) == -1 && errno == ENXIO, "a neighbour outlives the network");
	CHECK(!neighbour(SIOCGARP, 0x0a4d0039, 0), "a permanent neighbour went with the network");
	CHECK(!neighbour(SIOCDARP, 0x0a4d0039, 0), "SIOCDARP: %s", strerror(errno));
}

static int key_cmd(int cmd, unsigned ifx, const u8 *mac, int idx, const u8 *tk, uint64_t rsc)
{
	begin(fam, 0, (unsigned)cmd, ifx);
	if (mac) put(NL80211_ATTR_MAC, mac, 6);
	char k[64]; int n = 0;
#define NK(t, d, l) do { struct nlattr *a_ = (void *)(k + n); a_->nla_type = (t); a_->nla_len = (unsigned short)(4 + (l)); memcpy(k + n + 4, d, l); n += NLA_ALIGN(4 + (l)); } while (0)
	u8 id = (u8)idx; unsigned ci = 0x000fac04, ty = mac ? NL80211_KEYTYPE_PAIRWISE : NL80211_KEYTYPE_GROUP;
	if (cmd == NL80211_CMD_NEW_KEY) { NK(NL80211_KEY_DATA, tk, 16); NK(NL80211_KEY_CIPHER, &ci, 4); NK(NL80211_KEY_SEQ, &rsc, 6); }
	NK(NL80211_KEY_IDX, &id, 1);
	if (cmd == NL80211_CMD_SET_KEY) NK(NL80211_KEY_DEFAULT, "", 0); else NK(NL80211_KEY_TYPE, &ty, 4);
	put(NL80211_ATTR_KEY, k, n);
	return talk();
}
static int authorise(unsigned ifx, const u8 *mac, int on)
{
	struct { unsigned mask, set; } fl = { 1u << NL80211_STA_FLAG_AUTHORIZED, on ? 1u << NL80211_STA_FLAG_AUTHORIZED : 0 };
	begin(fam, 0, NL80211_CMD_SET_STATION, ifx);
	put(NL80211_ATTR_MAC, mac, 6);
	put(NL80211_ATTR_STA_FLAGS2, &fl, sizeof fl);
	return talk();
}

/* ── the tests with this program as the air ── */
static void test_open(void)
{
	u8 f[2600];
	int n;
	do_scan(0);
	step = "open data";
	if (!join(0, 1)) return;
	n = raw_send(wire, amac, smac, ETH_T, "from here", 9);
	CHECK(n == 23, "send: %d", n);
	do n = listen_for(0x88, 1000);
	while (n >= 34 && !memcmp(heard + 26, LLC("\x86\xdd"), 8));   /* the kernel looks for IPv6 routers when it likes */
	CHECK(n == 26 + 8 + 9 && heard[1] == 0x01 && !memcmp(heard + 4, amac, 6) && !memcmp(heard + 10, smac, 6) &&
	      !memcmp(heard + 26, LT "from here", 17), "data on the air: %d bytes, flags %02x", n, heard[1]);
	n = data(f, smac, amac, 0, 0, 0, NULL, 0, 0, LT "from there", 18);
	say(f, n);
	CHECK(arrives(wire, "from there", 10, 1000) == 1, "data did not arrive");
	f[1] |= 0x08; say(f, n);
	CHECK(arrives(wire, "", 0, 60) == 0, "a duplicate arrived");
	for (int k = 10; k < 34; k++) { data(f, smac, amac, 0, 0, 0, NULL, 0, 0, LT "from there", 18); say(f, k); }
	f[1] = 0x03; say(f, n); f[1] = 0x00; say(f, n); f[1] = 0x01; say(f, n);
	f[1] = 0x02; f[15] ^= 1; say(f, n);
	drain(wire);
	n = data(f, bc, amac, -1, 0, 0, NULL, 0, 0, LT "to all", 14); say(f, n);
	CHECK(arrives(wire, "to all", 6, 1000) == 1, "a broadcast did not arrive");
	n = data(f, bc, smac, -1, 0, 0, NULL, 0, 0, LT "echo", 12); say(f, n);
	CHECK(arrives(wire, "", 0, 60) == 0, "our own broadcast came back");

	step = "fragments";
	n = data(f, smac, amac, -1, 4, 0, NULL, 0, 0, LT "one ", 12); unsigned s = aseq; say(f, n);
	aseq = s - 1; n = data(f, smac, amac, -1, 4, 1, NULL, 0, 0, "two ", 4); say(f, n);
	aseq = s - 1; n = data(f, smac, amac, -1, 0, 2, NULL, 0, 0, "three", 5); say(f, n);
	CHECK(arrives(wire, "one two three", 13, 1000) == 1, "fragments did not come together");
	n = data(f, smac, amac, -1, 4, 0, NULL, 0, 0, LT "one ", 12); s = aseq; say(f, n);
	aseq = s - 1; n = data(f, smac, amac, -1, 0, 2, NULL, 0, 0, "three", 5); say(f, n);
	CHECK(arrives(wire, "", 0, 60) == 0, "a hole between fragments");
	static u8 big[1200] = LT;
	for (int i = 0; i < 6; i++) {        /* more than a frame may hold */
		if (i) aseq = s - 1;
		n = data(f, smac, amac, -1, i < 5 ? 4 : 0, i, NULL, 0, 0, big, sizeof big);
		if (!i) s = aseq;
		say(f, n);
	}
	CHECK(arrives(wire, "", 0, 60) == 0, "fragments beyond the limit");

	step = "aggregates";
	u8 m[128] = { 0 };
	memcpy(m, smac, 6); memcpy(m + 6, amac, 6); m[13] = 12; memcpy(m + 14, LT "in 1", 12);
	memcpy(m + 28, smac, 6); memcpy(m + 34, amac, 6); m[41] = 12; memcpy(m + 42, LT "in 2", 12);
	n = data(f, smac, amac, 0, 0, 0, NULL, 0, 0, m, 54); f[24] = 0x80; say(f, n);
	CHECK(arrives(wire, "in 1", 4, 1000) == 1 && arrives(wire, "in 2", 4, 1000) == 1, "an aggregate did not come apart");
	for (int k = 1; k < 54; k++) { if (k >= 26 && k <= 28) continue;   /* one whole subframe */ data(f, smac, amac, 0, 0, 0, NULL, 0, 0, m, 54); f[24] = 0x80; say(f, 26 + k); }
	m[12] = 0xff; data(f, smac, amac, 0, 0, 0, NULL, 0, 0, m, 54); f[24] = 0x80; say(f, n);
	n = data(f, smac, amac, 0, 0, 0, NULL, 0, 0, LT "plain frame", 19); f[24] = 0x80; say(f, n);
	CHECK(arrives(wire, "", 0, 60) == 0, "a broken aggregate was taken");

	begin(fam, 0, NL80211_CMD_GET_STATION, sx);
	put(NL80211_ATTR_MAC, amac, 6);
	int e = talk();
	struct nlattr *si = rep ? attr(rep, replen, NL80211_ATTR_STA_INFO) : NULL;
	struct nlattr *sg = si ? attr(ADATA(si), ALEN(si), NL80211_STA_INFO_SIGNAL) : NULL;
	CHECK(e == 0 && sg && *(signed char *)ADATA(sg) == -40, "GET_STATION: %d", e);
	leave(1);
	n = data(f, smac, amac, 0, 0, 0, NULL, 0, 0, LT "late", 12); say(f, n);
	CHECK(arrives(wire, "", 0, 60) == 0, "data after leaving");
	/* again, and away by ourselves */
	join(0, 0);
	n = data(f, smac, amac, 0, 0, 0, NULL, 0, 0, LT "again", 13); say(f, n);
	CHECK(arrives(wire, "again", 5, 1000) == 1, "no data after joining again");
	leave(0);
}

/* What the station sends next must be data under key; its packet number. The
 * kernel's own IPv6 (it looks for routers within a second of the join) may come
 * first: sealed as well, and passed over. */
static uint64_t next_pn(const u8 *key)
{
	u8 *b; int n, len;
	uint64_t pn;
	raw_send(wire, amac, smac, ETH_T, "secret", 6);
	do {
		len = listen_for(0x88, 1000);
		pn = len ? unseal(key, len, &b, &n) : 0;
	} while (pn && n >= 8 && !memcmp(b, LLC("\x86\xdd"), 8));
	CHECK(pn && n == 14 && !memcmp(b, LT "secret", 14), "what was sent is not sealed with the key (%d bytes)", len);
	return pn;
}

static void test_secure(void)
{
	static const u8 K1[16] = "pairwise key 01", K2[16] = "pairwise key 02", G1[16] = "group key no 1.", G2[16] = "group key no 2.";
	u8 f[2600];
	int n, e;
	do_scan(1);
	if (!join(1, 1)) return;
	step = "the closed port";
	CHECK(authorise(sx, amac, 1) == -ENOLINK, "the port opened without a key");
	raw_send(wire, amac, smac, ETH_T, "too early", 9);
	raw_send(pae, amac, smac, 0x888e, "\x02\x03\0\0", 4);
	n = listen_for(0x88, 1000);
	CHECK(n == 26 + 8 + 4 && !(heard[1] & 0x40) && !memcmp(heard + 26, LP, 8), "EAPOL out: %d bytes", n);
	CHECK(!listen_for(0x88, 60), "data left before the port was open");
	n = data(f, smac, amac, 0, 0, 0, NULL, 0, 0, LP "\x02\x03\0\0", 12); say(f, n);
	CHECK(arrives(pae, "\x02\x03\0\0", 4, 1000) == 1, "EAPOL did not arrive");
	n = data(f, smac, amac, 0, 0, 0, NULL, 0, 0, LT "clear", 13); say(f, n);
	n = data(f, bc, amac, -1, 0, 0, NULL, 0, 0, LT "clear", 13); say(f, n);
	n = data(f, bc, amac, -1, 0, 0, NULL, 0, 0, LP "clear", 13); say(f, n);
	CHECK(arrives(wire, "", 0, 60) == 0 && arrives(pae, "", 0, 0) == 0, "clear data arrived");

	step = "keys";
	CHECK((e = key_cmd(NL80211_CMD_NEW_KEY, sx, amac, 0, K1, 0)) == 0, "NEW_KEY pairwise: %d", e);
	CHECK((e = key_cmd(NL80211_CMD_NEW_KEY, sx, NULL, 1, G1, 5)) == 0, "NEW_KEY group: %d", e);
	CHECK((e = authorise(sx, amac, 1)) == 0, "authorised: %d", e);
	uint64_t p1 = next_pn(K1), p2 = next_pn(K1);
	CHECK(p2 > p1, "packet numbers %llu %llu", (unsigned long long)p1, (unsigned long long)p2);
	CHECK(key_cmd(NL80211_CMD_NEW_KEY, sx, amac, 0, K1, 0) == 0, "the same key again");
	uint64_t p3 = next_pn(K1);
	CHECK(p3 > p2, "installed again, the packet number went from %llu to %llu", (unsigned long long)p2, (unsigned long long)p3);
	CHECK(key_cmd(NL80211_CMD_DEL_KEY, sx, amac, 0, NULL, 0) == 0, "DEL_KEY");
	raw_send(wire, amac, smac, ETH_T, "no key", 6);
	CHECK(!listen_for(0x88, 60), "data in clear after DEL_KEY");
	CHECK(key_cmd(NL80211_CMD_NEW_KEY, sx, amac, 0, K1, 0) == 0, "NEW_KEY after DEL_KEY");
	uint64_t p4 = next_pn(K1);
	CHECK(p4 > p3, "removed and installed, the packet number went from %llu to %llu", (unsigned long long)p3, (unsigned long long)p4);
	begin(fam, 0, NL80211_CMD_GET_KEY, sx);
	put(NL80211_ATTR_MAC, amac, 6); put(NL80211_ATTR_KEY_IDX, "\0", 1);
	e = talk();
	struct nlattr *q = rep ? attr(rep, replen, NL80211_ATTR_KEY_SEQ) : NULL;
	CHECK(e == 0 && q && ALEN(q) == 6 && !attr(rep, replen, NL80211_ATTR_KEY_DATA), "GET_KEY: %d", e);

	step = "sealed data in";
	n = data(f, smac, amac, 0, 0, 0, K1, 0, 10, LT "sealed", 14); say(f, n);
	CHECK(arrives(wire, "sealed", 6, 1000) == 1, "a sealed frame did not arrive");
	say(f, n);
	CHECK(arrives(wire, "", 0, 60) == 0, "a replay arrived");
	n = data(f, smac, amac, 0, 0, 0, K1, 0, 9, LT "older", 13); say(f, n);
	CHECK(arrives(wire, "", 0, 60) == 0, "an older packet number arrived");
	n = data(f, smac, amac, 5, 0, 0, K1, 0, 9, LT "other tid", 17); say(f, n);
	CHECK(arrives(wire, "other tid", 9, 1000) == 1, "another TID has its own counter");
	n = data(f, smac, amac, 0, 0, 0, K1, 0, 500, LT "forged", 14); f[n - 1] ^= 1; say(f, n);
	n = data(f, smac, amac, 0, 0, 0, K2, 0, 501, LT "wrong key", 17); say(f, n);
	n = data(f, smac, amac, 0, 0, 0, NULL, 0, 0, LT "clear", 13); say(f, n);
	n = data(f, smac, amac, 0, 0, 0, G1, 1, 502, LT "group key", 17); say(f, n);
	n = data(f, bc, amac, -1, 0, 0, K1, 0, 503, LT "pair key", 16); say(f, n);
	for (int k = 26; k < 26 + 17; k++) { data(f, smac, amac, 0, 0, 0, K1, 0, 504, LT "short", 13); say(f, k); }
	CHECK(arrives(wire, "", 0, 60) == 0, "a frame that must not pass arrived: %.12s", got + 14);
	n = data(f, smac, amac, 0, 0, 0, K1, 0, 11, LT "next", 12); say(f, n);
	CHECK(arrives(wire, "next", 4, 1000) == 1, "a forged frame moved the replay counter");
	n = data(f, bc, amac, -1, 0, 0, G1, 1, 5, LT "old group", 17); say(f, n);
	n = data(f, bc, amac, -1, 0, 0, G1, 1, 6, LT "group", 13); say(f, n);
	CHECK(arrives(wire, "group", 5, 1000) == 1, "a group frame (or one older than its start)");
	n = data(f, smac, amac, 0, 0, 0, K1, 0, 12, LP "\x02\x03\0\0", 12); say(f, n);
	CHECK(arrives(pae, "\x02\x03\0\0", 4, 1000) == 1, "sealed EAPOL");
	key_cmd(NL80211_CMD_DEL_KEY, sx, amac, 0, NULL, 0);
	key_cmd(NL80211_CMD_NEW_KEY, sx, amac, 0, K1, 0);
	n = data(f, smac, amac, 0, 0, 0, K1, 0, 12, LT "replayed", 16); say(f, n);
	CHECK(arrives(wire, "", 0, 60) == 0, "a replay after the key was removed and installed");

	step = "sealed fragments";
	unsigned s;
	n = data(f, smac, amac, 0, 4, 0, K1, 0, 20, LT "a", 9); s = aseq; say(f, n);
	aseq = s - 1; n = data(f, smac, amac, 0, 0, 1, K1, 0, 21, "b", 1); say(f, n);
	CHECK(arrives(wire, "ab", 2, 1000) == 1, "sealed fragments");
	n = data(f, smac, amac, 0, 4, 0, K1, 0, 22, LT "a", 9); s = aseq; say(f, n);
	aseq = s - 1; n = data(f, smac, amac, 0, 0, 1, K1, 0, 24, "b", 1); say(f, n);
	n = data(f, smac, amac, 0, 4, 0, K1, 0, 25, LT "a", 9); s = aseq; say(f, n);
	aseq = s - 1; n = data(f, smac, amac, 0, 0, 1, NULL, 0, 0, "b", 1); say(f, n);
	n = data(f, smac, amac, 0, 4, 0, K1, 0, 26, LT "a", 9); s = aseq; say(f, n);
	key_cmd(NL80211_CMD_NEW_KEY, sx, amac, 0, K2, 0);
	aseq = s - 1; n = data(f, smac, amac, 0, 0, 1, K2, 0, 27, "b", 1); say(f, n);
	CHECK(arrives(wire, "", 0, 60) == 0, "fragments that do not belong together");

	step = "new keys";
	CHECK(next_pn(K2) > 0, "the second key");
	CHECK(key_cmd(NL80211_CMD_NEW_KEY, sx, NULL, 2, G2, 0) == 0, "NEW_KEY group 2");
	n = data(f, bc, amac, -1, 0, 0, G2, 2, 1, LT "group 2", 15); say(f, n);
	CHECK(arrives(wire, "group 2", 7, 1000) == 1, "the new group key");
	CHECK(key_cmd(NL80211_CMD_NEW_KEY, sx, amac, 0, K1, 0) == 0, "back to the first key");
	CHECK(next_pn(K1) > p4, "a key that came back starts over");
	leave(1);
	/* the keys went with the network */
	join(1, 0);
	raw_send(wire, amac, smac, ETH_T, "old key", 7);
	n = data(f, smac, amac, 0, 0, 0, K1, 0, 900, LT "old key", 15); say(f, n);
	CHECK(!listen_for(0x88, 60) && arrives(wire, "", 0, 60) == 0, "a key outlived its network");
	leave(0);
}

static void test_timeout_and_noise(void)
{
	void *p;
	int len, e;
	do_scan(0);
	step = "a channel off";
	/* heard on channel 2, but it says it is on 1: that is where to join it */
	u8 b[512];
	struct { struct nlattr a; unsigned v; } fl = { { 8, 0 }, 2417 };
	begin(fam, 0, NL80211_CMD_TRIGGER_SCAN, sx);
	put(NL80211_ATTR_SCAN_FREQUENCIES, &fl, sizeof fl);
	put32(NL80211_ATTR_SCAN_FLAGS, NL80211_SCAN_FLAG_FLUSH);
	CHECK((e = talk()) == 0, "TRIGGER_SCAN: %d", e);
	usleep(10000);
	len = beacon(b, 0);
	begin(simfam, 0, 2, 0);
	put(1, smac, 6); put(3, b, len); put32(6, (unsigned)-40); put32(19, 2417);
	CHECK((e = talk_on(air)) == 0, "a beacon on channel 2: %d", e);
	CHECK(event(ev, NL80211_CMD_NEW_SCAN_RESULTS, sx, 3000, &p, &len), "no NEW_SCAN_RESULTS");
	step = "no answer";
	drain(ev);
	CHECK((e = auth_req()) == 0, "AUTHENTICATE on the channel the network names: %d", e);
	e = event(ev, NL80211_CMD_AUTHENTICATE, sx, 2000, &p, &len);
	CHECK(e && attr(p, len, NL80211_ATTR_TIMED_OUT), "no TIMED_OUT");
	begin(fam, 0, NL80211_CMD_ASSOCIATE, sx);
	put(NL80211_ATTR_MAC, amac, 6); put(NL80211_ATTR_SSID, "lanes", 5);
	CHECK((e = talk()) == -ENOTCONN, "ASSOCIATE before AUTHENTICATE: %d", e);
	CHECK((e = key_cmd(NL80211_CMD_NEW_KEY, sx, amac, 0, (const u8 *)"0123456789abcdef", 0)) == -ENOLINK, "NEW_KEY on no network: %d", e);
	step = "noise";
	join(0, 0);
	unsigned r = 12345;
	for (int i = 0; i < 20000; i++) {
		u8 f[300];
		r = r * 1103515245 + 12345;
		int n = (int)(r >> 16) % 280 + 1;
		for (int k = 0; k < n; k++) { r = r * 1103515245 + 12345; f[k] = (u8)(r >> 16); }
		if (n >= 24 && i % 8) {      /* most of them look right as far as the addresses */
			static const u8 t[] = { 0x08, 0x88, 0x10, 0xb0, 0x80, 0x50, 0xd0, 0x88 };
			f[0] = t[r >> 20 & 7]; f[1] = (u8)(0x02 * (f[0] & 8 ? 1 : 0) | (i % 3 ? 0 : f[1] & 0x4c));
			memcpy(f + 4, smac, 6); memcpy(f + 10, amac, 6); memcpy(f + 16, amac, 6);
		}
		say(f, n);
	}
	/* On one busy CPU the noise comes faster than it is read, and the radio's queue
	 * (1024 frames) refuses what does not fit. So first a mark, again until it is
	 * through: the queue moves. Then one frame, sent once, must arrive. */
	u8 f[100];
	int n;
	for (e = 0, r = 0; e < 50 && !r; e++) {
		n = data(f, smac, amac, 0, 0, 0, NULL, 0, 0, LT "mark", 12); say(f, n);
		int a;
		while ((a = arrives(wire, "mark", 4, 100)) == -1) ;
		r = a == 1;
	}
	CHECK(r, "nothing arrives after the noise");
	usleep(100000);
	drain(wire);
	n = data(f, smac, amac, 0, 0, 0, NULL, 0, 0, LT "still here", 18); say(f, n);
	CHECK(arrives(wire, "still here", 10, 1000) == 1, "no data after the noise");
	leave(0);

	step = "privileges";
	pid_t c = fork();
	if (!c) {
		if (setgid(65534) || setuid(65534)) _exit(9);
		int s = socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC);
		static const int cmds[] = { NL80211_CMD_AUTHENTICATE, NL80211_CMD_ASSOCIATE, NL80211_CMD_DEAUTHENTICATE, NL80211_CMD_NEW_KEY,
			NL80211_CMD_SET_KEY, NL80211_CMD_DEL_KEY, NL80211_CMD_GET_KEY, NL80211_CMD_SET_STATION, NL80211_CMD_NEW_STATION,
			NL80211_CMD_DEL_STATION, NL80211_CMD_FRAME, NL80211_CMD_REGISTER_FRAME, NL80211_CMD_START_AP, NL80211_CMD_SET_WIPHY };
		for (unsigned i = 0; i < sizeof cmds / sizeof *cmds; i++) {
			begin(fam, 0, (unsigned)cmds[i], sx);
			int v = talk_on(s);
			if (v != -EPERM) { printf("FAIL command %d without CAP_NET_ADMIN: %d\n", cmds[i], v); _exit(1); }
		}
		_exit(0);
	}
	int st = 0;
	waitpid(c, &st, 0);
	CHECK(st == 0, "an unprivileged user: %x", st);
}

/* ── both sides the kernel's: the second radio as hostapd runs it ── */
static int ap_sock, ap_ev;
static int reg(int s, unsigned type)
{
	unsigned short t = (unsigned short)type;
	begin(fam, 0, NL80211_CMD_REGISTER_FRAME, ax);
	put(NL80211_ATTR_FRAME_TYPE, &t, 2);
	put(NL80211_ATTR_FRAME_MATCH, NULL, 0);
	return talk_on(s);
}
/* the next management frame to the access point; its length */
static int ap_hears(int fc, u8 *f)
{
	void *p; int len;
	while (event(ap_sock, NL80211_CMD_FRAME, ax, 1500, &p, &len)) {
		struct nlattr *a = attr(p, len, NL80211_ATTR_FRAME);
		if (a && ALEN(a) >= 24 && *(u8 *)ADATA(a) == fc) { memcpy(f, ADATA(a), (size_t)ALEN(a)); return ALEN(a); }
	}
	return 0;
}
static void ap_says(const u8 *f, int n)
{
	void *p; int len;
	drain(ap_ev);
	begin(fam, 0, NL80211_CMD_FRAME, ax);
	put(NL80211_ATTR_FRAME, f, n);
	int e = talk();
	struct nlattr *c = rep ? attr(rep, replen, NL80211_ATTR_COOKIE) : NULL;
	CHECK(e == 0 && c, "FRAME: %d", e);
	uint64_t ck = c ? *(uint64_t *)ADATA(c) : 0;
	e = event(ap_ev, NL80211_CMD_FRAME_TX_STATUS, ax, 1500, &p, &len);
	c = e ? attr(p, len, NL80211_ATTR_COOKIE) : NULL;
	CHECK(c && *(uint64_t *)ADATA(c) == ck && attr(p, len, NL80211_ATTR_ACK), "no FRAME_TX_STATUS with ACK");
}
static void test_two_radios(int mlme)
{
	static const u8 PK[16] = "kernel pairwise", GK[16] = "kernel group key";
	u8 f[2048], b[512];
	void *p;
	int len, n, e;
	step = "access point";
	ap_sock = socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC);
	ap_ev = socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC);
	setsockopt(ap_ev, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, &mlme, 4);
	struct ifreq ir = { 0 };
	strcpy(ir.ifr_name, aname);
	CHECK(ioctl(wire, SIOCGIFHWADDR, &ir) == 0, "address of %s", aname);
	memcpy(amac, ir.ifr_hwaddr.sa_data, 6);
	begin(fam, 0, NL80211_CMD_SET_INTERFACE, ax); put32(NL80211_ATTR_IFTYPE, NL80211_IFTYPE_AP);
	CHECK((e = talk()) == 0, "SET_INTERFACE: %d", e);
	CHECK(reg(ap_sock, 0xb0) == 0 && reg(ap_sock, 0x00) == 0 && reg(ap_sock, 0xc0) == 0, "REGISTER_FRAME");
	for (int i = 0; i < 100; i++) {      /* programs that came and went: ours stay */
		int s = socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC);
		for (int k = 0; k < 4; k++) if (reg(s, 0xa0 + (unsigned)k * 0x10)) { CHECK(0, "REGISTER_FRAME of program %d", i); i = 100; break; }
		close(s);
	}
	n = beacon(b, 1);
	begin(fam, 0, NL80211_CMD_START_AP, ax);
	put(NL80211_ATTR_BEACON_HEAD, b, 36 + 7 + 10 + 3);
	put(NL80211_ATTR_BEACON_TAIL, b + 36 + 7 + 10 + 3 + 6, n - (36 + 7 + 10 + 3 + 6));
	put32(NL80211_ATTR_BEACON_INTERVAL, 20); put32(NL80211_ATTR_DTIM_PERIOD, 2);
	put(NL80211_ATTR_SSID, "lanes", 5); put32(NL80211_ATTR_WIPHY_FREQ, 2412); put(NL80211_ATTR_PRIVACY, NULL, 0);
	CHECK((e = talk()) == 0, "START_AP: %d", e);
	CHECK((e = key_cmd(NL80211_CMD_NEW_KEY, ax, NULL, 1, GK, 0)) == 0, "the access point's group key: %d", e);
	CHECK((e = key_cmd(NL80211_CMD_SET_KEY, ax, NULL, 1, NULL, 0)) == 0, "SET_KEY: %d", e);
	int aw = raw_open(ax, ETH_T), ap = raw_open(ax, 0x888e);

	for (int round = 0; round < 3; round++) {
		step = "two radios: join";
		drain(ev);
		struct { struct nlattr a; unsigned v; } fl = { { 8, 0 }, 2412 };
		begin(fam, 0, NL80211_CMD_TRIGGER_SCAN, sx);
		put(NL80211_ATTR_SCAN_FREQUENCIES, &fl, sizeof fl);
		CHECK((e = talk()) == 0, "TRIGGER_SCAN: %d", e);
		CHECK(event(ev, NL80211_CMD_NEW_SCAN_RESULTS, sx, 3000, &p, &len), "NEW_SCAN_RESULTS");
		CHECK((e = auth_req()) == 0, "AUTHENTICATE: %d", e);
		CHECK(ap_hears(0xb0, f) == 30, "the access point did not hear the authentication");
		n = hdr(f, 0xb0, smac, amac, amac); memcpy(f + n, "\0\0\x02\0\0\0", 6);
		ap_says(f, n + 6);
		CHECK(event(ev, NL80211_CMD_AUTHENTICATE, sx, 1000, &p, &len), "AUTHENTICATE event");
		begin(fam, 0, NL80211_CMD_ASSOCIATE, sx);
		put(NL80211_ATTR_MAC, amac, 6); put(NL80211_ATTR_SSID, "lanes", 5); put(NL80211_ATTR_IE, rsn, sizeof rsn);
		put32(NL80211_ATTR_CIPHER_SUITES_PAIRWISE, 0x000fac04); put32(NL80211_ATTR_CIPHER_SUITE_GROUP, 0x000fac04);
		put(NL80211_ATTR_CONTROL_PORT, NULL, 0);
		CHECK((e = talk()) == 0, "ASSOCIATE: %d", e);
		CHECK(ap_hears(0x00, f) > 40, "the access point did not hear the association");
		n = assoc_resp(f, 0, 1);
		unsigned short aid = 1, li = 10;
		struct { unsigned mask, set; } sf = { 1u << NL80211_STA_FLAG_WME, 1u << NL80211_STA_FLAG_WME };
		begin(fam, 0, NL80211_CMD_NEW_STATION, ax);
		put(NL80211_ATTR_MAC, smac, 6); put(NL80211_ATTR_STA_AID, &aid, 2); put(NL80211_ATTR_STA_LISTEN_INTERVAL, &li, 2);
		put(NL80211_ATTR_STA_SUPPORTED_RATES, "\x82\x84\x8b\x96\x0c\x12\x18\x24", 8); put(NL80211_ATTR_STA_FLAGS2, &sf, sizeof sf);
		CHECK((e = talk()) == 0, "NEW_STATION: %d", e);
		ap_says(f, n);
		CHECK(event(ev, NL80211_CMD_ASSOCIATE, sx, 1000, &p, &len), "ASSOCIATE event");

		step = "two radios: handshake";
		drain(pae); drain(ap); drain(wire); drain(aw);
		n = raw_send(ap, smac, amac, 0x888e, "msg 1", 5);
		CHECK(n == 19, "EAPOL sent by the access point: %d %s", n, strerror(errno));
		CHECK(arrives(pae, "msg 1", 5, 1000) == 1, "EAPOL to the station");
		raw_send(pae, amac, smac, 0x888e, "msg 2", 5);
		CHECK(arrives(ap, "msg 2", 5, 1000) == 1, "EAPOL to the access point");
		raw_send(aw, smac, amac, ETH_T, "early", 5);
		raw_send(wire, amac, smac, ETH_T, "early", 5);
		CHECK(arrives(wire, "", 0, 60) == 0 && arrives(aw, "", 0, 60) == 0, "data before the port was open");
		CHECK((e = key_cmd(NL80211_CMD_NEW_KEY, sx, amac, 0, PK, 0)) == 0, "station key: %d", e);
		CHECK((e = key_cmd(NL80211_CMD_NEW_KEY, sx, NULL, 1, GK, 0)) == 0, "station group key: %d", e);
		CHECK((e = key_cmd(NL80211_CMD_NEW_KEY, ax, smac, 0, PK, 0)) == 0, "access point key: %d", e);
		CHECK(authorise(sx, amac, 1) == 0 && authorise(ax, smac, 1) == 0, "authorised");

		step = "two radios: data";
		static u8 big[1486];
		for (int i = 0; i < 200; i++) {
			memset(big, i, sizeof big);
			int l = 46 + i * 7;
			raw_send(aw, i % 5 ? smac : bc, amac, ETH_T, big, l);
			e = arrives(wire, big, l, 1000);
			raw_send(wire, amac, smac, ETH_T, big, l);
			int e2 = arrives(aw, big, l, 1000);
			if (e != 1 || e2 != 1) { CHECK(0, "round %d frame %d of %d bytes: down %d up %d", round, i, l, e, e2); break; }
		}
		if (!round) {      /* an address is asked for and the answer kept */
			step = "two radios: arp";
			struct ifreq r = { 0 };
			struct sockaddr_in *in = (void *)&r.ifr_addr, to = { .sin_family = AF_INET, .sin_port = htons(9), .sin_addr.s_addr = htonl(0x0a4d0001) };
			int u = socket(AF_INET, SOCK_DGRAM, 0), as = raw_open(ax, 0x0806);
			strcpy(r.ifr_name, sname);
			in->sin_family = AF_INET; in->sin_addr.s_addr = htonl(0x0a4d0009);
			CHECK(ioctl(u, SIOCSIFADDR, &r) == 0, "address: %s", strerror(errno));
			in->sin_addr.s_addr = htonl(0xffffff00);
			CHECK(ioctl(u, SIOCSIFNETMASK, &r) == 0, "mask: %s", strerror(errno));
			sendto(u, "x", 1, 0, (void *)&to, sizeof to);
			u8 a[28] = { 0, 1, 8, 0, 6, 4, 0, 2 };
			memcpy(a + 8, amac, 6); memcpy(a + 14, "\x0a\x4d\0\x01", 4); memcpy(a + 18, smac, 6); memcpy(a + 24, "\x0a\x4d\0\x09", 4);
			CHECK(wait_in(as, 1000), "no ARP request");
			raw_send(as, smac, amac, 0x0806, a, 28);
			struct arpreq q = { 0 };
			memcpy(&q.arp_pa, &to, sizeof q.arp_pa);
			strcpy(q.arp_dev, sname);
			for (e = -1; e && q.arp_flags < 500; q.arp_flags++) { struct arpreq t = q; t.arp_flags = 0; usleep(1000); e = ioctl(u, SIOCGARP, &t); }
			CHECK(e == 0, "the ARP answer was not kept");
			in->sin_addr.s_addr = 0;
			ioctl(u, SIOCSIFADDR, &r);
			close(u); close(as);
		}
		step = "two radios: leave";
		if (round == 1) {
			begin(fam, 0, NL80211_CMD_DEL_STATION, ax); put(NL80211_ATTR_MAC, smac, 6);
			CHECK((e = talk()) == 0, "DEL_STATION: %d", e);
			raw_send(wire, amac, smac, ETH_T, "stranger", 8);
			CHECK(arrives(aw, "", 0, 60) == 0, "data from a removed station");
			n = hdr(f, 0xc0, smac, amac, amac); f[n] = 6; f[n + 1] = 0;
			ap_says(f, n + 2);
		} else {
			unsigned short why = 3;
			begin(fam, 0, NL80211_CMD_DEAUTHENTICATE, sx); put(NL80211_ATTR_MAC, amac, 6); put(NL80211_ATTR_REASON_CODE, &why, 2);
			CHECK((e = talk()) == 0, "DEAUTHENTICATE: %d", e);
			CHECK(ap_hears(0xc0, f) == 26, "the access point did not hear us leave");
			begin(fam, 0, NL80211_CMD_DEL_STATION, ax); put(NL80211_ATTR_MAC, smac, 6);
			CHECK((e = talk()) == 0, "DEL_STATION: %d", e);
		}
		CHECK(event(ev, NL80211_CMD_DEAUTHENTICATE, sx, 1000, &p, &len), "DEAUTHENTICATE event");
	}
	begin(fam, 0, NL80211_CMD_STOP_AP, ax);
	CHECK((e = talk()) == 0, "STOP_AP: %d", e);
	begin(fam, 0, NL80211_CMD_SET_INTERFACE, ax); put32(NL80211_ATTR_IFTYPE, NL80211_IFTYPE_STATION);
	CHECK((e = talk()) == 0, "SET_INTERFACE station: %d", e);
}

/* a DHCP server's way to a client without an address: SIOCSARP */
static void test_arp(void)
{
	step = "arp";
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct arpreq q = { .arp_flags = ATF_COM };
	struct sockaddr_in *in = (void *)&q.arp_pa;
	in->sin_family = AF_INET;
	in->sin_addr.s_addr = htonl(0x0a4d0037);
	strcpy(q.arp_dev, sname);
	CHECK(ioctl(s, SIOCGARP, &q) == -1 && errno == ENXIO, "SIOCGARP of nobody: %s", strerror(errno));
	CHECK(ioctl(s, SIOCSARP, &q) == -1 && errno == EINVAL, "SIOCSARP without a card's kind: %s", strerror(errno));
	q.arp_ha.sa_family = ARPHRD_ETHER;
	memcpy(q.arp_ha.sa_data, amac, 6);
	CHECK(ioctl(s, SIOCSARP, &q) == 0, "SIOCSARP: %s", strerror(errno));
	memset(&q.arp_ha, 0, sizeof q.arp_ha);
	CHECK(ioctl(s, SIOCGARP, &q) == 0 && !memcmp(q.arp_ha.sa_data, amac, 6) && q.arp_flags == ATF_COM, "SIOCGARP: %x", q.arp_flags);
	CHECK(ioctl(s, SIOCDARP, &q) == 0 && ioctl(s, SIOCDARP, &q) == -1 && errno == ENXIO, "SIOCDARP: %s", strerror(errno));
	close(s);
}

static int start_ap(int s, unsigned ifx)
{
	u8 b[512];
	int n = beacon(b, 1);
	begin(fam, 0, NL80211_CMD_SET_INTERFACE, ifx); put32(NL80211_ATTR_IFTYPE, NL80211_IFTYPE_AP);
	int e = talk_on(s);
	if (e) return e;
	begin(fam, 0, NL80211_CMD_START_AP, ifx);
	put(NL80211_ATTR_BEACON_HEAD, b, 56);
	put(NL80211_ATTR_BEACON_TAIL, b + 62, n - 62);
	put32(NL80211_ATTR_BEACON_INTERVAL, 20); put32(NL80211_ATTR_DTIM_PERIOD, 2);
	put(NL80211_ATTR_SSID, "lanes", 5); put32(NL80211_ATTR_WIPHY_FREQ, 2412); put(NL80211_ATTR_PRIVACY, NULL, 0);
	return talk_on(s);
}

/* the second radio goes to a namespace of its own and comes back when that ends, with
 * nothing of what it did there; neither do permanent neighbours stay in the ARP table */
static void test_namespace(void)
{
	step = "namespaces";
	int a[2], b[2], st = 0;
	char c = 0;
	if (pipe(a) || pipe(b)) { CHECK(0, "pipe"); return; }
	pid_t p = fork();
	if (!p) {
		close(a[0]); close(b[1]);
		if (unshare(CLONE_NEWNET)) _exit(2);
		int none = if_nametoindex(aname) == 0;
		if (write(a[1], "x", 1) != 1 || read(b[0], &c, 1) != 1) _exit(3);
		struct ifreq r = { 0 };
		strcpy(r.ifr_name, aname);
		int s = socket(AF_INET, SOCK_DGRAM, 0), here = !ioctl(s, SIOCGIFFLAGS, &r), up = r.ifr_flags & IFF_UP;
		r.ifr_flags |= IFF_UP;
		int set = !ioctl(s, SIOCSIFFLAGS, &r);
		if (!(none && here && !up && set)) _exit(1);
		int g = socket(AF_NETLINK, SOCK_RAW, NETLINK_GENERIC);
		if (start_ap(g, if_nametoindex(aname))) _exit(4);
		struct arpreq q = { .arp_flags = ATF_COM | ATF_PERM };
		q.arp_pa.sa_family = AF_INET; q.arp_ha.sa_family = ARPHRD_ETHER;
		strcpy(q.arp_dev, aname);
		for (unsigned i = 1; i <= 64; i++) {
			((struct sockaddr_in *)&q.arp_pa)->sin_addr.s_addr = htonl(0x0a630000 + i);
			if (ioctl(s, SIOCSARP, &q)) _exit(5);
		}
		_exit(0);
	}
	close(a[1]); close(b[0]);
	if (read(a[0], &c, 1) != 1) CHECK(0, "no child");
	begin(fam, 0, NL80211_CMD_SET_WIPHY_NETNS, ax);
	put32(NL80211_ATTR_PID, (unsigned)p);
	int e = talk();
	CHECK(e == 0, "SET_WIPHY_NETNS: %d", e);
	CHECK(if_nametoindex(aname) == 0, "%s is still here", aname);
	if (write(b[1], "x", 1) != 1) CHECK(0, "pipe");
	waitpid(p, &st, 0);
	CHECK(st == 0, "in the namespace: %x", st);
	unsigned i = 0;
	for (int k = 0; k < 20000 && !(i = if_nametoindex(aname)); k++) usleep(100);   /* up again at once */
	CHECK(i, "%s did not come back", aname);
	ax = i;
	struct ifreq r = { 0 };
	strcpy(r.ifr_name, aname);
	r.ifr_flags = IFF_UP;
	CHECK(ioctl(wire, SIOCSIFFLAGS, &r) == 0, "up again");
	e = start_ap(fd, ax);
	CHECK(e == 0, "START_AP after the namespace: %d, the old one goes on", e);
	begin(fam, 0, NL80211_CMD_STOP_AP, ax);
	CHECK((e = talk()) == 0, "STOP_AP: %d", e);
}

/* ── setting up ── */
static int grp_scan, grp_mlme;
static unsigned family(const char *name)
{
	unsigned id = 0;
	begin(GENL_ID_CTRL, 0, CTRL_CMD_GETFAMILY, 0);
	put(CTRL_ATTR_FAMILY_NAME, name, (int)strlen(name) + 1);
	if (talk() || !rep) return 0;
	struct nlattr *a = attr(rep, replen, CTRL_ATTR_FAMILY_ID), *g = attr(rep, replen, CTRL_ATTR_MCAST_GROUPS);
	if (a) id = *(unsigned short *)ADATA(a);
	if (g && !strcmp(name, "nl80211"))
		for (char *x = ADATA(g); x < (char *)g + g->nla_len; x += NLA_ALIGN(((struct nlattr *)x)->nla_len)) {
			struct nlattr *nm = attr(ADATA(x), ALEN((struct nlattr *)x), CTRL_ATTR_MCAST_GRP_NAME), *gi = attr(ADATA(x), ALEN((struct nlattr *)x), CTRL_ATTR_MCAST_GRP_ID);
			if (nm && gi && !strcmp(ADATA(nm), "scan")) grp_scan = *(int *)ADATA(gi);
			if (nm && gi && !strcmp(ADATA(nm), "mlme")) grp_mlme = *(int *)ADATA(gi);
		}
	return id;
}
static unsigned radio(int phy, char *name)
{
	begin(fam, 0, NL80211_CMD_GET_INTERFACE, 0);
	put32(NL80211_ATTR_WIPHY, (unsigned)phy);
	if (talk() || !rep) return 0;
	struct nlattr *n = attr(rep, replen, NL80211_ATTR_IFNAME), *i = attr(rep, replen, NL80211_ATTR_IFINDEX), *m = attr(rep, replen, NL80211_ATTR_MAC);
	if (!n || !i || !m) return 0;
	snprintf(name, 16, "%s", (char *)ADATA(n));
	if (!phy) memcpy(smac, ADATA(m), 6);
	return *(unsigned *)ADATA(i);
}
static void on_alarm(int s) { (void)s; printf("FAIL stuck in: %s\nFAILED\n", step); _exit(1); }

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	signal(SIGALRM, on_alarm);
	alarm(100);
	sb_init();
	fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
	ev = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
	if (fd < 0 || ev < 0 || !(fam = family("nl80211")) || !(simfam = family("MAC80211_HWSIM"))) { puts("no radio"); puts("OK"); return 0; }
	sx = radio(0, sname);
	ax = radio(1, aname);
	CHECK(sx && ax, "two radios wanted");
	if (!sx || !ax) { puts("FAILED"); return 1; }
	setsockopt(ev, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, &grp_scan, 4);
	setsockopt(ev, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, &grp_mlme, 4);
	air = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
	int big = 4 << 20;
	setsockopt(air, SOL_SOCKET, SO_RCVBUFFORCE, &big, sizeof big);
	setsockopt(ev, SOL_SOCKET, SO_RCVBUFFORCE, &big, sizeof big);
	wire = raw_open(sx, ETH_T);
	pae = raw_open(sx, 0x888e);
	begin(simfam, 0, 1, 0);
	int e = talk_on(air);
	CHECK(e == 0, "REGISTER with the simulator: %d", e);
	if (!e) {
		test_open();
		printf("open: %d\n", fails);
		test_secure();
		printf("secure: %d\n", fails);
		test_timeout_and_noise();
		printf("noise: %d\n", fails);
	}
	close(air);
	test_two_radios(grp_mlme);
	test_arp();
	test_namespace();
	if (ax) test_two_radios(grp_mlme);
	if (fails) { printf("FAILED %d\n", fails); return 1; }
	puts("OK");
	return 0;
}
