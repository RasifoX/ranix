// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* TCP MSG_MORE on loopback, as Linux: 16 bytes sent with it are held, and the
 * next 1-byte send delivers 17 in one read; bytes held with nothing after go
 * out within 200 ms; held bytes come before the end on close. Ranix sent each
 * piece at once (LTP send02: the peer read 16 of 16+1). OK. */
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static void nap(int ms) { struct timespec t = { 0, ms * 1000000L }; nanosleep(&t, NULL); }

/* the first read that returns data within 2 s: its length, or -errno */
static long first_read(int s, char *b)
{
	for (int i = 0; i < 400; i++) {
		long r = recv(s, b, 64, MSG_DONTWAIT);
		if (r >= 0) return r;
		if (errno != EAGAIN) return -errno;
		nap(5);
	}
	return -EAGAIN;
}

static int pair(int *c, int *d)
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(0x7f000001) };
	socklen_t l = sizeof a;
	int ls = socket(AF_INET, SOCK_STREAM, 0);
	if (ls < 0 || bind(ls, (void *)&a, l) || getsockname(ls, (void *)&a, &l) || listen(ls, 1)) return -1;
	*c = socket(AF_INET, SOCK_STREAM, 0);
	if (connect(*c, (void *)&a, l)) return -1;
	*d = accept(ls, 0, 0);
	close(ls);
	return *d < 0 ? -1 : 0;
}

int main(void)
{
	char x[16], b[64];
	int c, d;
	memset(x, 'B', sizeof x);
	if (pair(&c, &d)) { puts("FAIL socket pair"); return 1; }
	for (int step = 1; step <= 20; step++) {
		send(c, x, 16, 0);
		long r = first_read(d, b);
		if (r != 16) { printf("FAIL step %d: plain send read %ld, want 16\n", step, r); return 1; }
		send(c, x, 16, MSG_MORE);
		nap(20);
		r = recv(d, b, 64, MSG_DONTWAIT);
		if (r != -1) { printf("FAIL step %d: MSG_MORE bytes went out at once (%ld)\n", step, r); return 1; }
		send(c, x, 1, 0);
		r = first_read(d, b);
		if (r != 17) { printf("FAIL step %d: read %ld after MSG_MORE 16 + 1, want 17\n", step, r); return 1; }
	}
	send(c, x, 5, MSG_MORE);   /* nothing after it: out within 200 ms */
	nap(400);
	long r = recv(d, b, 64, MSG_DONTWAIT);
	if (r != 5) { printf("FAIL held bytes with nothing after: read %ld after 400 ms, want 5\n", r); return 1; }
	send(c, x, 3, MSG_MORE);   /* held, then close: they come before the end */
	close(c);
	r = first_read(d, b);
	long e = first_read(d, b);
	if (r != 3 || e != 0) { printf("FAIL close after MSG_MORE: read %ld then %ld, want 3 then 0\n", r, e); return 1; }
	close(d);
	puts("OK");
	return 0;
}
