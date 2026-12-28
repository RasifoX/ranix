/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* DRM syncobjs with many threads at once: nobody wakes before the signal it waits
 * for, and nobody sleeps through it.
 *   timeline: a thread signals points in order, others wait for points to come
 *   turns:    two threads hand a turn back and forth over two binary ones, with resets
 *   sets:     WAIT_ALL and wait-for-any while others signal in a random order
 *   handles:  they are made, exported, imported and destroyed under the waits
 *   places:   what each call that puts a fence into a timeline makes of it
 *   files:    what a sync_file says about itself, and what is none
 *   details:  arguments at their limits, one thread
 *   test_drmsync [seconds per part] [/dev/dri/renderD128]
 * Prints OK, on a card without timeline syncobjs too. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>
#include <sys/ioctl.h>

struct cap { uint64_t id, value; };
struct so_create { uint32_t handle, flags; };
struct so_handle { uint32_t handle, flags; int32_t fd; uint32_t pad; };
struct so_wait { uint64_t handles; int64_t timeout; uint32_t n, flags, first, pad; };
struct so_twait { uint64_t handles, points; int64_t timeout; uint32_t n, flags, first, pad; };
struct so_array { uint64_t handles; uint32_t n, pad; };
struct so_tarray { uint64_t handles, points; uint32_t n, flags; };
struct so_transfer { uint32_t src, dst; uint64_t src_point, dst_point; uint32_t flags, pad; };
struct fence_info { char obj[32], driver[32]; int32_t status; uint32_t flags; uint64_t ns; };
struct file_info { char name[32]; int32_t status; uint32_t flags, n, pad; uint64_t info; };
struct merge { char name[32]; int32_t fd2, fence; uint32_t flags, pad; };
#define D(n, t) _IOWR('d', n, t)
#define GET_CAP   D(0x0c, struct cap)
#define CREATE    D(0xBF, struct so_create)
#define DESTROY   D(0xC0, struct so_create)
#define TO_FD     D(0xC1, struct so_handle)
#define FROM_FD   D(0xC2, struct so_handle)
#define WAIT      D(0xC3, struct so_wait)
#define RESET     D(0xC4, struct so_array)
#define SIGNAL    D(0xC5, struct so_array)
#define TWAIT     D(0xCA, struct so_twait)
#define QUERY     D(0xCB, struct so_tarray)
#define TRANSFER  D(0xCC, struct so_transfer)
#define TSIGNAL   D(0xCD, struct so_tarray)
#define MERGE     _IOWR('>', 3, struct merge)
#define FILE_INFO _IOWR('>', 4, struct file_info)
#define ALL 1u
#define FOR_SUBMIT 2u
#define AVAILABLE 4u
#define SYNC_FILE 1u                        /* of TO_FD and FROM_FD */
#define NOBODY 0x7fffffffu                  /* a handle that is none */

static int fd, fails, threads;
static double seconds = 1.5;
#define FAIL(...) do { if (__atomic_fetch_add(&fails, 1, __ATOMIC_RELAXED) < 10) { fprintf(stderr, "FAIL %s:%d: ", __func__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)
#define GET(x) __atomic_load_n(&(x), __ATOMIC_ACQUIRE)
#define SET(x, v) __atomic_store_n(&(x), v, __ATOMIC_RELEASE)

static int io(unsigned long r, void *a) { return ioctl(fd, r, a) ? -errno : 0; }
static int64_t now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000000LL + t.tv_nsec; }
static uint32_t rnd(uint32_t *s) { *s ^= *s << 13; *s ^= *s >> 17; *s ^= *s << 5; return *s; }
static void pause_a_bit(uint32_t *s) { uint32_t r = rnd(s) % 8; if (r == 0) usleep(rnd(s) % 200); else if (r < 3) sched_yield(); else for (volatile uint32_t i = rnd(s) % 400; i; i--); }

