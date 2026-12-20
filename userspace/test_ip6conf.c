/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /proc/sys/net/ipv6/conf, as Linux's addrconf sysctls, and the kernel's own
 * link-local, which NetworkManager deletes when it makes its own. Linux: conf
 * holds all, default and one directory per device of the reader's network
 * namespace, each with accept_ra, disable_ipv6, forwarding, hop_limit and
 * use_tempaddr; default/use_tempaddr is readable (NM falls back on it for
 * ipv6.ip6-privacy and asserted on Ranix without it); hop_limit takes 1 to
 * 255 and is the hop limit of unicast packets sent; disable_ipv6 1 takes the
 * device's IPv6 addresses away (lo's ::1 included: nothing reaches it) and 0 brings its
 * link-local (and lo's ::1) back, unless its address generation mode is none;
 * RTM_DELADDR of the kernel's link-local succeeds; accept_ra 0 stops the
 * kernel learning an address from Router Advertisements (checked on eth0
 * when it had one from them); a user without CAP_NET_ADMIN cannot write.
 * Runs in a new network namespace for lo, and on the first other device with
 * a link-local (eth0 here; a dummy device on Linux) for the rest, restoring
 * it. Run as root. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

#define C "/proc/sys/net/ipv6/conf/"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf(" (errno %d)\n", errno); fails++; } } while (0)

static long rd(const char *dev, const char *name)
{
	char p[128], b[32] = {0};
	snprintf(p, sizeof p, C "%s/%s", dev, name);
	int fd = open(p, O_RDONLY);
	if (fd < 0) return -99999;
	int n = (int)read(fd, b, sizeof(b) - 1);
	close(fd);
	return n > 0 ? strtol(b, NULL, 10) : -99999;
}

/* 0, or -errno of the open or the write */
static int wr(const char *dev, const char *name, long v)
{
	char p[128], b[32];
	snprintf(p, sizeof p, C "%s/%s", dev, name);
	int n = snprintf(b, sizeof(b), "%ld\n", v);
	int fd = open(p, O_WRONLY);
	if (fd < 0) return -errno;
	int r = (int)write(fd, b, (size_t)n);
	int e = errno;
	close(fd);
	return r == n ? 0 : -e;
}

/* does /proc/net/if_inet6 list an address of dev; scope 0x20 link, 0x00 global */
static int has_addr(const char *dev, int scope, char *hex_out)
{
	FILE *f = fopen("/proc/net/if_inet6", "r");
	if (!f) return 0;
	char a[64], name[32];
	unsigned idx, plen, sc, fl;
	int found = 0;
	while (fscanf(f, "%63s %x %x %x %x %31s", a, &idx, &plen, &sc, &fl, name) == 6)
		if (!strcmp(name, dev) && (int)sc == scope) { found = 1; if (hex_out) strcpy(hex_out, a); break; }
	fclose(f);
	return found;
}

static void hex_to_in6(const char *hex, struct in6_addr *a)
{
	for (int i = 0; i < 16; i++) { unsigned v; sscanf(hex + 2 * i, "%2x", &v); a->s6_addr[i] = (unsigned char)v; }
}

static void put_attr(struct nlmsghdr *h, int type, const void *data, int len)
{
	struct rtattr *ra = (struct rtattr *)((char *)h + NLMSG_ALIGN(h->nlmsg_len));
	ra->rta_type = (unsigned short)type;
	ra->rta_len = (unsigned short)RTA_LENGTH(len);
	memcpy(RTA_DATA(ra), data, (size_t)len);
	h->nlmsg_len = NLMSG_ALIGN(h->nlmsg_len) + RTA_ALIGN(ra->rta_len);
}

static int nl_ack(void *req, unsigned len)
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
	put_attr(&req.h, IFA_LOCAL, a, 16);
	return nl_ack(&req, req.h.nlmsg_len);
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

static void link_up(const char *dev)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct ifreq r;
	memset(&r, 0, sizeof r);
	strncpy(r.ifr_name, dev, IFNAMSIZ - 1);
	if (ioctl(s, SIOCGIFFLAGS, &r) == 0) { r.ifr_flags |= IFF_UP; ioctl(s, SIOCSIFFLAGS, &r); }
	close(s);
}

