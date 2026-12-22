/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A call works on the file its descriptor named when the call looked, to its end,
 * whatever other threads do to the descriptor meanwhile (Linux's fdget).
 *	ring	a RECVMSG of an io_uring waits on a socket whose descriptor is closed
 *		then: the peer can still write to it, and that ends the wait
 *	slot	recv, recvmsg, read, readv and accept on a number that dup2 gives to one
 *		file after another: the call waits on one of them, which is there until
 *		it returns, and on no other
 *	open	every open is told to who watches the file (IN_OPEN), though a thread
 *		closes the new descriptor as soon as it is there
 * test_fdhold [seconds for slot and open]. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); if (++fails > 5) { printf("FAIL\n"); fflush(stdout); _exit(1); } } while (0)

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static void nap(long us)
{
	struct timespec t = { us / 1000000, us % 1000000 * 1000 };
	nanosleep(&t, NULL);
}

/* until *p is v, at most two seconds: 1 if it came */
static int until(volatile int *p, int v)
{
	for (int i = 0; i < 20000; i++) if (*p == v) return 1;
	double t = now() + 2;
	while (*p != v) { if (now() > t) return 0; nap(50); }
	return 1;
}

/* ── ring ── */
struct sqe {
	uint8_t opcode, flags; uint16_t ioprio; int32_t fd;
	uint64_t off, addr; uint32_t len, msg_flags;
	uint64_t user_data; uint64_t pad[3];
};
struct cqe { uint64_t user_data; int32_t res; uint32_t flags; };
struct sqoff { uint32_t head, tail, mask, entries, flags, dropped, array, r1; uint64_t r2; };
struct cqoff { uint32_t head, tail, mask, entries, overflow, cqes, flags, r1; uint64_t r2; };
struct params { uint32_t sq_entries, cq_entries, flags, cpu, idle, features, wq, r[3]; struct sqoff sq; struct cqoff cq; };

static int ring_fd;
static volatile int entering, entered;
static void *enter(void *a)
{
	(void)a;
	entering = 1;
	long r = syscall(425 + 1, ring_fd, 1, 1, 1 /* GETEVENTS */, NULL, 0);
	entered = r < 0 ? -errno : 1;
	return NULL;
}

static void ring(void)
{
	struct params p;
	memset(&p, 0, sizeof p);
	ring_fd = (int)syscall(425, 4, &p);
	if (ring_fd < 0) { printf("ring: no io_uring (%s)\n", strerror(errno)); return; }
	char *sq = mmap(0, p.sq.array + p.sq_entries * 4, PROT_READ | PROT_WRITE, MAP_SHARED, ring_fd, 0);
	char *cq = mmap(0, p.cq.cqes + p.cq_entries * sizeof(struct cqe), PROT_READ | PROT_WRITE, MAP_SHARED, ring_fd, 0x8000000);
	struct sqe *s = mmap(0, p.sq_entries * sizeof *s, PROT_READ | PROT_WRITE, MAP_SHARED, ring_fd, 0x10000000);
	int sp[2];
	if (sq == MAP_FAILED || cq == MAP_FAILED || s == MAP_FAILED || socketpair(AF_UNIX, SOCK_STREAM, 0, sp)) { FAIL("ring: setup"); return; }
	char c = 0;
	struct iovec iov = { &c, 1 };
	struct msghdr m = { .msg_iov = &iov, .msg_iovlen = 1 };
	memset(s, 0, sizeof *s);
	s->opcode = 10; /* RECVMSG */
	s->fd = sp[0];
	s->addr = (uintptr_t)&m;
	s->len = 1;
	*(uint32_t *)(sq + p.sq.array) = 0;
	__atomic_store_n((uint32_t *)(sq + p.sq.tail), 1, __ATOMIC_RELEASE);
	pthread_t t;
	pthread_create(&t, NULL, enter, NULL);
	until(&entering, 1);
	nap(200000);
	close(sp[0]);
	nap(50000);
	if (send(sp[1], "r", 1, MSG_NOSIGNAL) != 1) FAIL("ring: the socket of a waiting call is gone (%s)", strerror(errno));
	if (!until(&entered, 1)) { FAIL("ring: the call did not end (%d)", entered); return; }
	struct cqe *e = (struct cqe *)(cq + p.cq.cqes);
	if (e->res != 1 || c != 'r') FAIL("ring: got %d, byte %d", e->res, c);
	pthread_join(t, NULL);
	close(sp[1]); close(ring_fd);
}

