/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* DRM calls whose arguments lie in the card's own memory. A program may keep the
 * arrays it hands to an ioctl anywhere, so also in a mapped buffer, in pages nobody
 * has touched yet: the call takes a page fault on the very device it is talking to.
 * Every call here gets such an address, in a child with a deadline, and has to come
 * back with the right answer. Then bad addresses (EFAULT, the card still works), and
 * mappings being touched while the handle table grows and shrinks; and framebuffers in
 * a layout the card's driver has not (EINVAL) and in those a driver lists (the kernel's own check).
 *   test_drmargs [/dev/dri/card0]
 * Prints OK, without a card too. */
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>

struct version { int major, minor, patch; size_t name_len; char *name; size_t date_len; char *date; size_t desc_len; char *desc; };
struct get_cap { uint64_t capability, value; };
struct gem_close { uint32_t handle, pad; };
struct card_res { uint64_t fb, crtc, conn, enc; uint32_t nfb, ncrtc, nconn, nenc, minw, maxw, minh, maxh; };
struct create_dumb { uint32_t height, width, bpp, flags, handle, pitch; uint64_t size; };
struct map_dumb { uint32_t handle, pad; uint64_t offset; };
struct get_blob { uint32_t blob_id, length; uint64_t data; };
struct create_blob { uint64_t data; uint32_t length, blob_id; };
struct fb_cmd2 { uint32_t fb_id, width, height, format, flags, handles[4], pitches[4], offsets[4]; uint64_t modifier[4]; };
struct sync_create { uint32_t handle, flags; };
struct sync_destroy { uint32_t handle, pad; };
struct sync_array { uint64_t handles; uint32_t count, pad; };
struct sync_points { uint64_t handles, points; uint32_t count, flags; };
struct sync_wait { uint64_t handles; int64_t timeout; uint32_t count, flags, first, pad; };
struct vgpu_param { uint64_t param, value; };

#define D(n, t) _IOWR('d', n, t)
#define VERSION       D(0x00, struct version)
#define GEM_CLOSE     _IOW('d', 0x09, struct gem_close)
#define GET_CAP       D(0x0c, struct get_cap)
#define VGPU_GETPARAM D(0x43, struct vgpu_param)
#define GETRES        D(0xA0, struct card_res)
#define GETBLOB       D(0xAC, struct get_blob)
#define CREATE_DUMB   D(0xB2, struct create_dumb)
#define MAP_DUMB      D(0xB3, struct map_dumb)
#define ADDFB2        D(0xB8, struct fb_cmd2)
#define CREATEBLOB    D(0xBD, struct create_blob)
#define SYNC_CREATE   D(0xBF, struct sync_create)
#define SYNC_DESTROY  D(0xC0, struct sync_destroy)
#define SYNC_WAIT     D(0xC3, struct sync_wait)
#define SYNC_RESET    D(0xC4, struct sync_array)
#define SYNC_SIGNAL   D(0xC5, struct sync_array)
#define SYNC_QUERY    D(0xCB, struct sync_points)
#define SYNC_TSIGNAL  D(0xCD, struct sync_points)

static int fd, has_sync, has_tl;
static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

static int io(unsigned long req, void *a) { return ioctl(fd, req, a) ? -errno : 0; }

#define SIZE (64 * 1024)

static uint32_t buffer(uint64_t *off)
{
	struct create_dumb c = { .width = 128, .height = 128, .bpp = 32 };
	if (io(CREATE_DUMB, &c)) return 0;
	struct map_dumb m = { .handle = c.handle };
	if (io(MAP_DUMB, &m)) return 0;
	*off = m.offset;
	return c.handle;
}

static void *map(uint64_t off)
{
	void *p = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)off);
	return p == MAP_FAILED ? NULL : p;
}

/* what: the bytes the call will find at the returned address, written through another
 * mapping; the returned one has not been touched */
static uint8_t *fresh(const void *what, size_t n, uint8_t **seen)
{
	uint64_t off;
	if (!buffer(&off)) return NULL;
	uint8_t *a = map(off), *b = map(off);
	if (!a || !b) return NULL;
	memset(a, 0, SIZE);
	if (n) memcpy(a, what, n);
	if (seen) *seen = a;
	return b;
}

static uint32_t syncobj(int signaled)
{
	struct sync_create c = { .flags = (uint32_t)signaled };
	return io(SYNC_CREATE, &c) ? 0 : c.handle;
}

/* ── one call each, in a child ───────────────────────────────── */

static int t_version(void)
{
	uint8_t *seen, *u = fresh(NULL, 0, &seen);
	struct version v = { .name_len = 32, .name = (char *)u };
	int e = io(VERSION, &v);
	return e || !v.name_len || strlen((char *)seen) != v.name_len;
}

