// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* The end of a TCP stream, when a reset follows it. All the peer sent is read, then 0:
 * a reset after the peer's FIN is no error of the reader, by whichever call it reads,
 * and one in TIME_WAIT is none at all (a late copy of the peer's data draws an ACK from
 * us, and the peer, done and gone, resets that). Downloads that had arrived whole ended
 * with ECONNRESET now and then. Without a FIN the same reset is an error, once.
 * Root (AF_PACKET, a network namespace). Prints OK or FAIL lines; passes on Linux 6.1. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

static int fails;
static const char *what, *by;
#define FAIL(...) do { printf("FAIL %s, %s: ", what, by); printf(__VA_ARGS__); putchar('\n'); fails++; } while (0)
#define IS(expr, want) do { long got = (expr), exp = (want); if (got != exp) FAIL("line %d, %s is %ld, not %ld", __LINE__, #expr, got, exp); } while (0)

enum { WORDS = 3000 };                 /* more than one segment, read in pieces */
static uint8_t sent[WORDS];

static int bits(int s, int ms) { struct pollfd p = { s, POLLIN | POLLRDHUP, 0 }; poll(&p, 1, ms); return p.revents; }
static int pending(int s) { int e = -1; socklen_t l = sizeof e; getsockopt(s, SOL_SOCKET, SO_ERROR, &e, &l); return e; }

/* A network of our own: no port and no setting of the machine is touched. Linux takes a
 * packet that AF_PACKET sent from 127.0.0.1 only with these two settings. */
static void own_net(void)
{
	static const char *const set[] = { "/proc/sys/net/ipv4/conf/lo/route_localnet", "/proc/sys/net/ipv4/conf/lo/accept_local" };
	struct ifreq r = { .ifr_name = "lo", .ifr_flags = IFF_UP | IFF_RUNNING };
	int s;
	if (unshare(CLONE_NEWNET) || (s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)) < 0 || ioctl(s, SIOCSIFFLAGS, &r)) { perror("a network of our own"); exit(1); }
	close(s);
	for (int i = 0; i < 2; i++) {
		int f = open(set[i], O_WRONLY | O_CLOEXEC);
		if (f >= 0 && write(f, "1", 1) != 1) perror(set[i]);
		if (f >= 0) close(f);
	}
}

/* ── a connection over lo ─────────────────────────────────────── */
static struct sockaddr_in at[2];       /* of end 0, whom this is about, and of its peer */
static void joined(int s[2])           /* s[0] is a socket not connected */
{
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t l = sizeof a;
	int ls = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (bind(ls, (void *)&a, l) || listen(ls, 1) || getsockname(ls, (void *)&a, &l) || connect(s[0], (void *)&a, l) ||
	    (s[1] = accept4(ls, NULL, NULL, SOCK_CLOEXEC)) < 0) { perror("connection"); exit(1); }
	close(ls);
	getsockname(s[0], (void *)&at[0], &l); getsockname(s[1], (void *)&at[1], &l);
}

static uint16_t csum(const void *d, size_t n, uint32_t acc)
{
	const uint8_t *b = d;
	for (size_t i = 0; i + 1 < n; i += 2) acc += (uint32_t)(b[i] << 8 | b[i + 1]);
	if (n & 1) acc += (uint32_t)b[n - 1] << 8;
	while (acc >> 16) acc = (acc & 0xffff) + (acc >> 16);
	return (uint16_t)~acc;
}

/* 4 bytes of data to end 0 as if its peer sent them, with a sequence number long past;
 * back when the reset of the ACK that they draw has been on the wire */
