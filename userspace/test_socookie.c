/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * getsockopt(SO_COOKIE) as Linux: a 64-bit identity, never 0, the same each
 * time for one socket and different between sockets (Unix stream and
 * datagram, TCP, UDP, both ends of a socketpair), optlen 8; a 4-byte buffer
 * is EINVAL. systemd 262 asks it of each connected stream and its services
 * failed with "Failed to get cookie of connected stream: Protocol not
 * available". Measured the same on Linux 5.15. FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef SO_COOKIE
#define SO_COOKIE 57
#endif

static int bad;
static uint64_t cookie(int fd)
{
	uint64_t c = 0; socklen_t l = sizeof c;
	if (getsockopt(fd, SOL_SOCKET, SO_COOKIE, &c, &l) || l != 8) { printf("FAIL SO_COOKIE: %s (len %u)\n", strerror(errno), l); bad = 1; return 0; }
	return c;
}

int main(void)
{
	int sp[2];
	socketpair(AF_UNIX, SOCK_STREAM, 0, sp);
	int fds[] = { sp[0], sp[1], socket(AF_UNIX, SOCK_DGRAM, 0), socket(AF_INET, SOCK_STREAM, 0), socket(AF_INET, SOCK_DGRAM, 0) };
	uint64_t c[5];
	for (int i = 0; i < 5; i++) {
		c[i] = cookie(fds[i]);
		if (!c[i]) { printf("FAIL socket %d: cookie 0\n", i); bad = 1; }
		if (cookie(fds[i]) != c[i]) { printf("FAIL socket %d: cookie changed\n", i); bad = 1; }
		for (int j = 0; j < i; j++) if (c[i] == c[j]) { printf("FAIL sockets %d and %d share a cookie\n", j, i); bad = 1; }
	}
	uint32_t small; socklen_t l = sizeof small;
	if (getsockopt(fds[0], SOL_SOCKET, SO_COOKIE, &small, &l) != -1 || errno != EINVAL) { printf("FAIL 4-byte buffer: want EINVAL\n"); bad = 1; }
	for (int i = 0; i < 5; i++) close(fds[i]);
	printf("%s\n", bad ? "FAIL" : "OK");
	return bad;
}