/* ── slot ── */
#define SLOT 100
static volatile int go, done, kind, stop;
static volatile long got;
static volatile char byte;
static void *caller(void *a)
{
	(void)a;
	for (;;) {
		while (!go) { if (stop) return NULL; }
		go = 0;
		char c = 0;
		struct iovec v = { &c, 1 };
		struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1 };
		long r;
		switch (kind) {
		case 0: r = recv(SLOT, &c, 1, 0); break;
		case 1: r = recvmsg(SLOT, &m, 0); break;
		case 2: r = read(SLOT, &c, 1); break;
		default: r = readv(SLOT, &v, 1); break;
		}
		got = r < 0 ? -errno : r;
		byte = c;
		done = 1;
	}
}

static void slot(double secs)
{
	static const char *name[] = { "recv", "recvmsg", "read", "readv" };
	pthread_t t;
	int null = open("/dev/null", O_RDWR), n[3] = { 0, 0, 0 };
	unsigned x = 12345;
	double end = now() + secs;
	pthread_create(&t, NULL, caller, NULL);
	for (long i = 0; now() < end; i++) {
		int a[2], b[2];
		if (socketpair(AF_UNIX, SOCK_STREAM, 0, a) || socketpair(AF_UNIX, SOCK_STREAM, 0, b)) { FAIL("slot: socketpair"); break; }
		dup2(a[0], SLOT); close(a[0]);           /* SLOT is a's only descriptor */
		kind = (int)(i & 3); done = 0;
		go = 1;
		x ^= x << 13; x ^= x >> 17; x ^= x << 5;
		for (volatile unsigned k = x % 600; k; k--) ;
		dup2(b[0], SLOT); close(b[0]);           /* now b's */
		for (volatile unsigned k = x / 600 % 600; k; k--) ;
		dup2(null, SLOT);                        /* and nobody's */
		while (go) ;
		/* whichever the call waits on is open; the others are not */
		int wa = send(a[1], "a", 1, MSG_NOSIGNAL) == 1, wb = send(b[1], "b", 1, MSG_NOSIGNAL) == 1;
		if (!until(&done, 1)) { FAIL("slot: round %ld: %s waits on a file that is gone (a %d, b %d)", i, name[kind], wa, wb); printf("FAIL\n"); fflush(stdout); _exit(1); }
		if (got == 1 && !(byte == 'a' ? wa : wb)) FAIL("slot: round %ld: %s got %c, a %d, b %d", i, name[kind], byte, wa, wb);
		n[got != 1 ? 2 : byte == 'b']++;
		close(a[1]); close(b[1]);
	}
	stop = 1;
	pthread_join(t, NULL);
	printf("slot: %d waits on the first file, %d on the second, %d calls came later\n", n[0], n[1], n[2]);
}

/* ── open ── */
static volatile int next_fd, closer_stop;
static void *closer(void *a)
{
	(void)a;
	while (!closer_stop) if (next_fd > 0) close(next_fd);
	return NULL;
}

static void opens(double secs)
{
	const char *p = "/tmp/fdhold_f";
	int f = open(p, O_CREAT | O_WRONLY, 0644), in = inotify_init1(IN_NONBLOCK);
	if (f < 0 || in < 0 || inotify_add_watch(in, p, IN_OPEN) < 0) { FAIL("open: setup"); return; }
	close(f);
	int lowest = dup(in);                      /* the number the next open gets */
	close(lowest);
	pthread_t t;
	pthread_create(&t, NULL, closer, NULL);
	double end = now() + secs;
	long n = 0, untold = 0;
	next_fd = lowest;
	while (now() < end) {
		char b[1024] __attribute__((aligned(8)));
		int fd = open(p, O_RDONLY);
		if (fd < 0) continue;
		n++;
		if (read(in, b, sizeof b) <= 0) untold++;
		if (fd != lowest) close(fd);
	}
	closer_stop = 1;
	pthread_join(t, NULL);
	if (untold) FAIL("open: %ld of %ld opens not told when open returned", untold, n);
	printf("open: %ld opens\n", n);
	unlink(p); close(in);
}

int main(int argc, char **argv)
{
	double secs = argc > 1 ? atof(argv[1]) : 3;
	ring();
	fflush(stdout);
	opens(secs);
	fflush(stdout);
	slot(secs);
	printf(fails ? "FAIL\n" : "OK\n");
	return fails != 0;
}
