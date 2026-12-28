/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A mapping of a card's buffer keeps the buffer. Pages are touched for the first
 * time after the handle, the card fd, or both are gone; in a forked child; in what a
 * munmap of the middle left; after mremap. Each time they show what was written
 * before. When the last mapping goes the memory comes back: more is made and dropped
 * than the machine has. A mapping made with a file that only reads stays so.
 * Then offsets where a program has no buffer, and that a
 * mapping holds the open card as well.
 *   test_drmmap [/dev/dri/card0]
 * Prints OK, without a card too. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/utsname.h>
#include <sys/wait.h>

struct create_dumb { uint32_t height, width, bpp, flags, handle, pitch; uint64_t size; };
struct map_dumb { uint32_t handle, pad; uint64_t offset; };
struct gem_close { uint32_t handle, pad; };
struct prime { uint32_t handle, flags; int32_t fd; };
#define GEM_CLOSE    _IOW('d', 0x09, struct gem_close)
#define PRIME_FD     _IOWR('d', 0x2d, struct prime)
#define SET_MASTER   _IO('d', 0x1e)
#define DROP_MASTER  _IO('d', 0x1f)
#define CREATE_DUMB  _IOWR('d', 0xB2, struct create_dumb)
#define MAP_DUMB     _IOWR('d', 0xB3, struct map_dumb)

static const char *card = "/dev/dri/card0";
static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d ", __func__, __LINE__); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

#define PG    4096u
#define SIZE  (512u * 512 * 4)
#define PAGES (SIZE / PG)

typedef struct { int fd; uint32_t handle; uint64_t off; } buf_t;

static int make(buf_t *b, int fd, uint32_t side)
{
	struct create_dumb c = { .width = side, .height = side, .bpp = 32 };
	if (ioctl(fd, CREATE_DUMB, &c)) return -errno;
	struct map_dumb m = { .handle = c.handle };
	if (ioctl(fd, MAP_DUMB, &m)) return -errno;
	*b = (buf_t){ fd, c.handle, m.offset };
	return 0;
}

static uint32_t *map(const buf_t *b, size_t len)
{
	void *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, b->fd, (off_t)b->off);
	return p == MAP_FAILED ? NULL : p;
}

static void drop(buf_t *b) { struct gem_close c = { .handle = b->handle }; CHECK(ioctl(b->fd, GEM_CLOSE, &c) == 0, "GEM_CLOSE"); }

/* pages [from, to) of a mapping show what fill() wrote with that seed */
static void fill(uint32_t *p, uint32_t seed) { for (uint32_t i = 0; i < PAGES; i++) p[i * 1024 + i % 1024] = seed + i; }
static int shows(const uint32_t *p, uint32_t seed, uint32_t from, uint32_t to)
{
	for (uint32_t i = from; i < to; i++) if (p[i * 1024 + i % 1024] != seed + i) return 0;
	return 1;
}

static sig_atomic_t in_test;
static void on_bus(int s) { (void)s; static const char m[] = "FAIL SIGBUS or SIGSEGV on a page of a mapping\n"; if (in_test) { ssize_t r = write(1, m, sizeof(m) - 1); (void)r; } _exit(1); }

/* two mappings of a new buffer: one written through, one not touched yet */
static uint32_t *fresh(buf_t *b, int fd, uint32_t seed)
{
	if (make(b, fd, 512)) return NULL;
	uint32_t *w = map(b, SIZE), *u = map(b, SIZE);
	if (!w || !u) return NULL;
	fill(w, seed);
	munmap(w, SIZE);
	return u;
}

static void closed_first(void)
{
	buf_t b;
	int fd = open(card, O_RDWR | O_CLOEXEC);
	uint32_t *u = fresh(&b, fd, 100), *v = fresh(&b, fd, 200);
	if (!u || !v) { CHECK(0, "buffers: %d", errno); return; }
	drop(&b);                                  /* v's handle; u's stays */
	CHECK(shows(v, 200, 0, PAGES), "after GEM_CLOSE");
	v[5] = 77;
	CHECK(v[5] == 77, "write after GEM_CLOSE");
	/* others made now must not land on it */
	buf_t o[8];
	uint32_t *p[8];
	for (int i = 0; i < 8; i++) { p[i] = fresh(&o[i], fd, 9000); if (p[i]) fill(p[i], 9000); }
	CHECK(shows(v, 200, 0, PAGES), "pages of a mapped buffer were given to another");
	close(fd);
	CHECK(shows(u, 100, 0, PAGES), "after close of the card");
	for (int i = 0; i < 8; i++) if (p[i]) { CHECK(shows(p[i], 9000, 0, PAGES), "after close, buffer %d", i); munmap(p[i], SIZE); }
	munmap(u, SIZE);
	munmap(v, SIZE);
}