/* one datagram to [::1]:47124: 0 delivered, -errno of the send, or -ETIMEDOUT */
static int udp_to_lo(void)
{
	int r = socket(AF_INET6, SOCK_DGRAM, 0), s = socket(AF_INET6, SOCK_DGRAM, 0);
	struct sockaddr_in6 a = { .sin6_family = AF_INET6, .sin6_port = htons(47124) };
	bind(r, (struct sockaddr *)&a, sizeof a);
	a.sin6_addr = in6addr_loopback;
	struct timeval tv = { 1, 0 };
	setsockopt(r, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	int ret = sendto(s, "x", 1, 0, (struct sockaddr *)&a, sizeof a) == 1 ? 0 : -errno;
	char b[4];
	if (!ret && recv(r, b, sizeof b, 0) != 1) ret = -ETIMEDOUT;
	close(r);
	close(s);
	return ret;
}

/* the hop limit of one UDP datagram to ::1, as a packet socket on lo sees it; -1 none */
static int hops_to_lo(void)
{
	int ps = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_IPV6));
	if (ps < 0) return -1;
	struct sockaddr_ll ll = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_IPV6),
	                          .sll_ifindex = (int)if_nametoindex("lo") };
	bind(ps, (struct sockaddr *)&ll, sizeof ll);
	struct timeval tv = { 2, 0 };
	setsockopt(ps, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	int us = socket(AF_INET6, SOCK_DGRAM, 0);
	struct sockaddr_in6 d = { .sin6_family = AF_INET6, .sin6_port = htons(47123) };
	d.sin6_addr = in6addr_loopback;
	sendto(us, "hop", 3, 0, (struct sockaddr *)&d, sizeof d);
	close(us);
	unsigned char b[2048];
	int hops = -1;
	for (int i = 0; i < 8 && hops < 0; i++) {
		ssize_t n = recv(ps, b, sizeof b, 0);
		if (n < 0) break;
		/* ethernet header, then IPv6: next header 17 (UDP), port 47123 */
		if (n >= 14 + 40 + 8 && b[14 + 6] == 17 && b[14 + 40 + 2] == (47123 >> 8) && b[14 + 40 + 3] == (47123 & 0xff))
			hops = b[14 + 7];
	}
	close(ps);
	return hops;
}

static int wait_addr(const char *dev, int scope, int want, int secs)
{
	for (int i = 0; i < secs * 4; i++) {
		if (has_addr(dev, scope, NULL) == want) return 1;
		usleep(250000);
	}
	return has_addr(dev, scope, NULL) == want;
}

/* in a new network namespace: lo */
static void lo_part(void)
{
	link_up("lo");
	static const char *const files[5] = { "accept_ra", "disable_ipv6", "forwarding", "hop_limit", "use_tempaddr" };
	int seen = 0;
	DIR *d = opendir(C);
	struct dirent *e;
	while (d && (e = readdir(d)))
		if (!strcmp(e->d_name, "all") || !strcmp(e->d_name, "default") || !strcmp(e->d_name, "lo")) seen++;
	if (d) closedir(d);
	CHECK(seen == 3, "conf lists all, default and lo (%d)", seen);
	for (int i = 0; i < 5; i++) {
		CHECK(rd("all", files[i]) != -99999, "all/%s reads", files[i]);
		CHECK(rd("default", files[i]) != -99999, "default/%s reads", files[i]);
		CHECK(rd("lo", files[i]) != -99999, "lo/%s reads", files[i]);
	}
	long t = rd("default", "use_tempaddr");
	CHECK(t >= -1 && t <= 2, "default/use_tempaddr is a privacy mode (%ld)", t);
	CHECK(rd("lo", "disable_ipv6") == 0 && rd("lo", "forwarding") == 0, "lo: IPv6 on, not forwarding");
	CHECK(rd("lo", "hop_limit") == 64, "lo/hop_limit is 64 (%ld)", rd("lo", "hop_limit"));
	CHECK(wr("lo", "forwarding", 0) == 0, "forwarding takes 0");
	CHECK(wr("lo", "use_tempaddr", -1) == 0 && rd("lo", "use_tempaddr") == -1, "use_tempaddr takes -1");

	/* hop_limit: 1..255, and what unicast leaves with */
	CHECK(wr("lo", "hop_limit", 0) == -EINVAL, "hop_limit 0 is EINVAL");
	CHECK(wr("lo", "hop_limit", 256) == -EINVAL, "hop_limit 256 is EINVAL");
	CHECK(wr("lo", "hop_limit", 33) == 0 && rd("lo", "hop_limit") == 33, "hop_limit takes 33");
	int h = hops_to_lo();
	CHECK(h == 33, "a datagram to ::1 leaves with hop limit 33 (%d)", h);
	wr("lo", "hop_limit", 64);
	h = hops_to_lo();
	CHECK(h == 64, "and with 64 again (%d)", h);

	/* disable_ipv6 on lo: ::1 goes, then comes back */
	CHECK(udp_to_lo() == 0, "a datagram reaches ::1");
	CHECK(wr("lo", "disable_ipv6", 1) == 0 && rd("lo", "disable_ipv6") == 1, "lo/disable_ipv6 takes 1");
	CHECK(udp_to_lo() < 0, "nothing reaches ::1 with IPv6 off");
	CHECK(!has_addr("lo", 0x10, NULL), "if_inet6 lists no ::1");
	CHECK(wr("lo", "disable_ipv6", 0) == 0, "lo/disable_ipv6 takes 0");
	CHECK(wait_addr("lo", 0x10, 1, 3), "::1 is back");
	CHECK(udp_to_lo() == 0, "a datagram reaches ::1 again");

	/* all/disable_ipv6 sets the default too */
	CHECK(wr("all", "disable_ipv6", 1) == 0 && rd("default", "disable_ipv6") == 1 && rd("lo", "disable_ipv6") == 1,
	      "all/disable_ipv6 sets default and lo");
	wr("all", "disable_ipv6", 0);
	CHECK(rd("default", "disable_ipv6") == 0 && rd("lo", "disable_ipv6") == 0 && wait_addr("lo", 0x10, 1, 3),
	      "and back");

	pid_t c = fork();
	if (c == 0) {
		if (setgid(65534) || setuid(65534)) _exit(2);
		int r = wr("lo", "hop_limit", 7);
		_exit(r == -EACCES || r == -EPERM ? 0 : 1);
	}
	int st = 0;
	waitpid(c, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "a user cannot write it");
	CHECK(rd("lo", "hop_limit") == 64, "its value is unchanged");
}