static void late_copy(void)
{
	uint8_t p[44] = { 0x45, 0, 0, sizeof p, 0, 0, 0, 0, 64, 6 }, *t = p + 20, ph[12 + 24] = { 0 };
	uint32_t seq = 1, n = sizeof p - 20;
	memcpy(p + 12, &at[1].sin_addr, 4); memcpy(p + 16, &at[0].sin_addr, 4);
	uint16_t c = csum(p, 20, 0);
	p[10] = (uint8_t)(c >> 8); p[11] = (uint8_t)c;
	memcpy(t, &at[1].sin_port, 2); memcpy(t + 2, &at[0].sin_port, 2);
	seq = htonl(seq); memcpy(t + 4, &seq, 4);
	t[12] = 5 << 4; t[13] = 0x18; t[14] = 0x20;
	memcpy(ph, p + 12, 8); ph[9] = 6; ph[11] = (uint8_t)n; memcpy(ph + 12, t, n);
	c = csum(ph, sizeof ph, 0);
	t[16] = (uint8_t)(c >> 8); t[17] = (uint8_t)c;
	struct sockaddr_ll a = { .sll_family = AF_PACKET, .sll_protocol = htons(0x0800), .sll_ifindex = (int)if_nametoindex("lo"), .sll_halen = 6 };
	int s = socket(AF_PACKET, SOCK_DGRAM | SOCK_CLOEXEC, htons(0x0800));
	if (s < 0 || sendto(s, p, sizeof p, 0, (void *)&a, sizeof a) != sizeof p) { perror("AF_PACKET"); exit(1); }
	for (int reset = 0; !reset;) {
		if (!(bits(s, 3000) & POLLIN)) { FAIL("no reset came for the late copy"); break; }
		reset = recv(s, p, sizeof p, 0) >= 40 && p[9] == 6 && !memcmp(t + 2, &at[0].sin_port, 2) && (t[13] & 4);
	}
	close(s);
	usleep(20000);                 /* and end 0 has had it */
}

/* ── the ways to read ──────────────────────────────────────── */
static long r_read(int s, uint8_t *b, size_t n)    { return read(s, b, n); }
static long r_recv(int s, uint8_t *b, size_t n)    { return recv(s, b, n, 0); }
static long r_waitall(int s, uint8_t *b, size_t n) { return recv(s, b, n, MSG_WAITALL); }
static long r_peek(int s, uint8_t *b, size_t n)    { long r = recv(s, b, n, MSG_PEEK); return r > 0 ? recv(s, b, (size_t)r, 0) : r; }
static long r_msg(int s, uint8_t *b, size_t n)
{
	struct iovec v[2] = { { b, 7 }, { b + 7, n - 7 } };
	struct msghdr m = { .msg_iov = v, .msg_iovlen = 2 };
	return recvmsg(s, &m, 0);
}
static long r_splice(int s, uint8_t *b, size_t n)
{
	int p[2];
	if (pipe2(p, O_CLOEXEC)) return -1;
	long r = splice(s, NULL, p[1], NULL, n, 0);
	int e = errno;
	if (r > 0) r = read(p[0], b, n);
	close(p[0]); close(p[1]);
	errno = e;
	return r;
}
static const struct { const char *name; long (*f)(int, uint8_t *, size_t); } reads[] = {
	{ "read", r_read }, { "recv", r_recv }, { "MSG_WAITALL", r_waitall }, { "MSG_PEEK", r_peek }, { "recvmsg", r_msg }, { "splice", r_splice },
};
enum { NREADS = sizeof reads / sizeof *reads };

/* all of it, then what the read after it says: 0, or the errno */
static int to_the_end(int s, long (*f)(int, uint8_t *, size_t))
{
	uint8_t b[1000];
	size_t n = 0;
	long r;
	while ((r = f(s, b, sizeof b)) > 0) {
		if (n + (size_t)r > WORDS || memcmp(b, sent + n, (size_t)r)) { FAIL("what is read at %zu is not what was sent", n); break; }
		n += (size_t)r;
	}
	int e = r < 0 ? errno : 0;
	if (n != WORDS) FAIL("%zu bytes of %d were read", n, WORDS);
	return e;
}