static uint32_t make(void) { struct so_create c = {0}; int e = io(CREATE, &c); if (e) FAIL("CREATE: %d", e); return c.handle; }
static void drop(uint32_t h) { struct so_create c = { .handle = h }; int e = io(DESTROY, &c); if (e) FAIL("DESTROY: %d", e); }
static int sig(uint32_t h) { struct so_array a = { (uintptr_t)&h, 1, 0 }; return io(SIGNAL, &a); }
static int reset(const uint32_t *h, uint32_t n) { struct so_array a = { (uintptr_t)h, n, 0 }; return io(RESET, &a); }
static int tsig(uint32_t h, uint64_t p) { struct so_tarray a = { (uintptr_t)&h, (uintptr_t)&p, 1, 0 }; return io(TSIGNAL, &a); }
static int wait_for(const uint32_t *h, uint32_t n, uint32_t flags, uint32_t *first)
{
	struct so_wait w = { .handles = (uintptr_t)h, .timeout = now() + 20000000000LL, .n = n, .flags = flags | FOR_SUBMIT };
	int e = io(WAIT, &w);
	if (first) *first = w.first;
	return e;
}
static int twait(uint32_t h, uint64_t p)
{
	struct so_twait w = { .handles = (uintptr_t)&h, .points = (uintptr_t)&p, .timeout = now() + 20000000000LL, .n = 1, .flags = FOR_SUBMIT };
	return io(TWAIT, &w);
}

static void run(void *(*f)(void *), int n)
{
	pthread_t t[64];
	for (int i = 0; i < n; i++) pthread_create(&t[i], NULL, f, (void *)(intptr_t)i);
	for (int i = 0; i < n; i++) pthread_join(t[i], NULL);
}

/* ── timeline ── */

static uint32_t line;
static uint64_t made, last;                 /* the point about to be signaled; the one after which nothing comes */
static uint64_t waits;

static void *timeline(void *arg)
{
	int id = (int)(intptr_t)arg;
	uint32_t s = 77u + (uint32_t)id * 7919u;
	if (id == 0) {
		int64_t end = now() + (int64_t)(seconds * 1e9);
		uint64_t p = 0;
		while (now() < end && !GET(fails)) {
			SET(made, ++p);
			int e = tsig(line, p);
			if (e) FAIL("TIMELINE_SIGNAL %llu: %d", (unsigned long long)p, e);
			pause_a_bit(&s);
		}
		SET(last, p + 8);                   /* nobody waits for more than four ahead */
		for (int i = 0; i < 8; i++) { SET(made, ++p); tsig(line, p); }
		return NULL;
	}
	while (!GET(fails)) {
		uint64_t p = GET(made) + 1 + rnd(&s) % 4, l = GET(last);
		if (l && p > l) break;
		int e = twait(line, p);
		uint64_t m = GET(made);
		if (e) { FAIL("wait for %llu: %d, signaled up to %llu", (unsigned long long)p, e, (unsigned long long)m); break; }
		if (m < p) FAIL("woke for %llu at %llu", (unsigned long long)p, (unsigned long long)m);
		__atomic_fetch_add(&waits, 1, __ATOMIC_RELAXED);
	}
	return NULL;
}

/* ── turns ── */

static uint32_t mine[64];                   /* thread i waits on mine[i], its partner is i ^ 1 */
static uint64_t turn[32];
static int over[32];

static void *turns(void *arg)
{
	int id = (int)(intptr_t)arg, pair = id / 2;
	int64_t end = now() + (int64_t)(seconds * 1e9);
	for (uint64_t k = (uint64_t)(id & 1);; k += 2) {       /* the turns that are mine */
		if (k) {
			int e = wait_for(&mine[id], 1, 0, NULL);
			if (e) { FAIL("pair %d turn %llu: %d", pair, (unsigned long long)k, e); break; }
			if (GET(turn[pair]) != k) { FAIL("pair %d: turn %llu came at %llu", pair, (unsigned long long)k, (unsigned long long)GET(turn[pair])); break; }
			reset(&mine[id], 1);
			if (GET(over[pair])) break;
		}
		int stop = now() > end || GET(fails);
		if (stop) SET(over[pair], 1);
		SET(turn[pair], k + 1);
		sig(mine[id ^ 1]);
		if (stop) break;
	}
	return NULL;
}

/* ── sets ── */

enum { SETN = 8 };
static uint32_t set[SETN];
static int lit[SETN];
static pthread_barrier_t gate;
static uint64_t rounds;
static int set_over;

