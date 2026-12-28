/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* 3D on a virtio-gpu (QEMU -device virtio-gpu-gl-pci), by raw ioctls: what Mesa's
 * virgl driver does, without Mesa. Pictures go to the host and come back whole and
 * in part, a command stream copies one into another, and a long stream shows that
 * nothing waits that need not: EXECBUFFER returns while the host still draws, WAIT
 * sleeps and does not spin, a fence fd polls ready at the end, a signal ends a wait,
 * a killed program goes at once. Then what must be refused, many programs at once,
 * what the calls that show a picture do while it is still being drawn, dumb buffers
 * named in what the host draws, and a screen that changes hands while a call waits.
 * test_virgl N: N seconds of flips while every processor asks for the frame count (2).
 * Prints OK; without 3D, when it is refused as it should be. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/utsname.h>
#include <sys/wait.h>

struct version { int major, minor, patch; size_t name_len; char *name; size_t date_len; char *date; size_t desc_len; char *desc; };
struct gem_close { uint32_t handle, pad; };
struct vmap { uint64_t offset; uint32_t handle, pad; };
struct exec { uint32_t flags, size; uint64_t command, handles; uint32_t nhandles; int32_t fence_fd; };
struct param { uint64_t param, value; };
struct create { uint32_t target, format, bind, width, height, depth, array_size, last_level, nr_samples, flags, bo, res, size, stride; };
struct info { uint32_t bo, res, size, blob_mem; };
struct xfer { uint32_t bo, x, y, z, w, h, d, level, offset, stride, layer_stride; };
struct vwait { uint32_t handle, flags; };
struct caps { uint32_t id, ver; uint64_t addr; uint32_t size, pad; };
struct mode { uint32_t clock; uint16_t hdisplay, hs, he, ht, hskew, vdisplay, vs, ve, vt, vscan; uint32_t vrefresh, flags, type; char name[32]; };
struct card_res { uint64_t fb, crtc, conn, enc; uint32_t nfb, ncrtc, nconn, nenc, minw, maxw, minh, maxh; };
struct crtc { uint64_t conns; uint32_t nconn, crtc_id, fb_id, x, y, gamma_size, mode_valid; struct mode mode; };
struct connector { uint64_t encs, modes, props, prop_values; uint32_t nmodes, nprops, nencs, encoder_id, id, type, type_id, connection, mm_w, mm_h, subpixel, pad; };
struct fb2 { uint32_t fb_id, width, height, format, flags, handles[4], pitches[4], offsets[4]; uint64_t modifier[4]; };
struct flip { uint32_t crtc_id, fb_id, flags, reserved; uint64_t user_data; };
struct dirty { uint32_t fb_id, flags, color, n; uint64_t clips; };
struct cursor { uint32_t flags, crtc_id, x, y, w, h, handle; };
struct dumb { uint32_t height, width, bpp, flags, handle, pitch; uint64_t size; };
struct dumbmap { uint32_t handle, pad; uint64_t offset; };
struct prime { uint32_t handle, flags; int32_t fd; };
struct seq { uint32_t crtc_id, active; uint64_t seq; int64_t ns; };
struct event { uint32_t type, length; uint64_t user_data; uint32_t sec, usec, seq, crtc_id; };

#define D(n, t) _IOWR('d', n, t)
#define VERSION     D(0x00, struct version)
#define GEM_CLOSE   _IOW('d', 0x09, struct gem_close)
#define SET_MASTER  _IO('d', 0x1e)
#define DROP_MASTER _IO('d', 0x1f)
#define TO_FD       D(0x2d, struct prime)
#define FROM_FD     D(0x2e, struct prime)
#define GET_SEQ     D(0x3b, struct seq)
#define VMAP        D(0x41, struct vmap)
#define EXEC        D(0x42, struct exec)
#define GETPARAM    D(0x43, struct param)
#define CREATE      D(0x44, struct create)
#define INFO        D(0x45, struct info)
#define FROM_HOST   D(0x46, struct xfer)
#define TO_HOST     D(0x47, struct xfer)
#define VWAIT       D(0x48, struct vwait)
#define GET_CAPS    D(0x49, struct caps)
#define GETRES      D(0xA0, struct card_res)
#define GETCRTC     D(0xA1, struct crtc)
#define SETCRTC     D(0xA2, struct crtc)
#define CURSOR      D(0xA3, struct cursor)
#define GETCONN     D(0xA7, struct connector)
#define RMFB        D(0xAF, unsigned int)
#define PAGE_FLIP   D(0xB0, struct flip)
#define DIRTYFB     D(0xB1, struct dirty)
#define CREATE_DUMB D(0xB2, struct dumb)
#define MAP_DUMB    D(0xB3, struct dumbmap)
#define ADDFB2      D(0xB8, struct fb2)

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: ", __func__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); fails++; } } while (0)

static int io(int fd, unsigned long req, void *a) { return ioctl(fd, req, a) ? -errno : 0; }
static double ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static double cpu_ms(void)
{
	struct rusage r;
	getrusage(RUSAGE_SELF, &r);
	return (r.ru_utime.tv_sec + r.ru_stime.tv_sec) * 1e3 + (r.ru_utime.tv_usec + r.ru_stime.tv_usec) / 1e3;
}

/* ── pictures ────────────────────────────────────────────────── */

typedef struct { uint32_t bo, res, w, h, size, *px; } tex_t;

static int tex(int fd, uint32_t w, uint32_t h, tex_t *t)
{
	/* a 2D texture, BGRX: drawn to, sampled, shown */
	struct create c = { .target = 2, .format = 2, .bind = 1 << 1 | 1 << 3 | 1 << 18, .width = w, .height = h, .depth = 1, .array_size = 1, .size = w * h * 4 };
	int e = io(fd, CREATE, &c);
	if (e) return e;
	*t = (tex_t){ c.bo, c.res, w, h, w * h * 4, NULL };
	struct vmap m = { .handle = c.bo };
	if ((e = io(fd, VMAP, &m))) return e;
	void *p = mmap(NULL, t->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)m.offset);
	if (p == MAP_FAILED) return -errno;
	t->px = p;
	return 0;
}

static void tex_free(int fd, tex_t *t)
{
	struct gem_close c = { .handle = t->bo };
	munmap(t->px, t->size);
	CHECK(io(fd, GEM_CLOSE, &c) == 0, "GEM_CLOSE");
}

static int xfer(int fd, unsigned long to_from, const tex_t *t, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
	struct xfer a = { .bo = t->bo, .x = x, .y = y, .w = w, .h = h, .d = 1, .offset = (y * t->w + x) * 4 };
	return io(fd, to_from, &a);
}

static int busy(int fd, const tex_t *t) { struct vwait w = { t->bo, 1 }; return io(fd, VWAIT, &w); }
static int done(int fd, const tex_t *t) { struct vwait w = { t->bo, 0 }; return io(fd, VWAIT, &w); }

static uint32_t pat(uint32_t s, uint32_t x, uint32_t y) { return ((x * 2654435761u) ^ (y * 40503u) ^ s) & 0xffffff; }
static void paint(tex_t *t, uint32_t s) { for (uint32_t y = 0; y < t->h; y++) for (uint32_t x = 0; x < t->w; x++) t->px[y * t->w + x] = pat(s, x, y); }

