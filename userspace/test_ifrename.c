/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* test_ifrename: a network card gets another name, as udev gives every card one
 * by its place in the machine ("enp3s0"), and says the address it came with, by
 * which netplan and systemd's .link files find it. An installed Debian or
 * Ubuntu configures its card under that name: without the rename it has no
 * network. On the first device that is not loopback, as root:
 *   - RTM_SETLINK with an index and IFLA_IFNAME, and SIOCSIFNAME, rename it; the
 *     index stays, the old name is gone from the ioctls, /sys and /proc
 *   - a listener hears RTM_NEWLINK with the new name, and udev a "move" event
 *     with the old path; name_assign_type becomes 4
 *   - a name in use is EEXIST, a bad one EINVAL, one too long ERANGE, "%d" takes
 *     the first free number, and all of it needs CAP_NET_ADMIN
 *   - IFLA_PERM_ADDRESS and ETHTOOL_GPERMADDR; ETHTOOL_GDRVINFO's driver
 * The device is set down for it (Linux before 6.2 asks for that) and gets its
 * name back. Usage: test_ifrename */
#include <arpa/inet.h>
#include <errno.h>
#include <linux/ethtool.h>
#include <linux/if.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <linux/sockios.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef IFLA_PERM_ADDRESS
#define IFLA_PERM_ADDRESS 54
#endif

unsigned if_nametoindex(const char *);
char *if_indextoname(unsigned, char *);

static int fails, sk;
static void check(const char *what, int ok)
{
	if (!ok) { printf("FAIL %s (errno %d %s)\n", what, errno, strerror(errno)); fails++; }
}

static int nl_open(int proto, unsigned groups)
{
	int s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, proto);
	struct sockaddr_nl a = { .nl_family = AF_NETLINK, .nl_groups = groups };
	if (s >= 0 && bind(s, (struct sockaddr *)&a, sizeof a)) { close(s); return -1; }
	return s;
}

/* RTM_SETLINK idx with IFLA_IFNAME name: 0 or the errno it was answered with */
static int nl_name(int idx, const char *name)
{
	struct { struct nlmsghdr h; struct ifinfomsg i; char a[128]; } q;
	memset(&q, 0, sizeof q);
	size_t l = strlen(name) + 1;
	struct rtattr *a = (struct rtattr *)q.a;
	a->rta_type = IFLA_IFNAME;
	a->rta_len = (unsigned short)RTA_LENGTH(l);
	memcpy(RTA_DATA(a), name, l);
	q.h.nlmsg_len = NLMSG_LENGTH(sizeof q.i) + RTA_SPACE(l);
	q.h.nlmsg_type = RTM_SETLINK;
	q.h.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
	q.i.ifi_index = idx;
	int s = nl_open(NETLINK_ROUTE, 0);
	char r[4096];
	if (s < 0 || send(s, &q, q.h.nlmsg_len, 0) < 0) return -1;
	ssize_t n = recv(s, r, sizeof r, 0);
	close(s);
	struct nlmsghdr *h = (struct nlmsghdr *)r;
	if (n < (ssize_t)NLMSG_LENGTH(sizeof(struct nlmsgerr)) || h->nlmsg_type != NLMSG_ERROR) return -1;
	return -((struct nlmsgerr *)NLMSG_DATA(h))->error;
}

/* an attribute of link idx, by RTM_GETLINK: its length, -1 when it is not there */
static int nl_attr(int idx, int want, void *out, int cap)
{
	struct { struct nlmsghdr h; struct ifinfomsg i; } q = { { sizeof q, RTM_GETLINK, NLM_F_REQUEST, 1, 0 }, { .ifi_index = idx } };
	static char r[32768];
	int s = nl_open(NETLINK_ROUTE, 0), got = -1;
	if (s < 0 || send(s, &q, sizeof q, 0) < 0) return -2;
	ssize_t n = recv(s, r, sizeof r, 0);
	close(s);
	struct nlmsghdr *h = (struct nlmsghdr *)r;
	if (n <= 0 || h->nlmsg_type != RTM_NEWLINK) return -2;
	int l = (int)IFLA_PAYLOAD(h);
	for (struct rtattr *a = IFLA_RTA(NLMSG_DATA(h)); RTA_OK(a, l); a = RTA_NEXT(a, l))
		if ((a->rta_type & 0x3fff) == want) {
			got = (int)RTA_PAYLOAD(a);
			memcpy(out, RTA_DATA(a), (size_t)(got < cap ? got : cap));
		}
	return got;
}

