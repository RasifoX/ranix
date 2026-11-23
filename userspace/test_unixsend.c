/* SPDX-License-Identifier: EUPL-1.2 */
/* send() on a blocking unix stream socket queues all of the buffer, waiting for
 * room if the reader is slow, and a unix datagram goes whole, as in Linux.
 * Ranix cut send() at one skb (1536 bytes) and asyncio's unix server waited for
 * the rest of a line (CPython test_asyncio.test_server). Prints OK. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <sys/socket.h>

static int rd;
static size_t got;

static void *reader(void *x)
{
	(void)x;
	static char b[8192];
	ssize_t r;
	usleep(50000);
	while ((r = read(rd, b, sizeof b)) > 0) got += (size_t)r;
	return 0;
}

int main(void)
{
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) { printf("FAIL: socketpair\n"); return 1; }
	static char m[5121];
	memset(m, '1', sizeof m - 1);
	m[sizeof m - 1] = '\n';
	ssize_t n = send(sv[0], m, sizeof m, 0);
	if (n != (ssize_t)sizeof m) { printf("FAIL: stream send of %zu returned %zd\n", sizeof m, n); return 1; }
	ssize_t t = 0, r;
	char b[8192];
	while (t < n && (r = recv(sv[1], b, sizeof b, 0)) > 0) t += r;
	if (t != n || b[(r > 0 ? r : 1) - 1] != '\n') { printf("FAIL: read back %zd of %zd\n", t, n); return 1; }

	/* more than the send buffer: a blocking send waits for the reader */
	static char big[1 << 20];
	rd = sv[1];
	pthread_t th;
	pthread_create(&th, 0, reader, 0);
	n = send(sv[0], big, sizeof big, 0);
	shutdown(sv[0], SHUT_WR);
	pthread_join(th, 0);
	if (n != (ssize_t)sizeof big || got != sizeof big) { printf("FAIL: 1 MB send %zd, reader got %zu\n", n, got); return 1; }

	int dv[2];
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, dv)) { printf("FAIL: dgram socketpair\n"); return 1; }
	static char d[4000];
	n = send(dv[0], d, sizeof d, 0);
	r = recv(dv[1], b, sizeof b, 0);
	if (n != (ssize_t)sizeof d || r != (ssize_t)sizeof d) { printf("FAIL: datagram of %zu: sent %zd, received %zd\n", sizeof d, n, r); return 1; }
	printf("OK\n");
	return 0;
}