/* how many pixels are not seed in's inside the box, or seed out's outside it */
static uint32_t wrong(const tex_t *t, uint32_t in, uint32_t out, uint32_t x0, uint32_t y0, uint32_t w, uint32_t h)
{
	uint32_t n = 0;
	for (uint32_t y = 0; y < t->h; y++) for (uint32_t x = 0; x < t->w; x++) {
		int i = x >= x0 && x < x0 + w && y >= y0 && y < y0 + h;
		n += (t->px[y * t->w + x] & 0xffffff) != pat(i ? in : out, x, y);
	}
	return n;
}

/* ── command streams ─────────────────────────────────────────── */

/* one RESOURCE_COPY_REGION: the same box, from a to b */
static uint32_t *copy(uint32_t *o, const tex_t *a, const tex_t *b, uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
	uint32_t c[] = { 17 | 13 << 16, b->res, 0, x, y, 0, a->res, 0, x, y, 0, w, h, 1 };
	memcpy(o, c, sizeof(c));
	return o + 14;
}

static int submit(int fd, const void *cmd, uint32_t bytes, const uint32_t *bos, uint32_t n, uint32_t flags, int32_t *fence)
{
	struct exec e = { .flags = flags, .size = bytes, .command = (uintptr_t)cmd, .handles = (uintptr_t)bos, .nhandles = n, .fence_fd = fence ? *fence : -1 };
	int r = io(fd, EXEC, &e);
	if (fence) *fence = e.fence_fd;
	return r;
}

/* n copies of the whole of a to b: work that takes a while */
static int work(int fd, const tex_t *a, const tex_t *b, uint32_t n, uint32_t flags, int32_t *fence)
{
	uint32_t *cmd = malloc(n * 56), *p = cmd, bos[2] = { a->bo, b->bo };
	for (uint32_t i = 0; i < n; i++) p = copy(p, a, b, 0, 0, a->w, a->h);
	int e = submit(fd, cmd, n * 56, bos, 2, flags, fence);
	free(cmd);
	return e;
}

/* the number of copies that keeps the host busy for about 300 ms */
static uint32_t calibrate(int fd, const tex_t *a, const tex_t *b)
{
	uint32_t n = 20;
	for (;;) {
		double t = ms();
		if (work(fd, a, b, n, 0, NULL) || done(fd, b)) return 0;
		t = ms() - t;
		if (t > 200 || n >= 16000) return n;
		n = (uint32_t)(n * (t > 5 ? 330 / t : 8));
		if (n > 16000) n = 16000;
	}
}

static uint32_t N;                          /* of them */

static void pictures(int fd)
{
	tex_t a, b;
	CHECK(tex(fd, 200, 120, &a) == 0 && tex(fd, 200, 120, &b) == 0, "RESOURCE_CREATE");
	if (fails) return;
	struct info in = { .bo = a.bo };
	CHECK(io(fd, INFO, &in) == 0 && in.res == a.res && in.size >= a.size, "RESOURCE_INFO %u %u", in.res, in.size);
	paint(&a, 1);
	CHECK(xfer(fd, TO_HOST, &a, 0, 0, 200, 120) == 0 && done(fd, &a) == 0, "TO_HOST");
	paint(&a, 2);
	CHECK(xfer(fd, TO_HOST, &a, 30, 10, 50, 60) == 0 && done(fd, &a) == 0, "TO_HOST, a part");
	memset(a.px, 0, a.size);
	CHECK(xfer(fd, FROM_HOST, &a, 0, 0, 200, 120) == 0 && done(fd, &a) == 0, "FROM_HOST");
	uint32_t w = wrong(&a, 2, 1, 30, 10, 50, 60);
	CHECK(w == 0, "%u pixels wrong after a round trip", w);

	paint(&b, 3);
	CHECK(xfer(fd, TO_HOST, &b, 0, 0, 200, 120) == 0, "TO_HOST");
	paint(&a, 4);
	CHECK(xfer(fd, TO_HOST, &a, 0, 0, 200, 120) == 0, "TO_HOST");
	uint32_t cmd[14], bos[2] = { a.bo, b.bo };
	copy(cmd, &a, &b, 17, 5, 100, 90);
	CHECK(submit(fd, cmd, sizeof(cmd), bos, 2, 0, NULL) == 0, "EXECBUFFER");
	CHECK(xfer(fd, FROM_HOST, &b, 0, 0, 200, 120) == 0 && done(fd, &b) == 0, "FROM_HOST");
	w = wrong(&b, 4, 3, 17, 5, 100, 90);
	CHECK(w == 0, "%u pixels wrong after a copy", w);
	tex_free(fd, &a);
	tex_free(fd, &b);
}

static void on_alarm(int s) { (void)s; }

static void waiting(int fd, const tex_t *a, const tex_t *b)
{
	double t0, t1, t2, c0, c1;
	int e, tries = 0;
	do {                                       /* a host whose processors are all taken can hold this one for as long: asked again then */
		t0 = ms();
		CHECK(work(fd, a, b, N, 0, NULL) == 0, "EXECBUFFER");
		t1 = ms(), c0 = cpu_ms();
		e = busy(fd, b);
		CHECK(done(fd, b) == 0, "WAIT");
		t2 = ms(), c1 = cpu_ms();
		fprintf(stderr, "%u copies: EXECBUFFER %.2f ms, done after %.1f ms, WAIT used %.1f ms of the processor\n", N, t1 - t0, t2 - t0, c1 - c0);
	} while (t1 - t0 >= (t2 - t0) / 3 && ++tries < 5);
	CHECK(t1 - t0 < (t2 - t0) / 3, "EXECBUFFER took %.1f of %.1f ms", t1 - t0, t2 - t0);
	CHECK(e == -EBUSY, "WAIT NOWAIT while it runs: %d", e);
	CHECK(c1 - c0 < (t2 - t1) / 3, "WAIT used %.1f of %.1f ms", c1 - c0, t2 - t1);
	CHECK(busy(fd, b) == 0, "busy after WAIT");

	int32_t f = -1;
	CHECK(work(fd, a, b, N, 2, &f) == 0 && f >= 0, "EXECBUFFER with a fence fd: %d", f);
	struct pollfd p = { .fd = f, .events = POLLIN };
	CHECK(poll(&p, 1, 0) == 0 || busy(fd, b) == 0, "fence fd ready while it runs");
	t0 = ms();
	CHECK(poll(&p, 1, 10000) == 1 && p.revents == POLLIN, "fence fd: %x", p.revents);
	CHECK(busy(fd, b) == 0, "busy although the fence fd is ready");
	uint32_t cmd[14], bos[2] = { a->bo, b->bo };
	copy(cmd, a, b, 0, 0, 8, 8);
	CHECK(submit(fd, cmd, sizeof(cmd), bos, 2, 1, &f) == 0, "EXECBUFFER after a fence fd");
	close(f);

	/* a signal ends a wait, and the work goes on */
	struct sigaction sa = { .sa_handler = on_alarm };
	sigaction(SIGALRM, &sa, NULL);
	CHECK(work(fd, a, b, N, 0, NULL) == 0, "EXECBUFFER");
	ualarm(20000, 0);
	t0 = ms();
	e = done(fd, b);
	CHECK(e == -EINTR || e == 0, "WAIT with a signal: %d", e);
	CHECK(done(fd, b) == 0, "WAIT");

	/* killed while it waits, with work under way: gone at once, that work does not matter to anybody */
	pid_t c = fork();
	if (!c) {
		int d = open("/dev/dri/renderD128", O_RDWR);
		tex_t x, y;
		if (d < 0 || tex(d, a->w, a->h, &x) || tex(d, a->w, a->h, &y)) _exit(1);
		for (;;) {
			for (int i = 0; i < 4; i++) if (work(d, &x, &y, N, 0, NULL)) _exit(2);
			if (done(d, &y)) _exit(3);
		}
	}
	usleep(150000);
	kill(c, SIGKILL);
	t0 = ms();
	int st;
	waitpid(c, &st, 0);
	t1 = ms() - t0;
	CHECK(WIFSIGNALED(st), "the child ended by itself: %x", st);
	fprintf(stderr, "a killed program was gone after %.1f ms\n", t1);
	CHECK(done(fd, b) == 0, "WAIT after it");
}

