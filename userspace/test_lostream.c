/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Streams between two sockets of this machine, over IPv4 and IPv6: writes and reads of all
 * sizes, blocking and not, a reader that pauses until the window shuts, packet sockets
 * that come and go meanwhile. Every byte must arrive in its place. A packet socket that
 * was there first sees each segment by itself, no longer than the MTU, with a right TCP
 * checksum, and the interface counts the segments, whoever looks. */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define BIG 200000
static unsigned char at(unsigned long i) { return (unsigned char)(i * 31 + (i >> 8) * 7 + (i >> 16)); }
static unsigned rnd(unsigned *s, unsigned n) { *s = *s * 1103515245u + 12345u; return (*s >> 8) % n; }

static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad++; printf("FAIL " __VA_ARGS__); printf(" (errno %d)\n", errno); } } while (0)

struct side { int fd, pause; unsigned seed; unsigned long total, moved; long wrong_at; };

static void *reader(void *v)
{
	struct side *r = v;
	unsigned char *b = malloc(BIG);
	for (;;) {
		if (r->pause && rnd(&r->seed, 40) == 0) usleep(3000);
		long n = recv(r->fd, b, 1 + rnd(&r->seed, rnd(&r->seed, 4) ? BIG : 3000), 0);
		if (n <= 0) break;
		for (long i = 0; i < n && r->wrong_at < 0; i++)
			if (b[i] != at(r->moved + (unsigned long)i)) r->wrong_at = (long)r->moved + i;
		r->moved += (unsigned long)n;
	}
	free(b);
	return NULL;
}

static void *writer(void *v)
{
	struct side *w = v;
	unsigned char *b = malloc(BIG);
	while (w->moved < w->total) {
		unsigned long n = 1 + rnd(&w->seed, rnd(&w->seed, 3) ? BIG : 4000);
		if (n > w->total - w->moved) n = w->total - w->moved;
		for (unsigned long i = 0; i < n; i++) b[i] = at(w->moved + i);
		int dont = rnd(&w->seed, 2) ? MSG_DONTWAIT : 0;
		long k = send(w->fd, b, n, dont | MSG_NOSIGNAL);
		memset(b, 0xee, n);   /* what was taken is no longer ours to change */
		if (k < 0 && errno == EAGAIN) {
			struct pollfd p = { w->fd, POLLOUT, 0 };
			poll(&p, 1, 1000);
			continue;
		}
		if (k <= 0) break;
		w->moved += (unsigned long)k;
	}
	shutdown(w->fd, SHUT_WR);
	free(b);
	return NULL;
}

static int link_up(int fam, int s[2])
{
	struct sockaddr_in6 a6 = { .sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT };
	struct sockaddr_in a4 = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	struct sockaddr *a = fam == AF_INET ? (void *)&a4 : (void *)&a6;
	socklen_t l = fam == AF_INET ? sizeof a4 : sizeof a6;
	int ls = socket(fam, SOCK_STREAM, 0);
	s[0] = socket(fam, SOCK_STREAM, 0);
	int ok = !bind(ls, a, l) && !listen(ls, 1) && !getsockname(ls, a, &l) && !connect(s[0], a, l) &&
	         (s[1] = accept(ls, NULL, NULL)) >= 0;
	close(ls);
	return ok;
}

static unsigned long rx_packets(void)
{
	char line[512];
	unsigned long bytes, n = 0;
	FILE *f = fopen("/proc/net/dev", "r");
	while (f && fgets(line, sizeof line, f)) if (sscanf(line, " lo: %lu %lu", &bytes, &n) == 2) break;
	if (f) fclose(f);
	return n;
}

static volatile int stop;
static void *come_and_go(void *v)
{
	(void)v;
	while (!stop) { int p = socket(AF_PACKET, SOCK_RAW, htons(3)); usleep(2000); if (p >= 0) close(p); usleep(2000); }
	return NULL;
}

