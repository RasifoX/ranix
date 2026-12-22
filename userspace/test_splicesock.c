/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* splice and sendfile with sockets. A socket of messages gives one message for
 * each call, whole if the pipe has room for it, and takes what a call moves as
 * one message; a stream gives what it has. Once something moved nothing waits.
 * What the other end did not take is still in the pipe, what the pipe had no
 * room for is still in the socket. Ranix read 4096 bytes at a time and then
 * waited for more: 9000 bytes of a datagram were cut to 4096, a splice from a
 * socket never came back, and bytes that a full or closed socket refused were
 * lost. Each case runs in a child with a time limit. Prints FAIL lines, or OK. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

enum { UDP, DGRAM, SEQPACKET, TCP, STREAM, NKIND };
static const char *const kind_name[] = { "udp", "unix dgram", "unix seqpacket", "tcp", "unix stream" };
static const char *now = "";     /* the case at hand */
static int kind, a, b, p[2];     /* a writes to b */
static int bad;                  /* the child's */
static unsigned char out[70000], in[70000];

#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s, %s: ", kind_name[kind], now); printf(__VA_ARGS__); printf("\n"); bad = 1; } } while (0)
/* the call's result, and its errno when it is -1 */
#define WANT(call, want) do { errno = 0; long r_ = (call); int e_ = errno; long w_ = (want); \
	CHECK(w_ < 0 ? r_ == -1 && e_ == -w_ : r_ == w_, "%s = %ld (%s), not %ld", #call, r_, r_ < 0 ? strerror(e_) : "-", w_); } while (0)

static void open_pair(void)
{
	struct sockaddr_in s = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t l = sizeof s;
	int v[2], type = kind == TCP ? SOCK_STREAM : SOCK_DGRAM;
	if (kind == UDP || kind == TCP) {
		int q = socket(AF_INET, type, 0);
		bind(q, (void *)&s, l);
		getsockname(q, (void *)&s, &l);
		if (kind == TCP) listen(q, 1);
		a = socket(AF_INET, type, 0);
		if (connect(a, (void *)&s, l)) { printf("FAIL: connect: %s\n", strerror(errno)); exit(1); }
		b = kind == TCP ? accept(q, NULL, NULL) : q;
	} else {
		socketpair(AF_UNIX, kind == STREAM ? SOCK_STREAM : kind == DGRAM ? SOCK_DGRAM : SOCK_SEQPACKET, 0, v);
		a = v[0];
		b = v[1];
	}
	if (pipe(p)) exit(1);
}

static void nonblock(int fd) { fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK); }
static void settle(void) { usleep(20000); }   /* what loopback carries has arrived */
static int same(size_t n) { return !memcmp(in, out, n); }
static void fill_pipe(void)
{
	nonblock(p[1]);
	while (write(p[1], out, 4096) > 0) ;
	fcntl(p[1], F_SETFL, fcntl(p[1], F_GETFL) & ~O_NONBLOCK);
}
static long drain(int fd)
{
	long all = 0, r;
	nonblock(fd);
	while (all < (long)sizeof in && (r = read(fd, in + all, sizeof in - (size_t)all)) > 0) all += r;
	return all;
}

/* ── from a socket ─────────────────────────────────────────────────────── */

static void messages_in(void)
{
	now = "one message for each call";
	write(a, out, 5); write(a, out, 3); settle();
	WANT(splice(b, NULL, p[1], NULL, 100, 0), 5);
	WANT(splice(b, NULL, p[1], NULL, 100, 0), 3);
	drain(p[0]);
	now = "a long message";
	write(a, out, 9000); settle();
	WANT(splice(b, NULL, p[1], NULL, 65536, 0), 9000);
	CHECK(drain(p[0]) == 9000 && same(9000), "other bytes");
	now = "part of a message";
	write(a, out, 9000); settle(); nonblock(b);
	WANT(splice(b, NULL, p[1], NULL, 100, 0), 100);
	WANT(splice(b, NULL, p[1], NULL, 100, 0), -EAGAIN);
	drain(p[0]);
	now = "an empty message";
	if (send(a, out, 0, 0) == 0) {   /* whether UDP takes one is not at issue here */
		settle();
		WANT(splice(b, NULL, p[1], NULL, 100, 0), 0);
	}
	now = "a message over the end of the ring";
	write(p[1], out, 61000);
	for (int left = 60000, r; left && (r = (int)read(p[0], in, (size_t)left)) > 0; left -= r) ;
	write(a, out, 9000); settle();
	WANT(splice(b, NULL, p[1], NULL, 65536, 0), 9000);
	read(p[0], in, 1000);
	CHECK(drain(p[0]) == 9000 && same(9000), "other bytes");
}

