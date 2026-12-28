/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The address a socket sends from is the one it was bound to, on IPv6 too, so
 * the answer finds it; and a socket that is disconnected (AF_UNSPEC) is again
 * what bind made it, with no address when bind named none. Runs in a
 * network namespace of its own. Prints FAIL lines, then OK or FAILED. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <poll.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

static int fails;
#define CHECK(ok, ...) do { if (!(ok)) { printf("FAIL " __VA_ARGS__); printf(" (%s)\n", strerror(errno)); fflush(stdout); fails++; } } while (0)

static struct sockaddr_in6 a6(const char *a, int port)
{
	struct sockaddr_in6 s = { .sin6_family = AF_INET6, .sin6_port = htons(port) };
	inet_pton(AF_INET6, a, &s.sin6_addr);
	return s;
}
static struct sockaddr_in a4(const char *a, int port)
{
	struct sockaddr_in s = { .sin_family = AF_INET, .sin_port = htons(port) };
	inet_pton(AF_INET, a, &s.sin_addr);
	return s;
}
#define SA(x) (struct sockaddr *)&(x), sizeof(x)

static void addr_add(const char *a)
{
	struct { struct nlmsghdr h; struct ifaddrmsg m; struct rtattr r; struct in6_addr a; } q = {
		{ sizeof q, RTM_NEWADDR, NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE, 1, 0 },
		{ AF_INET6, 128, IFA_F_NODAD, 0, 1 }, { RTA_LENGTH(16), IFA_LOCAL } };
	char b[512];
	int s = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	inet_pton(AF_INET6, a, &q.a);
	send(s, &q, sizeof q, 0);
	int n = recv(s, b, sizeof b, 0);
	CHECK(n > 0 && ((struct nlmsgerr *)NLMSG_DATA(b))->error == 0, "add %s", a);
	close(s);
}
static int hears(int s, const char *what)
{
	struct pollfd p = { s, POLLIN, 0 };
	int ok = poll(&p, 1, 500) == 1 && (p.revents & POLLIN);
	CHECK(ok, "%s", what);
	return ok;
}

int main(void)
{
	struct sockaddr unspec = { .sa_family = AF_UNSPEC };
	struct ifreq f = { .ifr_name = "lo", .ifr_flags = IFF_UP };
	char b[8], t[64];
	alarm(20);
	if (unshare(CLONE_NEWNET)) { perror("skip: unshare"); return 0; }
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	ioctl(s, SIOCSIFFLAGS, &f);
	close(s);
	addr_add("fd00::1");
	addr_add("fd00::2");
	struct sockaddr_in6 one = a6("fd00::1", 7001), two = a6("fd00::2", 7002), any6 = a6("::", 7003), from;
	socklen_t fl = sizeof from;

	/* UDP: there and back */
	int srv = socket(AF_INET6, SOCK_DGRAM, 0), cli = socket(AF_INET6, SOCK_DGRAM, 0);
	CHECK(!bind(srv, SA(one)) && !bind(cli, SA(two)), "bind udp");
	/* the first datagrams may go by a device that is only just up (Linux: 1 run in 20) */
	struct pollfd p = { srv, POLLIN, 0 };
	for (int i = 0; i < 10 && !(p.revents & POLLIN); i++) {
		CHECK(sendto(cli, "q", 1, 0, SA(one)) == 1, "udp send");
		poll(&p, 1, 200);
	}
	if (hears(srv, "udp question")) {
		recvfrom(srv, b, sizeof b, 0, (struct sockaddr *)&from, &fl);
		CHECK(!memcmp(&from.sin6_addr, &two.sin6_addr, 16), "udp comes from %s", inet_ntop(AF_INET6, &from.sin6_addr, t, sizeof t));
		sendto(srv, "a", 1, 0, (struct sockaddr *)&from, fl);
		hears(cli, "udp answer");
	}
	close(srv); close(cli);

	/* TCP from the address it was bound to */
	srv = socket(AF_INET6, SOCK_STREAM, 0); cli = socket(AF_INET6, SOCK_STREAM, 0);
	CHECK(!bind(srv, SA(one)) && !listen(srv, 4) && !bind(cli, SA(two)), "bind tcp");
	CHECK(!connect(cli, SA(one)), "tcp connect");
	int c = accept4(srv, (struct sockaddr *)&from, &fl, SOCK_NONBLOCK);
	CHECK(c >= 0 && !memcmp(&from.sin6_addr, &two.sin6_addr, 16), "tcp comes from %s", inet_ntop(AF_INET6, &from.sin6_addr, t, sizeof t));
	close(c); close(cli); close(srv);

	/* a datagram socket connected and let go has no address again (Linux 7.3.10
	 * says so too, yet hears only at the one it had picked: that one is asked) */
	srv = socket(AF_INET6, SOCK_DGRAM, 0); cli = socket(AF_INET6, SOCK_DGRAM, 0);
	CHECK(!bind(srv, SA(any6)) && !connect(srv, SA(one)) && !connect(srv, &unspec, sizeof unspec), "udp connect, disconnect");
	struct sockaddr_in6 to = a6("fd00::1", 7003);
	fl = sizeof from;
	CHECK(!getsockname(srv, (struct sockaddr *)&from, &fl) && IN6_IS_ADDR_UNSPECIFIED(&from.sin6_addr) && from.sin6_port == htons(7003), "udp name after disconnect");
	sendto(cli, "x", 1, 0, SA(to));
	hears(srv, "udp after disconnect");
	close(srv); close(cli);

	/* a stream socket too: its port stays, the address connect picked goes */
	struct sockaddr_in l = a4("127.0.0.1", 7004), any = a4("0.0.0.0", 7005), now;
	socklen_t nl = sizeof now;
	srv = socket(AF_INET, SOCK_STREAM, 0); cli = socket(AF_INET, SOCK_STREAM, 0);
	CHECK(!bind(srv, SA(l)) && !listen(srv, 4), "listen");
	CHECK(!bind(cli, SA(any)) && !connect(cli, SA(l)) && !connect(cli, &unspec, sizeof unspec), "tcp connect, disconnect");
	CHECK(!getsockname(cli, (struct sockaddr *)&now, &nl) && !now.sin_addr.s_addr && now.sin_port == htons(7005), "tcp name after disconnect");
	close(cli); close(srv);

	if (fails) printf("FAILED %d\n", fails); else printf("OK\n");
	return fails != 0;
}