static int t_getres(void)
{
	uint8_t *seen, *u = fresh(NULL, 0, &seen);
	struct card_res r = { .crtc = (uintptr_t)u, .conn = (uintptr_t)u + 4096, .ncrtc = 1, .nconn = 1 };
	uint32_t c, k;
	int e = io(GETRES, &r);
	memcpy(&c, seen, 4);
	memcpy(&k, seen + 4096, 4);
	return e || r.ncrtc != 1 || !r.nconn || !c || (r.nconn == 1 && !k);
}

static int t_blob(void)
{
	static const char text[] = "a picture of the card itself";
	uint8_t *seen, *in = fresh(text, sizeof(text), NULL), *out = fresh(NULL, 0, &seen);
	struct create_blob c = { .data = (uintptr_t)in, .length = sizeof(text) };
	if (io(CREATEBLOB, &c)) return 1;
	struct get_blob g = { .blob_id = c.blob_id, .length = sizeof(text), .data = (uintptr_t)out };
	return io(GETBLOB, &g) || g.length != sizeof(text) || memcmp(seen, text, sizeof(text));
}

static int t_sync(void)
{
	uint32_t h[2] = { syncobj(0), syncobj(0) };
	struct sync_array s = { .handles = (uintptr_t)fresh(h, sizeof(h), NULL), .count = 2 };
	if (!h[0] || !h[1] || io(SYNC_SIGNAL, &s)) return 1;
	struct sync_wait w = { .handles = (uintptr_t)fresh(h, sizeof(h), NULL), .count = 2, .flags = 1 };
	if (io(SYNC_WAIT, &w)) return 2;
	s.handles = (uintptr_t)fresh(h, sizeof(h), NULL);
	if (io(SYNC_RESET, &s)) return 3;
	w.handles = (uintptr_t)fresh(h, sizeof(h), NULL);
	w.flags = 1 | 2;                         /* all, and wait for the submission */
	return io(SYNC_WAIT, &w) == -ETIME ? 0 : 4;
}

static int t_points(void)
{
	uint32_t h[2] = { syncobj(0), syncobj(0) };
	uint64_t p[2] = { 5, 9 };
	uint8_t *seen;
	struct sync_points a = { .handles = (uintptr_t)fresh(h, sizeof(h), NULL), .points = (uintptr_t)fresh(p, sizeof(p), NULL), .count = 2 };
	if (io(SYNC_TSIGNAL, &a)) return 1;
	a.handles = (uintptr_t)fresh(h, sizeof(h), NULL);
	a.points = (uintptr_t)fresh(NULL, 0, &seen);
	return io(SYNC_QUERY, &a) || memcmp(seen, p, sizeof(p));
}

static int t_param(void)
{
	uint8_t *seen, *u = fresh(NULL, 0, &seen);
	uint64_t v;
	struct vgpu_param g = { .param = 1, .value = (uintptr_t)&v };
	if (io(VGPU_GETPARAM, &g)) return 0;     /* a card without 3D has no calls of its own */
	g.value = (uintptr_t)u;
	return io(VGPU_GETPARAM, &g) != 0 || memcmp(seen, &v, 4);
}

/* 0: came back and right; a child that cannot even be killed is left behind */
static int run(const char *name, int (*fn)(void))
{
	fflush(stdout);
	pid_t p = fork();
	if (!p) _exit(fn());
	for (int i = 0; i < 1000; i++) {
		int st;
		if (waitpid(p, &st, WNOHANG) == p) {
			int bad = !WIFEXITED(st) || WEXITSTATUS(st);
			CHECK(!bad, "%s: status %x", name, st);
			return bad;
		}
		usleep(5000);
	}
	kill(p, SIGKILL);
	usleep(500000);
	CHECK(0, "%s: did not come back, %s", name, waitpid(p, NULL, WNOHANG) == p ? "killed" : "and cannot be killed");
	return 2;
}

/* ── bad addresses ───────────────────────────────────────────── */

