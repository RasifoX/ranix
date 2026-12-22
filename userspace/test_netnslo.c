/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A new network namespace's loopback, as Linux: down and without addresses,
 * 127/8 unreachable (ENETUNREACH) and ::1 no source (EADDRNOTAVAIL) until it is
 * set up; 127/8 bindable all along. bubblewrap's setup (RTM_NEWADDR
 * 127.0.0.1/8 with CREATE|EXCL, then RTM_NEWLINK IFF_UP) must succeed; plain
 * "ip link set lo up" gives it 127.0.0.1/8 and ::1 itself; setting it down
 * again keeps 127.0.0.1 and its local routes and drops ::1. All of it also for
 * an ordinary user, whose user namespace owns the network namespace (a rootless
 * container, a browser's sandbox); on a socket of the machine's own network the
 * same user gets EPERM, from outside and from inside. Each case runs in
 * a child of its own namespace. Measured on Linux 5.15 the same way. Prints OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>

static int bad;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: "); printf(__VA_ARGS__); printf(" (errno %d)\n", errno); bad++; } } while (0)

static int lo_flags(void)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct ifreq r;
	memset(&r, 0, sizeof(r));
	strcpy(r.ifr_name, "lo");
	int f = ioctl(s, SIOCGIFFLAGS, &r) ? -1 : r.ifr_flags;
	close(s);
	return f;
}

static int lo_set(int up)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct ifreq r;
	memset(&r, 0, sizeof(r));
	strcpy(r.ifr_name, "lo");
	int rc = ioctl(s, SIOCGIFFLAGS, &r);
	if (!rc) {
		r.ifr_flags = up ? (r.ifr_flags | IFF_UP) : (r.ifr_flags & ~IFF_UP);
		rc = ioctl(s, SIOCSIFFLAGS, &r);
	}
	close(s);
	return rc;
}

/* SIOCGIFADDR of lo: the address, 0 with errno set when it has none */
static unsigned lo_addr(void)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct ifreq r;
	memset(&r, 0, sizeof(r));
	strcpy(r.ifr_name, "lo");
	errno = 0;
	unsigned a = ioctl(s, SIOCGIFADDR, &r) ? 0 : ntohl(((struct sockaddr_in *)&r.ifr_addr)->sin_addr.s_addr);
	close(s);
	return a;
}

/* connect a UDP socket: 0 or the errno */
static int udp4_connect(unsigned ip)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(9), .sin_addr.s_addr = htonl(ip) };
	int e = connect(s, (void *)&a, sizeof(a)) ? errno : 0;
	close(s);
	return e;
}

static int udp6_connect_lo(void)
{
	int s = socket(AF_INET6, SOCK_DGRAM, 0);
	struct sockaddr_in6 a = { .sin6_family = AF_INET6, .sin6_port = htons(9), .sin6_addr = IN6ADDR_LOOPBACK_INIT };
	int e = connect(s, (void *)&a, sizeof(a)) ? errno : 0;
	close(s);
	return e;
}

static int bind6_lo(void)
{
	int s = socket(AF_INET6, SOCK_DGRAM, 0);
	struct sockaddr_in6 a = { .sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT };
	int e = bind(s, (void *)&a, sizeof(a)) ? errno : 0;
	close(s);
	return e;
}

static int bind4(unsigned ip)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(ip) };
	int e = bind(s, (void *)&a, sizeof(a)) ? errno : 0;
	close(s);
	return e;
}

/* send one request and return the ack's error (0, or a positive errno) */
static int g_nl = -1;       /* a socket to ask on, instead of a new one */

static int nl_request(void *msg, unsigned len)
{
	int fd = g_nl >= 0 ? dup(g_nl) : socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	struct sockaddr_nl k = { .nl_family = AF_NETLINK };
	if (sendto(fd, msg, len, 0, (void *)&k, sizeof(k)) != (ssize_t)len) { close(fd); return -1; }
	char buf[4096];
	ssize_t n = recv(fd, buf, sizeof(buf), 0);
	close(fd);
	struct nlmsghdr *h = (void *)buf;
	if (n < (ssize_t)sizeof(*h) || h->nlmsg_type != NLMSG_ERROR) return -1;
	return -((struct nlmsgerr *)NLMSG_DATA(h))->error;
}

