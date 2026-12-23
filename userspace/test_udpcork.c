// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* UDP MSG_MORE (corking), as Linux: a send with it is held, nothing arrives,
 * and the next send without it sends one datagram of both. Through send(),
 * sendto() and sendmsg(). Ranix sent each piece at once (LTP send02: 16 bytes
 * read where one datagram of 17 was due). Threads may add to one datagram at the
 * same time: every datagram is whole pieces. OK. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int rcv(int s, int want, const char *how)
{
	char b[64];
	ssize_t n = recv(s, b, sizeof b, MSG_DONTWAIT);
	if (want == 0) {
		if (n != -1 || errno != EAGAIN) { printf("FAIL %s: %zd bytes arrived while corked\n", how, n); return 1; }
		return 0;
	}
	if (n != want) { printf("FAIL %s: read %zd, want %d in one datagram\n", how, n, want); return 1; }
	return 0;
}

enum { THREADS = 3, ROUNDS = 4000, PIECE = 97 };

static int shared, threads_bad;

/* Pieces of one letter each: a datagram is whole pieces, whatever thread they
 * are from. */
static void *adder(void *arg)
{
	char piece[PIECE];
	memset(piece, 'a' + (int)(long)arg, sizeof(piece));
	for (int i = 0; i < ROUNDS; i++) {
		ssize_t n = send(shared, piece, sizeof(piece), (i & 3) != 3 ? MSG_MORE : 0);
		if (n != sizeof(piece) && errno != EMSGSIZE) __atomic_store_n(&threads_bad, errno, __ATOMIC_RELAXED);
	}
	return NULL;
}

static int threads(int r, int s)
{
	static char b[65536];
	pthread_t t[THREADS];
	shared = s;
	for (long i = 0; i < THREADS; i++) pthread_create(&t[i], NULL, adder, (void *)i);
	int bad = 0;
	for (int i = 0, idle = 0; idle < 2; i++) {
		ssize_t n = recv(r, b, sizeof(b), MSG_DONTWAIT);
		if (n < 0) {   /* nothing now: the last look comes after the threads are done */
			if (__atomic_load_n(&shared, __ATOMIC_RELAXED) == -1) idle++;
			else if (i % 64 == 0) usleep(100);
			if (idle == 0 && i > 0 && pthread_tryjoin_np(t[THREADS - 1], NULL) == 0) {
				for (int j = 0; j < THREADS - 1; j++) pthread_join(t[j], NULL);
				__atomic_store_n(&shared, -1, __ATOMIC_RELAXED);
			}
			continue;
		}
		if (n % PIECE) bad++;
		for (ssize_t k = 0; k < n; k++)
			if (b[k] != b[k - k % PIECE]) { bad++; break; }
	}
	if (bad || threads_bad) printf("FAIL threads: %d datagrams of broken pieces, errno %d\n", bad, threads_bad);
	send(s, "", 0, 0);   /* what they left held */
	recv(r, b, sizeof(b), MSG_DONTWAIT);
	return bad || threads_bad;
}

int main(void)
{
	int r = socket(AF_INET, SOCK_DGRAM, 0), s = socket(AF_INET, SOCK_DGRAM, 0), u = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t al = sizeof a;
	if (bind(r, (void *)&a, sizeof a) || getsockname(r, (void *)&a, &al) || connect(s, (void *)&a, sizeof a)) { puts("FAIL setup"); return 1; }
	char sixteen[16];
	memset(sixteen, 'x', sizeof sixteen);

	if (send(s, sixteen, 16, MSG_MORE) != 16) { puts("FAIL send MSG_MORE"); return 1; }
	if (rcv(r, 0, "send")) return 1;
	if (send(s, "y", 1, 0) != 1) { puts("FAIL send"); return 1; }
	if (rcv(r, 17, "send")) return 1;

	if (sendto(u, sixteen, 16, MSG_MORE, (void *)&a, sizeof a) != 16) { puts("FAIL sendto MSG_MORE"); return 1; }
	if (rcv(r, 0, "sendto")) return 1;
	if (sendto(u, "y", 1, 0, (void *)&a, sizeof a) != 1) { puts("FAIL sendto"); return 1; }
	if (rcv(r, 17, "sendto")) return 1;

	struct iovec v = { sixteen, 16 };
	struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1 };
	if (sendmsg(s, &m, MSG_MORE) != 16) { puts("FAIL sendmsg MSG_MORE"); return 1; }
	if (rcv(r, 0, "sendmsg")) return 1;
	v.iov_base = "y"; v.iov_len = 1;
	if (sendmsg(s, &m, 0) != 1) { puts("FAIL sendmsg"); return 1; }
	if (rcv(r, 17, "sendmsg")) return 1;
	if (threads(r, s)) return 1;
	puts("OK");
	return 0;
}
