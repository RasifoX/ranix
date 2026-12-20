/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* IPv6 routes over rtnetlink, as NetworkManager uses them when it runs IPv6
 * itself: it deletes the kernel's fe80::/64 and adds its own, then the routes
 * of the advertised prefixes and the default via the router. Linux: in a new
 * network namespace, with no route a datagram to 2001:db8:5::7 cannot be
 * sent; RTM_NEWROUTE of 2001:db8:5::/64 dev lo takes metric 1024 when none is given, and then it can; the same
 * prefix, metric and device again is EEXIST, another metric is a second
 * route; RTM_DELROUTE deletes the first route that matches what it gives
 * (metric, gateway, protocol), ESRCH when none does. On a device (eth0 here,
 * a dummy on Linux) the kernel's fe80::/64 (metric 256, proto kernel) can be
 * deleted and comes back with the link set down and up; a route via a
 * link-local gateway on the device is added, listed with its gateway, and
 * deleted only by its own gateway. Run as root. Prints FAIL lines, then OK
 * or FAIL. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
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
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static void put_attr(struct nlmsghdr *h, int type, const void *data, int len)
{
	struct rtattr *ra = (struct rtattr *)((char *)h + NLMSG_ALIGN(h->nlmsg_len));
	ra->rta_type = (unsigned short)type;
	ra->rta_len = (unsigned short)RTA_LENGTH(len);
	memcpy(RTA_DATA(ra), data, (size_t)len);
	h->nlmsg_len = NLMSG_ALIGN(h->nlmsg_len) + RTA_ALIGN(ra->rta_len);
}

/* RTM_NEWROUTE/RTM_DELROUTE: gw NULL for none, metric 0 and proto 0 for none */
static int route(int type, int nlflags, const char *dst, int plen, int oif,
                 const char *gw, unsigned metric, int proto)
{
	struct { struct nlmsghdr h; struct rtmsg r; char attrs[128]; } req;
	memset(&req, 0, sizeof(req));
	req.h.nlmsg_len = NLMSG_LENGTH(sizeof(struct rtmsg));
	req.h.nlmsg_type = (unsigned short)type;
	req.h.nlmsg_flags = (unsigned short)(NLM_F_REQUEST | NLM_F_ACK | nlflags);
	req.r.rtm_family = AF_INET6;
	req.r.rtm_dst_len = (unsigned char)plen;
	req.r.rtm_table = RT_TABLE_MAIN;
	req.r.rtm_protocol = (unsigned char)(type == RTM_NEWROUTE && !proto ? RTPROT_STATIC : proto);
	req.r.rtm_scope = RT_SCOPE_UNIVERSE;
	req.r.rtm_type = type == RTM_NEWROUTE ? RTN_UNICAST : RTN_UNSPEC;
	struct in6_addr a;
	inet_pton(AF_INET6, dst, &a);
	put_attr(&req.h, RTA_DST, &a, 16);
	if (oif) put_attr(&req.h, RTA_OIF, &oif, 4);
	if (gw) { inet_pton(AF_INET6, gw, &a); put_attr(&req.h, RTA_GATEWAY, &a, 16); }
	if (metric) put_attr(&req.h, RTA_PRIORITY, &metric, 4);
	int s = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (s < 0) return -errno;
	if (send(s, &req, req.h.nlmsg_len, 0) < 0) { int e = errno; close(s); return -e; }
	char buf[1024];
	ssize_t n = recv(s, buf, sizeof buf, 0);
	close(s);
	if (n < (ssize_t)NLMSG_LENGTH(sizeof(struct nlmsgerr))) return -EIO;
	struct nlmsghdr *h = (struct nlmsghdr *)buf;
	if (h->nlmsg_type != NLMSG_ERROR) return -EIO;
	return ((struct nlmsgerr *)NLMSG_DATA(h))->error;
}

/* Is there a main-table route dst/plen on oif with this metric (0: any) and
 * gateway (NULL: none)? Its protocol in *proto. */
