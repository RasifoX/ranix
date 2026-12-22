/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* An interface's number and name, and whose interface it is. Every way to ask
 * gives the same number, lo is 1 in every network namespace, and the interface
 * ioctls act on the namespace the socket was made in, not the caller's: the
 * right to change it is asked for there too. An MTU reads the same everywhere.
 * Needs root. Each failure on a line; OK when there is none. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { int e_ = errno; printf("FAIL: "); printf(__VA_ARGS__); \
	printf(" (errno %d)\n", e_); fails++; } } while (0)

static int ask(int s, unsigned long cmd, const char *name, struct ifreq *r)
{
	memset(r, 0, sizeof(*r));
	strncpy(r->ifr_name, name, IFNAMSIZ - 1);
	return ioctl(s, cmd, r);
}

static long sys_num(const char *dev, const char *file)
{
	char p[128], b[32] = "";
	snprintf(p, sizeof(p), "/sys/class/net/%s/%s", dev, file);
	int fd = open(p, O_RDONLY);
	if (fd < 0) return -1;
	ssize_t n = read(fd, b, sizeof(b) - 1);
	close(fd);
	return n > 0 ? atol(b) : -1;
}

static void numbers(int s)
{
	struct ifreq r;
	struct if_nameindex *all = if_nameindex();
	CHECK(all != NULL, "the list of interfaces");
	for (int i = 0; all && all[i].if_index; i++) {
		const char *n = all[i].if_name;
		int ix = (int)all[i].if_index;
		CHECK(ask(s, SIOCGIFINDEX, n, &r) == 0 && r.ifr_ifindex == ix, "%s: ioctl says %d, netlink %d", n, r.ifr_ifindex, ix);
		CHECK(sys_num(n, "ifindex") == ix, "%s: /sys says %ld, netlink %d", n, sys_num(n, "ifindex"), ix);
		memset(&r, 0, sizeof(r));
		r.ifr_ifindex = ix;
		CHECK(ioctl(s, SIOCGIFNAME, &r) == 0 && !strcmp(r.ifr_name, n), "number %d is \"%s\", not \"%s\"", ix, r.ifr_name, n);
		for (int k = 0; k < i; k++) CHECK((int)all[k].if_index != ix, "%s and %s share a number", all[k].if_name, n);
		CHECK(ask(s, SIOCGIFMTU, n, &r) == 0 && sys_num(n, "mtu") == r.ifr_mtu, "%s: /sys says MTU %ld, the ioctl %d", n, sys_num(n, "mtu"), r.ifr_mtu);
		if (!strcmp(n, "lo")) continue;
		int was = r.ifr_mtu;
		r.ifr_mtu = 1400;
		CHECK(ioctl(s, SIOCSIFMTU, &r) == 0, "%s: set the MTU", n);
		CHECK(sys_num(n, "mtu") == 1400, "%s: /sys says MTU %ld after 1400 was set", n, sys_num(n, "mtu"));
		r.ifr_mtu = was;
		CHECK(ioctl(s, SIOCSIFMTU, &r) == 0, "%s: set the MTU back", n);
	}
	if (all) if_freenameindex(all);
	static const int none[] = { 0, -1, 99999 };
	for (int i = 0; i < 3; i++) {
		memset(&r, 0, sizeof(r));
		r.ifr_ifindex = none[i];
		CHECK(ioctl(s, SIOCGIFNAME, &r) == -1 && errno == ENODEV, "number %d names something", none[i]);
	}
}

/* one attribute as text, or "errno N" for a read that failed; "none": no such file */
static const char *attr(const char *dev, const char *file)
{
	static char b[64];
	char p[128];
	snprintf(p, sizeof(p), "/sys/class/net/%s/%s", dev, file);
	int fd = open(p, O_RDONLY);
	if (fd < 0) return "none";
	ssize_t n = read(fd, b, sizeof(b) - 1);
	if (n < 0) snprintf(b, sizeof(b), "errno %d", errno);
	else b[n && b[n - 1] == '\n' ? n - 1 : n] = '\0';
	close(fd);
	return b;
}
#define ATTR(dev, file, want) CHECK(!strcmp(attr(dev, file), want), "%s/%s: \"%s\", not \"%s\"", dev, file, attr(dev, file), want)

