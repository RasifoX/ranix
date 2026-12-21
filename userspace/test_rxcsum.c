/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A datagram whose checksum does not add up never reaches a socket and is
 * never answered, as on Linux: an IPv4 header checksum, a UDP checksum, a TCP
 * SYN's checksum and an ICMP echo's checksum, each wrong, while the same
 * datagram with the right checksum (and a UDP one with none, 0) goes through.
 * Needs a peer on eth0 that sends them: QEMU -netdev socket to a helper that
 * answers ARP as 10.0.2.2 and sends the frames once this test says hello to
 * 10.0.2.2:7000 (the VDS's secf-netinject.py); it reports what it saw the
 * guest answer in a VERDICT datagram. SKIP when nothing comes from a peer in
 * 20 s (the suite's own network has none). Gives eth0 10.0.2.15/24 when it
 * has no address (Linux without configuration). Root. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } while (0)

static void ensure_addr(void)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct ifreq r;
	memset(&r, 0, sizeof r);
	strcpy(r.ifr_name, "eth0");
	if (ioctl(s, SIOCGIFADDR, &r) == 0 && ((struct sockaddr_in *)&r.ifr_addr)->sin_addr.s_addr) { close(s); return; }
	struct sockaddr_in *a = (struct sockaddr_in *)&r.ifr_addr;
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

int main(void)
{
	if (if_nametoindex("eth0") == 0) { puts("SKIP no eth0\nOK"); return 0; }
	ensure_addr();
	int u = socket(AF_INET, SOCK_DGRAM, 0), t = socket(AF_INET, SOCK_STREAM, 0), one = 1;
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(7001) };
	setsockopt(t, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	if (bind(u, (struct sockaddr *)&a, sizeof a)) { FAIL("bind udp: %s", strerror(errno)); return 1; }
	a.sin_port = htons(7002);
	if (bind(t, (struct sockaddr *)&a, sizeof a) || listen(t, 8)) { FAIL("tcp listen: %s", strerror(errno)); return 1; }
	struct sockaddr_in peer = { .sin_family = AF_INET, .sin_port = htons(7000) };
	inet_pton(AF_INET, "10.0.2.2", &peer.sin_addr);
	int seen_a = 0, seen_bbad = 0, seen_bgood = 0, seen_z = 0, tb = -1, tg = -1, ib = -1, ig = -1;
	time_t start = time(NULL), end = start + 120, hello = 0;
	int heard = 0;
	while (time(NULL) < end && tb < 0) {
		if (!heard && time(NULL) > start + 20) { puts("SKIP no peer sending on eth0 (needs secf-netinject.py)\nOK"); return 0; }
		if (time(NULL) != hello) { sendto(u, "hello", 5, 0, (struct sockaddr *)&peer, sizeof peer); hello = time(NULL); }
		struct pollfd pf = { u, POLLIN, 0 };
		if (poll(&pf, 1, 300) <= 0) continue;
		char b[256];
		ssize_t n = recv(u, b, sizeof b - 1, 0);
		if (n <= 0) continue;
		b[n] = 0;
		heard = 1;
		if (!strcmp(b, "A-bad")) seen_a = 1;
		else if (!strcmp(b, "B-bad")) seen_bbad = 1;
		else if (!strcmp(b, "B-good")) seen_bgood = 1;
		else if (!strcmp(b, "Z-none")) seen_z = 1;
		else if (!strncmp(b, "VERDICT", 7))
			sscanf(b, "VERDICT tcp_bad=%d tcp_good=%d icmp_bad=%d icmp_good=%d", &tb, &tg, &ib, &ig);
	}
	if (tb < 0) { FAIL("the peer sent datagrams but no verdict"); return 1; }
	if (seen_a) FAIL("a datagram with a wrong IPv4 header checksum reached the socket");
	if (seen_bbad) FAIL("a UDP datagram with a wrong checksum reached the socket");
	if (!seen_bgood) FAIL("the UDP datagram with the right checksum did not arrive");
	if (!seen_z) FAIL("the UDP datagram without a checksum (0) did not arrive");
	if (tb) FAIL("a TCP SYN with a wrong checksum was answered (%d segments)", tb);
	if (!tg) FAIL("the TCP SYN with the right checksum was not answered");
	if (ib) FAIL("an ICMP echo with a wrong checksum was answered");
	if (!ig) FAIL("the ICMP echo with the right checksum was not answered");
	if (fails) return 1;
	puts("OK");
	return 0;
}