static int io_name(const char *from, const char *to)
{
	struct ifreq r;
	memset(&r, 0, sizeof r);
	strncpy(r.ifr_name, from, IFNAMSIZ - 1);
	memcpy(r.ifr_newname, to, strnlen(to, IFNAMSIZ));
	return ioctl(sk, SIOCSIFNAME, &r) ? errno : 0;
}

static int set_up(const char *name, int up)
{
	struct ifreq r;
	memset(&r, 0, sizeof r);
	strncpy(r.ifr_name, name, IFNAMSIZ - 1);
	if (ioctl(sk, SIOCGIFFLAGS, &r)) return -1;
	if (up) r.ifr_flags |= IFF_UP; else r.ifr_flags &= ~IFF_UP;
	return ioctl(sk, SIOCSIFFLAGS, &r);
}

static int ethtool(const char *name, void *data)
{
	struct ifreq r;
	memset(&r, 0, sizeof r);
	strncpy(r.ifr_name, name, IFNAMSIZ - 1);
	r.ifr_data = data;
	return ioctl(sk, SIOCETHTOOL, &r) ? errno : 0;
}

static int there(const char *dir, const char *name)
{
	char p[256];
	struct stat st;
	snprintf(p, sizeof p, "%s/%s", dir, name);
	return stat(p, &st) == 0;
}

static void slurp(const char *p, char *b, size_t cap)
{
	FILE *f = fopen(p, "r");
	size_t n = f ? fread(b, 1, cap - 1, f) : 0;
	b[n] = '\0';
	if (f) fclose(f);
}

/* a message on s, within 3 s, that has() takes */
static int hear(int s, int (*has)(const char *, ssize_t, const char *, const char *), const char *a, const char *b)
{
	static char m[16384];
	for (int k = 0; k < 30; k++) {
		struct pollfd p = { s, POLLIN, 0 };
		if (poll(&p, 1, 100) <= 0) continue;
		ssize_t n = recv(s, m, sizeof m, 0);
		if (n > 0 && has(m, n, a, b)) return 1;
	}
	return 0;
}

static int has_newlink(const char *m, ssize_t n, const char *name, const char *unused)
{
	(void)unused;
	for (struct nlmsghdr *h = (struct nlmsghdr *)m; NLMSG_OK(h, (size_t)n); h = NLMSG_NEXT(h, n)) {
		int l = (int)IFLA_PAYLOAD(h);
		if (h->nlmsg_type != RTM_NEWLINK) continue;
		for (struct rtattr *a = IFLA_RTA(NLMSG_DATA(h)); RTA_OK(a, l); a = RTA_NEXT(a, l))
			if (a->rta_type == IFLA_IFNAME && !strcmp(RTA_DATA(a), name)) return 1;
	}
	return 0;
}

static int ends(const char *s, const char *end)
{
	size_t a = strlen(s), b = strlen(end);
	return a >= b && !strcmp(s + a - b, end);
}

/* "move@.../net/NEW" with DEVPATH_OLD=.../net/OLD and INTERFACE=NEW */
static int has_move(const char *m, ssize_t n, const char *now, const char *old)
{
	char e_now[64], e_old[64], e_if[64];
	int o = 0, i = 0;
	snprintf(e_now, sizeof e_now, "/net/%s", now);
	snprintf(e_old, sizeof e_old, "/net/%s", old);
	snprintf(e_if, sizeof e_if, "INTERFACE=%s", now);
	if (strncmp(m, "move@", 5) || !ends(m, e_now)) return 0;
	for (const char *p = m; p < m + n; p += strlen(p) + 1) {
		if (!strncmp(p, "DEVPATH_OLD=/", 13) && ends(p, e_old)) o = 1;
		if (!strcmp(p, e_if)) i = 1;
	}
	return o && i;
}