/* A buffer's fd is readable once nothing writes the buffer any more, also when more work came after the
 * first look; a fence's fd once that work is done. Poll and epoll alike. */
static void watched(int fd, const tex_t *a, const tex_t *b)
{
	struct prime p = { .handle = b->bo, .flags = O_CLOEXEC };
	CHECK(io(fd, TO_FD, &p) == 0, "PRIME_HANDLE_TO_FD");
	for (int how = 0; how < 4 && !fails; how++) {
		int fence = how & 2, ep = how & 1 ? epoll_create1(EPOLL_CLOEXEC) : -1;
		int32_t f = -1;
		CHECK(work(fd, a, b, N, 2, &f) == 0, "EXECBUFFER");
		struct pollfd q = { fence ? f : p.fd, POLLIN, 0 };
		struct epoll_event e = { .events = EPOLLIN };
		if (ep >= 0) CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, q.fd, &e) == 0, "EPOLL_CTL_ADD");
		int early = ep < 0 ? poll(&q, 1, 0) : epoll_wait(ep, &e, 1, 0);
		CHECK(early == 0 || busy(fd, b) == 0, "%s %s: ready while it runs", fence ? "fence" : "buffer", ep < 0 ? "poll" : "epoll");
		CHECK(work(fd, a, b, N, 0, NULL) == 0, "EXECBUFFER, more on the same buffer");
		CHECK((ep < 0 ? poll(&q, 1, 20000) : epoll_wait(ep, &e, 1, 20000)) == 1, "%s %s: nothing in 20 s", fence ? "fence" : "buffer", ep < 0 ? "poll" : "epoll");
		CHECK(fence || busy(fd, b) == 0, "buffer %s: readable while it is written", ep < 0 ? "poll" : "epoll");
		CHECK(done(fd, b) == 0, "WAIT");
		if (ep >= 0) close(ep);
		close(f);
	}
	close(p.fd);
}

/* Two on one open file. Of a buffer: one sleeps in poll, more work comes, and the other's look moves what the kernel
 * waits for on to that. Of a fence: both look for the first time at once. The sleeper hears of the end all the same. */
struct sleeper { int fd, said; double at; };
static void *asleep(void *arg)
{
	struct sleeper *s = arg;
	struct pollfd q = { s->fd, POLLIN, 0 };
	s->said = poll(&q, 1, 3000);               /* it looks once more when the time is over: too late, but a yes */
	s->at = ms();
	return NULL;
}

static void shared(int fd, const tex_t *a, const tex_t *b)
{
	struct prime p = { .handle = b->bo, .flags = O_CLOEXEC };
	CHECK(io(fd, TO_FD, &p) == 0, "PRIME_HANDLE_TO_FD");
	for (int i = 0; i < 200 && !fails; i++) {
		int32_t f = -1;
		CHECK(work(fd, a, b, i & 1 ? 2 : 1 + N / 60, 2, &f) == 0, "EXECBUFFER");      /* the buffer's: long enough to be slept on */
		struct sleeper s = { .fd = i & 1 ? f : p.fd };
		struct pollfd look = { s.fd, POLLIN, 0 };
		pthread_t t;
		CHECK(pthread_create(&t, NULL, asleep, &s) == 0, "a thread");
		if (!(i & 1)) {
			usleep(200);
			CHECK(work(fd, a, b, 1, 0, NULL) == 0, "EXECBUFFER, more on the same buffer");
		}
		for (double t0 = ms(); poll(&look, 1, 0) == 0 && ms() - t0 < 3000; ) ;
		double seen = ms();
		pthread_join(t, NULL);
		CHECK(s.said == 1 && s.at - seen < 1500, "%s, round %d: the one who slept heard of the end %.0f ms after the one who looked",
		      i & 1 ? "fence" : "buffer", i, s.at - seen);
		CHECK(done(fd, b) == 0, "WAIT");
		close(f);
	}
	close(p.fd);
}

/* Points of a timeline that wait for work that runs. A user has 4096 of them at most (Linux has no such end), closing the
 * card makes no room, the one refused leaves the timeline as it was, and once the work has ended there is room again. */
struct so_create { uint32_t handle, flags; };
struct so_handle { uint32_t handle, flags; int32_t fd; uint32_t pad; };
struct so_tarray { uint64_t handles, points; uint32_t n, flags; };
struct so_transfer { uint32_t src, dst; uint64_t src_point, dst_point; uint32_t flags, pad; };
#define SO_CREATE   D(0xBF, struct so_create)
#define SO_DESTROY  D(0xC0, struct so_create)
#define SO_FROM_FD  D(0xC2, struct so_handle)
#define SO_QUERY    D(0xCB, struct so_tarray)
#define SO_TRANSFER D(0xCC, struct so_transfer)
#define SO_TSIGNAL  D(0xCD, struct so_tarray)

static int points(int fd, uint32_t h, uint64_t from, uint32_t n)       /* from + 1 ... from + n */
{
	uint32_t hs[1000];
	uint64_t pt[1000];
	int e = 0;
	for (uint32_t i = 0; i < n && !e; i += 1000) {
		struct so_tarray a = { (uintptr_t)hs, (uintptr_t)pt, n - i < 1000 ? n - i : 1000, 0 };
		for (uint32_t k = 0; k < a.n; k++) { hs[k] = h; pt[k] = from + i + k + 1; }
		e = io(fd, SO_TSIGNAL, &a);
	}
	return e;
}

static uint64_t last_of(int fd, uint32_t h, uint32_t flags)            /* flags 1: the last put in, 0: the last that ended */
{
	uint64_t pt = 0;
	struct so_tarray a = { (uintptr_t)&h, (uintptr_t)&pt, 1, flags };
	CHECK(io(fd, SO_QUERY, &a) == 0, "SYNCOBJ_QUERY");
	return pt;
}

