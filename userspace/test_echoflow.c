// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A network card that has just been set up carries everything it is given. Four
 * TCP connections at once send a pattern to an echo service and read it back;
 * every byte has to come, in order, and soon. A receive ring that lost its
 * order while the address was asked for (two CPUs in the driver) loses frames or
 * gives one the length of another from then on: the connections nearly stand still.
 *   test_echoflow [ADDR [PORT]]: by default the test machine's echo service,
 *   10.0.2.100 port 7
 * Prints OK, or OK when there is no such service. */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum { CONNS = 4, TOTAL = 1 << 20, PIECE = 16384, PATIENCE = 15000 };   /* bytes there and back on each; ms for all */

static uint8_t at(size_t o) { return (uint8_t)(o ^ o >> 8 ^ o >> 16); }

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6; }

int main(int argc, char **argv)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)(argc > 2 ? atoi(argv[2]) : 7)) };
	struct { size_t out, in; } c[CONNS];
	struct pollfd p[CONNS];
	static uint8_t b[PIECE];
	inet_pton(AF_INET, argc > 1 ? argv[1] : "10.0.2.100", &a.sin_addr);
	double t0 = now();
	for (int i = 0; i < CONNS; i++) {
		int s = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0), e = 0;
		socklen_t l = sizeof(e);
		struct pollfd q = { .fd = s, .events = POLLOUT };
		if (connect(s, (struct sockaddr *)&a, sizeof(a)) && errno != EINPROGRESS) e = errno;
		else if (poll(&q, 1, PATIENCE) != 1) e = ETIMEDOUT;
		else getsockopt(s, SOL_SOCKET, SO_ERROR, &e, &l);
		if (e && i == 0) { printf("skip: no echo service (%s)\n", strerror(e)); puts("OK"); return 0; }
		if (e) { printf("FAIL connection %d: %s\n", i, strerror(e)); return 1; }
		c[i].out = c[i].in = 0;
		p[i] = (struct pollfd){ .fd = s, .events = POLLIN | POLLOUT };
	}
	for (int left = CONNS; left; ) {
		if (now() - t0 > PATIENCE) {
			for (int i = 0; i < CONNS; i++) printf("connection %d: %zu of %d bytes came back\n", i, c[i].in, TOTAL);
			puts("FAIL the connections stand still");
			return 1;
		}
		poll(p, CONNS, 100);
		for (int i = 0; i < CONNS; i++) {
			if (p[i].revents & POLLOUT) {
				size_t n = TOTAL - c[i].out < PIECE ? TOTAL - c[i].out : PIECE;
				for (size_t k = 0; k < n; k++) b[k] = at(c[i].out + k);
				ssize_t r = write(p[i].fd, b, n);
				if (r > 0) c[i].out += (size_t)r;
				if (c[i].out == TOTAL) p[i].events = POLLIN;
			}
			if (!(p[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
			ssize_t r = read(p[i].fd, b, sizeof(b));
			if (r == 0 || (r < 0 && errno != EAGAIN)) { printf("FAIL connection %d: %s\n", i, r ? strerror(errno) : "closed"); return 1; }
			for (ssize_t k = 0; k < r; k++, c[i].in++)
				if (b[k] != at(c[i].in)) { printf("FAIL connection %d: byte %zu is wrong\n", i, c[i].in); return 1; }
			if (c[i].in == TOTAL) { p[i].fd = -1; left--; }
		}
	}
	printf("%d connections, %d bytes each, there and back in %.0f ms\n", CONNS, TOTAL, now() - t0);
	puts("OK");
	return 0;
}
