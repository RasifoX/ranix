/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* IPv6 addresses over rtnetlink, as systemd and `ip -6 addr` use them, in a
 * new network namespace. Linux: once lo is up it has ::1/128 (scope host) on
 * its own; RTM_NEWADDR of ::1/128 is EEXIST with NLM_F_EXCL and succeeds with
 * NLM_F_REPLACE (systemd's loopback setup sends CREATE|REPLACE); a new address
 * takes IFA_F_NODAD and IFA_F_NOPREFIXROUTE in IFA_FLAGS and lifetimes in
 * IFA_CACHEINFO, which RTM_GETADDR gives back; it is reachable at once; a
 * valid lifetime of 0, or a preferred one above the valid one, is EINVAL;
 * RTM_DELADDR needs the address and prefix length both, else EADDRNOTAVAIL.
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#ifndef IFA_F_NOPREFIXROUTE
#define IFA_F_NOPREFIXROUTE 0x200
#endif

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static int lo_index;

static void put_attr(struct nlmsghdr *h, int type, const void *data, int len)
{
	struct rtattr *ra = (struct rtattr *)((char *)h + NLMSG_ALIGN(h->nlmsg_len));
	ra->rta_type = (unsigned short)type;
	ra->rta_len = (unsigned short)RTA_LENGTH(len);
	memcpy(RTA_DATA(ra), data, (size_t)len);
	h->nlmsg_len = NLMSG_ALIGN(h->nlmsg_len) + RTA_ALIGN(ra->rta_len);
}

/* One AF_INET6 RTM_NEWADDR/RTM_DELADDR on lo; -errno, 0 for success.
 * flags32 < 0: no IFA_FLAGS; valid == 0 and pref == 0: no IFA_CACHEINFO. */
static int nl_addr6(int type, int nlflags, const char *ip, int plen,
                    long flags32, unsigned pref, unsigned valid, int with_ci)
{
	struct { struct nlmsghdr h; struct ifaddrmsg a; char attrs[128]; } req;
	memset(&req, 0, sizeof(req));
	req.h.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifaddrmsg));
	req.h.nlmsg_type = (unsigned short)type;
	req.h.nlmsg_flags = (unsigned short)(NLM_F_REQUEST | NLM_F_ACK | nlflags);
	req.h.nlmsg_seq = 1;
	req.a.ifa_family = AF_INET6;
	req.a.ifa_prefixlen = (unsigned char)plen;
	req.a.ifa_index = (unsigned)lo_index;
	struct in6_addr a;
	inet_pton(AF_INET6, ip, &a);
	put_attr(&req.h, IFA_LOCAL, &a, 16);
	if (flags32 >= 0) { unsigned f = (unsigned)flags32; put_attr(&req.h, IFA_FLAGS, &f, 4); }
	if (with_ci) {
		struct ifa_cacheinfo ci = { .ifa_prefered = pref, .ifa_valid = valid };
		put_attr(&req.h, IFA_CACHEINFO, &ci, sizeof ci);
	}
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

/* What RTM_GETADDR (AF_INET6) says of ip on lo: found, prefix, scope, flags, lifetimes */
struct seen { int found, plen, scope; unsigned flags, pref, valid; };

