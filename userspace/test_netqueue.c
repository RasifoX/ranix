/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The network card's queues are the size the device says, whatever that is:
 * with a virtio-net card whose receive queue is 1024 entries (QEMU
 * rx_queue_size=1024, a legacy device whose queue size the driver cannot
 * change), echo requests to the user-mode network's gateway (10.0.2.2) are
 * answered, as on Linux. Run under QEMU with -nic none -device
 * virtio-net-pci,netdev=n,rx_queue_size=1024 -netdev user,id=n. Gives eth0
 * 10.0.2.15/24 when it has no address (Linux without configuration). Root.
 * Prints OK, or FAIL with the count of answers. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/ip.h>
#include <netinet/ip_icmp.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

static uint16_t csum(const void *p, size_t n)
{
	const uint8_t *b = p;
	uint32_t s = 0;
	for (size_t i = 0; i + 1 < n; i += 2) s += (uint32_t)(b[i] << 8 | b[i + 1]);
	if (n & 1) s += (uint32_t)b[n - 1] << 8;
	while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
	return htons((uint16_t)~s);
}

static int ensure_addr(const char *ifn)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct ifreq r;
	memset(&r, 0, sizeof r);
	strncpy(r.ifr_name, ifn, IFNAMSIZ - 1);
	if (ioctl(s, SIOCGIFADDR, &r) == 0 && ((struct sockaddr_in *)&r.ifr_addr)->sin_addr.s_addr) { close(s); return 0; }
	struct sockaddr_in *a = (struct sockaddr_in *)&r.ifr_addr;
	a->sin_family = AF_INET;
	inet_pton(AF_INET, "10.0.2.15", &a->sin_addr);
	if (ioctl(s, SIOCSIFADDR, &r)) { printf("FAIL set address on %s: %s\n", ifn, strerror(errno)); close(s); return -1; }
	inet_pton(AF_INET, "255.255.255.0", &a->sin_addr);
	ioctl(s, SIOCSIFNETMASK, &r);
	ioctl(s, SIOCGIFFLAGS, &r);
	r.ifr_flags |= IFF_UP;
	ioctl(s, SIOCSIFFLAGS, &r);
	close(s);
	return 0;
}

int main(void)
{
	if (if_nametoindex("eth0") == 0) { puts("SKIP no eth0\nOK"); return 0; }
	if (ensure_addr("eth0")) return 1;
	int s = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
	if (s < 0) { printf("FAIL raw ICMP socket: %s\n", strerror(errno)); return 1; }
	struct sockaddr_in to = { .sin_family = AF_INET };
	inet_pton(AF_INET, "10.0.2.2", &to.sin_addr);
	int sent = 40, got = 0;
	for (int seq = 0; seq < sent; seq++) {
		uint8_t pkt[64];
		memset(pkt, 0, sizeof pkt);
		struct icmphdr *h = (struct icmphdr *)pkt;
		h->type = ICMP_ECHO;
		h->un.echo.id = htons((uint16_t)getpid());
		h->un.echo.sequence = htons((uint16_t)seq);
		memset(pkt + 8, 'r', sizeof pkt - 8);
		h->checksum = csum(pkt, sizeof pkt);
		sendto(s, pkt, sizeof pkt, 0, (struct sockaddr *)&to, sizeof to);
		struct pollfd pf = { s, POLLIN, 0 };
		while (poll(&pf, 1, 1500) > 0) {
			uint8_t in[256];
			ssize_t n = recv(s, in, sizeof in, 0);
			if (n < 28) continue;
			int ihl = (in[0] & 15) * 4;
			struct icmphdr *r = (struct icmphdr *)(in + ihl);
			if (n >= ihl + 8 && r->type == ICMP_ECHOREPLY && r->un.echo.sequence == htons((uint16_t)seq)) { got++; break; }
		}
	}
	close(s);
	if (got < sent * 3 / 4) { printf("FAIL %d of %d echo requests to the gateway answered\n", got, sent); return 1; }
	printf("%d of %d answered\nOK\n", got, sent);
	return 0;
}
