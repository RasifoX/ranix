/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The kernel's fe80::/64 route on a device, as NetworkManager meets it when
 * it runs IPv6 itself. Linux: fe80::/64 (metric 256, proto kernel) is the
 * prefix route of the device's own link-local address. NetworkManager sets
 * the address generation mode to none and turns IPv6 off and on: the kernel
 * makes no link-local address then, and no fe80::/64 route either, so after
 * NetworkManager deleted the kernel's route it does not come back (it adds
 * its own, metric 1024). With the mode back to eui64, off and on brings both
 * back; deleting the kernel's link-local address takes its route along. Run
 * as root on a device other than lo (on Linux in a network namespace with a
 * dummy device up). Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static int wr(const char *dev, const char *name, long v)
{
	char p[128], b[32];
	snprintf(p, sizeof p, "/proc/sys/net/ipv6/conf/%s/%s", dev, name);
	int n = snprintf(b, sizeof(b), "%ld\n", v);
	int fd = open(p, O_WRONLY);
	if (fd < 0) return -errno;
	int r = (int)write(fd, b, (size_t)n);
	close(fd);
	return r == n ? 0 : -1;
}

static int nl_ack(void *req, size_t len)
{
	int s = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (s < 0) return -errno;
	if (send(s, req, len, 0) < 0) { int e = errno; close(s); return -e; }
	char buf[1024];
	ssize_t n = recv(s, buf, sizeof buf, 0);
	close(s);
	if (n < (ssize_t)NLMSG_LENGTH(sizeof(struct nlmsgerr))) return -EIO;
	struct nlmsghdr *h = (struct nlmsghdr *)buf;
	if (h->nlmsg_type != NLMSG_ERROR) return -EIO;
	return ((struct nlmsgerr *)NLMSG_DATA(h))->error;
}

/* IFLA_AF_SPEC { AF_INET6 { IFLA_INET6_ADDR_GEN_MODE } }, as NetworkManager sends it */
static int set_gen_mode(int ifindex, unsigned char mode)
{
	struct { struct nlmsghdr h; struct ifinfomsg m; char attrs[64]; } req;
	memset(&req, 0, sizeof(req));
	req.h.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifinfomsg));
	req.h.nlmsg_type = RTM_NEWLINK;
	req.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	req.m.ifi_family = AF_UNSPEC;
	req.m.ifi_index = ifindex;
	struct { struct rtattr spec; struct rtattr fam; struct rtattr gen; unsigned char v[4]; } n;
	memset(&n, 0, sizeof n);
	n.gen.rta_type = IFLA_INET6_ADDR_GEN_MODE; n.gen.rta_len = RTA_LENGTH(1); n.v[0] = mode;
	n.fam.rta_type = AF_INET6 | NLA_F_NESTED; n.fam.rta_len = RTA_LENGTH(sizeof(struct rtattr) + 4);
	n.spec.rta_type = IFLA_AF_SPEC | NLA_F_NESTED; n.spec.rta_len = (unsigned short)sizeof n;
	memcpy((char *)&req.h + req.h.nlmsg_len, &n, sizeof n);
	req.h.nlmsg_len += sizeof n;
	return nl_ack(&req, req.h.nlmsg_len);
}

static int del_addr6(int ifindex, const struct in6_addr *a, int plen)
{
	struct { struct nlmsghdr h; struct ifaddrmsg m; char attrs[64]; } req;
	memset(&req, 0, sizeof(req));
	req.h.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifaddrmsg));
	req.h.nlmsg_type = RTM_DELADDR;
	req.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	req.m.ifa_family = AF_INET6;
	req.m.ifa_prefixlen = (unsigned char)plen;
	req.m.ifa_index = (unsigned)ifindex;
	struct rtattr *ra = (struct rtattr *)((char *)&req.h + NLMSG_ALIGN(req.h.nlmsg_len));
	ra->rta_type = IFA_LOCAL;
	ra->rta_len = RTA_LENGTH(16);
	memcpy(RTA_DATA(ra), a, 16);
	req.h.nlmsg_len = NLMSG_ALIGN(req.h.nlmsg_len) + RTA_ALIGN(ra->rta_len);
	return nl_ack(&req, req.h.nlmsg_len);
}