static struct seen dump_find(const char *ip)
{
	struct seen r = { 0 };
	struct in6_addr want;
	inet_pton(AF_INET6, ip, &want);
	int s = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (s < 0) return r;
	struct timeval tv = { 5, 0 };
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	struct { struct nlmsghdr h; struct ifaddrmsg a; } req;
	memset(&req, 0, sizeof req);
	req.h.nlmsg_len = sizeof req;
	req.h.nlmsg_type = RTM_GETADDR;
	req.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	req.h.nlmsg_seq = 2;
	req.a.ifa_family = AF_INET6;
	if (send(s, &req, sizeof req, 0) < 0) { close(s); return r; }
	static char buf[32768];
	for (int done = 0; !done; ) {
		ssize_t n = recv(s, buf, sizeof buf, 0);
		if (n <= 0) break;
		for (struct nlmsghdr *h = (struct nlmsghdr *)buf; NLMSG_OK(h, (unsigned)n); h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_type == NLMSG_DONE || h->nlmsg_type == NLMSG_ERROR) { done = 1; break; }
			if (h->nlmsg_type != RTM_NEWADDR) continue;
			struct ifaddrmsg *a = NLMSG_DATA(h);
			if (a->ifa_family != AF_INET6 || (int)a->ifa_index != lo_index) continue;
			int alen = (int)IFA_PAYLOAD(h), hit = 0;
			unsigned flags = a->ifa_flags, pref = 0, valid = 0;
			for (struct rtattr *ra = IFA_RTA(a); RTA_OK(ra, alen); ra = RTA_NEXT(ra, alen)) {
				if (ra->rta_type == IFA_ADDRESS && RTA_PAYLOAD(ra) == 16 &&
				    !memcmp(RTA_DATA(ra), &want, 16)) hit = 1;
				if (ra->rta_type == IFA_FLAGS && RTA_PAYLOAD(ra) == 4) memcpy(&flags, RTA_DATA(ra), 4);
				if (ra->rta_type == IFA_CACHEINFO && RTA_PAYLOAD(ra) >= 8) {
					struct ifa_cacheinfo *ci = RTA_DATA(ra);
					pref = ci->ifa_prefered; valid = ci->ifa_valid;
				}
			}
			if (hit) {
				r.found = 1; r.plen = a->ifa_prefixlen; r.scope = a->ifa_scope;
				r.flags = flags; r.pref = pref; r.valid = valid;
			}
		}
	}
	close(s);
	return r;
}