static void stream_in(void)
{
	now = "what a stream has";
	write(a, out, 5); write(a, out + 5, 3); settle();
	WANT(splice(b, NULL, p[1], NULL, 100, 0), 8);
	write(a, out + 8, 9000); settle();
	WANT(splice(b, NULL, p[1], NULL, 100, 0), 100);
	for (int left = 8900, r; left && (r = (int)splice(b, NULL, p[1], NULL, 65536, 0)) > 0; left -= r) ;
	CHECK(drain(p[0]) == 9008 && same(9008), "other bytes");
	now = "the end of a stream";
	write(a, out, 5); close(a); settle();
	WANT(splice(b, NULL, p[1], NULL, 100, 0), 5);
	WANT(splice(b, NULL, p[1], NULL, 100, 0), 0);
}

static void on_alarm(int s) { (void)s; }
static void full_pipe(void)
{
	struct sigaction sa = { .sa_handler = on_alarm };
	struct itimerval it = { { 0, 0 }, { 0, 100000 } };
	now = "a full pipe";
	fill_pipe();
	write(a, out, 5000); settle();
	WANT(splice(b, NULL, p[1], NULL, 65536, SPLICE_F_NONBLOCK), -EAGAIN);
	sigaction(SIGALRM, &sa, NULL);
	setitimer(ITIMER_REAL, &it, NULL);
	WANT(splice(b, NULL, p[1], NULL, 65536, 0), -EINTR);
	CHECK(drain(b) == 5000 && same(5000), "the socket lost what the pipe had no room for");
}

static void nothing_there(void)
{
	loff_t at = 0;
	now = "nothing there";
	if (kind == STREAM) WANT(splice(b, NULL, p[1], NULL, 100, SPLICE_F_NONBLOCK), -EAGAIN);
	nonblock(b);
	WANT(splice(b, NULL, p[1], NULL, 100, 0), -EAGAIN);
	WANT(splice(b, &at, p[1], NULL, 100, 0), -EINVAL);
	now = "nobody reads the pipe";
	signal(SIGPIPE, SIG_IGN);
	close(p[0]);
	write(a, out, 10); settle();
	WANT(splice(b, NULL, p[1], NULL, 100, 0), -EPIPE);
	CHECK(drain(b) == 10, "the socket lost its bytes");
}

/* ── to a socket ───────────────────────────────────────────────────────── */

static void message_out(void)
{
	now = "what a call moves is one message";
	write(p[1], out, 5); write(p[1], out + 5, 3);
	WANT(splice(p[0], NULL, a, NULL, 100, 0), 8);
	WANT(recv(b, in, sizeof in, 0), 8);
	if (kind != UDP) return;   /* Linux 6.1 makes a message of each page for the others */
	write(p[1], out, 10000);
	WANT(splice(p[0], NULL, a, NULL, 65536, 0), 10000);
	WANT(recv(b, in, sizeof in, 0), 10000);
	CHECK(same(10000), "other bytes");
	write(p[1], out, 10000);
	WANT(splice(p[0], NULL, a, NULL, 6000, 0), 6000);
	WANT(recv(b, in, sizeof in, 0), 6000);
	CHECK(drain(p[0]) == 4000 && !memcmp(in, out + 6000, 4000), "the pipe lost the rest");
	now = "a message over the end of the ring";
	write(p[1], out, 61000);
	for (int left = 60000, r; left && (r = (int)read(p[0], in, (size_t)left)) > 0; left -= r) ;
	write(p[1], out + 61000, 9000);
	WANT(splice(p[0], NULL, a, NULL, 65536, 0), 10000);
	WANT(recv(b, in, sizeof in, 0), 10000);
	CHECK(!memcmp(in, out + 60000, 10000), "other bytes");
}