static void *sets(void *arg)
{
	int id = (int)(intptr_t)arg;
	uint32_t s = 5u + (uint32_t)id * 104729u;
	int64_t end = now() + (int64_t)(seconds * 1e9);
	for (;;) {
		if (id == 0) {
			int e = reset(set, SETN);
			if (e) FAIL("RESET: %d", e);
			memset(lit, 0, sizeof(lit));
			rounds++;
			if (now() > end || GET(fails)) set_over = 1;
		}
		pthread_barrier_wait(&gate);
		if (set_over) return NULL;
		if (id < SETN) {
			pause_a_bit(&s);
			SET(lit[id], 1);
			sig(set[id]);
		} else if (id & 1) {
			int e = wait_for(set, SETN, ALL, NULL);
			if (e) FAIL("WAIT_ALL: %d", e);
			for (int i = 0; i < SETN; i++) if (!GET(lit[i])) FAIL("WAIT_ALL woke without %d", i);
		} else {
			uint32_t first = 99;
			int e = wait_for(set, SETN, 0, &first);
			if (e) FAIL("wait for any: %d", e);
			else if (first >= SETN || !GET(lit[first])) FAIL("wait for any woke for %u", first);
		}
		pthread_barrier_wait(&gate);
	}
}

/* ── handles ── */

static void *handles(void *arg)
{
	int id = (int)(intptr_t)arg;
	uint32_t s = 99u + (uint32_t)id * 31337u;
	int64_t end = now() + (int64_t)(seconds * 1e9);
	while (now() < end && !GET(fails)) {
		uint32_t h[4];
		for (int i = 0; i < 4; i++) h[i] = make();
		struct so_handle x = { .handle = h[1], .fd = -1 };
		int e = io(TO_FD, &x);
		if (e) { FAIL("HANDLE_TO_FD: %d", e); break; }
		struct so_handle y = { .fd = x.fd };
		e = io(FROM_FD, &y);
		if (e) FAIL("FD_TO_HANDLE: %d", e);
		close(x.fd);
		drop(h[1]);                             /* the import keeps the object */
		sig(y.handle);
		e = wait_for(&y.handle, 1, 0, NULL);
		if (e) FAIL("wait on an import: %d", e);
		uint64_t p = 1 + rnd(&s) % 100, q = 0;
		tsig(h[2], p);
		struct so_tarray a = { (uintptr_t)&h[2], (uintptr_t)&q, 1, 0 };
		e = io(QUERY, &a);
		if (e || q != p) FAIL("QUERY: %d, %llu for %llu", e, (unsigned long long)q, (unsigned long long)p);
		struct so_wait w = { .handles = (uintptr_t)h, .timeout = now() + 50000, .n = 1, .flags = FOR_SUBMIT };
		e = io(WAIT, &w);                       /* nobody signals h[0] */
		if (e != -ETIME) FAIL("wait on an empty one: %d", e);
		drop(h[0]);
		drop(h[2]);
		drop(h[3]);
		drop(y.handle);
	}
	return NULL;
}

/* ── places ── */

static uint64_t at(uint32_t h)
{
	uint64_t q = ~0ull;
	struct so_tarray a = { (uintptr_t)&h, (uintptr_t)&q, 1, 0 };
	int e = io(QUERY, &a);
	if (e) FAIL("QUERY: %d", e);
	return q;
}
static uint32_t make_at(uint64_t p) { uint32_t h = make(); int e = tsig(h, p); if (e) FAIL("TIMELINE_SIGNAL: %d", e); return h; }
static int transfer(uint32_t src, uint64_t p, uint32_t dst) { struct so_transfer t = { .src = src, .dst = dst, .src_point = p }; return io(TRANSFER, &t); }
static int to_file(uint32_t h) { struct so_handle x = { h, SYNC_FILE, -1, 0 }; int e = io(TO_FD, &x); if (e) FAIL("a sync_file: %d", e); return x.fd; }
static int from_file(uint32_t h, int file) { struct so_handle x = { h, SYNC_FILE, file, 0 }; return io(FROM_FD, &x); }
#define AT(h, want, ...) do { uint64_t q_ = at(h); if (q_ != (want)) { FAIL(__VA_ARGS__); fprintf(stderr, "  at %llu, not %llu\n", (unsigned long long)q_, (unsigned long long)(want)); } } while (0)

