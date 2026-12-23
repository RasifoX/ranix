// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* /proc/net/dev after more than a hundred million bytes: a number wider than its
 * column stays a field of its own. In a network of its own lo carries the bytes;
 * its line must have the name and 16 numbers, sent and received alike, and as many
 * as were sent. ifconfig, netstat and top read the line by its fields. Prints OK. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

enum { PIECE = 60000, TIMES = 1800 };        /* 108 MB: nine digits, as wide as the widest column */

int main(void)
{
	if (unshare(CLONE_NEWNET)) { printf("FAIL unshare: %s\n", strerror(errno)); return 1; }
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct ifreq r = { .ifr_flags = IFF_UP | IFF_RUNNING };
	strcpy(r.ifr_name, "lo");
	if (ioctl(s, SIOCSIFFLAGS, &r)) { printf("FAIL lo up: %s\n", strerror(errno)); return 1; }
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t l = sizeof(a);
	static char b[PIECE];
	if (bind(s, (struct sockaddr *)&a, sizeof(a)) || getsockname(s, (struct sockaddr *)&a, &l)) { printf("FAIL bind: %s\n", strerror(errno)); return 1; }
	for (int i = 0; i < TIMES; i++)
		if (sendto(s, b, PIECE, 0, (struct sockaddr *)&a, sizeof(a)) != PIECE || recv(s, b, PIECE, 0) != PIECE) { printf("FAIL datagram %d: %s\n", i, strerror(errno)); return 1; }

	FILE *f = fopen("/proc/net/dev", "r");
	char line[512], name[32];
	int fields = 0, end = 0;
	unsigned long long v[17] = { 0 };
	while (f && fgets(line, sizeof(line), f)) {
		if (sscanf(line, " %31[^: ]:%n", name, &end) != 1 || !end || strcmp(name, "lo")) { end = 0; continue; }
		for (int at = end, n = 0; fields < 17 && sscanf(line + at, " %llu%n", &v[fields], &n) == 1; at += n) fields++;
		break;
	}
	if (f) fclose(f);
	unsigned long long want = (unsigned long long)PIECE * TIMES;
	int bad = fields != 16 || v[0] < want || v[0] > want + want / 10 || v[8] != v[0] || v[9] != v[1];
	if (bad) printf("%d numbers, received %llu in %llu, sent %llu in %llu, of %llu bytes: %s", fields, v[0], v[1], v[8], v[9], want, line);
	puts(bad ? "FAIL" : "OK");
	return bad;
}