/* a datagram to ip:port over UDPv6 arrives */
static int udp6_reaches(const char *ip, int port)
{
	struct sockaddr_in6 sa = { .sin6_family = AF_INET6, .sin6_port = htons((unsigned short)port) };
	inet_pton(AF_INET6, ip, &sa.sin6_addr);
	int r = socket(AF_INET6, SOCK_DGRAM, 0), w = socket(AF_INET6, SOCK_DGRAM, 0);
	int ok = 0;
	struct timeval tv = { 2, 0 };
	setsockopt(r, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	if (bind(r, (struct sockaddr *)&sa, sizeof sa) == 0 &&
	    sendto(w, "ping", 4, 0, (struct sockaddr *)&sa, sizeof sa) == 4) {
		char b[8];
		ok = recv(r, b, sizeof b, 0) == 4 && !memcmp(b, "ping", 4);
	} else {
		printf("note: bind/send %s: %s\n", ip, strerror(errno));
	}
	close(r); close(w);
	return ok;
}

int main(void)
{
	if (unshare(CLONE_NEWNET) != 0) { printf("FAIL unshare(CLONE_NEWNET): %s\n", strerror(errno)); return 1; }
	lo_index = (int)if_nametoindex("lo");
	CHECK(lo_index > 0, "no lo in the new namespace");

	struct ifreq ifr;
	memset(&ifr, 0, sizeof ifr);
	strcpy(ifr.ifr_name, "lo");
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	ioctl(s, SIOCGIFFLAGS, &ifr);
	ifr.ifr_flags |= IFF_UP;
	CHECK(ioctl(s, SIOCSIFFLAGS, &ifr) == 0, "bring lo up: %s", strerror(errno));
	close(s);

	struct seen lo1 = dump_find("::1");
	CHECK(lo1.found, "::1 not on lo once it is up");
	CHECK(!lo1.found || (lo1.plen == 128 && lo1.scope == RT_SCOPE_HOST),
	      "::1 is /%d scope %d, want /128 scope host", lo1.plen, lo1.scope);

	int rc;
	rc = nl_addr6(RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL, "::1", 128, -1, 0, 0, 0);
	CHECK(rc == -EEXIST, "add ::1/128 to lo with NLM_F_EXCL: %d, want EEXIST", rc);
	rc = nl_addr6(RTM_NEWADDR, NLM_F_CREATE | NLM_F_REPLACE, "::1", 128, -1, 0, 0, 0);
	CHECK(rc == 0, "add ::1/128 to lo with NLM_F_REPLACE (systemd): %d, want 0", rc);

	const char *g = "2001:db8::5";
	rc = nl_addr6(RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL, g, 64,
	              IFA_F_NODAD | IFA_F_NOPREFIXROUTE, 3000, 6000, 1);
	CHECK(rc == 0, "add %s/64 nodad noprefixroute: %d", g, rc);
	struct seen a = dump_find(g);
	CHECK(a.found, "RTM_GETADDR does not show %s", g);
	if (a.found) {
		CHECK(a.plen == 64, "prefix /%d, want /64", a.plen);
		CHECK(a.scope == RT_SCOPE_UNIVERSE, "scope %d, want global", a.scope);
		CHECK((a.flags & (IFA_F_NODAD | IFA_F_NOPREFIXROUTE)) == (IFA_F_NODAD | IFA_F_NOPREFIXROUTE),
		      "flags 0x%x lack nodad/noprefixroute", a.flags);
		CHECK(!(a.flags & IFA_F_PERMANENT), "flags 0x%x: permanent with a lifetime", a.flags);
		CHECK(a.valid > 5900 && a.valid <= 6000, "valid lifetime %u, want about 6000", a.valid);
		CHECK(a.pref > 2900 && a.pref <= 3000, "preferred lifetime %u, want about 3000", a.pref);
	}
	rc = nl_addr6(RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL, g, 64, -1, 0, 0, 0);
	CHECK(rc == -EEXIST, "add %s again with NLM_F_EXCL: %d, want EEXIST", g, rc);
	CHECK(udp6_reaches(g, 4711), "UDP to %s on lo did not arrive", g);

	rc = nl_addr6(RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL, "2001:db8::6", 64, -1, 0, 0, 1);
	CHECK(rc == -EINVAL, "valid lifetime 0: %d, want EINVAL", rc);
	rc = nl_addr6(RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL, "2001:db8::6", 64, -1, 600, 300, 1);
	CHECK(rc == -EINVAL, "preferred above valid: %d, want EINVAL", rc);
	CHECK(!dump_find("2001:db8::6").found, "a refused address shows in RTM_GETADDR");

	rc = nl_addr6(RTM_DELADDR, 0, g, 48, -1, 0, 0, 0);
	CHECK(rc == -EADDRNOTAVAIL, "delete %s/48 (it is /64): %d, want EADDRNOTAVAIL", g, rc);
	rc = nl_addr6(RTM_DELADDR, 0, g, 64, -1, 0, 0, 0);
	CHECK(rc == 0, "delete %s/64: %d", g, rc);
	CHECK(!dump_find(g).found, "%s still shown after RTM_DELADDR", g);
	rc = nl_addr6(RTM_DELADDR, 0, g, 64, -1, 0, 0, 0);
	CHECK(rc == -EADDRNOTAVAIL, "delete %s twice: %d, want EADDRNOTAVAIL", g, rc);

	/* no lifetimes, no flags: permanent */
	const char *p = "2001:db8:1::7";
	rc = nl_addr6(RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL, p, 64, -1, 0, 0, 0);
	CHECK(rc == 0, "add %s/64: %d", p, rc);
	struct seen b = dump_find(p);
	CHECK(b.found && (b.flags & IFA_F_PERMANENT) && b.valid == 0xffffffffu,
	      "%s: found %d flags 0x%x valid %u, want permanent", p, b.found, b.flags, b.valid);
	rc = nl_addr6(RTM_DELADDR, 0, p, 64, -1, 0, 0, 0);
	CHECK(rc == 0, "delete %s/64: %d", p, rc);

	printf(fails ? "FAIL\n" : "OK\n");
	return fails ? 1 : 0;
}