static int listed(const char *dst, int plen, int oif, unsigned metric, const char *gw, int *proto)
{
	struct in6_addr want, wgw;
	inet_pton(AF_INET6, dst, &want);
	if (gw) inet_pton(AF_INET6, gw, &wgw);
	struct { struct nlmsghdr h; struct rtmsg r; } req;
	memset(&req, 0, sizeof(req));
	req.h.nlmsg_len = sizeof(req);
	req.h.nlmsg_type = RTM_GETROUTE;
	req.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	req.r.rtm_family = AF_INET6;
	int s = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (s < 0 || send(s, &req, sizeof req, 0) < 0) return 0;
	static char buf[65536];
	int found = 0, done = 0;
	while (!done) {
		ssize_t n = recv(s, buf, sizeof buf, 0);
		if (n <= 0) break;
		for (struct nlmsghdr *h = (struct nlmsghdr *)buf; NLMSG_OK(h, (unsigned)n); h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_type == NLMSG_DONE || h->nlmsg_type == NLMSG_ERROR) { done = 1; break; }
			if (h->nlmsg_type != RTM_NEWROUTE) continue;
			struct rtmsg *r = NLMSG_DATA(h);
			if (r->rtm_family != AF_INET6 || r->rtm_dst_len != plen) continue;
			struct in6_addr d = IN6ADDR_ANY_INIT, g = IN6ADDR_ANY_INIT;
			int o = 0, hasgw = 0, table = r->rtm_table;
			unsigned m = 0;
			int len = (int)RTM_PAYLOAD(h);
			for (struct rtattr *a = RTM_RTA(r); RTA_OK(a, len); a = RTA_NEXT(a, len)) {
				if (a->rta_type == RTA_DST) memcpy(&d, RTA_DATA(a), 16);
				if (a->rta_type == RTA_GATEWAY) { memcpy(&g, RTA_DATA(a), 16); hasgw = 1; }
				if (a->rta_type == RTA_OIF) memcpy(&o, RTA_DATA(a), 4);
				if (a->rta_type == RTA_PRIORITY) memcpy(&m, RTA_DATA(a), 4);
				if (a->rta_type == RTA_TABLE) memcpy(&table, RTA_DATA(a), 4);
			}
			if (table != RT_TABLE_MAIN || o != oif || memcmp(&d, &want, 16)) continue;
			if (metric && m != metric) continue;
			if (gw ? !hasgw || memcmp(&g, &wgw, 16) : hasgw) continue;
			found = 1;
			if (proto) *proto = r->rtm_protocol;
		}
	}
	close(s);
	return found;
}

static int send_to(const char *ip)
{
	int s = socket(AF_INET6, SOCK_DGRAM, 0);
	struct sockaddr_in6 a = { .sin6_family = AF_INET6, .sin6_port = htons(9) };
	inet_pton(AF_INET6, ip, &a.sin6_addr);
	int r = sendto(s, "x", 1, 0, (struct sockaddr *)&a, sizeof a) == 1 ? 0 : -errno;
	close(s);
	return r;
}

static void set_up(const char *dev, int up)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct ifreq r;
	memset(&r, 0, sizeof r);
	strncpy(r.ifr_name, dev, IFNAMSIZ - 1);
	if (ioctl(s, SIOCGIFFLAGS, &r) == 0) {
		if (up) r.ifr_flags |= IFF_UP; else r.ifr_flags &= ~IFF_UP;
		ioctl(s, SIOCSIFFLAGS, &r);
	}
	close(s);
}

#define ADD (NLM_F_CREATE | NLM_F_EXCL)