/* The timeline belongs to the fence: a plain one ends it, one from a timeline brings its place along. */
static void places(void)
{
	uint32_t h, plain = make(), line7 = make_at(7), two = make_at(5);
	sig(plain);
	tsig(two, 7);                                   /* 5, then 7 */

	h = make_at(5); reset(&h, 1);              AT(h, 0, "RESET"); drop(h);
	h = make_at(5); sig(h);                    AT(h, 0, "SIGNAL"); drop(h);
	int file = to_file(plain);
	h = make_at(5); from_file(h, file);        AT(h, 0, "a plain sync_file"); drop(h);
	close(file);
	h = make_at(5); transfer(plain, 0, h);     AT(h, 0, "TRANSFER of a plain one"); drop(h);

	h = make_at(5); transfer(line7, 0, h);     AT(h, 7, "TRANSFER of a timeline");
	tsig(h, 9);                                AT(h, 9, "and on from there"); AT(line7, 7, "the one it came from"); drop(h);
	file = to_file(line7);
	h = make(); from_file(h, file);            AT(h, 7, "a timeline's sync_file"); drop(h);
	close(file);
	for (uint64_t p = 1; p <= 7; p++) {             /* 6 and 7 are the last point; the one before it is over */
		h = make_at(2);
		int e = transfer(two, p, h);
		if (e) FAIL("TRANSFER of point %llu: %d", (unsigned long long)p, e);
		AT(h, p > 5 ? 7ull : 0ull, "TRANSFER of point %llu", (unsigned long long)p);
		drop(h);
	}
	h = make_at(2);
	int e = transfer(two, 8, h);
	if (e != -EINVAL) FAIL("TRANSFER of a point to come: %d", e);
	AT(h, 2, "and it changed something");
	drop(h);
	transfer(two, 0, two);                     AT(two, 7, "TRANSFER onto itself");
	reset(&two, 1); tsig(two, 3);              AT(two, 3, "a new timeline after RESET");
	drop(two); drop(line7); drop(plain);
}

/* ── files ── */

static void files(void)
{
	int64_t t0 = now();
	uint32_t h = make();
	int pfd[2], file, e;
	sig(h);
	file = to_file(h);
	struct fence_info f[2];
	memset(f, 0, sizeof(f));
	struct file_info i = { .n = 2, .info = (uintptr_t)f };
	e = ioctl(file, FILE_INFO, &i) ? -errno : 0;
	if (e || i.status != 1 || i.n != 1 || strcmp(i.name, "stub-stub0-0")) FAIL("FILE_INFO: %d, status %d, %u fences, \"%.32s\"", e, i.status, i.n, i.name);
	if (f[0].status != 1 || strcmp(f[0].driver, "stub") || (int64_t)f[0].ns < t0 || (int64_t)f[0].ns > now()) FAIL("its fence: status %d, \"%.32s\", at %lld", f[0].status, f[0].driver, (long long)f[0].ns);
	i = (struct file_info){ .flags = 1 };
	e = ioctl(file, FILE_INFO, &i) ? -errno : 0;
	if (e != -EINVAL) FAIL("FILE_INFO with flags: %d", e);

	if (pipe(pfd)) { FAIL("pipe"); return; }
	struct merge m = { .name = "pipe", .fd2 = pfd[0] };
	e = ioctl(file, MERGE, &m) ? -errno : 0;
	if (e != -ENOENT) FAIL("MERGE with a pipe: %d", e);
	m = (struct merge){ .name = "none", .fd2 = -1 };
	e = ioctl(file, MERGE, &m) ? -errno : 0;
	if (e != -ENOENT) FAIL("MERGE with no file: %d", e);
	m = (struct merge){ .name = "both", .fd2 = file };
	i = (struct file_info){ 0 };
	if (ioctl(file, MERGE, &m) || ioctl(m.fence, FILE_INFO, &i) || i.n != 1 || strcmp(i.name, "both")) FAIL("MERGE: %u fences, \"%.32s\"", i.n, i.name);
	else close(m.fence);

	if ((e = from_file(NOBODY, pfd[0])) != -EINVAL) FAIL("a pipe into nobody: %d", e);
	if ((e = from_file(NOBODY, -1)) != -EINVAL) FAIL("no file into nobody: %d", e);
	if ((e = from_file(NOBODY, file)) != -ENOENT) FAIL("a sync_file into nobody: %d", e);
	if ((e = from_file(h, pfd[0])) != -EINVAL) FAIL("a pipe: %d", e);
	close(pfd[0]); close(pfd[1]); close(file);
	drop(h);
}

/* ── details ── */

