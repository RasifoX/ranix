// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* AF_PACKET's PACKET_VNET_HDR and PACKET_RESERVE as Linux (LTP sendto03):
 * VNET_HDR is for raw sockets only (EINVAL on a datagram one) and reads back;
 * a frame received on such a socket has a zeroed struct virtio_net_hdr
 * first, one sent through it has the header taken off (offloads refused,
 * as Linux 6.8 does for such a frame); a reserve up to INT_MAX is taken (Ranix stopped at 4096) but a ring
 * frame whose network offset would not fit tp_net's 16 bits is dropped,
 * counted, never written (CVE-2020-14386). Run as root, on lo. Prints OK or
 * FAIL lines. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef PACKET_VNET_HDR
#define PACKET_VNET_HDR 15
#endif
#define PROTO 0x88b5   /* IEEE local experimental */

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static int lo_index(void)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct ifreq ifr;
	memset(&ifr, 0, sizeof ifr);
	strcpy(ifr.ifr_name, "lo");
	ioctl(s, SIOCGIFFLAGS, &ifr);
	ifr.ifr_flags |= IFF_UP;
	ioctl(s, SIOCSIFFLAGS, &ifr);
	ioctl(s, SIOCGIFINDEX, &ifr);
	close(s);
	return ifr.ifr_ifindex;
}

static int raw_on(int ifi, int vnet)
{
	int s = socket(AF_PACKET, SOCK_RAW, htons(PROTO));
	int one = 1;
	if (vnet) setsockopt(s, SOL_PACKET, PACKET_VNET_HDR, &one, sizeof one);
	struct sockaddr_ll a = { .sll_family = AF_PACKET, .sll_protocol = htons(PROTO), .sll_ifindex = ifi };
	bind(s, (struct sockaddr *)&a, sizeof a);
	return s;
}

/* the next frame of ours on s into b, within 1 s: its length, or -1 */
static int recv_ours(int s, unsigned char *b, int n, int off)
{
	struct pollfd p = { s, POLLIN, 0 };
	while (poll(&p, 1, 1000) > 0) {
		int r = recv(s, b, n, 0);
		if (r >= off + 14 && b[off + 12] == (PROTO >> 8) && b[off + 13] == (PROTO & 0xff)) return r;
	}
	return -1;
}

int main(void)
{
	int ifi = lo_index();
	int one = 1, v = 0;
	socklen_t vl = sizeof v;
	int dg = socket(AF_PACKET, SOCK_DGRAM, htons(PROTO));
	CHECK(setsockopt(dg, SOL_PACKET, PACKET_VNET_HDR, &one, sizeof one) == -1 && errno == EINVAL,
	      "PACKET_VNET_HDR on a datagram socket was not EINVAL");
	close(dg);
	int rx = raw_on(ifi, 1), tx = raw_on(ifi, 0), vtx = raw_on(ifi, 1);
	getsockopt(rx, SOL_PACKET, PACKET_VNET_HDR, &v, &vl);
	CHECK(v == 1, "PACKET_VNET_HDR reads back %d", v);

	unsigned char f[64], b[256];
	memset(f, 0, sizeof f);
	memset(f, 0xff, 6);
	f[6] = 2;
	f[12] = PROTO >> 8; f[13] = PROTO & 0xff;
	for (int i = 14; i < 64; i++) f[i] = (unsigned char)i;
	struct sockaddr_ll to = { .sll_family = AF_PACKET, .sll_protocol = htons(PROTO), .sll_ifindex = ifi, .sll_halen = 6 };
	sendto(tx, f, sizeof f, 0, (struct sockaddr *)&to, sizeof to);
	int n = recv_ours(rx, b, sizeof b, 10);
	static const unsigned char zero[10];
	CHECK(n == 10 + 64 && !memcmp(b, zero, 10) && !memcmp(b + 10, f, 64),
	      "a frame on a VNET_HDR socket: %d bytes, want a zeroed 10-byte header then the 64-byte frame", n);

	/* send through the header: it is taken off; offloads are refused */
	unsigned char vf[10 + 64];
	memset(vf, 0, 10);
	memcpy(vf + 10, f, 64);
	int plain = raw_on(ifi, 0);
	long sr = sendto(vtx, vf, sizeof vf, 0, (struct sockaddr *)&to, sizeof to);
	CHECK(sr == (long)sizeof vf, "send through VNET_HDR returned %ld (%s)", sr, strerror(errno));
	n = recv_ours(plain, b, sizeof b, 0);
	CHECK(n == 64 && !memcmp(b, f, 64), "the frame sent through VNET_HDR arrived as %d bytes, want the 64 without the header", n);
	vf[1] = 1;   /* gso_type TCPV4 */
	CHECK(sendto(vtx, vf, sizeof vf, 0, (struct sockaddr *)&to, sizeof to) == -1 && errno == EINVAL,
	      "a segmentation offload was not refused");
	vf[1] = 0;
	vf[0] = 1;   /* NEEDS_CSUM on a frame that is not IP */
	CHECK(sendto(vtx, vf, sizeof vf, 0, (struct sockaddr *)&to, sizeof to) == -1 && errno == EINVAL,
	      "a checksum offload on a non-IP frame was not refused");

	/* the reserve: INT_MAX + 1 refused, 0xffff - 75 taken; with VNET_HDR that
	 * puts the network header past 16 bits: dropped, not written */
	int big = raw_on(ifi, 1), ver = TPACKET_V2;
	unsigned int huge = 0x80000000u;
	setsockopt(big, SOL_PACKET, PACKET_VERSION, &ver, sizeof ver);
	CHECK(setsockopt(big, SOL_PACKET, PACKET_RESERVE, &huge, sizeof huge) == -1 && errno == EINVAL,
	      "a reserve past INT_MAX was taken");
	int res = 0xffff - 75;
	CHECK(setsockopt(big, SOL_PACKET, PACKET_RESERVE, &res, sizeof res) == 0, "a reserve of %d: %s", res, strerror(errno));
	struct tpacket_req q = { .tp_block_size = 0x800000, .tp_frame_size = 0x11000, .tp_block_nr = 1 };
	q.tp_frame_nr = q.tp_block_size / q.tp_frame_size;
	int rr = setsockopt(big, SOL_PACKET, PACKET_RX_RING, &q, sizeof q);
	if (rr == 0) {
		unsigned char *ring = mmap(NULL, q.tp_block_size, PROT_READ | PROT_WRITE, MAP_SHARED, big, 0);
		struct tpacket_stats st;
		socklen_t sl = sizeof st;
		getsockopt(big, SOL_PACKET, PACKET_STATISTICS, &st, &sl);   /* start over */
		sendto(tx, f, sizeof f, 0, (struct sockaddr *)&to, sizeof to);
		usleep(200000);
		sl = sizeof st;
		getsockopt(big, SOL_PACKET, PACKET_STATISTICS, &st, &sl);
		CHECK(st.tp_drops >= 1, "a frame whose network offset is past 16 bits was not dropped (%u drops)", st.tp_drops);
		CHECK(ring != MAP_FAILED && ((struct tpacket2_hdr *)ring)->tp_status == TP_STATUS_KERNEL,
		      "the dropped frame was handed to the reader");
	} else {
		CHECK(errno == EINVAL, "RX_RING with VNET_HDR and a large reserve: %s", strerror(errno));
	}
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