static void run(int fam, unsigned long total, int pause, int taps, unsigned seed)
{
	int s[2];
	pthread_t t[4], g;
	unsigned long was = rx_packets();
	if (!link_up(fam, s)) { CHECK(0, "no connection, family %d", fam); return; }
	struct side d[4] = { { s[0], 0, seed, total, 0, -1 }, { s[1], pause, seed + 1, total, 0, -1 },
	                     { s[1], 0, seed + 2, total / 4, 0, -1 }, { s[0], 0, seed + 3, total / 4, 0, -1 } };
	stop = 0;
	if (taps) pthread_create(&g, NULL, come_and_go, NULL);
	for (int i = 0; i < 4; i++) pthread_create(&t[i], NULL, i & 1 ? reader : writer, &d[i]);
	for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
	stop = 1;
	if (taps) pthread_join(g, NULL);
	for (int i = 1; i < 4; i += 2)
		CHECK(d[i].moved == d[i].total && d[i].wrong_at < 0, "family %d pause %d taps %d: %lu of %lu bytes, first wrong at %ld",
		      fam, pause, taps, d[i].moved, d[i].total, d[i].wrong_at);
	struct ifreq r = { .ifr_name = "lo" };
	if (!ioctl(s[0], SIOCGIFMTU, &r) && r.ifr_mtu == 1500)
		CHECK(rx_packets() - was >= (total + total / 4) / 1460, "%lu packets counted for %lu bytes", rx_packets() - was, total + total / 4);
	close(s[0]); close(s[1]);
}

static unsigned sum16(unsigned s, const unsigned char *p, int n)
{
	for (int i = 0; i < n; i += 2) s += (unsigned)p[i] << 8 | (i + 1 < n ? p[i + 1] : 0);
	return s;
}

/* the packet socket is there before the bytes */
static void watched(void)
{
	int p = socket(AF_PACKET, SOCK_RAW, htons(0x0800)), s[2], frames = 0, longest = 0, wrong = 0;
	unsigned char f[4096], out[60000], in[60000];
	if (p < 0 || !link_up(AF_INET, s)) { CHECK(0, "watch"); return; }
	struct ifreq r = { .ifr_name = "lo" };
	ioctl(p, SIOCGIFMTU, &r);
	for (int k = 0; k < 8; k++) {
		for (unsigned i = 0; i < sizeof out; i++) out[i] = at(i + (unsigned)k);
		CHECK(send(s[0], out, sizeof out, 0) == sizeof out && recv(s[1], in, sizeof in, MSG_WAITALL) == sizeof in &&
		      !memcmp(in, out, sizeof in), "watched bytes");
		for (long n; (n = recv(p, f, sizeof f, MSG_DONTWAIT | MSG_TRUNC)) > 0; ) {
			const unsigned char *ip = f + 14;
			int len = ip[2] << 8 | ip[3], h = (ip[0] & 15) * 4;
			if (n < 34 || ip[9] != 6) continue;
			frames++;
			if (n - 14 > longest) longest = (int)n - 14;
			if (n > (long)sizeof f || r.ifr_mtu != 1500) continue;
			unsigned c = sum16(6 + (unsigned)(len - h), ip + 12, 8);
			c = sum16(c, ip + h, len - h);
			while (c >> 16) c = (c & 0xffff) + (c >> 16);
			wrong += c != 0xffff;
		}
	}
	CHECK(frames && longest <= r.ifr_mtu && !wrong, "watched: %d frames, longest %d, %d checksums wrong", frames, longest, wrong);
	close(p); close(s[0]); close(s[1]);
}

int main(void)
{
	int f = socket(AF_INET, SOCK_DGRAM, 0);
	struct ifreq r = { .ifr_name = "lo" };
	ioctl(f, SIOCGIFFLAGS, &r);
	r.ifr_flags |= IFF_UP;
	ioctl(f, SIOCSIFFLAGS, &r);
	close(f);
	for (unsigned k = 0; k < 2; k++) {
		run(AF_INET, 40000000, 0, 0, 1 + k);
		run(AF_INET, 15000000, 1, 0, 11 + k);
		run(AF_INET, 15000000, 1, 1, 21 + k);
		run(AF_INET6, 15000000, 1, 0, 31 + k);
		run(AF_INET6, 15000000, 0, 1, 41 + k);
	}
	watched();
	puts(bad ? "FAIL" : "OK");
	return bad != 0;
}
