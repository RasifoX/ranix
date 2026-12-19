/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Many IPv6 addresses on one device, as a host serving many sites or a
 * container runtime gives it. Linux has no count limit for the addresses
 * root adds with RTM_NEWADDR (only memory): in a new network namespace, 200
 * addresses on lo all go in, RTM_GETADDR lists every one, each is the
 * machine's own at once (a datagram to the last one arrives), and
 * RTM_DELADDR takes them all away again. Prints FAIL lines, then OK or FAIL. */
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

#define COUNT 200

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static int lo_index;

/* 2001:db8:100::<n+1> */
static struct in6_addr nth(int n)
{
	struct in6_addr a;
	inet_pton(AF_INET6, "2001:db8:100::", &a);
	a.s6_addr[14] = (unsigned char)((n + 1) >> 8);
	a.s6_addr[15] = (unsigned char)(n + 1);
	return a;
}

/* One AF_INET6 RTM_NEWADDR/RTM_DELADDR of addr/128 on lo, nodad: 0 or -errno */
static int nl_addr6(int s, int type, int nlflags, const struct in6_addr *addr)
{
	struct { struct nlmsghdr h; struct ifaddrmsg a; char attrs[64]; } req;
	memset(&req, 0, sizeof(req));
	req.h.nlmsg_len = NLMSG_LENGTH(sizeof(struct ifaddrmsg));
	req.h.nlmsg_type = (unsigned short)type;
	req.h.nlmsg_flags = (unsigned short)(NLM_F_REQUEST | NLM_F_ACK | nlflags);
	req.h.nlmsg_seq = 1;
	req.a.ifa_family = AF_INET6;
	req.a.ifa_prefixlen = 128;
	req.a.ifa_flags = IFA_F_NODAD;
	req.a.ifa_index = (unsigned)lo_index;
	struct rtattr *ra = (struct rtattr *)((char *)&req + NLMSG_ALIGN(req.h.nlmsg_len));
	ra->rta_type = IFA_LOCAL;
	ra->rta_len = (unsigned short)RTA_LENGTH(16);
	memcpy(RTA_DATA(ra), addr, 16);
	req.h.nlmsg_len = NLMSG_ALIGN(req.h.nlmsg_len) + RTA_ALIGN(ra->rta_len);
	if (send(s, &req, req.h.nlmsg_len, 0) < 0) return -errno;
	char buf[1024];
	ssize_t n = recv(s, buf, sizeof buf, 0);
	if (n < (ssize_t)NLMSG_LENGTH(sizeof(struct nlmsgerr))) return -EIO;
	struct nlmsghdr *h = (struct nlmsghdr *)buf;
	if (h->nlmsg_type != NLMSG_ERROR) return -EIO;
	return ((struct nlmsgerr *)NLMSG_DATA(h))->error;
}

/* RTM_GETADDR (AF_INET6): how many of the COUNT test addresses lo shows,
 * each marked in seen[] (a duplicate counts as a failure) */
static int dump_count(int *dups)
{
	static unsigned char seen[COUNT];
	memset(seen, 0, sizeof seen);
	*dups = 0;
	int s = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (s < 0) return -1;
	struct timeval tv = { 5, 0 };
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	struct { struct nlmsghdr h; struct ifaddrmsg a; } req;
	memset(&req, 0, sizeof req);
	req.h.nlmsg_len = sizeof req;
	req.h.nlmsg_type = RTM_GETADDR;
	req.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	req.h.nlmsg_seq = 2;
	req.a.ifa_family = AF_INET6;
	if (send(s, &req, sizeof req, 0) < 0) { close(s); return -1; }
	struct in6_addr base = nth(-1);
	static char buf[65536];
	int found = 0;
	for (int done = 0; !done; ) {
		ssize_t n = recv(s, buf, sizeof buf, 0);
		if (n <= 0) { printf("note: dump recv: %s\n", strerror(errno)); break; }
		for (struct nlmsghdr *h = (struct nlmsghdr *)buf; NLMSG_OK(h, (unsigned)n); h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_type == NLMSG_DONE || h->nlmsg_type == NLMSG_ERROR) { done = 1; break; }
			if (h->nlmsg_type != RTM_NEWADDR) continue;
			struct ifaddrmsg *a = NLMSG_DATA(h);
			if (a->ifa_family != AF_INET6 || (int)a->ifa_index != lo_index) continue;
			int alen = (int)IFA_PAYLOAD(h);
			for (struct rtattr *ra = IFA_RTA(a); RTA_OK(ra, alen); ra = RTA_NEXT(ra, alen)) {
				if (ra->rta_type != IFA_ADDRESS || RTA_PAYLOAD(ra) != 16) continue;
				const unsigned char *b = RTA_DATA(ra);
				if (memcmp(b, base.s6_addr, 14) != 0) continue;
				int k = (b[14] << 8 | b[15]) - 1;
				if (k < 0 || k >= COUNT) continue;
				if (seen[k]) (*dups)++;
				else { seen[k] = 1; found++; }
			}
		}
	}
	close(s);
	return found;
}