static void piled(int fd, const tex_t *a, const tex_t *b)
{
	struct utsname u;
	uname(&u);
	int ends = strstr(u.version, "Ranix") != NULL, two = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC), e;
	struct so_create here = {0}, there = {0};
	if (io(fd, SO_CREATE, &here) == -EOPNOTSUPP) { close(two); return; }
	CHECK(io(two, SO_CREATE, &there) == 0, "SYNCOBJ_CREATE");
	int32_t f = -1;
	CHECK(work(fd, a, b, N, 2, &f) == 0, "EXECBUFFER");
	struct so_handle x = { here.handle, 1, f, 0 }, y = { there.handle, 1, f, 0 };
	CHECK(io(fd, SO_FROM_FD, &x) == 0 && io(two, SO_FROM_FD, &y) == 0, "the work's fence into a syncobj");
	e = points(two, there.handle, 0, 3000);
	CHECK(e == 0, "3000 points that wait: %d", e);
	close(two);
	e = points(fd, here.handle, 0, 20000);
	uint64_t last = last_of(fd, here.handle, 1), over = last_of(fd, here.handle, 0);
	struct so_transfer t = { .src = here.handle, .dst = here.handle, .src_point = 1, .dst_point = last + 1 };
	int e2 = io(fd, SO_TRANSFER, &t), late = busy(fd, b) == 0;
	fprintf(stderr, "points that wait: %llu more, then %s\n", (unsigned long long)last, strerror(-e));
	CHECK(late || over == 0, "point %llu before the work has ended", (unsigned long long)over);
	if (ends && !late) CHECK(e == -ENOMEM && e2 == -ENOMEM && last > 1000 && last <= 1096, "%llu more points wait: %d; TRANSFER: %d", (unsigned long long)last, e, e2);
	else CHECK(late || (e == 0 && e2 == 0), "20000 points: %d, TRANSFER: %d", e, e2);
	last += !e2;
	CHECK(done(fd, b) == 0, "WAIT");
	for (double t0 = ms(); last_of(fd, here.handle, 0) != last && ms() - t0 < 3000; ) usleep(1000);
	CHECK(last_of(fd, here.handle, 0) == last, "the work has ended, but not its points");
	CHECK(points(fd, here.handle, last, 5000) == 0 && last_of(fd, here.handle, 0) == last + 5000, "no room again after the work");
	CHECK(io(fd, SO_DESTROY, &here) == 0, "SYNCOBJ_DESTROY");
	close(f);
}

static void refused(int fd, const tex_t *a)
{
	int nowhere = 8, v = 0;
	struct param p = { 0x1234, (uintptr_t)&v };
	CHECK(io(fd, GETPARAM, &p) == -EINVAL, "unknown parameter");
	p = (struct param){ 1, nowhere };
	CHECK(io(fd, GETPARAM, &p) == -EFAULT, "GETPARAM to nowhere");
	uint8_t buf[4096] = {0};
	struct caps c = { .id = 1, .ver = 1, .addr = (uintptr_t)buf, .size = sizeof(buf) };
	CHECK(io(fd, GET_CAPS, &c) == 0 && *(uint32_t *)buf, "GET_CAPS");
	c.size = 0;
	CHECK(io(fd, GET_CAPS, &c) == -EINVAL, "GET_CAPS size 0");
	c.size = 64; c.id = 77;
	CHECK(io(fd, GET_CAPS, &c) == -EINVAL, "GET_CAPS unknown set");
	c.id = 1; c.addr = (uint64_t)nowhere;
	CHECK(io(fd, GET_CAPS, &c) == -EFAULT, "GET_CAPS to nowhere");

	struct vwait w = { 0x7777, 0 };
	CHECK(io(fd, VWAIT, &w) == -ENOENT, "WAIT for no buffer");
	struct info in = { .bo = 0x7777 };
	CHECK(io(fd, INFO, &in) == -ENOENT, "INFO of no buffer");
	struct vmap m = { .handle = 0x7777 };
	CHECK(io(fd, VMAP, &m) == -ENOENT, "MAP of no buffer");
	struct xfer x = { .bo = 0x7777, .w = 1, .h = 1, .d = 1 };
	CHECK(io(fd, TO_HOST, &x) == -ENOENT, "TO_HOST of no buffer");
	x.bo = a->bo; x.stride = 64;
	CHECK(io(fd, TO_HOST, &x) == -EINVAL, "TO_HOST with a stride");

	uint32_t cmd[14], bos[2] = { a->bo, 0x7777 };
	copy(cmd, a, a, 0, 0, 1, 1);
	CHECK(submit(fd, cmd, 56, bos, 2, 0, NULL) == -ENOENT, "EXECBUFFER with no such buffer");
	CHECK(submit(fd, cmd, 56, bos, 1, 0x80, NULL) == -EINVAL, "EXECBUFFER unknown flag");
	CHECK(submit(fd, (void *)8, 56, bos, 1, 0, NULL) == -EFAULT, "EXECBUFFER stream from nowhere");
	CHECK(submit(fd, cmd, 56, (void *)8, 1, 0, NULL) == -EFAULT, "EXECBUFFER handles from nowhere");
	int32_t f = 0;
	CHECK(submit(fd, cmd, 56, bos, 1, 1, &f) == -EINVAL, "EXECBUFFER in-fence that is none");
	CHECK(submit(fd, cmd, 0xffffffffu, bos, 1, 0, NULL) < 0, "EXECBUFFER of 4 GiB");
	CHECK(submit(fd, cmd, 56, bos, 0xffffffffu, 0, NULL) < 0, "EXECBUFFER with 4 billion buffers");

	/* What the kernel lets through (Linux: a box outside the picture, any stream) must do
	 * no harm: from a client of its own, whose context the host may give up. */
	int d = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	tex_t y;
	CHECK(d >= 0 && tex(d, 64, 64, &y) == 0, "a second client");
	static const uint32_t box[][7] = { { 0, 0, 0, 65, 64, 1, 0 }, { 63, 63, 0, 0xffffffffu, 2, 1, 0 }, { 0, 0, 0, 64, 64, 2, 0 }, { 0, 0, 5, 1, 1, 1, 0 }, { 0, 0, 0, 8, 8, 1, 9 }, { 0x80000000u, 0, 0, 0x80000000u, 1, 1, 0 } };
	for (unsigned i = 0; i < sizeof(box) / sizeof(box[0]); i++)
		for (int k = 0; k < 2; k++) {
			struct xfer b = { y.bo, box[i][0], box[i][1], box[i][2], box[i][3], box[i][4], box[i][5], box[i][6], 0, 0, 0 };
			int e = io(d, k ? TO_HOST : FROM_HOST, &b);
			CHECK(e == 0 || e == -EINVAL, "box %u: %d", i, e);
		}
	struct xfer o = { .bo = y.bo, .w = 64, .h = 64, .d = 1, .offset = 0xfffffff0u };
	int e = io(d, FROM_HOST, &o);
	CHECK(e == 0 || e == -EINVAL, "offset outside: %d", e);
	uint32_t junk[256];
	for (int i = 0; i < 256; i++) junk[i] = 0xffffffffu - (uint32_t)i * 77777;
	CHECK(submit(d, junk, sizeof(junk), &y.bo, 1, 0, NULL) == 0, "a stream of junk");
	e = done(d, &y);
	CHECK(e == 0, "WAIT after junk: %d", e);
	close(d);
}

/* ── showing a picture that is not finished ──────────────────── */

static int event(int fd, int timeout, struct event *ev)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };
	return poll(&p, 1, timeout) == 1 && read(fd, ev, sizeof(*ev)) == sizeof(*ev) && ev->type == 2;
}