/* bubblewrap's loopback_setup, message for message */
static int bwrap_addr(void)
{
	struct { struct nlmsghdr h; struct ifaddrmsg a; struct rtattr ra; unsigned ip; } m;
	memset(&m, 0, sizeof(m));
	m.h.nlmsg_len = sizeof(m);
	m.h.nlmsg_type = RTM_NEWADDR;
	m.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK | NLM_F_EXCL | NLM_F_CREATE;
	m.h.nlmsg_seq = 1;
	m.a.ifa_family = AF_INET;
	m.a.ifa_prefixlen = 8;
	m.a.ifa_flags = IFA_F_PERMANENT;
	m.a.ifa_scope = RT_SCOPE_HOST;
	m.a.ifa_index = if_nametoindex("lo");
	m.ra.rta_type = IFA_LOCAL;
	m.ra.rta_len = RTA_LENGTH(4);
	m.ip = htonl(INADDR_LOOPBACK);
	return nl_request(&m, sizeof(m));
}

static int bwrap_up(void)
{
	struct { struct nlmsghdr h; struct ifinfomsg i; } m;
	memset(&m, 0, sizeof(m));
	m.h.nlmsg_len = sizeof(m);
	m.h.nlmsg_type = RTM_NEWLINK;
	m.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	m.h.nlmsg_seq = 2;
	m.i.ifi_family = AF_UNSPEC;
	m.i.ifi_index = if_nametoindex("lo");
	m.i.ifi_flags = IFF_UP;
	m.i.ifi_change = IFF_UP;
	return nl_request(&m, sizeof(m));
}

/* the addresses the RTM_GETADDR dump shows on lo, by family */
static void lo_dump(int *v4, int *v6)
{
	int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	struct { struct nlmsghdr h; struct ifaddrmsg a; } q;
	memset(&q, 0, sizeof(q));
	q.h.nlmsg_len = sizeof(q);
	q.h.nlmsg_type = RTM_GETADDR;
	q.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
	q.a.ifa_family = AF_UNSPEC;
	struct sockaddr_nl k = { .nl_family = AF_NETLINK };
	sendto(fd, &q, sizeof(q), 0, (void *)&k, sizeof(k));
	unsigned lo = if_nametoindex("lo");
	*v4 = *v6 = 0;
	char buf[16384];
	for (;;) {
		ssize_t n = recv(fd, buf, sizeof(buf), 0);
		if (n <= 0) break;
		for (struct nlmsghdr *h = (void *)buf; NLMSG_OK(h, n); h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_type == NLMSG_DONE || h->nlmsg_type == NLMSG_ERROR) { close(fd); return; }
			struct ifaddrmsg *a = NLMSG_DATA(h);
			if (h->nlmsg_type != RTM_NEWADDR || a->ifa_index != lo) continue;
			if (a->ifa_family == AF_INET) (*v4)++;
			if (a->ifa_family == AF_INET6) (*v6)++;
		}
	}
	close(fd);
}

static void born_down(void)
{
	int f = lo_flags(), v4, v6;
	CHECK(f >= 0 && (f & IFF_LOOPBACK) && !(f & IFF_UP), "new lo is down (flags %#x)", f);
	CHECK(lo_addr() == 0 && errno == EADDRNOTAVAIL, "new lo has no IPv4 address");
	lo_dump(&v4, &v6);
	CHECK(v4 == 0 && v6 == 0, "new lo has no addresses in the dump (v4 %d v6 %d)", v4, v6);
	CHECK(udp4_connect(0x7f000001) == ENETUNREACH, "127.0.0.1 unreachable while lo has no address");
	CHECK(udp6_connect_lo() == EADDRNOTAVAIL, "::1 has no source while lo has none");
	CHECK(bind6_lo() == EADDRNOTAVAIL, "::1 not bindable while lo has none");
	CHECK(bind4(0x7f000001) == 0, "127.0.0.1 bindable even so");
}