/* the first device other than lo with a link-local */
static int dev_part(void)
{
	FILE *f = fopen("/proc/net/if_inet6", "r");
	if (!f) return 0;
	char a[64], dev[32] = "";
	unsigned idx, plen, sc, fl;
	while (fscanf(f, "%63s %x %x %x %x %31s", a, &idx, &plen, &sc, &fl, dev) == 6)
		if (strcmp(dev, "lo") && sc == 0x20) break;
		else dev[0] = 0;
	fclose(f);
	if (!dev[0]) { printf("skip: no device with a link-local\n"); return 0; }
	int ifx = (int)if_nametoindex(dev);
	char hex[40];
	has_addr(dev, 0x20, hex);
	struct in6_addr llad;
	hex_to_in6(hex, &llad);
	int had_global = wait_addr(dev, 0x00, 1, 10);   /* the boot's SLAAC may still be under way */
	printf("on %s (ifindex %d)%s\n", dev, ifx, had_global ? ", with a global address" : "");

	/* the kernel's link-local can be deleted; disable_ipv6 1 then 0 brings it back */
	CHECK(del_addr6(ifx, &llad, 64) == 0, "RTM_DELADDR of the kernel's link-local");
	CHECK(!has_addr(dev, 0x20, NULL), "the link-local is gone");
	CHECK(del_addr6(ifx, &llad, 64) == -EADDRNOTAVAIL, "deleting it again is EADDRNOTAVAIL");
	CHECK(wr(dev, "disable_ipv6", 1) == 0 && wr(dev, "disable_ipv6", 0) == 0, "disable_ipv6 1 then 0");
	CHECK(wait_addr(dev, 0x20, 1, 3), "the link-local is back");

	/* off: every address goes; with generation mode none, the link-local stays away */
	CHECK(set_gen_mode(ifx, 1) == 0, "address generation mode none");
	CHECK(wr(dev, "disable_ipv6", 1) == 0, "disable_ipv6 1");
	CHECK(!has_addr(dev, 0x20, NULL) && !has_addr(dev, 0x00, NULL), "no IPv6 address with IPv6 off");
	CHECK(wr(dev, "disable_ipv6", 0) == 0, "disable_ipv6 0");
	usleep(500000);
	CHECK(!has_addr(dev, 0x20, NULL), "no link-local with generation mode none");
	CHECK(set_gen_mode(ifx, 0) == 0, "address generation mode eui64");
	wr(dev, "disable_ipv6", 1);
	wr(dev, "disable_ipv6", 0);
	CHECK(wait_addr(dev, 0x20, 1, 3), "the link-local is back with eui64");
	char hex2[40] = "";
	has_addr(dev, 0x20, hex2);
	CHECK(!strcmp(hex, hex2), "the same one (%s, %s)", hex, hex2);

	if (!had_global) { printf("skip: no address from Router Advertisements on %s\n", dev); return 1; }
	/* accept_ra 0: what the routers advertise makes no address; 1: it does again */
	CHECK(wr(dev, "accept_ra", 0) == 0, "accept_ra 0");
	wr(dev, "disable_ipv6", 1);
	wr(dev, "disable_ipv6", 0);
	sleep(4);
	CHECK(!has_addr(dev, 0x00, NULL), "no global address with accept_ra 0");
	CHECK(wr(dev, "accept_ra", 1) == 0, "accept_ra 1");
	wr(dev, "disable_ipv6", 1);
	wr(dev, "disable_ipv6", 0);
	CHECK(wait_addr(dev, 0x00, 1, 8), "the global address is back with accept_ra 1");
	return 1;
}

int main(void)
{
	pid_t c = fork();
	if (c == 0) {
		if (unshare(CLONE_NEWNET)) { printf("FAIL unshare (errno %d)\n", errno); _exit(1); }
		lo_part();
		fflush(stdout);
		_exit(fails ? 1 : 0);
	}
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) fails++;
	dev_part();
	printf(fails ? "FAIL\n" : "OK\n");
	return fails ? 1 : 0;
}