static void lo_part(void)
{
	set_up("lo", 1);
	int lo = (int)if_nametoindex("lo"), proto = -1;
	CHECK(send_to("2001:db8:5::7") < 0, "no route: nothing is sent");
	CHECK(route(RTM_NEWROUTE, ADD, "2001:db8:5::", 64, lo, NULL, 0, 0) == 0, "add 2001:db8:5::/64 dev lo");
	CHECK(listed("2001:db8:5::", 64, lo, 1024, NULL, &proto) && proto == RTPROT_STATIC,
	      "it is listed with metric 1024 and its protocol (%d)", proto);
	CHECK(send_to("2001:db8:5::7") == 0, "with the route it is sent (%d)", send_to("2001:db8:5::7"));
	CHECK(route(RTM_NEWROUTE, ADD, "2001:db8:5::", 64, lo, NULL, 0, 0) == -EEXIST, "the same again is EEXIST");
	CHECK(route(RTM_NEWROUTE, ADD, "2001:db8:5::", 64, lo, NULL, 50, 0) == 0, "metric 50 is another route");
	CHECK(route(RTM_DELROUTE, 0, "2001:db8:5::", 64, lo, NULL, 1024, 0) == 0, "delete metric 1024");
	CHECK(!listed("2001:db8:5::", 64, lo, 1024, NULL, NULL) && listed("2001:db8:5::", 64, lo, 50, NULL, NULL),
	      "metric 50 is left");
	CHECK(route(RTM_DELROUTE, 0, "2001:db8:5::", 64, lo, NULL, 1024, 0) == -ESRCH, "metric 1024 again is ESRCH");
	CHECK(route(RTM_DELROUTE, 0, "2001:db8:5::", 64, lo, NULL, 0, RTPROT_KERNEL) == -ESRCH,
	      "with another protocol is ESRCH");
	CHECK(route(RTM_DELROUTE, 0, "2001:db8:5::", 64, 0, NULL, 0, 0) == 0, "delete by prefix alone");
	CHECK(!listed("2001:db8:5::", 64, lo, 0, NULL, NULL), "none is left");
	CHECK(send_to("2001:db8:5::7") < 0, "and nothing is sent again");
}

static int dev_part(void)
{
	char name[IF_NAMESIZE] = "";
	struct if_nameindex *l = if_nameindex();
	for (struct if_nameindex *p = l; p && p->if_index; p++)
		if (strcmp(p->if_name, "lo")) { strcpy(name, p->if_name); break; }
	if_freenameindex(l);
	if (!name[0]) { printf("skip: no device but lo\n"); return 0; }
	int x = (int)if_nametoindex(name), proto = -1;
	printf("on %s (ifindex %d)\n", name, x);

	/* NetworkManager's: delete the kernel's fe80::/64, add its own */
	CHECK(listed("fe80::", 64, x, 256, NULL, &proto) && proto == RTPROT_KERNEL,
	      "fe80::/64 metric 256 proto kernel (proto %d)", proto);
	CHECK(route(RTM_DELROUTE, 0, "fe80::", 64, x, NULL, 256, RTPROT_KERNEL) == 0, "delete the kernel's fe80::/64");
	CHECK(!listed("fe80::", 64, x, 256, NULL, NULL), "it is gone");
	CHECK(route(RTM_DELROUTE, 0, "fe80::", 64, x, NULL, 256, RTPROT_KERNEL) == -ESRCH, "again is ESRCH");
	CHECK(route(RTM_NEWROUTE, ADD, "fe80::", 64, x, NULL, 1024, RTPROT_BOOT) == 0, "add fe80::/64 metric 1024");
	CHECK(listed("fe80::", 64, x, 1024, NULL, NULL), "it is listed");

	/* a route via a link-local gateway */
	CHECK(route(RTM_NEWROUTE, ADD, "2001:db8:7::", 64, x, "fe80::1", 0, 0) == 0, "add 2001:db8:7::/64 via fe80::1");
	CHECK(listed("2001:db8:7::", 64, x, 1024, "fe80::1", NULL), "it is listed with its gateway");
	CHECK(route(RTM_DELROUTE, 0, "2001:db8:7::", 64, x, "fe80::2", 0, 0) == -ESRCH, "another gateway is ESRCH");
	CHECK(route(RTM_DELROUTE, 0, "2001:db8:7::", 64, x, "fe80::1", 0, 0) == 0, "its gateway deletes it");
	CHECK(!listed("2001:db8:7::", 64, x, 0, "fe80::1", NULL), "it is gone");

	/* down and up: root's go, the kernel's fe80::/64 is back */
	set_up(name, 0);
	set_up(name, 1);
	int back = 0;
	for (int i = 0; i < 20 && !back; i++) { back = listed("fe80::", 64, x, 256, NULL, NULL); if (!back) usleep(250000); }
	CHECK(back, "the kernel's fe80::/64 is back after down and up");
	CHECK(!listed("fe80::", 64, x, 1024, NULL, NULL), "root's went with the link");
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