static uint32_t fb_rows(int fd, const tex_t *t, uint32_t w, uint32_t h, uint32_t pitch)
{
	struct fb2 f = { .width = w, .height = h, .format = 0x34325258, .handles = { t->bo }, .pitches = { pitch } };
	return io(fd, ADDFB2, &f) ? 0 : f.fb_id;
}
static uint32_t fb(int fd, const tex_t *t) { return fb_rows(fd, t, t->w, t->h, t->w * 4); }

/* KMS itself waits for the picture (2), leaves it to a device that keeps the order (1), or copies it (0) */
static int flip_mode(int m)
{
	int f = open("/sys/class/drm/ranix_flip", O_WRONLY);
	if (f < 0) return -1;
	int e = dprintf(f, "%d", m) > 0 ? 0 : -1;
	close(f);
	return e;
}

static uint32_t crtc, conn;
static struct mode m[64];

static int screen(int fd)
{
	struct card_res r = { .crtc = (uintptr_t)&crtc, .conn = (uintptr_t)&conn, .ncrtc = 1, .nconn = 1 };
	CHECK(io(fd, GETRES, &r) == 0 && crtc && conn, "GETRESOURCES");
	struct connector k = { .id = conn, .modes = (uintptr_t)m, .nmodes = 64 };
	CHECK(io(fd, GETCONN, &k) == 0 && k.nmodes && k.nmodes <= 64, "GETCONNECTOR");
	return !fails;
}

static void flips(int fd, int strict)
{
	if (!screen(fd)) return;
	uint32_t W = m[0].hdisplay, H = m[0].vdisplay;
	tex_t a, b, s;
	CHECK(tex(fd, W, H, &a) == 0 && tex(fd, W, H, &b) == 0 && tex(fd, W, H, &s) == 0, "pictures of %ux%u", W, H);
	uint32_t fa = fb(fd, &a), fbb = fb(fd, &b);
	CHECK(fa && fbb, "ADDFB2");
	struct crtc c = { .crtc_id = crtc, .fb_id = fa, .conns = (uintptr_t)&conn, .nconn = 1, .mode_valid = 1, .mode = m[0] };
	int e = io(fd, SETCRTC, &c);
	if (e == -EACCES || e == -EPERM) { fprintf(stderr, "somebody else has the screen: no flips\n"); return; }
	CHECK(e == 0, "SETCRTC %d", e);
	uint32_t n = calibrate(fd, &s, &b);
	struct event ev;

	/* The picture comes from s, which takes a while; the flip does not wait in the call. Where the program shares its
	 * processor with the one that rings the device, QEMU can hold both for as long as it draws: then once more. */
	double t0, t1, t2;
	struct flip f = { .crtc_id = crtc, .fb_id = fbb, .flags = 1, .user_data = 11 };
	int still, tries = 0;
	for (;;) {                                 /* as in quick() */
		t0 = ms();
		CHECK(n && work(fd, &s, &b, n, 0, NULL) == 0, "EXECBUFFER");
		t1 = ms();
		e = io(fd, PAGE_FLIP, &f);
		t2 = ms();
		still = busy(fd, &b);
		CHECK(e == 0, "PAGE_FLIP %d", e);
		if ((still && t2 - t1 < 50) || e || ++tries == 5) break;
		CHECK(event(fd, 10000, &ev) && ev.user_data == 11, "flip event");
	}
	int second = -EBUSY, came = 0;
	if (strict) {
		struct flip g = { .crtc_id = crtc, .fb_id = fa, .flags = 1, .user_data = 12 };
		second = io(fd, PAGE_FLIP, &g);
		came = event(fd, 0, &ev);
		int over = busy(fd, &b) == 0;      /* held up until the picture was finished: both may be right */
		CHECK(second == -EBUSY || over, "a second PAGE_FLIP while one waits: %d", second);
		CHECK(!came || over, "the event came before the picture was finished");
	}
	CHECK((came || event(fd, 10000, &ev)) && ev.user_data == 11, "flip event");
	double t3 = ms();
	int left = busy(fd, &b);
	fprintf(stderr, "%s: PAGE_FLIP %.2f ms, picture %s then, event after %.1f ms of %.1f\n", strict ? "KMS waits" : "device order",
	        t2 - t1, still ? "unfinished" : "finished", t3 - t0, (done(fd, &b), ms() - t0));
	CHECK(t2 - t1 < 50, "PAGE_FLIP took %.1f ms", t2 - t1);
	CHECK(still == -EBUSY, "not busy at the flip: nothing was tested");
	if (strict) CHECK(left == 0, "shown unfinished");
	if (second == 0) CHECK(event(fd, 10000, &ev) && ev.user_data == 12, "the second flip's event");

	/* back, then the framebuffer goes away while its flip waits: the event comes, and flips go on */
	f = (struct flip){ .crtc_id = crtc, .fb_id = fa, .flags = 1, .user_data = 13 };
	for (int i = 0; i < 100 && (e = io(fd, PAGE_FLIP, &f)) == -EBUSY; i++) usleep(10000);
	CHECK(e == 0 && event(fd, 10000, &ev) && ev.user_data == 13, "flip back: %d", e);
	CHECK(work(fd, &s, &b, n, 0, NULL) == 0, "EXECBUFFER");
	f = (struct flip){ .crtc_id = crtc, .fb_id = fbb, .flags = 1, .user_data = 14 };
	CHECK(io(fd, PAGE_FLIP, &f) == 0, "PAGE_FLIP");
	CHECK(io(fd, RMFB, &fbb) == 0, "RMFB of a waiting framebuffer");
	CHECK(event(fd, 10000, &ev) && ev.user_data == 14, "event of a flip whose framebuffer is gone");
	c.fb_id = fa;
	CHECK(io(fd, SETCRTC, &c) == 0, "SETCRTC after it");
	f = (struct flip){ .crtc_id = crtc, .fb_id = fa, .flags = 1, .user_data = 15 };
	CHECK(io(fd, PAGE_FLIP, &f) == 0 && event(fd, 10000, &ev) && ev.user_data == 15, "flip after it");

	/* no flips outside the refresh here: the flag is refused, as Linux's driver does */
	f.flags = 3;
	CHECK(io(fd, PAGE_FLIP, &f) == -EINVAL, "PAGE_FLIP ASYNC");
	/* and one that is left waiting when the program goes: its end is part of the test (close in main) */
	fbb = fb(fd, &b);
	CHECK(fbb && work(fd, &s, &b, n, 0, NULL) == 0, "EXECBUFFER");
	f = (struct flip){ .crtc_id = crtc, .fb_id = fbb, .flags = 1, .user_data = 16 };
	CHECK(io(fd, PAGE_FLIP, &f) == 0, "PAGE_FLIP");
	munmap(a.px, a.size);                      /* a mapping would keep the card open */
	munmap(b.px, b.size);
	munmap(s.px, s.size);
}

/* Every pixel of the pages is seed's, within limit ms. Where KMS copies a picture it has
 * the host send it first: then its pages show what was copied. */
static int pages(const tex_t *t, uint32_t seed, int limit)
{
	for (double end = ms() + limit; wrong(t, seed, 0, 0, 0, t->w, t->h); usleep(2000)) if (ms() > end) return 0;
	return 1;
}

