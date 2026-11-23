/* SPDX-License-Identifier: EUPL-1.2 */
/* ifconfig's way of giving a device an address: SIOCSIFADDR sets it with its
 * class's mask, SIOCSIFNETMASK narrows the mask, the subnet is routed out of
 * that device, a mask with a hole is refused, and SIOCGIFBRDADDR follows
 * address and mask (ifconfig printed "Bcast:[NONE SET]" on the modem).
 * eth1 gets its old address back at the end. Root only. Prints OK. */
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <netinet/in.h>

static int fd;

static int set(unsigned long cmd, const char *dev, const char *addr)
{
	struct ifreq r;
	memset(&r, 0, sizeof r);
	strncpy(r.ifr_name, dev, IFNAMSIZ - 1);
	struct sockaddr_in *sin = (struct sockaddr_in *)&r.ifr_addr;
	sin->sin_family = AF_INET;
	inet_pton(AF_INET, addr, &sin->sin_addr);
	return ioctl(fd, cmd, &r);
}

static const char *get(unsigned long cmd, const char *dev, char *out)
{
	struct ifreq r;
	memset(&r, 0, sizeof r);
	strncpy(r.ifr_name, dev, IFNAMSIZ - 1);
	if (ioctl(fd, cmd, &r) < 0) return "error";
	return inet_ntop(AF_INET, &((struct sockaddr_in *)&r.ifr_addr)->sin_addr, out, 16);
}

/* the source address the kernel picks for dst: the route's device's */
static const char *source_for(const char *dst, char *out)
{
	int u = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(9) }, me;
	socklen_t l = sizeof me;
	inet_pton(AF_INET, dst, &a.sin_addr);
	if (connect(u, (struct sockaddr *)&a, sizeof a) < 0 || getsockname(u, (struct sockaddr *)&me, &l) < 0) {
		close(u);
		return "no route";
	}
	close(u);
	return inet_ntop(AF_INET, &me.sin_addr, out, 16);
}

int main(void)
{
	char old_ip[16], old_mask[16], b[16];
	fd = socket(AF_INET, SOCK_DGRAM, 0);
	if (fd < 0) { printf("FAIL: socket\n"); return 1; }
	strcpy(old_ip, get(SIOCGIFADDR, "eth1", b));
	strcpy(old_mask, get(SIOCGIFNETMASK, "eth1", b));
	const char *bad = NULL;

	if (set(SIOCSIFADDR, "eth1", "172.20.1.5") < 0) { printf("FAIL: SIOCSIFADDR: %s\n", strerror(errno)); return 1; }
	if (strcmp(get(SIOCGIFADDR, "eth1", b), "172.20.1.5")) bad = "address not set";
	else if (strcmp(get(SIOCGIFNETMASK, "eth1", b), "255.255.0.0")) bad = "class B mask not given";
	else if (strcmp(get(SIOCGIFBRDADDR, "eth1", b), "172.20.255.255")) bad = "broadcast not the class B subnet's";
	else if (set(SIOCSIFNETMASK, "eth1", "255.255.255.0") < 0) bad = "SIOCSIFNETMASK refused";
	else if (strcmp(get(SIOCGIFNETMASK, "eth1", b), "255.255.255.0")) bad = "mask not set";
	else if (strcmp(get(SIOCGIFBRDADDR, "eth1", b), "172.20.1.255")) bad = "broadcast did not follow the mask";
	else if (strcmp(source_for("172.20.1.9", b), "172.20.1.5")) bad = "subnet not routed out of eth1";
	else if (set(SIOCSIFNETMASK, "eth1", "255.0.255.0") == 0 || errno != EINVAL) bad = "mask with a hole taken";

	set(SIOCSIFADDR, "eth1", old_ip);
	set(SIOCSIFNETMASK, "eth1", old_mask);
	if (!bad && strcmp(get(SIOCGIFADDR, "eth1", b), old_ip)) bad = "old address not back";
	if (bad) { printf("FAIL: %s (%s)\n", bad, b); return 1; }
	printf("OK\n");
	return 0;
}