static void renamed(const char *how, int idx, const char *now, const char *old)
{
	char w[128], b[IFNAMSIZ] = "", t[4096], p[128];
	snprintf(w, sizeof w, "%s: index %d is %s now", how, idx, now);
	check(w, if_indextoname((unsigned)idx, b) && !strcmp(b, now) && (int)if_nametoindex(now) == idx);
	snprintf(w, sizeof w, "%s: no %s any more", how, old);
	check(w, if_nametoindex(old) == 0 && errno == ENODEV);
	snprintf(w, sizeof w, "%s: /sys/class/net", how);
	check(w, there("/sys/class/net", now) && !there("/sys/class/net", old));
	snprintf(w, sizeof w, "%s: /proc/sys/net/ipv4/conf", how);
	check(w, there("/proc/sys/net/ipv4/conf", now) && !there("/proc/sys/net/ipv4/conf", old));
	slurp("/proc/net/dev", t, sizeof t);
	snprintf(p, sizeof p, "%s:", now);
	char *at = strstr(t, p);
	snprintf(w, sizeof w, "%s: /proc/net/dev", how);
	check(w, at && at > t && (at[-1] == ' ' || at[-1] == '\n'));
	snprintf(p, sizeof p, "/sys/class/net/%s/name_assign_type", now);
	slurp(p, t, sizeof t);
	snprintf(w, sizeof w, "%s: name_assign_type is 4 (%.10s)", how, t);
	check(w, !strcmp(t, "4\n"));
}

static void addresses(int idx, const char *name)
{
	uint8_t mac[32] = { 0 }, perm[32] = { 0 }, zero[6] = { 0 };
	uint32_t e[2 + 8] = { ETHTOOL_GPERMADDR, 32 };      /* struct ethtool_perm_addr: cmd, size, data */
	check("IFLA_ADDRESS", nl_attr(idx, IFLA_ADDRESS, mac, 32) == 6);
	check("IFLA_PERM_ADDRESS", nl_attr(idx, IFLA_PERM_ADDRESS, perm, 32) == 6 && memcmp(perm, zero, 6));
	errno = ethtool(name, e);
	check("ETHTOOL_GPERMADDR", !errno && e[1] == 6 && !memcmp(e + 2, perm, 6));
	e[0] = ETHTOOL_GPERMADDR; e[1] = 3;
	errno = ethtool(name, e);
	check("ETHTOOL_GPERMADDR with room for 3 is ETOOSMALL", errno == 525);
	check("lo came with no address", nl_attr(1, IFLA_PERM_ADDRESS, perm, 32) == -1);
	struct ethtool_drvinfo d = { .cmd = ETHTOOL_GDRVINFO };
	errno = ethtool(name, &d);
	check("ETHTOOL_GDRVINFO says the driver", !errno && d.driver[0] && d.version[0]);
	unsigned b1, b2, b3, fn;
	check("and where it is", sscanf(d.bus_info, "%x:%x:%x.%x", &b1, &b2, &b3, &fn) == 4);
	check("not the bus's driver but the card's", strcmp(d.driver, "virtio-pci") != 0);
	printf("  %s: driver %s at %s\n", name, d.driver, d.bus_info);
	d.cmd = ETHTOOL_GDRVINFO;
	errno = ethtool("lo", &d);
	check("lo has no driver to name", errno == EOPNOTSUPP);
}

