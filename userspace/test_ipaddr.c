/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Addresses and routes set by hand, as `ip addr add|del` (rtnetlink) and
 * `route add|del` (SIOCADDRT/SIOCDELRT) do, on the device named by argv[1]
 * (an address it has is put back at the end, statically). Linux answers:
 * EEXIST for an address or route already there, ESRCH for a route that is not,
 * EADDRNOTAVAIL for an address the device does not have, and SIOCGIFADDR says
 * EADDRNOTAVAIL once the address is gone. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <net/route.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static const char *dev;
static int ifindex;

/* One RTM_NEWADDR/RTM_DELADDR; the kernel's answer as -errno, 0 for success. */
static int nl_addr(int type, int flags, const char *ip, int prefix)
{
	struct { struct nlmsghdr h; struct ifaddrmsg a; char attrs[64]; } req;
	memset(&req, 0, sizeof(req));
	req.h.nlmsg_type = (unsigned short)type;
	req.h.nlmsg_flags = (unsigned short)(NLM_F_REQUEST | NLM_F_ACK | flags);
	req.h.nlmsg_seq = 1;
	req.a.ifa_family = AF_INET;
	req.a.ifa_prefixlen = (unsigned char)prefix;
	req.a.ifa_index = (unsigned)ifindex;
	struct rtattr *ra = (struct rtattr *)req.attrs;
	int len = NLMSG_LENGTH(sizeof(struct ifaddrmsg));
	for (int t = IFA_LOCAL; t >= IFA_ADDRESS; t--) {
		ra->rta_type = (unsigned short)t;
		ra->rta_len = RTA_LENGTH(4);
		inet_pton(AF_INET, ip, RTA_DATA(ra));
		len += RTA_ALIGN(ra->rta_len);
		ra = (struct rtattr *)((char *)ra + RTA_ALIGN(ra->rta_len));
	}
	req.h.nlmsg_len = (unsigned)len;
	int s = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (s < 0) return -errno;
	if (send(s, &req, (size_t)len, 0) < 0) { int e = errno; close(s); return -e; }
	char buf[512];
	ssize_t n = recv(s, buf, sizeof buf, 0);
	close(s);
	if (n < (ssize_t)NLMSG_LENGTH(sizeof(struct nlmsgerr))) return -EIO;
	struct nlmsghdr *h = (struct nlmsghdr *)buf;
	if (h->nlmsg_type != NLMSG_ERROR) return -EIO;
	return ((struct nlmsgerr *)NLMSG_DATA(h))->error;
}

static int if_get(unsigned long req, char *out)
{
	struct ifreq r;
	memset(&r, 0, sizeof r);
	snprintf(r.ifr_name, sizeof r.ifr_name, "%s", dev);
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	int rc = ioctl(s, req, &r) == 0 ? 0 : -errno;
	close(s);
	if (!rc && out) inet_ntop(AF_INET, &((struct sockaddr_in *)&r.ifr_addr)->sin_addr, out, 16);
	return rc;
}

static int if_up(void)
{
	struct ifreq r;
	memset(&r, 0, sizeof r);
	snprintf(r.ifr_name, sizeof r.ifr_name, "%s", dev);
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	int rc = ioctl(s, SIOCGIFFLAGS, &r);
	r.ifr_flags |= IFF_UP;
	if (!rc) rc = ioctl(s, SIOCSIFFLAGS, &r);
	close(s);
	return rc;
}

static void put_sin(struct sockaddr *sa, const char *ip)
{
	struct sockaddr_in *a = (struct sockaddr_in *)sa;
	memset(a, 0, sizeof *a);
	a->sin_family = AF_INET;
	inet_pton(AF_INET, ip, &a->sin_addr);
}

static int rt(unsigned long req, const char *dst, const char *mask, const char *gw)
{
	struct rtentry e;
	memset(&e, 0, sizeof e);
	put_sin(&e.rt_dst, dst);
	put_sin(&e.rt_genmask, mask);
	e.rt_flags = RTF_UP;
	if (gw) { put_sin(&e.rt_gateway, gw); e.rt_flags |= RTF_GATEWAY; }
	e.rt_dev = (char *)dev;
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	int rc = ioctl(s, req, &e) == 0 ? 0 : -errno;
	close(s);
	return rc;
}

/* /proc/net/route has a line for dev with this destination (and gateway) */
static int has_route(const char *dst, const char *gw)
{
	struct in_addr d, g = { 0 };
	inet_pton(AF_INET, dst, &d);
	if (gw) inet_pton(AF_INET, gw, &g);
	char want[64], line[256];
	snprintf(want, sizeof want, "%s\t%08X\t%08X", dev, d.s_addr, g.s_addr);
	FILE *f = fopen("/proc/net/route", "r");
	int found = 0;
	while (f && fgets(line, sizeof line, f)) if (!strncmp(line, want, strlen(want))) found = 1;
	if (f) fclose(f);
	return found;
}