/* s is seed's picture from now on, and to becomes one by n copies of it */
static void draw(int fd, tex_t *s, uint32_t seed, const tex_t *to, uint32_t n)
{
	paint(s, seed);
	CHECK(xfer(fd, TO_HOST, s, 0, 0, s->w, s->h) == 0 && work(fd, s, to, n, 0, NULL) == 0, "drawing picture %u", seed);
}

/* The call comes back before that drawing ends. A processor whose doorbell the host is
 * slow to answer stands still for as long, whoever runs on it: asked again then. */
static void quick(int fd, const char *what, unsigned long req, void *arg, tex_t *s, uint32_t seed, const tex_t *to, uint32_t n)
{
	double t = 0;
	int e = 0, still = 0;
	for (int i = 0; i < 5 && !e && (t >= 50 || !still); i++) {
		draw(fd, s, seed, to, n);
		t = ms();
		e = io(fd, req, arg);
		t = ms() - t;
		still = busy(fd, to) == -EBUSY;
	}
	CHECK(e == 0, "%s: %d", what, e);
	CHECK(t < 50 && still, "%s took %.1f ms", what, t);
}

/* KMS copies what it shows, as it has to on a display that cannot take a program's buffer.
 * The copy waits for the drawing; the program that asks for it does not, and need not ask again. */
static void copies(int fd)
{
	if (!screen(fd)) return;
	uint32_t W = m[0].hdisplay, H = m[0].vdisplay;
	tex_t a, b, s, arrow;
	CHECK(tex(fd, W, H, &a) == 0 && tex(fd, W, H, &b) == 0 && tex(fd, W, H, &s) == 0 && tex(fd, 64, 64, &arrow) == 0, "pictures of %ux%u", W, H);
	uint32_t fa = fb(fd, &a), fbb = fb(fd, &b);
	struct crtc c = { .crtc_id = crtc, .fb_id = fa, .conns = (uintptr_t)&conn, .nconn = 1, .mode_valid = 1, .mode = m[0] };
	CHECK(fa && fbb && io(fd, SETCRTC, &c) == 0, "SETCRTC");
	uint32_t n = calibrate(fd, &s, &b);
	struct dirty d = { .fb_id = fa };
	struct event ev;

	draw(fd, &s, 1, &a, 1);
	CHECK(done(fd, &a) == 0 && io(fd, DIRTYFB, &d) == 0 && pages(&a, 1, 0), "a finished picture is copied in the call");
	quick(fd, "DIRTYFB", DIRTYFB, &d, &s, 2, &a, n);
	CHECK(done(fd, &a) == 0 && pages(&a, 2, 1000), "the picture was not copied when it was finished");
	struct cursor on = { 1, crtc, 0, 0, 64, 64, arrow.bo }, move = { .flags = 2, .crtc_id = crtc, .x = 9, .y = 9 }, off = { .flags = 1, .crtc_id = crtc };
	quick(fd, "CURSOR on", CURSOR, &on, &s, 3, &a, n);
	quick(fd, "CURSOR move", CURSOR, &move, &s, 3, &a, n);
	quick(fd, "CURSOR off", CURSOR, &off, &s, 3, &a, n);

	double t = 0;
	for (int i = 0; i < 5 && !fails && (!i || t >= 50); i++) {     /* as in quick() */
		struct flip f = { .crtc_id = crtc, .fb_id = fbb, .flags = 1, .user_data = 21 };
		CHECK(io(fd, SETCRTC, &c) == 0, "SETCRTC");
		draw(fd, &s, 10 + (uint32_t)i, &b, n);
		t = ms();
		CHECK(io(fd, PAGE_FLIP, &f) == 0, "PAGE_FLIP");
		t = ms() - t;
		int early = event(fd, 0, &ev);
		CHECK(!early || busy(fd, &b) == 0, "the event came before the picture was finished");
		CHECK((early || event(fd, 10000, &ev)) && ev.user_data == 21, "no event of the flip");
		CHECK(busy(fd, &b) == 0 && pages(&b, 10 + (uint32_t)i, 0), "the event, but not the picture");
	}
	CHECK(t < 50, "PAGE_FLIP took %.1f ms", t);

	/* SETCRTC promises the picture on the screen */
	draw(fd, &s, 4, &a, n);
	CHECK(io(fd, SETCRTC, &c) == 0 && busy(fd, &a) == 0 && pages(&a, 4, 0), "SETCRTC came back without the picture");

	/* the framebuffer goes with a copy waiting, then the program */
	draw(fd, &s, 5, &a, n);
	CHECK(io(fd, DIRTYFB, &d) == 0 && io(fd, RMFB, &fa) == 0 && done(fd, &a) == 0, "RMFB with a copy waiting");
	c.fb_id = d.fb_id = fbb;
	CHECK(io(fd, SETCRTC, &c) == 0, "SETCRTC after it");
	draw(fd, &s, 6, &b, n);
	CHECK(io(fd, DIRTYFB, &d) == 0, "DIRTYFB");
	munmap(a.px, a.size);
	munmap(b.px, b.size);
	munmap(s.px, s.size);
	munmap(arrow.px, arrow.size);
}

/* ── many at once ────────────────────────────────────────────── */

/* ── dumb buffers, by number, in what the host draws ─────────── */

static void gone(tex_t *t) { if (t->px) munmap(t->px, t->size); }      /* a mapping would keep the card open */

/* w: a multiple of 16 */
static int dumb(int fd, uint32_t w, uint32_t h, tex_t *t)
{
	struct dumb d = { .width = w, .height = h, .bpp = 32 };
	int e = io(fd, CREATE_DUMB, &d);
	if (e) return e;
	*t = (tex_t){ d.handle, 0, w, h, w * h * 4, NULL };
	struct dumbmap m = { .handle = d.handle };
	if ((e = io(fd, MAP_DUMB, &m))) return e;
	void *p = d.pitch == w * 4 ? mmap(NULL, t->size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)m.offset) : MAP_FAILED;
	if (p == MAP_FAILED) return -errno;
	t->px = p;
	return 0;
}

static uint32_t number(int fd, uint32_t bo) { struct info i = { .bo = bo }; return io(fd, INFO, &i) ? 0 : i.res; }

/* A dumb buffer's picture is upside down at the host, seen from a texture: stripes,
 * every row the same, look alike from both sides. */
static void stripes(tex_t *t, uint32_t s) { for (uint32_t i = 0; i < t->size / 4; i++) t->px[i] = pat(s, i % t->w, 0); }

/* a's stripes arrive in b */
static int arrives(int fd, const tex_t *a, tex_t *b, uint32_t seed)
{
	uint32_t cmd[14], bos[2] = { a->bo, b->bo }, n = 0;
	copy(cmd, a, b, 0, 0, b->w, b->h);
	memset(b->px, 0, b->size);
	if (submit(fd, cmd, sizeof(cmd), bos, 2, 0, NULL) || xfer(fd, FROM_HOST, b, 0, 0, b->w, b->h) || done(fd, b)) return 0;
	for (uint32_t i = 0; i < b->size / 4; i++) n += (b->px[i] & 0xffffff) != pat(seed, i % b->w, 0);
	return n == 0;
}

/* does anything this file draws still arrive: one wrong number, and the host takes nothing more from it */
static int draws(int fd, tex_t *a, tex_t *b, uint32_t seed)
{
	stripes(a, seed);
	return !xfer(fd, TO_HOST, a, 0, 0, a->w, a->h) && arrives(fd, a, b, seed);
}