static void forked(int fd)
{
	buf_t b;
	uint32_t *u = fresh(&b, fd, 300);
	if (!u) { CHECK(0, "buffer"); return; }
	int go[2], st;
	CHECK(pipe(go) == 0, "pipe");
	pid_t c = fork();
	if (!c) {
		char x;
		close(fd);
		close(go[1]);
		if (read(go[0], &x, 1) != 0) _exit(2);    /* until the parent has let go of everything */
		if (!shows(u, 300, 0, PAGES / 2)) _exit(3);
		u[3] = 0x1234;
		_exit(shows(u, 300, PAGES / 2, PAGES) ? 0 : 4);
	}
	uint32_t *again = map(&b, SIZE);
	drop(&b);
	munmap(u, SIZE);
	close(go[0]);
	close(go[1]);
	waitpid(c, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "first touch in a child: %x", st);
	CHECK(again && again[3] == 0x1234, "what the child wrote");
	munmap(again, SIZE);
}

static void in_parts(int fd)
{
	buf_t b;
	uint32_t *u = fresh(&b, fd, 400);
	if (!u) { CHECK(0, "buffer"); return; }
	drop(&b);
	CHECK(munmap((char *)u + 40 * PG, 50 * PG) == 0, "munmap of the middle");
	CHECK(shows(u, 400, 0, 40), "what is left in front");
	/* Linux 6.1 counts from the start of the part that is left and shows other pages */
	struct utsname un;
	if (uname(&un) == 0 && strstr(un.release, "ranix")) CHECK(shows(u, 400, 90, PAGES), "what is left behind");
	munmap((char *)u + 90 * PG, SIZE - 90 * PG);
	CHECK(shows(u, 400, 0, 40), "the first part alone");
	munmap(u, 40 * PG);

	u = fresh(&b, fd, 500);
	if (!u) { CHECK(0, "buffer"); return; }
	drop(&b);
	void *to = mmap(NULL, SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	uint32_t *m = mremap(u, SIZE, SIZE, MREMAP_MAYMOVE | MREMAP_FIXED, to);
	CHECK(m != MAP_FAILED, "mremap: %d", errno);
	if (m != MAP_FAILED) { CHECK(shows(m, 500, 0, PAGES), "after mremap"); munmap(m, SIZE); }
}

static void shared_fd(int fd)
{
	buf_t b;
	uint32_t *u = fresh(&b, fd, 600);
	struct prime p = { .handle = b.handle, .flags = O_RDWR | O_CLOEXEC, .fd = -1 };
	if (!u || ioctl(fd, PRIME_FD, &p)) { CHECK(u != NULL, "buffer"); return; }
	munmap(u, SIZE);
	uint32_t *d = mmap(NULL, SIZE, PROT_READ, MAP_SHARED, p.fd, 0);
	if (d == MAP_FAILED) { close(p.fd); return; }      /* not every driver maps them */
	drop(&b);
	close(p.fd);
	CHECK(shows(d, 600, 0, PAGES), "a dma-buf mapping after its fd and the handle");
	munmap(d, SIZE);
}

/* A mapping can do no more than the file it was made with: refused at mmap, refused
 * at mprotect, and after the mapping was moved or its pages were set anew. */
static void only_reads(const char *what, int fd, uint64_t off)
{
	void *w = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)off);
	CHECK(w == MAP_FAILED && errno == EACCES, "%s: mapped for writing (%d)", what, w == MAP_FAILED ? errno : 0);
	if (w != MAP_FAILED) munmap(w, SIZE);
	for (int how = 0; how < 3; how++) {
		static const char *const after[] = { "", ", moved", ", remap_file_pages" };
		void *r = mmap(NULL, SIZE, PROT_READ, MAP_SHARED, fd, (off_t)off);
		if (r == MAP_FAILED) { CHECK(0, "%s: not mapped for reading: %d", what, errno); return; }
		if (how == 1) {
			void *to = mmap(NULL, SIZE, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			void *m = mremap(r, SIZE, SIZE, MREMAP_MAYMOVE | MREMAP_FIXED, to);
			if (m == MAP_FAILED) { CHECK(0, "%s: mremap: %d", what, errno); munmap(r, SIZE); continue; }
			r = m;
		}
		if (how == 2) (void)remap_file_pages(r, SIZE, 0, off / PG, 0);       /* a driver may refuse it */
		int e = mprotect(r, SIZE, PROT_READ | PROT_WRITE) ? errno : 0;
		CHECK(e == EACCES, "%s%s: mprotect for writing says %d", what, after[how], e);
		munmap(r, SIZE);
	}
}

