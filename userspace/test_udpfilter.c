/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A classic BPF filter on a UDP socket (SO_ATTACH_FILTER), as Linux: it runs on
 * each datagram from the UDP header, so byte 8 is the first payload byte; 0
 * drops, a shorter answer trims the payload, SO_DETACH_FILTER takes it off.
 * NetworkManager's DHCP client filters the UDP socket it renews on; Ranix said
 * ENOPROTOOPT and every lease was dropped, so Debian 12 never came online and
 * its boot waited 60 s for the network (Casper, 12-20). Prints OK or FAIL. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <linux/filter.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>

static int rx, tx;
static struct sockaddr_in to;

static int attach(struct sock_filter *f, unsigned short n)
{
	struct sock_fprog p = { n, f };
	return setsockopt(rx, SOL_SOCKET, SO_ATTACH_FILTER, &p, sizeof p);
}

/* send msg, return the bytes received (-1 none within 300 ms) */
static int roundtrip(const char *msg, char *got, size_t cap)
{
	sendto(tx, msg, strlen(msg), 0, (struct sockaddr *)&to, sizeof to);
	ssize_t n = recv(rx, got, cap, 0);
	return n < 0 ? -1 : (int)n;
}

int main(void)
{
	char got[64];
	rx = socket(AF_INET, SOCK_DGRAM, 0);
	tx = socket(AF_INET, SOCK_DGRAM, 0);
	to.sin_family = AF_INET; to.sin_addr.s_addr = htonl(INADDR_LOOPBACK); to.sin_port = 0;
	if (bind(rx, (struct sockaddr *)&to, sizeof to)) { printf("FAIL bind: %s\n", strerror(errno)); return 1; }
	socklen_t l = sizeof to;
	getsockname(rx, (struct sockaddr *)&to, &l);
	struct timeval tv = { 0, 300000 };
	setsockopt(rx, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

	struct sock_filter drop[] = { BPF_STMT(BPF_RET | BPF_K, 0) };
	if (attach(drop, 1)) { printf("FAIL attach: %s\n", strerror(errno)); return 1; }
	if (roundtrip("hello", got, sizeof got) != -1) { puts("FAIL a drop-all filter let a datagram through"); return 1; }
	/* keep the UDP header and 3 payload bytes */
	struct sock_filter trim[] = { BPF_STMT(BPF_RET | BPF_K, 8 + 3) };
	if (attach(trim, 1)) { printf("FAIL replace: %s\n", strerror(errno)); return 1; }
	int n = roundtrip("hello", got, sizeof got);
	if (n != 3 || memcmp(got, "hel", 3)) { printf("FAIL trim to 3: got %d\n", n); return 1; }
	/* payload byte 0 is at offset 8; the destination port at 2 */
	struct sock_filter pick[] = {
		BPF_STMT(BPF_LD | BPF_B | BPF_ABS, 8),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 'A', 0, 3),
		BPF_STMT(BPF_LD | BPF_H | BPF_ABS, 2),
		BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, ntohs(to.sin_port), 0, 1),
		BPF_STMT(BPF_RET | BPF_K, 0xffff),
		BPF_STMT(BPF_RET | BPF_K, 0),
	};
	if (attach(pick, 6)) { printf("FAIL attach pick: %s\n", strerror(errno)); return 1; }
	if (roundtrip("Bxx", got, sizeof got) != -1) { puts("FAIL a datagram not starting with A passed"); return 1; }
	n = roundtrip("Ayes", got, sizeof got);
	if (n != 4 || memcmp(got, "Ayes", 4)) { printf("FAIL the A datagram: got %d\n", n); return 1; }
	int z = 0;   /* Linux wants an int here, though it reads nothing */
	if (setsockopt(rx, SOL_SOCKET, SO_DETACH_FILTER, &z, sizeof z)) { printf("FAIL detach: %s\n", strerror(errno)); return 1; }
	if (roundtrip("Bnow", got, sizeof got) != 4) { puts("FAIL after detach a datagram was lost"); return 1; }
	puts("OK");
	return 0;
}