/* is fe80::/64 metric 256 on oif in the main table? */
static int kernel_ll_route(int oif)
{
	struct { struct nlmsghdr h; struct rtmsg r; } req;
	memset(&req, 0, sizeof(req));
	req.h.nlmsg_len = sizeof(req);
	req.h.nlmsg_type = RTM_GETROUTE;
	req.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	req.r.rtm_family = AF_INET6;
	int s = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (s < 0 || send(s, &req, sizeof req, 0) < 0) return 0;
	static char buf[65536];
	const unsigned char fe80[16] = { 0xfe, 0x80 };
	int found = 0, done = 0;
	while (!done) {
		ssize_t n = recv(s, buf, sizeof buf, 0);
		if (n <= 0) break;
		for (struct nlmsghdr *h = (struct nlmsghdr *)buf; NLMSG_OK(h, (unsigned)n); h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_type == NLMSG_DONE || h->nlmsg_type == NLMSG_ERROR) { done = 1; break; }
			if (h->nlmsg_type != RTM_NEWROUTE) continue;
			struct rtmsg *r = NLMSG_DATA(h);
			if (r->rtm_family != AF_INET6 || r->rtm_dst_len != 64) continue;
			unsigned char d[16] = { 0 };
			int o = 0, table = r->rtm_table;
			unsigned m = 0;
			int len = (int)RTM_PAYLOAD(h);
			for (struct rtattr *a = RTM_RTA(r); RTA_OK(a, len); a = RTA_NEXT(a, len)) {
				if (a->rta_type == RTA_DST) memcpy(d, RTA_DATA(a), 16);
				if (a->rta_type == RTA_OIF) memcpy(&o, RTA_DATA(a), 4);
				if (a->rta_type == RTA_PRIORITY) memcpy(&m, RTA_DATA(a), 4);
				if (a->rta_type == RTA_TABLE) memcpy(&table, RTA_DATA(a), 4);
			}
			if (table == RT_TABLE_MAIN && o == oif && m == 256 && !memcmp(d, fe80, 16)) found = 1;
		}
	}
	close(s);
	return found;
}

/* the device's link-local address in *a; 1 when it has one */
static int ll_addr(const char *dev, struct in6_addr *a)
{
	struct ifaddrs *l, *p;
	int got = 0;
	if (getifaddrs(&l)) return 0;
	for (p = l; p; p = p->ifa_next) {
		if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET6 || strcmp(p->ifa_name, dev)) continue;
		struct in6_addr x = ((struct sockaddr_in6 *)p->ifa_addr)->sin6_addr;
		if (IN6_IS_ADDR_LINKLOCAL(&x)) { *a = x; got = 1; }
	}
	freeifaddrs(l);
	return got;
}

/* wait up to 3 s for the kernel's fe80::/64 on oif to be (want 1) or not be */
static int settle(int oif, int want)
{
	for (int i = 0; i < 30; i++) {
		if (kernel_ll_route(oif) == want) return 1;
		usleep(100000);
	}
	return 0;
}

static void off_on(const char *dev)
{
	wr(dev, "disable_ipv6", 1);
	wr(dev, "disable_ipv6", 0);
}

int main(void)
{
	char name[IF_NAMESIZE] = "";
	struct if_nameindex *l = if_nameindex();
	for (struct if_nameindex *q = l; q && q->if_index; q++)
		if (strcmp(q->if_name, "lo")) { strcpy(name, q->if_name); break; }
	if_freenameindex(l);
	if (!name[0]) { printf("FAIL no device but lo\nFAIL\n"); return 1; }
	int x = (int)if_nametoindex(name);
	printf("on %s (ifindex %d)\n", name, x);

	CHECK(settle(x, 1), "%s has the kernel's fe80::/64 metric 256", name);

	/* NetworkManager's: mode none, IPv6 off and on */
	CHECK(set_gen_mode(x, 1) == 0, "address generation mode none");
	off_on(name);
	usleep(500000);
	CHECK(settle(x, 0), "after mode none and off and on there is no kernel fe80::/64");
	struct in6_addr a;
	CHECK(!ll_addr(name, &a), "and no kernel link-local address");

	/* eui64 again: both come back */
	CHECK(set_gen_mode(x, 0) == 0, "address generation mode eui64");
	off_on(name);
	CHECK(settle(x, 1), "with eui64, off and on bring fe80::/64 back");
	int have = 0;
	for (int i = 0; i < 30 && !(have = ll_addr(name, &a)); i++) usleep(100000);
	CHECK(have, "and the link-local address");

	/* deleting the kernel's link-local address takes its route along */
	if (have) {
		CHECK(del_addr6(x, &a, 64) == 0, "delete the kernel's link-local address");
		CHECK(settle(x, 0), "its fe80::/64 goes with it");
		off_on(name);
		CHECK(settle(x, 1), "off and on bring it back");
	}
	printf(fails ? "FAIL\n" : "OK\n");
	return fails ? 1 : 0;
}