static void flat(int fd)
{
	if (!screen(fd)) return;
	uint32_t W = m[0].hdisplay, H = m[0].vdisplay;
	tex_t a = {0}, b = {0}, t = {0}, d = {0}, c = {0}, e = {0}, x = {0}, y = {0};

	/* the program draws already, then makes the buffer, shows it, and asks for its number last */
	CHECK(tex(fd, 64, 64, &a) == 0 && tex(fd, 64, 64, &b) == 0 && tex(fd, W, H, &t) == 0 && dumb(fd, W, 2 * H, &d) == 0, "buffers of %ux%u", W, H);
	if (fails) return;
	stripes(&d, 31);
	struct crtc k = { .crtc_id = crtc, .fb_id = fb_rows(fd, &d, W, H, W * 4), .conns = (uintptr_t)&conn, .nconn = 1, .mode_valid = 1, .mode = m[0] };
	int r = io(fd, SETCRTC, &k);
	if (r == -EACCES || r == -EPERM) { fprintf(stderr, "somebody else has the screen: no dumb buffers\n"); return; }
	CHECK(r == 0, "SETCRTC %d", r);
	CHECK((d.res = number(fd, d.bo)), "RESOURCE_INFO of a dumb buffer");
	arrives(fd, &d, &t, 31);                   /* the host has only the part on the screen yet: what counts is that it took the number */
	CHECK(draws(fd, &a, &b, 32), "a dumb buffer on the screen was named: nothing is drawn any more");
	CHECK(xfer(fd, TO_HOST, &d, 0, 0, W, 2 * H) == 0 && arrives(fd, &d, &t, 31), "a dumb buffer on the screen, by its number");

	/* shown with rows twice as long it is still the same one */
	k.fb_id = fb_rows(fd, &d, W, H, W * 8);
	CHECK(k.fb_id && io(fd, SETCRTC, &k) == 0, "SETCRTC, longer rows");
	CHECK(number(fd, d.bo) == d.res, "its number was %u, now %u", d.res, number(fd, d.bo));
	CHECK(arrives(fd, &d, &t, 31), "the number from before");
	CHECK(draws(fd, &a, &b, 33), "after it nothing is drawn any more");

	/* two programs have it, and the one that made it is the first to ask */
	int o = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	CHECK(o >= 0 && tex(o, 64, 64, &x) == 0 && tex(o, 64, 64, &y) == 0 && dumb(fd, 64, 64, &c) == 0, "a second program");
	struct prime p = { .handle = c.bo }, q = {0};
	CHECK(io(fd, TO_FD, &p) == 0 && (q.fd = p.fd, io(o, FROM_FD, &q)) == 0, "the buffer as an fd");
	c.res = number(fd, c.bo);
	e = c;
	e.bo = q.handle;
	CHECK(c.res && number(o, e.bo) == c.res, "two numbers: %u and %u", c.res, number(o, e.bo));
	stripes(&c, 34);
	CHECK(xfer(o, TO_HOST, &e, 0, 0, 64, 64) == 0 && arrives(o, &e, &y, 34), "another program's dumb buffer");
	CHECK(draws(o, &x, &y, 35), "after it nothing is drawn any more, second program");
	CHECK(arrives(fd, &c, &b, 34) && draws(fd, &a, &b, 36), "and in the first");
	close(p.fd);
	gone(&a); gone(&b); gone(&t); gone(&d); gone(&c); gone(&x); gone(&y);
	close(o);
}

/* ── the screen changes hands while a call waits ─────────────── */

static struct late { int fd, e; struct crtc c; } late;
static void *set_late(void *arg) { struct late *l = arg; l->e = io(l->fd, SETCRTC, &l->c); return NULL; }

/* The old owner's SETCRTC waits for its picture (where KMS does), then the session changes.
 * Whether it still comes in or is refused, the new owner's picture is the one that stays. */
static void owners(int old)
{
	if (!screen(old)) return;
	uint32_t W = m[0].hdisplay, H = m[0].vdisplay;
	int new = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	tex_t s = {0}, p = {0}, q = {0};
	CHECK(new >= 0 && tex(old, W, H, &s) == 0 && tex(old, W, H, &p) == 0 && tex(new, W, H, &q) == 0, "pictures of %ux%u", W, H);
	struct crtc c = { .crtc_id = crtc, .fb_id = fb(old, &s), .conns = (uintptr_t)&conn, .nconn = 1, .mode_valid = 1, .mode = m[0] }, g = { .crtc_id = crtc };
	int e = io(old, SETCRTC, &c);
	if (e == -EACCES || e == -EPERM) { fprintf(stderr, "somebody else has the screen: it does not change hands\n"); return; }
	CHECK(e == 0, "SETCRTC %d", e);
	uint32_t n = calibrate(old, &s, &p);
	pthread_t t;
	late = (struct late){ old, 0, c };
	late.c.fb_id = fb(old, &p);
	c.fb_id = fb(new, &q);
	draw(old, &s, 41, &p, n);
	if (!pthread_create(&t, NULL, set_late, &late)) {
		usleep(30000);
		CHECK(io(old, DROP_MASTER, NULL) == 0 && io(new, SET_MASTER, NULL) == 0, "the session changes");
		CHECK((e = io(new, SETCRTC, &c)) == 0, "SETCRTC of the new owner: %d", e);
		pthread_join(t, NULL);
		CHECK(io(new, GETCRTC, &g) == 0 && g.fb_id == c.fb_id, "the old owner's picture is on the screen (its SETCRTC: %d)", late.e);
		CHECK(late.e == 0 || late.e == -EACCES, "SETCRTC of the old owner: %d", late.e);
	}
	gone(&s); gone(&p); gone(&q);
	close(new);
}

/* ── the frame count ─────────────────────────────────────────── */

static struct { int fd; volatile int stop; } ask;
struct asker { int cpu, e; uint64_t reads, step; };

static void *asks(void *arg)
{
	struct asker *k = arg;
	cpu_set_t c;
	CPU_ZERO(&c);
	CPU_SET(k->cpu, &c);
	sched_setaffinity(0, sizeof(c), &c);
	for (uint64_t was = 0; !ask.stop && !k->e; k->reads++) {
		struct seq s = { .crtc_id = crtc };
		k->e = io(ask.fd, GET_SEQ, &s);
		if (k->reads && s.seq - was > k->step) k->step = s.seq - was;      /* one that goes back is a big one too */
		was = s.seq;
	}
	return NULL;
}

/* Each flip moves the count and its time; whoever asks next may do so by a clock that is a
 * little behind the one it was written by. */