static void details(void)
{
	enum { MANY = 1500, MOST = 4096 };
	static uint32_t h[MOST];
	static uint64_t p[MOST];
	for (int i = 0; i < MANY; i++) h[i] = make();
	struct so_array a = { (uintptr_t)h, MANY, 0 };
	int e = io(SIGNAL, &a);
	if (e) FAIL("SIGNAL of %d: %d", MANY, e);
	e = wait_for(h, MANY, ALL, NULL);
	if (e) FAIL("WAIT_ALL of %d: %d", MANY, e);
	e = wait_for(h, 1, AVAILABLE, NULL);            /* TIMELINE_WAIT's */
	if (e != -EINVAL) FAIL("WAIT with a flag that is not its own: %d", e);

	/* none: nothing to wait for, but nothing to change is a mistake */
	struct so_tarray t = { (uintptr_t)h, (uintptr_t)p, 0, 0 };
	struct so_twait w = { .handles = (uintptr_t)h, .points = (uintptr_t)p };
	a.n = 0;
	if ((e = wait_for(h, 0, ALL, NULL))) FAIL("WAIT for none: %d", e);
	if ((e = io(TWAIT, &w))) FAIL("TIMELINE_WAIT for none: %d", e);
	if ((e = io(SIGNAL, &a)) != -EINVAL) FAIL("SIGNAL of none: %d", e);
	if ((e = io(RESET, &a)) != -EINVAL) FAIL("RESET of none: %d", e);
	if ((e = io(QUERY, &t)) != -EINVAL) FAIL("QUERY of none: %d", e);
	if ((e = io(TSIGNAL, &t)) != -EINVAL) FAIL("TIMELINE_SIGNAL of none: %d", e);

	/* no points given: 0 each, not those of the call before, and a point behind the last one moves nothing back */
	uint32_t nobody = 0;
	uint64_t far = 1000;
	struct so_tarray lost = { (uintptr_t)&nobody, (uintptr_t)&far, 1, 0 };
	struct so_tarray none = { (uintptr_t)h, 0, 1, 0 };
	tsig(h[0], 5);
	e = io(TSIGNAL, &lost);
	if (e != -ENOENT) FAIL("TIMELINE_SIGNAL of nobody: %d", e);
	e = io(TSIGNAL, &none);
	if (e) FAIL("TIMELINE_SIGNAL without points: %d", e);
	AT(h[0], 5, "TIMELINE_SIGNAL without points");
	for (int i = 0; i < MANY; i++) drop(h[i]);

	uint32_t one = make();
	for (int i = 0; i < MOST; i++) h[i] = one;
	a.n = t.n = MOST;
	if ((e = io(SIGNAL, &a)) || (e = io(RESET, &a)) || (e = io(QUERY, &t))) FAIL("SIGNAL, RESET and QUERY of %d: %d", MOST, e);
	drop(one);
}

int main(int argc, char **argv)
{
	if (argc > 1) seconds = atof(argv[1]);
	fd = open(argc > 2 ? argv[2] : "/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
	if (fd < 0 && argc < 3) fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);   /* one that does not draw has no render node */
	struct cap c = { 0x14, 0 };
	if (fd < 0 || io(GET_CAP, &c) || !c.value) { fprintf(stderr, "no timeline syncobjs: skipped\n"); puts("OK"); return 0; }
	threads = (int)sysconf(_SC_NPROCESSORS_ONLN) * 2;
	if (threads < 4) threads = 4;
	if (threads > 32) threads = 32;
	alarm((unsigned)(seconds * 4 + 60));

	line = make();
	run(timeline, threads);
	drop(line);

	for (int i = 0; i < threads; i++) mine[i] = make();
	run(turns, threads);
	uint64_t t = 0;
	for (int i = 0; i < threads; i++) { drop(mine[i]); t += i & 1 ? 0 : turn[i / 2]; }

	for (int i = 0; i < SETN; i++) set[i] = make();
	int n = SETN + threads / 2;
	pthread_barrier_init(&gate, NULL, (unsigned)n);
	run(sets, n);
	for (int i = 0; i < SETN; i++) drop(set[i]);

	run(handles, threads);
	places();
	files();
	details();
	fprintf(stderr, "%d threads: %llu points, %llu waits; %llu turns; %llu sets\n", threads, (unsigned long long)last,
	        (unsigned long long)waits, (unsigned long long)t, (unsigned long long)rounds);
	if (fails) printf("FAIL %d\n", fails);
	else puts("OK");
	return fails != 0;
}
