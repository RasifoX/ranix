/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A frame that arrives interrupts at once, and on a PCI card by a message of the
 * receive queue's own (MSI-X), not over the shared interrupt line: 60 echo
 * requests to the user-mode network's gateway (10.0.2.2), 7 ms apart on a
 * machine otherwise idle, are answered within 2 ms in the median, and the
 * message interrupts of /proc/interrupts that name virtio grow by about one for
 * each. Ranix's virtio-net driver used the line, whose every interrupt costs a
 * read of the device and the controller's acknowledgement. Run under QEMU with
 * a virtio-net card on -netdev user. Gives eth0 10.0.2.15/24 when it has no
 * address (Linux without configuration). Root. Prints OK, or FAIL and why. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/ip_icmp.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define SENT   60
#define GAP_US 7000
#define MAX_US 2000

static double now_us(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec * 1e6 + (double)t.tv_nsec / 1e3;
}

static uint16_t csum(const void *p, size_t n)
{
	const uint8_t *b = p;
	uint32_t s = 0;
	for (size_t i = 0; i + 1 < n; i += 2) s += (uint32_t)(b[i] << 8 | b[i + 1]);
	while (s >> 16) s = (s & 0xFFFF) + (s >> 16);
	return htons((uint16_t)~s);
}

static void ensure_addr(void)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct ifreq r;
	memset(&r, 0, sizeof r);
	strcpy(r.ifr_name, "eth0");
	struct sockaddr_in *a = (struct sockaddr_in *)&r.ifr_addr;
	if (ioctl(s, SIOCGIFADDR, &r) == 0 && a->sin_addr.s_addr) { close(s); return; }
	a->sin_family = AF_INET;
	inet_pton(AF_INET, "10.0.2.15", &a->sin_addr);
	ioctl(s, SIOCSIFADDR, &r);
	inet_pton(AF_INET, "255.255.255.0", &a->sin_addr);
	ioctl(s, SIOCSIFNETMASK, &r);
	ioctl(s, SIOCGIFFLAGS, &r);
	r.ifr_flags |= IFF_UP;
	ioctl(s, SIOCSIFFLAGS, &r);
	close(s);
}

/* the message interrupts of virtio devices so far, over all CPUs; a line is
 * "NR: count count ... PCI-MSI... name" */
static long msi_count(void)
{
	char line[4096];
	long sum = 0;
	FILE *f = fopen("/proc/interrupts", "r");
	while (f && fgets(line, sizeof line, f)) {
		char *p = strchr(line, ':');
		if (!p || !strstr(line, "MSI") || !strstr(line, "virtio")) continue;
		for (p++;;) {
			char *end;
			long v = strtol(p, &end, 10);
			if (end == p || (*end != ' ' && *end != '\t')) break;
			sum += v;
			p = end;
		}
	}
	if (f) fclose(f);
	return sum;
}

static int cmp(const void *a, const void *b)
{
	double x = *(const double *)a, y = *(const double *)b;
	return x < y ? -1 : x > y;
}

int main(void)
{
	if (if_nametoindex("eth0") == 0) { puts("SKIP no eth0\nOK"); return 0; }
	ensure_addr();
	int s = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP), got = 0;
	if (s < 0) { perror("FAIL raw ICMP socket"); return 1; }
	struct sockaddr_in to = { .sin_family = AF_INET };
	inet_pton(AF_INET, "10.0.2.2", &to.sin_addr);
	double lat[SENT];
	long before = msi_count();
	for (int seq = 0; seq < SENT; seq++) {
		uint8_t pkt[64] = { 0 }, in[256];
		struct icmphdr *h = (struct icmphdr *)pkt;
		h->type = ICMP_ECHO;
		h->un.echo.id = htons((uint16_t)getpid());
		h->un.echo.sequence = htons((uint16_t)seq);
		h->checksum = csum(pkt, sizeof pkt);
		double t0 = now_us();
		sendto(s, pkt, sizeof pkt, 0, (struct sockaddr *)&to, sizeof to);
		struct pollfd pf = { s, POLLIN, 0 };
		while (poll(&pf, 1, 1000) > 0) {
			ssize_t n = recv(s, in, sizeof in, 0);
			int ihl = (in[0] & 15) * 4;
			struct icmphdr *r = (struct icmphdr *)(in + ihl);
			if (n >= ihl + 8 && r->type == ICMP_ECHOREPLY && r->un.echo.sequence == htons((uint16_t)seq)) {
				lat[got++] = now_us() - t0;
				break;
			}
		}
		usleep(GAP_US);
	}
	long irqs = msi_count() - before;
	close(s);
	if (got < SENT * 3 / 4) { printf("FAIL %d of %d echo requests to the gateway answered\n", got, SENT); return 1; }
	qsort(lat, (size_t)got, sizeof lat[0], cmp);
	printf("%d of %d answered, median %.0f us, 90%% within %.0f us, %ld message interrupts\n",
	       got, SENT, lat[got / 2], lat[got * 9 / 10], irqs);
	if (lat[got / 2] > MAX_US) { printf("FAIL the median answer took %.0f us, at most %d expected\n", lat[got / 2], MAX_US); return 1; }
#ifdef __x86_64__   /* elsewhere the card is not on PCI */
	if (irqs < got * 3 / 4) { printf("FAIL %ld message interrupts for %d frames\n", irqs, got); return 1; }
#endif
	puts("OK");
	return 0;
}
