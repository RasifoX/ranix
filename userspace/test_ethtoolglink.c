/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* test_ethtoolglink: SIOCETHTOOL ETHTOOL_GLINK reports a device's carrier, as
 * on Linux. NetworkManager asks it to learn whether carrier detection works;
 * when it failed, NetworkManager took every device's carrier as on and ran
 * DHCP on an unassociated wlan0, holding the boot for a minute in
 * NetworkManager-wait-online.
 *
 * lo always has a carrier (Linux's loopback answers GLINK with 1), an unknown
 * device is ENODEV, and every device the kernel lists answers GLINK with 0 or 1
 * matching IFF_RUNNING in its flags, the carrier netlink shows too.
 */
#include <errno.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef SIOCETHTOOL
#define SIOCETHTOOL 0x8946
#endif
#define ETHTOOL_GLINK 0x0000000a

struct ethtool_value { unsigned int cmd, data; };

static int fails;
static void check(const char *what, int ok)
{
	if (!ok) { printf("FAIL %s (errno %d)\n", what, errno); fails++; }
}

static int glink(int fd, const char *name, unsigned int *data)
{
	struct ethtool_value v = { ETHTOOL_GLINK, 0xdead };
	struct ifreq r;
	memset(&r, 0, sizeof(r));
	strncpy(r.ifr_name, name, IFNAMSIZ - 1);
	r.ifr_data = (char *)&v;
	int rc = ioctl(fd, SIOCETHTOOL, &r);
	*data = v.data;
	return rc;
}

int main(void)
{
	int fd = socket(AF_INET, SOCK_DGRAM, 0);
	check("socket", fd >= 0);
	unsigned int data;

	check("lo GLINK", glink(fd, "lo", &data) == 0);
	check("lo carrier 1", data == 1);

	errno = 0;
	check("unknown device ENODEV", glink(fd, "nosuchdev0", &data) == -1 && errno == ENODEV);

	/* SIOCGIFNAME: index to name, as if_indextoname asks; NetworkManager
	 * asks it before each ethtool call */
	unsigned int loi = if_nametoindex("lo");
	check("lo has an index", loi > 0);
	struct ifreq q;
	memset(&q, 0, sizeof(q));
	q.ifr_ifindex = (int)loi;
	check("SIOCGIFNAME lo", ioctl(fd, SIOCGIFNAME, &q) == 0 && strcmp(q.ifr_name, "lo") == 0);
	q.ifr_ifindex = 9999;
	errno = 0;
	check("SIOCGIFNAME unknown ENODEV", ioctl(fd, SIOCGIFNAME, &q) == -1 && errno == ENODEV);

	struct if_nameindex *ni = if_nameindex(), *p;
	int n = 0;
	for (p = ni; p && p->if_index; p++) {
		struct ifreq r;
		memset(&r, 0, sizeof(r));
		strncpy(r.ifr_name, p->if_name, IFNAMSIZ - 1);
		if (ioctl(fd, SIOCGIFFLAGS, &r) != 0) continue;
		int lower = !!(r.ifr_flags & IFF_RUNNING);
		char what[64];
		snprintf(what, sizeof what, "%s GLINK", p->if_name);
		check(what, glink(fd, p->if_name, &data) == 0);
		snprintf(what, sizeof what, "%s GLINK %u matches running %d", p->if_name, data, lower);
		/* a device set down has no carrier in its flags but may have one */
		if (r.ifr_flags & IFF_UP) check(what, data == (unsigned int)lower);
		n++;
	}
	if (ni) if_freenameindex(ni);
	check("some devices listed", n >= 1);
	close(fd);
	if (fails) return 1;
	printf("OK\n");
	return 0;
}