int main(int argc, char **argv)
{
	dev = argc > 1 ? argv[1] : "dummy0";
	ifindex = (int)if_nametoindex(dev);
	if (!ifindex) { printf("FAIL no device %s\n", dev); puts("FAIL"); return 1; }
	CHECK(if_up() == 0, "bring %s up: %s", dev, strerror(errno));
	char a[16] = "", orig[16] = "", omask[16] = "";
	int had = if_get(SIOCGIFADDR, orig) == 0 && if_get(SIOCGIFNETMASK, omask) == 0;
	int oprefix = 0;
	if (had) { struct in_addr m; inet_pton(AF_INET, omask, &m); oprefix = __builtin_popcount(m.s_addr); }

	/* a device with an address (a DHCP lease) gives it up first: Linux would
	 * keep both, Ranix holds one IPv4 address per device */
	int rc = had ? nl_addr(RTM_DELADDR, 0, orig, oprefix) : 0;
	CHECK(rc == 0, "ip addr del %s/%d: %s", orig, oprefix, strerror(-rc));
	rc = nl_addr(RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL, "10.77.0.5", 24);
	CHECK(rc == 0, "ip addr add 10.77.0.5/24: %s", strerror(-rc));
	CHECK(if_get(SIOCGIFADDR, a) == 0 && !strcmp(a, "10.77.0.5"), "SIOCGIFADDR says %s", a);
	CHECK(if_get(SIOCGIFNETMASK, a) == 0 && !strcmp(a, "255.255.255.0"), "SIOCGIFNETMASK says %s", a);
	CHECK(has_route("10.77.0.0", NULL), "no connected route 10.77.0.0 in /proc/net/route");
	rc = nl_addr(RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL, "10.77.0.5", 24);
	CHECK(rc == -EEXIST, "the same address again: %d, want EEXIST", rc);

	rc = rt(SIOCADDRT, "10.88.0.0", "255.255.0.0", "10.77.0.1");
	CHECK(rc == 0, "route add 10.88.0.0/16 gw 10.77.0.1: %s", strerror(-rc));
	CHECK(has_route("10.88.0.0", "10.77.0.1"), "no 10.88.0.0 via 10.77.0.1 in /proc/net/route");
	rc = rt(SIOCADDRT, "10.88.0.0", "255.255.0.0", "10.77.0.1");
	CHECK(rc == -EEXIST, "the same route again: %d, want EEXIST", rc);
	rc = rt(SIOCADDRT, "10.99.0.0", "255.255.0.0", "10.200.0.1");
	CHECK(rc == -ENETUNREACH, "a gateway on no link: %d, want ENETUNREACH", rc);
	rc = rt(SIOCDELRT, "10.88.0.0", "255.255.0.0", "10.77.0.1");
	CHECK(rc == 0, "route del: %s", strerror(-rc));
	CHECK(!has_route("10.88.0.0", "10.77.0.1"), "10.88.0.0 still in /proc/net/route");
	rc = rt(SIOCDELRT, "10.88.0.0", "255.255.0.0", "10.77.0.1");
	CHECK(rc == -ESRCH, "deleting it again: %d, want ESRCH", rc);

	rc = nl_addr(RTM_DELADDR, 0, "10.77.0.9", 24);
	CHECK(rc == -EADDRNOTAVAIL, "ip addr del of an address it lacks: %d, want EADDRNOTAVAIL", rc);
	rc = nl_addr(RTM_DELADDR, 0, "10.77.0.5", 24);
	CHECK(rc == 0, "ip addr del 10.77.0.5/24: %s", strerror(-rc));
	rc = if_get(SIOCGIFADDR, a);
	CHECK(rc == -EADDRNOTAVAIL, "SIOCGIFADDR with no address: %d, want EADDRNOTAVAIL", rc);
	CHECK(!has_route("10.77.0.0", NULL), "connected route 10.77.0.0 outlived its address");
	sleep(2);   /* an address root removed stays removed: no DHCP brings one back */
	rc = if_get(SIOCGIFADDR, a);
	CHECK(rc == -EADDRNOTAVAIL, "2 s after ip addr del: %d (%s), want EADDRNOTAVAIL", rc, rc ? "" : a);

	if (had) {
		rc = nl_addr(RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL, orig, oprefix);
		CHECK(rc == 0, "put %s/%d back: %s", orig, oprefix, strerror(-rc));
	}

	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