static void send_file(void)
{
	char name[] = "/tmp/splicesock.XXXXXX";
	int f = mkstemp(name);
	off_t at = 0;
	long all = 0, r;
	now = "sendfile";
	unlink(name);
	write(f, out, 20000);
	WANT(sendfile(a, f, &at, 20000), 20000);
	CHECK(at == 20000, "the offset is %ld", (long)at);
	settle(); nonblock(b);
	r = recv(b, in, sizeof in, 0);
	if (kind == UDP) CHECK(r == 20000, "the first message has %ld bytes", r);
	for (; r > 0; r = recv(b, in + all, sizeof in - (size_t)all, 0)) all += r;
	CHECK(all == 20000 && same(20000), "%ld bytes came, or others", all);
}

static void refused(void)
{
	long sent = 0, came = 0, r = 0;
	signal(SIGPIPE, SIG_IGN);
	now = "a socket that is full";
	nonblock(a); nonblock(b);
	for (int i = 0; i < 400 && r >= 0; i++) {   /* until it takes no more */
		unsigned char part[5000];
		for (int k = 0; k < 5000; k++) part[k] = (unsigned char)((sent + k) % 251);
		if (write(p[1], part, sizeof part) == (long)sizeof part) sent += (long)sizeof part;
		r = splice(p[0], NULL, a, NULL, 65536, SPLICE_F_NONBLOCK);
	}
	int right = 1;
	for (int dry = 0; came < sent && dry < 100; ) {   /* the rest goes as the reader makes room */
		r = read(b, in, sizeof in);
		for (long k = 0; k < r; k++) right &= in[k] == (came + k) % 251;
		if (r > 0) { came += r; dry = 0; } else { dry++; usleep(1000); }
		splice(p[0], NULL, a, NULL, 65536, SPLICE_F_NONBLOCK);
	}
	CHECK(came == sent && right, "%ld bytes of %ld came%s", came, sent, right ? "" : ", not the same");
	now = "nobody at the other end";
	write(p[1], out, 10);
	close(b); settle();
	splice(p[0], NULL, a, NULL, 1, 0);   /* TCP hears of it with the first byte */
	settle();
	r = splice(p[0], NULL, a, NULL, 5, 0);
	int e = errno;                       /* a connection that was reset says so, or that nobody is there: TCP's matter */
	CHECK(r == -1 && (e == EPIPE || (kind == TCP && e == ECONNRESET)), "splice gave %ld, errno %d", r, e);
	r = drain(p[0]);
	CHECK(r == (kind == TCP ? 9 : 10), "%ld bytes are left in the pipe", r);
}

/* ── files and pipes ───────────────────────────────────────────────────── */

static void files(void)
{
	char name[] = "/tmp/splicesock.XXXXXX";
	int f = mkstemp(name), q[2];
	loff_t at = 10;
	now = "a file at an offset";
	unlink(name);
	write(f, out, 60000);
	lseek(f, 7, SEEK_SET);
	WANT(splice(f, &at, p[1], NULL, 50000, 0), 50000);
	CHECK(at == 50010 && lseek(f, 0, SEEK_CUR) == 7, "offset %ld, position %ld", (long)at, (long)lseek(f, 0, SEEK_CUR));
	at = 60000;
	WANT(splice(p[0], NULL, f, &at, 50000, 0), 50000);
	CHECK(at == 110000 && lseek(f, 0, SEEK_CUR) == 7, "offset %ld, position %ld", (long)at, (long)lseek(f, 0, SEEK_CUR));
	CHECK(pread(f, in, 50000, 60000) == 50000 && !memcmp(in, out + 10, 50000), "other bytes");
	now = "what splice may join";
	WANT(splice(p[0], NULL, p[1], NULL, 5, 0), -EINVAL);
	WANT(splice(f, NULL, p[1], NULL, 5, 0x100), -EINVAL);
	WANT(splice(-1, NULL, -1, NULL, 0, 0x100), 0);
	now = "two pipes";
	pipe(q);
	write(p[1], out, 5); write(p[1], out + 5, 9000);
	WANT(splice(p[0], NULL, q[1], NULL, 65536, 0), 9005);
	WANT(splice(p[0], NULL, q[1], NULL, 65536, SPLICE_F_NONBLOCK), -EAGAIN);
	CHECK(drain(q[0]) == 9005 && same(9005), "other bytes");
	nonblock(q[1]);
	while (write(q[1], out, 4096) > 0) ;
	write(p[1], out, 5000);
	WANT(splice(p[0], NULL, q[1], NULL, 5000, 0), -EAGAIN);
	read(q[0], in, 4096);
	WANT(splice(p[0], NULL, q[1], NULL, 5000, 0), 4096);
	CHECK(drain(p[0]) == 904 && !memcmp(in, out + 4096, 904), "the first pipe lost the rest");
}