static void up_works(void)
{
	int f = lo_flags(), v4, v6;
	CHECK(f >= 0 && (f & IFF_UP), "lo is up (flags %#x)", f);
	CHECK(lo_addr() == 0x7f000001, "lo has 127.0.0.1");
	lo_dump(&v4, &v6);
	CHECK(v4 == 1 && v6 == 1, "lo shows 127.0.0.1 and ::1 (v4 %d v6 %d)", v4, v6);
	CHECK(udp4_connect(0x7f000001) == 0, "127.0.0.1 reachable");
	CHECK(udp4_connect(0x7f000002) == 0, "127.0.0.2 reachable (127/8 is local)");
	CHECK(udp6_connect_lo() == 0 && bind6_lo() == 0, "::1 reachable and bindable");
	CHECK(bind4(0x7f000001) == 0 && bind4(0x7f000005) == 0, "127/8 bindable");
}

static void case_bwrap(void)
{
	born_down();
	CHECK(bwrap_addr() == 0, "RTM_NEWADDR 127.0.0.1/8 on the new lo");
	CHECK(bwrap_addr() == EEXIST, "the same address again: EEXIST");
	CHECK(bwrap_up() == 0, "RTM_NEWLINK IFF_UP");
	up_works();
}

static void case_plain_up(void)
{
	born_down();
	CHECK(lo_set(1) == 0, "SIOCSIFFLAGS IFF_UP");
	up_works();
	CHECK(lo_set(0) == 0, "lo can be set down");
	int f = lo_flags(), v4, v6;
	CHECK(f >= 0 && !(f & IFF_UP), "lo is down again");
	CHECK(lo_addr() == 0x7f000001, "down keeps 127.0.0.1");
	lo_dump(&v4, &v6);
	CHECK(v4 == 1 && v6 == 0, "down drops ::1 (v4 %d v6 %d)", v4, v6);
	CHECK(udp4_connect(0x7f000001) == 0, "127.0.0.1 keeps its local route after down");
	CHECK(udp6_connect_lo() == EADDRNOTAVAIL && bind6_lo() == EADDRNOTAVAIL, "::1 gone after down");
	CHECK(lo_set(1) == 0, "lo up again");
	up_works();
}

static void put(const char *path, const char *text)
{
	int f = open(path, O_WRONLY);
	CHECK(f >= 0 && write(f, text, strlen(text)) == (ssize_t)strlen(text), "write %s", path);
	if (f >= 0) close(f);
}

/* become uid 1000, then root of an own user and network namespace */
static void ordinary_user(void)
{
	if (getuid() == 0) CHECK(setgid(1000) == 0 && setuid(1000) == 0, "become an ordinary user");
	prctl(PR_SET_DUMPABLE, 1);          /* its /proc files are its own again */
	char map[32];
	int uid = getuid(), gid = getgid();
	g_nl = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
	CHECK(bwrap_up() == EPERM, "the machine's lo is not an ordinary user's");
	if (unshare(CLONE_NEWUSER | CLONE_NEWNET)) { printf("FAIL: unshare(NEWUSER|NEWNET) errno %d\n", errno); _exit(1); }
	put("/proc/self/setgroups", "deny");
	snprintf(map, sizeof(map), "0 %d 1", uid); put("/proc/self/uid_map", map);
	snprintf(map, sizeof(map), "0 %d 1", gid); put("/proc/self/gid_map", map);
	CHECK(bwrap_up() == EPERM, "nor on a socket of the machine's network, as root of a user namespace");
	close(g_nl);
	g_nl = -1;
}

static int run(void (*fn)(void), int rootless)
{
	pid_t p = fork();
	if (p == 0) {
		if (rootless) ordinary_user();
		else
		if (unshare(CLONE_NEWNET)) { printf("FAIL: unshare(CLONE_NEWNET) errno %d\n", errno); _exit(1); }
		fn();
		fflush(stdout);
		_exit(bad ? 1 : 0);
	}
	int st = 0;
	waitpid(p, &st, 0);
	return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	int ok = 1;
	for (int rootless = getuid() != 0; rootless < 2; rootless++) {
		ok &= run(case_bwrap, rootless);
		ok &= run(case_plain_up, rootless);
	}
	int f = lo_flags();
	if (!(f & IFF_UP)) { printf("FAIL: the first namespace's lo is up\n"); ok = 0; }
	printf(ok ? "OK\n" : "FAIL\n");
	return !ok;
}