/* a datagram to addr over UDPv6 arrives */
static int udp6_reaches(const struct in6_addr *addr, int port)
{
	struct sockaddr_in6 sa = { .sin6_family = AF_INET6, .sin6_port = htons((unsigned short)port) };
	sa.sin6_addr = *addr;
	int r = socket(AF_INET6, SOCK_DGRAM, 0), w = socket(AF_INET6, SOCK_DGRAM, 0);
	int ok = 0;
	struct timeval tv = { 2, 0 };
	setsockopt(r, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	if (bind(r, (struct sockaddr *)&sa, sizeof sa) == 0 &&
	    sendto(w, "ping", 4, 0, (struct sockaddr *)&sa, sizeof sa) == 4) {
		char b[8];
		ok = recv(r, b, sizeof b, 0) == 4 && !memcmp(b, "ping", 4);
	} else {
		printf("note: bind/send: %s\n", strerror(errno));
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

	int nl = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	CHECK(nl >= 0, "netlink socket: %s", strerror(errno));
	int added = 0, rc = 0;
	for (int i = 0; i < COUNT; i++) {
		struct in6_addr a = nth(i);
		rc = nl_addr6(nl, RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL, &a);
		if (rc) break;
		added++;
	}
	CHECK(added == COUNT, "added %d of %d addresses, then %s", added, COUNT, strerror(-rc));
	struct in6_addr first = nth(0);
	rc = nl_addr6(nl, RTM_NEWADDR, NLM_F_CREATE | NLM_F_EXCL, &first);
	CHECK(rc == -EEXIST, "add the first one again: %d, want EEXIST", rc);

	int dups, found = dump_count(&dups);
	CHECK(found == added, "RTM_GETADDR shows %d of the %d added", found, added);
	CHECK(dups == 0, "RTM_GETADDR shows %d addresses twice", dups);
	if (added) {
		struct in6_addr last = nth(added - 1);
		CHECK(udp6_reaches(&last, 4712), "UDP to the last address added did not arrive");
	}

	/* every other one first, so removals land in the middle of the table */
	int removed = 0;
	for (int pass = 0; pass < 2; pass++)
		for (int i = pass; i < added; i += 2) {
			struct in6_addr a = nth(i);
			rc = nl_addr6(nl, RTM_DELADDR, 0, &a);
			CHECK(rc == 0, "delete address %d: %s", i, strerror(-rc));
			if (!rc) removed++;
			if (pass == 0 && i == added - 2) {
				struct in6_addr odd = nth(i + 1);
				CHECK(udp6_reaches(&odd, 4713), "an address kept is no longer ours after half went");
			}
		}
	CHECK(removed == added, "removed %d of %d", removed, added);
	rc = nl_addr6(nl, RTM_DELADDR, 0, &first);
	CHECK(rc == -EADDRNOTAVAIL, "delete a gone address: %d, want EADDRNOTAVAIL", rc);
	found = dump_count(&dups);
	CHECK(found == 0, "RTM_GETADDR still shows %d after all were deleted", found);
	close(nl);

	printf(fails ? "FAIL\n" : "OK\n");
	return fails ? 1 : 0;
}
