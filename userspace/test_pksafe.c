/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Memory safety of a packet ring and of /dev/claim's ioctl, as root:
 *  - a 64-byte TPACKET_V2 frame with PACKET_VNET_HDR has no room for the
 *    headers: the frame reports the packet, nothing lands past its end (a canary
 *    in the next frame stays);
 *  - a ring torn down and set again while another thread maps it, many times:
 *    the kernel lives;
 *  - an ioctl on /dev/claim whose argument is a kernel address is EFAULT.
 * Linux behaves so too (the claim part is Ranix's). OK. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_packet.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#ifndef PACKET_VNET_HDR
#define PACKET_VNET_HDR 15
#endif
static int bad;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); bad = 1; } while (0)

static int ring(int s, unsigned frame, unsigned nr)
{
	struct tpacket_req q = { 4096, 1, frame, nr };
	return setsockopt(s, SOL_PACKET, PACKET_RX_RING, &q, sizeof q);
}

static void small_frame(void)
{
	int s = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL)), v = TPACKET_V2, one = 1;
	if (s < 0) { FAIL("AF_PACKET: %s", strerror(errno)); return; }
	if (setsockopt(s, SOL_PACKET, PACKET_VERSION, &v, sizeof v) || setsockopt(s, SOL_PACKET, PACKET_VNET_HDR, &one, sizeof one)) { FAIL("options: %s", strerror(errno)); close(s); return; }
	if (ring(s, 64, 64)) { FAIL("a ring of 64-byte frames: %s", strerror(errno)); close(s); return; }
	uint8_t *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, s, 0);
	if (m == MAP_FAILED) { FAIL("mmap: %s", strerror(errno)); close(s); return; }
	/* frame 1 is the reader's: the kernel skips it, and its bytes are the canary */
	*(volatile uint32_t *)(m + 64) = TP_STATUS_USER;
	memset(m + 68, 0xAA, 60);
	struct sockaddr_ll a = { .sll_family = AF_PACKET, .sll_protocol = htons(ETH_P_ALL), .sll_ifindex = (int)if_nametoindex("lo") };
	if (bind(s, (struct sockaddr *)&a, sizeof a)) FAIL("bind lo: %s", strerror(errno));
	int u = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in d = { .sin_family = AF_INET, .sin_port = htons(9), .sin_addr.s_addr = htonl(0x7f000001) };
	sendto(u, "x", 1, 0, (struct sockaddr *)&d, sizeof d);
	struct pollfd p = { s, POLLIN, 0 };
	poll(&p, 1, 1000);
	struct tpacket2_hdr *h = (void *)m;
	if (!(h->tp_status & TP_STATUS_USER)) FAIL("the packet was not reported in frame 0");
	else if (h->tp_snaplen != 0) FAIL("frame 0 says %u bytes of data in a frame with no room", h->tp_snaplen);
	for (int i = 68; i < 128; i++) if (m[i] != 0xAA) { FAIL("byte %d of the next frame was written: the headers went past the frame", i - 64); break; }
	munmap(m, 4096); close(u); close(s);
}

static volatile int stop;
static int rs;
static void *mapper(void *x)
{
	(void)x;
	while (!stop) {
		volatile uint8_t *m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, rs, 0);
		if (m != MAP_FAILED) { (void)m[0]; munmap((void *)m, 4096); }
	}
	return NULL;
}

static void teardown_race(void)
{
	int v = TPACKET_V2;
	rs = socket(AF_PACKET, SOCK_RAW, htons(ETH_P_ALL));
	if (rs < 0 || setsockopt(rs, SOL_PACKET, PACKET_VERSION, &v, sizeof v)) { FAIL("AF_PACKET (2): %s", strerror(errno)); return; }
	pthread_t t;
	pthread_create(&t, NULL, mapper, NULL);
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	long n = 0;
	do {
		ring(rs, 2048, 2);
		struct tpacket_req z = { 0, 0, 0, 0 };
		setsockopt(rs, SOL_PACKET, PACKET_RX_RING, &z, sizeof z);
		n++;
		clock_gettime(CLOCK_MONOTONIC, &t1);
	} while (t1.tv_sec - t0.tv_sec < 3);
	stop = 1;
	pthread_join(t, NULL);
	close(rs);
	printf("ring set and torn down %ld times while mapped\n", n);
}

static void claim_kaddr(void)
{
	int fd = open("/dev/claim", O_RDWR);
	if (fd < 0) { puts("no /dev/claim: skipped"); return; }
	void *k = (void *)0xffffffff80100000UL;
	long r = ioctl(fd, 0xC1A4, k);
	if (r != -1 || errno != EFAULT) FAIL("an ioctl naming kernel memory returned %ld (%s), want EFAULT", r, r ? strerror(errno) : "success");
	close(fd);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	small_frame();
	teardown_race();
	claim_kaddr();
	puts(bad ? "FAILED" : "OK");
	return bad;
}