int main(void)
{
	char was[IFNAMSIZ] = "";
	int idx = 0;
	sk = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	for (int i = 1; i < 64 && !idx; i++)
		if (if_indextoname((unsigned)i, was) && strcmp(was, "lo")) idx = i;
	if (!idx) { printf("SKIP ifrename: no device but loopback\n"); return 77; }
	if (geteuid()) { printf("SKIP ifrename: needs root\n"); return 77; }
	int up = 0;
	struct ifreq r;
	memset(&r, 0, sizeof r);
	memcpy(r.ifr_name, was, IFNAMSIZ);
	if (!ioctl(sk, SIOCGIFFLAGS, &r)) up = !!(r.ifr_flags & IFF_UP);
	addresses(idx, was);

	int rt = nl_open(NETLINK_ROUTE, RTMGRP_LINK), ue = nl_open(NETLINK_KOBJECT_UEVENT, 1);
	check("the listeners", rt >= 0 && ue >= 0);
	check("set down", set_up(was, 0) == 0);

	/* by netlink, as udev does it */
	errno = nl_name(idx, "rnx0");
	check("RTM_SETLINK with a new name", errno == 0);
	if (errno) { set_up(was, up); printf("ifrename: %d failed\n", fails); return 1; }
	check("a listener hears it", hear(rt, has_newlink, "rnx0", NULL));
	check("udev hears a move", hear(ue, has_move, "rnx0", was));
	renamed("netlink", idx, "rnx0", was);
	errno = nl_name(idx, "rnx0");
	check("the name it has already", errno == 0);

	/* by ioctl */
	errno = io_name("rnx0", "rnx-ioctl.7");
	check("SIOCSIFNAME", errno == 0);
	renamed("ioctl", idx, "rnx-ioctl.7", "rnx0");
	errno = io_name("rnx0", "rnx1");
	check("a device that is not there is ENODEV", errno == ENODEV);

	/* what is refused */
	static const struct { const char *n; int e; } bad[] = {
		{ "lo", EEXIST }, { "a/b", EINVAL }, { "a:b", EINVAL }, { "a b", EINVAL }, { ".", EINVAL }, { "..", EINVAL }, { "a%s", EINVAL }, { "a%d%d", EINVAL },
	};
	for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
		char w[64];
		snprintf(w, sizeof w, "\"%s\" is errno %d by netlink", bad[i].n, bad[i].e);
		errno = nl_name(idx, bad[i].n);
		check(w, errno == bad[i].e);
		snprintf(w, sizeof w, "\"%s\" is errno %d by ioctl", bad[i].n, bad[i].e);
		errno = io_name("rnx-ioctl.7", bad[i].n);
		check(w, errno == bad[i].e);
	}
	errno = io_name("rnx-ioctl.7", "");
	check("no name is EINVAL", errno == EINVAL);
	errno = nl_name(idx, "sixteen-letters.");
	check("16 characters are ERANGE", errno == ERANGE);
	errno = nl_name(idx, "fifteen-letters");
	check("15 are not", errno == 0);

	/* a number of the kernel's choice */
	errno = nl_name(idx, "rnx%d");
	check("\"rnx%d\"", errno == 0);
	check("takes the first free number", (int)if_nametoindex("rnx0") == idx);
	errno = nl_name(idx, "rnx%d");
	check("\"rnx%d\" again", errno == 0);
	check("its own number is not free", (int)if_nametoindex("rnx1") == idx);

	/* without the capability */
	fflush(stdout);
	pid_t c = fork();
	if (!c) {
		if (setgid(65534) || setuid(65534)) _exit(3);
		_exit(nl_name(idx, "rnxu") == EPERM && io_name("rnx1", "rnxu") == EPERM ? 0 : 1);
	}
	int st = -1;
	waitpid(c, &st, 0);
	check("others get EPERM", WIFEXITED(st) && WEXITSTATUS(st) == 0);

	errno = nl_name(idx, was);
	check("its own name back", errno == 0);
	if (up) check("set up again", set_up(was, 1) == 0);
	addresses(idx, was);
	printf(fails ? "ifrename: %d failed\n" : "ifrename OK\n", fails);
	return !!fails;
}