static void bad(void)
{
	long pg = sysconf(_SC_PAGESIZE);
	uint8_t *p = mmap(NULL, (size_t)pg * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	mprotect(p + pg, (size_t)pg, PROT_NONE);
	uint64_t none = (uintptr_t)p + (uint64_t)pg, across = none - 2;
	for (int i = 0; i < 2; i++) {
		uint64_t at = i ? across : none;
		struct card_res r = { .crtc = at, .ncrtc = 1 };
		CHECK(io(GETRES, &r) == -EFAULT, "GETRESOURCES to %s", i ? "half a page" : "nowhere");
		struct create_blob c = { .data = at, .length = 64 };
		CHECK(io(CREATEBLOB, &c) == -EFAULT, "CREATEPROPBLOB");
		struct version v = { .name_len = 32, .name = (char *)(uintptr_t)at };
		CHECK(io(VERSION, &v) == -EFAULT, "VERSION");
		if (!has_sync) continue;
		struct sync_array s = { .handles = at, .count = 2 };
		CHECK(io(SYNC_SIGNAL, &s) == -EFAULT, "SYNCOBJ_SIGNAL");
		struct sync_wait w = { .handles = at, .count = 2 };
		CHECK(io(SYNC_WAIT, &w) == -EFAULT, "SYNCOBJ_WAIT");
		uint32_t h = syncobj(1);
		struct sync_points q = { .handles = (uintptr_t)&h, .points = i ? none - 4 : none, .count = 1 };
		CHECK(!has_tl || io(SYNC_QUERY, &q) == -EFAULT, "SYNCOBJ_QUERY");
		struct sync_destroy d = { .handle = h };
		CHECK(io(SYNC_DESTROY, &d) == 0, "SYNCOBJ_DESTROY");
	}
	munmap(p, (size_t)pg * 2);
}

/* ── the handle table changing under the fault path ──────────── */

static uint64_t shared_off;
static volatile int stop;
static volatile long touched, wrong;

static void *toucher(void *arg)
{
	(void)arg;
	while (!stop) {
		uint32_t *p = map(shared_off);
		if (!p) { wrong++; break; }
		for (int i = 0; i < SIZE / 4096; i++) if (p[i * 1024] != 0xc0de0000u + (uint32_t)i) wrong++;
		munmap(p, SIZE);
		touched++;
	}
	return NULL;
}

static void table(void)
{
	enum { MANY = 600 };
	static uint32_t h[MANY];
	uint32_t *p;
	if (!buffer(&shared_off) || !(p = map(shared_off))) { CHECK(0, "buffer"); return; }
	for (int i = 0; i < SIZE / 4096; i++) p[i * 1024] = 0xc0de0000u + (uint32_t)i;
	pthread_t t[3];
	for (int i = 0; i < 3; i++) pthread_create(&t[i], NULL, toucher, NULL);
	struct timespec a, b;
	clock_gettime(CLOCK_MONOTONIC, &a);
	int rounds = 0;
	do {
		int n = 0;
		uint64_t off;
		while (n < MANY && (h[n] = buffer(&off))) n++;
		CHECK(n == MANY, "%d buffers of %d", n, MANY);
		while (n--) { struct gem_close c = { .handle = h[n] }; CHECK(!io(GEM_CLOSE, &c), "GEM_CLOSE"); }
		clock_gettime(CLOCK_MONOTONIC, &b);
		rounds++;
	} while (b.tv_sec - a.tv_sec < 2);
	stop = 1;
	for (int i = 0; i < 3; i++) pthread_join(t[i], NULL);
	CHECK(!wrong && touched, "%ld mappings, %ld wrong", touched, wrong);
	fprintf(stderr, "table: %d rounds of %d buffers, %ld mappings touched\n", rounds, MANY, touched);
}

static int cap(uint64_t c)
{
	struct get_cap g = { .capability = c };
	return !io(GET_CAP, &g) && g.value;
}

static void layouts(const char *name)
{
	struct create_dumb c = { .width = 128, .height = 64, .bpp = 32 };
	CHECK(io(CREATE_DUMB, &c) == 0, "CREATE_DUMB");
	struct fb_cmd2 f = { .width = 128, .height = 64, .format = 0x34325258 /* XR24 */, .flags = 2 /* the modifier counts */,
	                     .handles = { c.handle }, .pitches = { c.pitch }, .modifier = { 1ull << 56 | 1 /* Intel's X */ } };
	if (!strcmp(name, "virtio_gpu")) CHECK(io(ADDFB2, &f) == -EINVAL, "a framebuffer in a layout this driver has not");
	int s = open("/sys/class/drm/ranix_flip", O_WRONLY);      /* root on Ranix */
	if (s < 0) return;
	CHECK(write(s, "l", 1) == 1, "framebuffers in the layouts a driver lists: %s, see dmesg", strerror(errno));
	close(s);
}

int main(int argc, char **argv)
{
	fd = open(argc > 1 ? argv[1] : "/dev/dri/card0", O_RDWR | O_CLOEXEC);
	uint64_t off;
	if (fd < 0 || !buffer(&off)) { fprintf(stderr, "no card: skipped\n"); puts("OK"); return 0; }
	has_sync = cap(0x13);
	has_tl = cap(0x14);
	struct version v = { .name_len = 32 };
	char name[33] = "";
	v.name = name;
	io(VERSION, &v);
	int stuck = run("VERSION", t_version) == 2;
	stuck |= !stuck && run("GETRESOURCES", t_getres) == 2;
	stuck |= !stuck && run("property blob", t_blob) == 2;
	if (has_sync) stuck |= !stuck && run("syncobj arrays", t_sync) == 2;
	if (has_tl) stuck |= !stuck && run("syncobj points", t_points) == 2;
	if (!strcmp(name, "virtio_gpu")) stuck |= !stuck && run("GETPARAM", t_param) == 2;
	if (!stuck) { bad(); table(); layouts(name); }
	fprintf(stderr, "driver %s, syncobj %d, timeline %d\n", name, has_sync, has_tl);
	if (!fails) printf("OK\n");
	fflush(stdout);
	_exit(fails != 0);
}
