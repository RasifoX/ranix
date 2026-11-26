/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* libpcap's capture, by hand: a TPACKET_V2 receive ring on a packet socket
 * bound to lo, mmapped. A UDP datagram to 127.0.0.1 must show up in the ring
 * both ways, as Linux gives a tap (PACKET_OUTGOING as it leaves, PACKET_HOST as
 * it arrives), at Linux's offsets (tp_net 80, tp_mac 66 for SOCK_RAW), with its
 * payload; poll says POLLIN; a frame given back is reused; PACKET_STATISTICS
 * counts; the mapping stays readable after the socket closes, until munmap.
 * Runs as root (CAP_NET_RAW). Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/if_packet.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

#define BLOCK 4096
#define NBLOCK 8
#define FRAME 2048

int main(void)
{
	int fd = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
	if (fd < 0) { printf("FAIL socket: %s\n", strerror(errno)); puts("FAIL"); return 1; }
	struct sockaddr_ll a = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_ALL),
	                         .sll_ifindex = (int)if_nametoindex("lo") };
	CHECK(bind(fd, (struct sockaddr *)&a, sizeof a) == 0, "bind lo: %s", strerror(errno));
	int v = TPACKET_V2;
	CHECK(setsockopt(fd, SOL_PACKET, PACKET_VERSION, &v, sizeof v) == 0, "PACKET_VERSION V2: %s", strerror(errno));
	socklen_t l = sizeof v;
	v = TPACKET_V2;
	CHECK(getsockopt(fd, SOL_PACKET, PACKET_HDRLEN, &v, &l) == 0 && v == 32, "PACKET_HDRLEN V2: %d", v);
	struct tpacket_req req = { BLOCK, NBLOCK, FRAME, NBLOCK * (BLOCK / FRAME) };
	CHECK(setsockopt(fd, SOL_PACKET, PACKET_RX_RING, &req, sizeof req) == 0, "PACKET_RX_RING: %s", strerror(errno));
	CHECK(setsockopt(fd, SOL_PACKET, PACKET_RX_RING, &req, sizeof req) == -1 && errno == EBUSY,
	      "a second ring: errno %d, want EBUSY", errno);
	size_t sz = (size_t)BLOCK * NBLOCK;
	uint8_t *ring = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	CHECK(ring != MAP_FAILED, "mmap the ring: %s", strerror(errno));
	if (ring == MAP_FAILED) { puts("FAIL"); return 1; }
	struct tpacket_stats st;
	l = sizeof st;
	getsockopt(fd, SOL_PACKET, PACKET_STATISTICS, &st, &l);   /* start from 0 */

	int u = socket(AF_INET, SOCK_DGRAM, 0), r = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	bind(r, (struct sockaddr *)&to, sizeof to);
	l = sizeof to;
	getsockname(r, (struct sockaddr *)&to, &l);
	const char msg[] = "ranix-ring-capture";
	CHECK(sendto(u, msg, sizeof msg, 0, (struct sockaddr *)&to, sizeof to) == (ssize_t)sizeof msg, "sendto");

	int got_out = 0, got_in = 0, frames = NBLOCK * (BLOCK / FRAME);
	for (int tries = 0; tries < 20 && !(got_out && got_in); tries++) {
		struct pollfd p = { .fd = fd, .events = POLLIN };
		if (poll(&p, 1, 100) <= 0) continue;
		for (int i = 0; i < frames; i++) {
			uint8_t *f = ring + i * FRAME;
			struct tpacket2_hdr *h = (struct tpacket2_hdr *)f;
			if (!(h->tp_status & TP_STATUS_USER)) continue;
			struct sockaddr_ll *ll = (struct sockaddr_ll *)(f + TPACKET_ALIGN(sizeof *h));
			if (h->tp_net == 80 && h->tp_mac == 66 && h->tp_snaplen >= 14 + 28 + sizeof msg &&
			    !memcmp(f + h->tp_net + 28, msg, sizeof msg)) {
				if (ll->sll_pkttype == PACKET_OUTGOING) got_out = 1;
				if (ll->sll_pkttype == PACKET_HOST) got_in = 1;
				CHECK(ll->sll_family == AF_PACKET && ll->sll_ifindex == a.sll_ifindex &&
				      ll->sll_protocol == htons(ETH_P_IP), "sockaddr_ll: family %d ifindex %d proto %04x",
				      ll->sll_family, ll->sll_ifindex, ntohs(ll->sll_protocol));
				CHECK(h->tp_len == h->tp_snaplen, "tp_len %u snaplen %u", h->tp_len, h->tp_snaplen);
				/* wall time, as now: a machine with no RTC and no NTP yet (the
				 * modem at boot) is in 1970, so no fixed lower bound */
				long long dt = (long long)h->tp_sec - (long long)time(NULL);
				CHECK(dt >= -5 && dt <= 5, "tp_sec %u is %lld s from the wall clock", h->tp_sec, dt);
			}
			__atomic_store_n(&h->tp_status, TP_STATUS_KERNEL, __ATOMIC_RELEASE);   /* give it back */
		}
	}
	CHECK(got_out, "no PACKET_OUTGOING copy of the datagram in the ring");
	CHECK(got_in, "no PACKET_HOST copy of the datagram in the ring");

	/* frames given back are filled again: more traffic than the ring holds */
	for (int i = 0; i < frames * 3; i++) sendto(u, msg, sizeof msg, 0, (struct sockaddr *)&to, sizeof to);
	usleep(200000);
	int user = 0;
	for (int i = 0; i < frames; i++) if (((struct tpacket2_hdr *)(ring + i * FRAME))->tp_status & TP_STATUS_USER) user++;
	CHECK(user == frames, "%d of %d frames filled after a flood", user, frames);
	l = sizeof st;
	CHECK(getsockopt(fd, SOL_PACKET, PACKET_STATISTICS, &st, &l) == 0 && st.tp_packets >= 2 && st.tp_drops > 0,
	      "PACKET_STATISTICS packets %u drops %u", st.tp_packets, st.tp_drops);

	close(fd);   /* the mapping keeps its pages */
	volatile uint32_t sum = 0;
	for (size_t i = 0; i < sz; i += 64) sum += ring[i];
	CHECK(munmap(ring, sz) == 0, "munmap after close: %s", strerror(errno));
	close(u); close(r);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