static void steady(int fd, int seconds)
{
	if (!screen(fd)) return;
	uint32_t W = m[0].hdisplay, H = m[0].vdisplay, f[2], flips = 0;
	tex_t a = {0}, b = {0};
	CHECK(tex(fd, W, H, &a) == 0 && tex(fd, W, H, &b) == 0 && (f[0] = fb(fd, &a)) && (f[1] = fb(fd, &b)), "pictures of %ux%u", W, H);
	if (fails) return;
	struct crtc c = { .crtc_id = crtc, .fb_id = f[0], .conns = (uintptr_t)&conn, .nconn = 1, .mode_valid = 1, .mode = m[0] };
	int e = io(fd, SETCRTC, &c), cpus = (int)sysconf(_SC_NPROCESSORS_ONLN);
	if (e == -EACCES || e == -EPERM) { fprintf(stderr, "somebody else has the screen: no frames counted\n"); return; }
	pthread_t t[64];
	struct asker k[64];
	struct seq s = { .crtc_id = crtc };
	if (io(fd, GET_SEQ, &s) == -EOPNOTSUPP) cpus = 0, fprintf(stderr, "no frame count (Linux's driver has none)\n");
	if (cpus > 64) cpus = 64;
	ask.fd = fd, ask.stop = 0;
	for (int i = 0; i < cpus; i++) {
		k[i] = (struct asker){ .cpu = i };
		if (pthread_create(&t[i], NULL, asks, &k[i])) cpus = i;
	}
	struct event ev;
	for (double end = ms() + seconds * 1000; ms() < end && !fails; flips++) {
		struct flip g = { .crtc_id = crtc, .fb_id = f[~flips & 1], .flags = 1, .user_data = flips };
		CHECK((e = io(fd, PAGE_FLIP, &g)) == 0 && event(fd, 10000, &ev) && ev.user_data == flips, "flip %u: %d", flips, e);
	}
	ask.stop = 1;
	uint64_t reads = 0, step = 0;
	for (int i = 0; i < cpus; i++) {
		pthread_join(t[i], NULL);
		CHECK(k[i].e == 0, "CRTC_GET_SEQUENCE on processor %d: %d", i, k[i].e);
		reads += k[i].reads;
		if (k[i].step > step) step = k[i].step;
	}
	fprintf(stderr, "%u flips, the frame count read %llu times on %d processors: at most %llu further from one to the next\n",
	        flips, (unsigned long long)reads, cpus, (unsigned long long)step);
	CHECK(step < 1000, "the frame count leapt by %llu", (unsigned long long)step);
	gone(&a); gone(&b);
}

struct merge { char name[32]; int32_t fd2, fence; uint32_t flags, pad; };
#define MERGE _IOWR('>', 3, struct merge)

/* one program of several: copies chained by fences that go around as fds, merged and polled; then the pixels */
static int client(uint32_t id, volatile int *stop, double limit)
{
	int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	int32_t chain = -1;
	tex_t a, b;
	if (tex(fd, 128, 128, &a) || tex(fd, 128, 128, &b)) return 2;
	uint32_t cmd[14], bos[2] = { a.bo, b.bo }, n = 0;
	copy(cmd, &a, &b, 0, 0, 128, 128);
	while (!*stop || n < 3) {
		if (ms() > limit) return 8;                /* nobody tells it to stop any more */
		uint32_t s = id * 100003 + ++n;
		paint(&a, s);
		int32_t f = chain;
		if (xfer(fd, TO_HOST, &a, 0, 0, 128, 128) || submit(fd, cmd, sizeof(cmd), bos, 2, chain < 0 ? 2 : 3, &f)) return 3;
		if (chain >= 0) {
			struct merge m = { .name = "chain", .fd2 = f };
			if (io(chain, MERGE, &m)) return 4;
			close(chain);
			close(f);
			f = m.fence;
		}
		chain = f;
		struct pollfd p = { chain, POLLIN, 0 };
		if (poll(&p, 1, 20000) != 1 || busy(fd, &b)) return 5;
		if (xfer(fd, FROM_HOST, &b, 0, 0, 128, 128) || done(fd, &b)) return 6;
		if (wrong(&b, s, s, 0, 0, 128, 128)) return 7;
	}
	return 0;                                  /* everything is still open: the exit takes it down */
}

static void together(void)
{
	int cpus = (int)sysconf(_SC_NPROCESSORS_ONLN), n = cpus * 2 > 12 ? 12 : cpus * 2 < 4 ? 4 : cpus * 2, st, killed = 0;
	pid_t c[12];
	uint32_t id = 0;
	volatile int *stop = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	double until = ms() + 1700, limit = until + 60000;
	CHECK(stop != MAP_FAILED, "mmap");
	if (stop == MAP_FAILED) return;
	for (int i = 0; i < n; i++) if (!(c[i] = fork())) _exit(client(++id + (uint32_t)i, stop, limit));
	for (int i = 0; ms() < until; i = (i + 1) % n) {      /* one goes in the middle of its work, another comes */
		usleep(70000);
		kill(c[i], SIGKILL);
		waitpid(c[i], &st, 0);
		CHECK(WIFSIGNALED(st), "client %d ended early: %x", i, st);
		killed++;
		id += (uint32_t)n;
		if (!(c[i] = fork())) _exit(client(id + (uint32_t)i, stop, limit));
	}
	*stop = 1;
	for (int i = 0; i < n; i++) {
		waitpid(c[i], &st, 0);
		CHECK(st == 0, "client %d: %x", i, st);
	}
	munmap((void *)stop, 4096);
	fprintf(stderr, "%d programs at once, %d of them killed on the way\n", n + killed, killed);
}

int main(int argc, char **argv)
{
	int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC), v = 0;
	char name[32] = "";
	struct version ver = { .name_len = 31, .name = name };
	struct param p = { 1, (uintptr_t)&v };
	int node = fd >= 0;
	if (!node) fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
	if (fd < 0 || io(fd, VERSION, &ver) || strcmp(name, "virtio_gpu") || io(fd, GETPARAM, &p) || !v) {
		struct exec e = {0};
		int r = fd >= 0 && !strcmp(name, "virtio_gpu") ? io(fd, EXEC, &e) : -ENOSYS;
		CHECK(r == -ENOSYS || r == -EINVAL, "EXECBUFFER without 3D: %d", r);      /* Linux: ENOSYS; here such a card has no calls of its own */
		CHECK(!node || strcmp(name, "virtio_gpu"), "a render node on a card that does not draw");
		if (!fails) fprintf(stderr, "no 3D: skipped\n");
		puts(fails ? "FAIL" : "OK");
		return fails != 0;
	}
	pictures(fd);
	tex_t a, b;
	CHECK(tex(fd, 1024, 1024, &a) == 0 && tex(fd, 1024, 1024, &b) == 0, "RESOURCE_CREATE");
	if (!fails && (N = calibrate(fd, &a, &b))) {
		waiting(fd, &a, &b);
		watched(fd, &a, &b);
		shared(fd, &a, &b);
		piled(fd, &a, &b);
	}
	refused(fd, &a);
	together();
	pictures(fd);                              /* all of that did no harm */
	close(fd);
	for (int s = 0; s < 2 && !fails; s++) {
		int card = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
		if (s && flip_mode(2)) { close(card); break; }
		if (card >= 0) flips(card, s);
		close(card);
		flip_mode(1);
	}
	if (!fails && !flip_mode(0)) {
		int card = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
		if (card >= 0) copies(card);
		close(card);
		flip_mode(1);
	}
	for (int i = 0; i < 3 && !fails; i++) {
		if (i == 2) flip_mode(2);
		int card = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
		if (card >= 0) i == 0 ? flat(card) : i == 1 ? steady(card, argc > 1 ? atoi(argv[1]) : 2) : owners(card);
		close(card);
	}
	flip_mode(1);
	fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	pictures(fd);
	if (fails) printf("FAIL %d\n", fails);
	else puts("OK");
	return fails != 0;
}
