/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* test_linknotify: a socket that joined RTNLGRP_LINK hears RTM_NEWLINK from
 * the kernel when a device's state changes, as on Linux (rtmsg_ifinfo).
 * NetworkManager waits for it: on Casper the carrier came after
 * NetworkManager started, no message came, DHCP never ran and the machine
 * stayed off the network. Root sets a non-loopback device down and up again;
 * each change must bring an RTM_NEWLINK for that index, the "up" one with IFF_UP.
 */
#include <errno.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

static int fails;
static void check(const char *what, int ok)
{
	if (!ok) { printf("FAIL %s (errno %d)\n", what, errno); fails++; }
}

/* waits up to 2 s for an RTM_NEWLINK of index idx from the kernel; its flags in *fl */
static int wait_newlink(int nl, int idx, unsigned *fl)
{
	char buf[8192];
	for (int round = 0; round < 20; round++) {
		struct pollfd p = { nl, POLLIN, 0 };
		if (poll(&p, 1, 100) <= 0) continue;
		struct sockaddr_nl from;
		socklen_t fl_len = sizeof from;
		ssize_t n = recvfrom(nl, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl_len);
		if (n <= 0) continue;
		if (from.nl_pid != 0) continue;   /* only the kernel's */
		for (struct nlmsghdr *h = (struct nlmsghdr *)buf; NLMSG_OK(h, (size_t)n); h = NLMSG_NEXT(h, n)) {
			if (h->nlmsg_type != RTM_NEWLINK) continue;
			struct ifinfomsg *ifi = NLMSG_DATA(h);
			if (ifi->ifi_index == idx) { *fl = ifi->ifi_flags; return 1; }
		}
	}
	return 0;
}

static int set_up(int fd, const char *name, int up)
{
	struct ifreq r;
	memset(&r, 0, sizeof r);
	strncpy(r.ifr_name, name, IFNAMSIZ - 1);
	if (ioctl(fd, SIOCGIFFLAGS, &r) != 0) return -1;
	if (up) r.ifr_flags |= IFF_UP; else r.ifr_flags &= ~IFF_UP;
	return ioctl(fd, SIOCSIFFLAGS, &r);
}

int main(void)
{
	struct if_nameindex *ni = if_nameindex(), *p;
	const char *dev = NULL;
	int idx = 0;
	for (p = ni; p && p->if_index; p++)
		if (strcmp(p->if_name, "lo") != 0) { dev = p->if_name; idx = (int)p->if_index; break; }
	if (!dev) { printf("SKIP no device but lo\nOK\n"); return 0; }

	int nl = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	struct sockaddr_nl a = { .nl_family = AF_NETLINK, .nl_groups = RTMGRP_LINK };
	check("netlink bind RTMGRP_LINK", nl >= 0 && bind(nl, (struct sockaddr *)&a, sizeof a) == 0);
	int fd = socket(AF_INET, SOCK_DGRAM, 0);

	unsigned fl = 0;
	/* start from up (a new device is down), and drop what that said */
	check("set up first", set_up(fd, dev, 1) == 0);
	usleep(300000);
	char junk[8192];
	while (recv(nl, junk, sizeof junk, MSG_DONTWAIT) > 0) ;
	check("set down", set_up(fd, dev, 0) == 0);
	check("RTM_NEWLINK after down", wait_newlink(nl, idx, &fl));
	check("down message without IFF_UP", !(fl & IFF_UP));
	check("set up", set_up(fd, dev, 1) == 0);
	check("RTM_NEWLINK after up", wait_newlink(nl, idx, &fl));
	check("up message with IFF_UP", fl & IFF_UP);

	if_freenameindex(ni);
	close(fd); close(nl);
	if (fails) return 1;
	printf("OK\n");
	return 0;
}
