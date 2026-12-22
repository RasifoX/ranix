/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* TCP_CORK, as tcp(7) has it: while it is set small writes wait to fill a segment, and go
 * out together when it is cleared, or after 200 ms, or before the connection's end.
 * nginx (tcp_nopush) sets it for every response: without it each one failed. */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static int bad;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); putchar('\n'); bad = 1; } } while (0)

static long ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void pair(int *a, int *b)
{
	struct sockaddr_in s = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t l = sizeof s;
	int ls = socket(AF_INET, SOCK_STREAM, 0);
	bind(ls, (void *)&s, sizeof s);
	listen(ls, 1);
	getsockname(ls, (void *)&s, &l);
	*a = socket(AF_INET, SOCK_STREAM, 0);
	if (connect(*a, (void *)&s, sizeof s)) perror("connect");
	*b = accept(ls, 0, 0);
	close(ls);
}

static int cork(int fd, int on) { return setsockopt(fd, IPPROTO_TCP, TCP_CORK, &on, sizeof on); }

/* something to read within so many ms */
static int comes(int fd, int within)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };
	return poll(&p, 1, within) == 1;
}

int main(void)
{
	int a, b, v = -1, n = 0;
	socklen_t l = sizeof v;
	char buf[8192], big[5000];
	memset(big, 'x', sizeof big);

	pair(&a, &b);
	CHECK(!getsockopt(a, IPPROTO_TCP, TCP_CORK, &v, &l) && v == 0, "new socket: cork %d errno %d", v, errno);
	CHECK(!cork(a, 1), "set: errno %d", errno);
	CHECK(!getsockopt(a, IPPROTO_TCP, TCP_CORK, &v, &l) && v == 1, "after set: cork %d", v);

	/* three kinds of small write: nothing arrives while corked, all of it at once after */
	CHECK(write(a, "one", 3) == 3 && send(a, "two", 3, 0) == 3, "write");
	FILE *f = tmpfile();
	fputs("three", f);
	fflush(f);
	off_t off = 0;
	CHECK(sendfile(a, fileno(f), &off, 5) == 5, "sendfile");
	CHECK(!comes(b, 60), "small writes left a corked socket");
	CHECK(!cork(a, 0), "clear");
	CHECK(comes(b, 1000), "nothing came after the cork was cleared");
	usleep(20000);
	CHECK(!ioctl(b, FIONREAD, &n) && n == 11, "arrived together: %d of 11", n);
	CHECK(read(b, buf, sizeof buf) == 11 && !memcmp(buf, "onetwothree", 11), "bytes changed");

	/* corked for good: 200 ms at most */
	cork(a, 1);
	long t0 = ms();
	CHECK(write(a, "late", 4) == 4, "write");
	CHECK(comes(b, 2000) && read(b, buf, sizeof buf) == 4, "held for good");
	long t = ms() - t0;
	CHECK(t >= 100 && t < 1000, "held %ld ms, not about 200", t);

	/* full segments do not wait for the end of a large write; its order stays */
	CHECK(write(a, "head", 4) == 4 && write(a, big, sizeof big) == sizeof big && write(a, "tail", 4) == 4, "write");
	cork(a, 0);
	for (n = 0; n < 5008 && comes(b, 1000);) {
		int r = read(b, buf + n, sizeof buf - n);
		if (r <= 0) break;
		n += r;
	}
	CHECK(n == 5008 && !memcmp(buf, "head", 4) && buf[4] == 'x' && buf[5003] == 'x' && !memcmp(buf + 5004, "tail", 4),
	      "large write: %d of 5008", n);

	/* what is held goes before the end */
	cork(a, 1);
	CHECK(write(a, "bye", 3) == 3, "write");
	close(a);
	for (n = 0; comes(b, 2000);) {
		int r = read(b, buf + n, sizeof buf - n);
		if (r <= 0) break;
		n += r;
	}
	CHECK(n == 3 && !memcmp(buf, "bye", 3), "before the end: %d of 3", n);
	close(b);

	/* as nginx has it: header, file, cleared, on one connection many times over */
	pair(&a, &b);
	t0 = ms();
	for (int i = 0; i < 200 && !bad; i++) {
		cork(a, 1);
		off = 0;
		CHECK(write(a, "header", 6) == 6 && sendfile(a, fileno(f), &off, 5) == 5, "round %d", i);
		cork(a, 0);
		for (n = 0; n < 11 && comes(b, 1000);) {
			int r = read(b, buf + n, 11 - n);
			if (r <= 0) break;
			n += r;
		}
		CHECK(n == 11 && !memcmp(buf, "headerthree", 11), "round %d: %d bytes", i, n);
	}
	CHECK(ms() - t0 < 5000, "200 answers took %ld ms", ms() - t0);

	int u = socket(AF_INET, SOCK_DGRAM, 0);
	CHECK(cork(u, 1) == -1, "a UDP socket took TCP_CORK");
	puts(bad ? "FAIL" : "OK");
	return bad;
}