#define MUCH 8000000L
static void *pump(void *arg)
{
	int f = *(int *)arg;
	for (long left = MUCH, r; left > 0; left -= r)
		if ((r = splice(f, NULL, p[1], NULL, (size_t)(rand() % 70000 + 1), 0)) <= 0) break;
	close(p[1]);
	return NULL;
}
static void *pour(void *arg)
{
	(void)arg;
	while (splice(p[0], NULL, a, NULL, (size_t)(rand() % 70000 + 1), 0) > 0) ;
	shutdown(a, SHUT_WR);
	return NULL;
}
static void flow(void)   /* a file, the pipe, the socket: all at once, nothing lost or out of place */
{
	char name[] = "/tmp/splicesock.XXXXXX";
	int f = mkstemp(name), right = 1;
	long came = 0, r;
	pthread_t t[2];
	now = "8 MB through a pipe";
	unlink(name);
	for (long i = 0; i < MUCH; ) {
		int n = 0;
		for (; n < 64000 && i < MUCH; n++, i++) in[n] = (unsigned char)(i % 251 ^ i >> 13);
		if (write(f, in, (size_t)n) != n) { CHECK(0, "the file: %s", strerror(errno)); return; }
	}
	lseek(f, 0, SEEK_SET);
	pthread_create(&t[0], NULL, pump, &f);
	pthread_create(&t[1], NULL, pour, NULL);
	while ((r = read(b, in, sizeof in)) > 0) {
		for (long k = 0; k < r; k++) right &= in[k] == (unsigned char)((came + k) % 251 ^ (came + k) >> 13);
		came += r;
	}
	pthread_join(t[0], NULL);
	pthread_join(t[1], NULL);
	CHECK(came == MUCH && right, "%ld bytes came%s", came, right ? "" : ", not the same");
}

static int run(void (*fn)(void), int k)
{
	int st;
	fflush(stdout);
	pid_t c = fork();
	if (!c) {
		kind = k;
		signal(SIGALRM, SIG_DFL);
		alarm(10);
		open_pair();
		fn();
		fflush(stdout);
		_exit(bad);
	}
	waitpid(c, &st, 0);
	if (WIFSIGNALED(st)) printf("FAIL %s: %s\n", kind_name[k], WTERMSIG(st) == SIGALRM ? "still waiting after 10 s" : strsignal(WTERMSIG(st)));
	return st != 0;
}

int main(void)
{
	int fails = 0;
	setvbuf(stdout, NULL, _IOLBF, 0);
	for (size_t i = 0; i < sizeof out; i++) out[i] = (unsigned char)(i % 251);
	for (int k = 0; k < NKIND; k++) {
		int stream = k >= TCP;
		fails += run(stream ? stream_in : messages_in, k);
		fails += run(full_pipe, k);
		fails += run(nothing_there, k);
		fails += run(send_file, k);
		if (!stream) { fails += run(message_out, k); continue; }
		fails += run(refused, k);
		fails += run(flow, k);
	}
	fails += run(files, STREAM);
	puts(fails ? "splicesock-fail" : "OK");
	return fails != 0;
}