/* what monitors and network managers read, for lo; and its counters count */
static void attributes(void)
{
	static const char *const zero[] = { "addr_assign_type", "dev_port", "dormant", "link_mode" };
	for (int i = 0; i < 4; i++) ATTR("lo", zero[i], "0");
	ATTR("lo", "addr_len", "6");
	ATTR("lo", "broadcast", "00:00:00:00:00:00");
	ATTR("lo", "carrier", "1");
	ATTR("lo", "dev_id", "0x0");
	ATTR("lo", "duplex", "errno 22");
	ATTR("lo", "speed", "errno 22");
	ATTR("lo", "flags", "0x9");
	ATTR("lo", "iflink", "1");
	ATTR("lo", "operstate", "unknown");
	ATTR("lo", "tx_queue_len", "1000");
	ATTR("lo", "type", "772");
	long rx = sys_num("lo", "statistics/rx_bytes"), tx = sys_num("lo", "statistics/tx_packets");
	int u = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = htons(9), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	char data[500] = { 0 };
	CHECK(sendto(u, data, sizeof(data), 0, (struct sockaddr *)&to, sizeof(to)) == (ssize_t)sizeof(data), "a datagram to lo");
	close(u);
	usleep(50000);
	CHECK(rx >= 0 && sys_num("lo", "statistics/rx_bytes") >= rx + 500, "rx_bytes went from %ld to %ld", rx, sys_num("lo", "statistics/rx_bytes"));
	CHECK(tx >= 0 && sys_num("lo", "statistics/tx_packets") > tx, "tx_packets stayed at %ld", tx);
	DIR *d = opendir("/sys/class/net/lo/statistics");
	int n = 0;
	for (struct dirent *e; d && (e = readdir(d)); ) if (e->d_name[0] != '.') { n++; CHECK(sys_num("lo/statistics", e->d_name) >= 0, "statistics/%s", e->d_name); }
	CHECK(n == 24, "%d files in statistics/, not 24", n);
	if (d) closedir(d);
}

static int up(int s)
{
	struct ifreq r;
	return ask(s, SIOCGIFFLAGS, "lo", &r) == 0 ? !!(r.ifr_flags & IFF_UP) : -1;
}

/* old: a socket of the first namespace, where lo is up. user: with a user
 * namespace too, whose root has no say over the first network. */
static void left(int old, int user)
{
	const char *w = user ? "user and net" : "net";
	if (unshare(CLONE_NEWNET | (user ? CLONE_NEWUSER : 0)) != 0) {
		CHECK(0, "unshare %s", w);
		return;
	}
	int own = socket(AF_INET, SOCK_DGRAM, 0);
	CHECK(own >= 0, "%s: a socket", w);
	CHECK(if_nametoindex("lo") == 1, "%s: lo is number %u", w, if_nametoindex("lo"));
	CHECK(up(own) == 0, "%s: the new lo is up", w);
	CHECK(up(old) == 1, "%s: the old socket shows the new namespace's lo", w);
	struct ifreq r;
	ask(old, SIOCGIFFLAGS, "lo", &r);
	r.ifr_flags |= IFF_UP;
	int e = ioctl(old, SIOCSIFFLAGS, &r) == 0 ? 0 : errno;
	CHECK(e == (user ? EPERM : 0), "%s: lo up through the old socket: errno %d", w, e);
	CHECK(up(own) == 0, "%s: that set the new lo up", w);
	ask(own, SIOCGIFFLAGS, "lo", &r);
	r.ifr_flags |= IFF_UP;
	CHECK(ioctl(own, SIOCSIFFLAGS, &r) == 0 && up(own) == 1, "%s: lo up through its own socket", w);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (access("/sys/class/net", F_OK) != 0) mount("sysfs", "/sys", "sysfs", 0, NULL);
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	CHECK(s >= 0, "a socket");
	struct ifreq r;
	ask(s, SIOCGIFFLAGS, "lo", &r);
	r.ifr_flags |= IFF_UP;
	CHECK(ioctl(s, SIOCSIFFLAGS, &r) == 0, "lo up");
	numbers(s);
	attributes();
	for (int user = 0; user < 2; user++) {
		pid_t p = fork();
		if (p == 0) { fails = 0; left(s, user); _exit(fails > 100 ? 100 : fails); }
		int st = 0;
		waitpid(p, &st, 0);
		CHECK(st == 0, "part %d: status 0x%x", user, st);
	}
	if (!fails) printf("OK\n");
	return fails ? 1 : 0;
}
