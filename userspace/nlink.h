/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* rtnetlink(7) requests for the tests of network devices: make, change, remove, give an
 * address; and a datagram there and back. Each says 0 or an errno. */
#pragma once
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_link.h>
#include <linux/rtnetlink.h>
#include <linux/veth.h>
#include <net/if.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

typedef struct { struct nlmsghdr h; union { struct ifinfomsg i; struct ifaddrmsg a; }; char rest[900]; } req_t;

static void *put(req_t *r, int type, const void *v, int n)
{
	struct rtattr *a = (void *)((char *)r + NLMSG_ALIGN(r->h.nlmsg_len));
	a->rta_type = type;
	a->rta_len = RTA_LENGTH(n);
	if (n) memcpy(RTA_DATA(a), v, n);
	r->h.nlmsg_len = NLMSG_ALIGN(r->h.nlmsg_len) + RTA_ALIGN(a->rta_len);
	return a;
}
static void end(req_t *r, struct rtattr *a) { a->rta_len = (char *)r + r->h.nlmsg_len - (char *)a; }
static req_t start(int type, int flags, int n)
{
	req_t r = { .h = { .nlmsg_len = NLMSG_LENGTH(n), .nlmsg_type = type, .nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | flags } };
	return r;
}
static int say(req_t *r)       /* 0 or the errno it was answered with */
{
	char b[8192];
	int s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE), e = EPROTO;
	struct nlmsghdr *h = (void *)b;
	if (send(s, r, r->h.nlmsg_len, 0) > 0 && recv(s, b, sizeof(b), 0) > 0 && h->nlmsg_type == NLMSG_ERROR)
		e = -((struct nlmsgerr *)NLMSG_DATA(h))->error;
	close(s);
	return e;
}
__attribute__((unused)) static int make(const char *kind, const char *name, const char *peer, int peerns)
{
	req_t r = start(RTM_NEWLINK, NLM_F_CREATE | NLM_F_EXCL, sizeof(struct ifinfomsg));
	put(&r, IFLA_IFNAME, name, strlen(name) + 1);
	struct rtattr *li = put(&r, IFLA_LINKINFO, 0, 0);
	put(&r, IFLA_INFO_KIND, kind, strlen(kind));
	if (peer) {
		struct rtattr *d = put(&r, IFLA_INFO_DATA, 0, 0), *p = put(&r, VETH_INFO_PEER, &(struct ifinfomsg){ 0 }, sizeof(struct ifinfomsg));
		put(&r, IFLA_IFNAME, peer, strlen(peer) + 1);
		if (peerns >= 0) put(&r, IFLA_NET_NS_FD, &peerns, 4);
		end(&r, p); end(&r, d);
	}
	end(&r, li);
	return say(&r);
}
__attribute__((unused)) static int change(const char *name, int type, int attr, int v, int up)
{
	req_t r = start(type, 0, sizeof(struct ifinfomsg));
	r.i.ifi_index = if_nametoindex(name);
	if (!r.i.ifi_index) return ENODEV;
	if (up) r.i.ifi_flags = r.i.ifi_change = IFF_UP;
	if (attr) put(&r, attr, &v, 4);
	return say(&r);
}
__attribute__((unused)) static int address(const char *name, const char *ip)
{
	req_t r = start(RTM_NEWADDR, NLM_F_CREATE, sizeof(struct ifaddrmsg));
	struct in_addr a;
	inet_pton(AF_INET, ip, &a);
	r.a = (struct ifaddrmsg){ .ifa_family = AF_INET, .ifa_prefixlen = 24, .ifa_index = if_nametoindex(name) };
	put(&r, IFA_LOCAL, &a, 4); put(&r, IFA_ADDRESS, &a, 4);
	return say(&r);
}
__attribute__((unused)) static int udp(const char *ip, int port)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	inet_pton(AF_INET, ip, &a.sin_addr);
	if (bind(s, (void *)&a, sizeof(a))) { close(s); return -1; }
	return s;
}
/* a datagram from here to ip, whose answerer sends it back: 1 when it came */
__attribute__((unused)) static int echo(const char *ip)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(7000) };
	char b[1400], c[1400];
	int s = socket(AF_INET, SOCK_DGRAM, 0), ok = 0;
	inet_pton(AF_INET, ip, &a.sin_addr);
	for (unsigned i = 0; i < sizeof(b); i++) b[i] = (char)(i * 7 + 1);
	for (int t = 0; t < 8 && !ok; t++) {
		struct pollfd p = { s, POLLIN, 0 };
		sendto(s, b, sizeof(b), 0, (void *)&a, sizeof(a));
		ok = poll(&p, 1, 300) == 1 && recv(s, c, sizeof(c), 0) == sizeof(c) && !memcmp(b, c, sizeof(b));
	}
	close(s);
	return ok;
}
__attribute__((unused)) static void answer(int s)
{
	char b[1500];
	struct sockaddr_in a;
	socklen_t n = sizeof(a);
	for (ssize_t r; (r = recvfrom(s, b, sizeof(b), 0, (void *)&a, &n)) >= 0; n = sizeof(a)) sendto(s, b, r, 0, (void *)&a, n);
	_exit(1);
}