static void rights(void)
{
	buf_t b;
	int fd = open(card, O_RDONLY | O_CLOEXEC);
	if (fd < 0 || make(&b, fd, 512)) { CHECK(0, "a card opened for reading: %d", errno); return; }
	only_reads("a card opened for reading", fd, b.off);
	struct prime p = { .handle = b.handle, .flags = O_CLOEXEC, .fd = -1 };
	if (!ioctl(fd, PRIME_FD, &p)) {
		void *d = mmap(NULL, SIZE, PROT_READ, MAP_SHARED, p.fd, 0);
		if (d != MAP_FAILED) { munmap(d, SIZE); only_reads("a dma-buf for reading", p.fd, 0); }
		close(p.fd);
	}
	drop(&b);
	close(fd);
}

/* twice the machine's memory, a buffer at a time: a mapping that kept one for good would run out */
static void comes_back(int fd)
{
	long all = sysconf(_SC_PHYS_PAGES) * 4096L * 2, one = 1024L * 1024 * 4 * 4;
	int n = 0;
	for (long got = 0; got < all; got += one, n++) {
		buf_t b;
		int e = make(&b, fd, 2048);
		uint32_t *p = e ? NULL : map(&b, (size_t)one);
		if (!p) { CHECK(0, "buffer %d of %ld MiB: %d", n, one >> 20, e ? e : -errno); return; }
		drop(&b);
		for (long i = 0; i < one / 4; i += 1024) p[i] = (uint32_t)i;
		munmap(p, (size_t)one);
	}
	fprintf(stderr, "%d buffers of %ld MiB made, mapped, dropped\n", n, one >> 20);
}

/* a mapping holds the open card as well: whoever was its master still is, until the
 * mapping goes too */
static void holds_card(int fd)
{
	ioctl(fd, DROP_MASTER);
	int a = open(card, O_RDWR | O_CLOEXEC), c = open(card, O_RDWR | O_CLOEXEC);
	buf_t b;
	if (ioctl(a, SET_MASTER)) { fprintf(stderr, "somebody else has the screen: master not looked at\n"); close(a); close(c); return; }
	uint32_t *p = make(&b, a, 512) ? NULL : map(&b, SIZE);
	CHECK(p, "mapping");
	close(a);
	CHECK(ioctl(c, SET_MASTER) == -1 && errno == EBUSY, "the card was closed under a mapping");
	if (p) munmap(p, SIZE);
	CHECK(ioctl(c, SET_MASTER) == 0, "SET_MASTER after the last mapping: %d", errno);
	close(c);
}

/* nothing of this file's is there: no mapping, or one that has no page */
static void nothing(const char *what, int fd, size_t len, uint64_t off, size_t at)
{
	const volatile char *p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, (off_t)off);
	if (p == MAP_FAILED) { CHECK(errno == EINVAL || errno == EACCES, "%s: %d", what, errno); return; }
	pid_t c = fork();
	if (!c) { signal(SIGBUS, SIG_DFL); (void)p[at]; _exit(0); }
	int st = 0;
	waitpid(c, &st, 0);
	CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGBUS, "%s: there is a page (%x)", what, st);
	munmap((void *)p, len);
}

static void refused(int fd)
{
	buf_t b;
	if (make(&b, fd, 512)) { CHECK(0, "buffer"); return; }
	nothing("past the end", fd, SIZE + PG, b.off, SIZE);
	nothing("offset 0", fd, SIZE, 0, 0);
	nothing("far away", fd, SIZE, 0x7ffffffff000, 0);
	int other = open(card, O_RDWR | O_CLOEXEC);
	nothing("a buffer of somebody else", other, SIZE, b.off, 0);
	close(other);
	drop(&b);
	nothing("a buffer that is gone", fd, SIZE, b.off, 0);
}

int main(int argc, char **argv)
{
	if (argc > 1) card = argv[1];
	int fd = open(card, O_RDWR | O_CLOEXEC);
	buf_t b;
	if (fd < 0 || make(&b, fd, 64)) { fprintf(stderr, "no card: skipped\n"); puts("OK"); return 0; }
	struct sigaction sa = { .sa_handler = on_bus };
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGSEGV, &sa, NULL);
	in_test = 1;
	setvbuf(stdout, NULL, _IOLBF, 0);
	closed_first();
	forked(fd);
	in_parts(fd);
	shared_fd(fd);
	rights();
	comes_back(fd);
	refused(fd);
	holds_card(fd);
	if (!fails) puts("OK");
	return fails != 0;
}