/* ── how it ends ────────────────────────────────────────────── */
static void sends_all(int s) { if (write(s, sent, WORDS) != WORDS) perror("write"); }

/* both ends done, ours first; then the late copy, and what its ACK draws from the peer's side */
static void over(int s[2])
{
	shutdown(s[0], SHUT_WR);
	sends_all(s[1]);
	while (!(bits(s[1], 100) & POLLRDHUP)) {}
	close(s[1]);
	while (!(bits(s[0], 100) & POLLRDHUP)) {}
	usleep(20000);                 /* the peer has our last ACK, and is gone */
	late_copy();
}
/* the peer is done and gone, we are not: what we send it is reset */
static void half(int s[2])
{
	sends_all(s[1]);
	close(s[1]);
	while (!(bits(s[0], 100) & POLLRDHUP)) {}
	if (write(s[0], "x", 1) != 1) FAIL("a write after the peer's end: %s", strerror(errno));
	while (!(bits(s[0], 100) & POLLERR)) {}
}
/* the peer goes without a FIN */
static void torn(int s[2])
{
	struct sockaddr none = { .sa_family = AF_UNSPEC };
	sends_all(s[1]);
	for (int n = 0; n < WORDS; usleep(1000)) ioctl(s[0], FIONREAD, &n);   /* a reset counts at the next byte only */
	connect(s[1], &none, sizeof none);
	while (!(bits(s[0], 100) & POLLHUP)) {}
	close(s[1]);
}
/* the same when our own FIN is out */
static void torn_after(int s[2]) { shutdown(s[0], SHUT_WR); torn(s); }
/* the same on a socket whose connection before this one had its end */
static void torn_second(int s[2])
{
	struct sockaddr none = { .sa_family = AF_UNSPEC };
	half(s);
	if (connect(s[0], &none, sizeof none)) FAIL("the first connection is not left: %s", strerror(errno));
	joined(s);
	torn(s);
}

static volatile sig_atomic_t pipes;
static void on_pipe(int sig) { (void)sig; pipes++; }

int main(void)
{
	static const struct { const char *name; void (*f)(int[2]); int read, again, left, left_unread; } ends[] = {
		/*                                                 the read at the end, the next, SO_ERROR after them, and before any */
		{ "a late copy after both ends", over,       0,          0, 0,     0 },
		{ "a reset after the peer's end", half,      0,          0, EPIPE, EPIPE },
		{ "a reset and no end",          torn,       ECONNRESET, 0, 0,     ECONNRESET },
		{ "a reset after our own end",   torn_after, ECONNRESET, 0, 0,     ECONNRESET },
		{ "a reset of the second",       torn_second, ECONNRESET, 0, 0,    ECONNRESET },
	};
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGPIPE, on_pipe);
	alarm(100);
	own_net();
	for (int i = 0; i < WORDS; i++) sent[i] = (uint8_t)(i * 7 + i / 251);
	for (size_t e = 0; e < sizeof ends / sizeof *ends; e++) {
		what = ends[e].name;
		for (int r = 0; r < NREADS; r++) {
			int s[2];
			by = reads[r].name;
			s[0] = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
			joined(s);
			ends[e].f(s);
			IS(to_the_end(s[0], reads[r].f), ends[e].read);
			long n = reads[r].f(s[0], (uint8_t[1000]){ 0 }, 1000);
			IS(n < 0 ? errno : n, ends[e].again);
			IS(pending(s[0]), ends[e].left);
			close(s[0]);
		}
		int s[2];                /* and what is told to one that writes, not reads */
		by = "write";
		s[0] = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
		joined(s);
		ends[e].f(s);
		IS(pending(s[0]), ends[e].left_unread);
		pipes = 0;
		IS(write(s[0], "x", 1) < 0 ? errno : 0, EPIPE);
		IS(pipes, 1);
		IS(to_the_end(s[0], r_read), 0);
		close(s[0]);
	}
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
