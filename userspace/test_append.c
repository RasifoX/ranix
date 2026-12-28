// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* What several tasks and threads append to one file at once is all there, each record
 * whole and each writer's in order, by every way there is to append: write, writev and
 * pwrite with O_APPEND, pwritev2 with RWF_APPEND, io_uring's WRITE and WRITEV, alone and
 * mixed. With a file truncated meanwhile no append leaves a hole in front of it. And where
 * the file's position is after each, what sendfile and splice say to an O_APPEND file, and
 * that O_TRUNC empties one.
 * On every directory given (/tmp); "fat" and "overlay" are mounts of its own (root).
 * "speed DIR": what one writer's append costs. FAIL lines, then OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/sendfile.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_io_uring_setup
#define SYS_io_uring_setup 425
#define SYS_io_uring_enter 426
#endif
#ifndef SYS_pwritev2
#define SYS_pwritev2 328
#endif
#ifndef RWF_APPEND
#define RWF_APPEND 0x10
#endif
#ifndef RWF_NOAPPEND
#define RWF_NOAPPEND 0x20
#endif

static int fails;
static const char *where = "";
#define T(ok, ...) do { if (!(ok)) { int e_ = errno; printf("FAIL %s, line %d: ", where, __LINE__); \
	printf(__VA_ARGS__); printf(" (errno %d)\n", e_); fails++; } } while (0)
#define ENDS(call, e) do { errno = 0; long r_ = (long)(call); T(r_ == -1 && errno == (e), #call " gave %ld, not " #e, r_); } while (0)

/* ── a ring of one entry ─────────────────────────────────── */
struct sqe { uint8_t opcode, flags; uint16_t ioprio; int32_t fd; uint64_t off, addr; uint32_t len, rw_flags;
             uint64_t user_data; uint16_t buf_index, personality; int32_t splice_fd_in; uint64_t pad[2]; };
struct cqe { uint64_t user_data; int32_t res; uint32_t flags; };
struct params { uint32_t sq_entries, cq_entries, flags, cpu, idle, features, wq_fd, resv[3], sq_off[10], cq_off[10]; };
typedef struct { int fd; struct params p; uint8_t *sq, *cq; struct sqe *sqes; } ring_t;
#define OP_WRITEV 2
#define OP_WRITE  23

static int ring_open(ring_t *r)
{
	memset(r, 0, sizeof *r);
	if ((r->fd = (int)syscall(SYS_io_uring_setup, 1, &r->p)) < 0) return -1;
	r->sq = mmap(NULL, r->p.sq_off[6] + r->p.sq_entries * 4, PROT_READ | PROT_WRITE, MAP_SHARED, r->fd, 0);
	r->cq = mmap(NULL, r->p.cq_off[5] + r->p.cq_entries * sizeof(struct cqe), PROT_READ | PROT_WRITE, MAP_SHARED, r->fd, 0x8000000);
	r->sqes = mmap(NULL, r->p.sq_entries * sizeof(struct sqe), PROT_READ | PROT_WRITE, MAP_SHARED, r->fd, 0x10000000);
	return r->sq == MAP_FAILED || r->cq == MAP_FAILED || (void *)r->sqes == MAP_FAILED ? -1 : 0;
}

static long ring_do(ring_t *r, int op, int fd, uint64_t off, const void *addr, uint32_t len, uint32_t rwf)
{
	uint32_t *tail = (uint32_t *)(r->sq + r->p.sq_off[1]), *head = (uint32_t *)(r->cq + r->p.cq_off[0]);
	memset(r->sqes, 0, sizeof *r->sqes);
	r->sqes->opcode = (uint8_t)op; r->sqes->fd = fd; r->sqes->off = off; r->sqes->addr = (uintptr_t)addr;
	r->sqes->len = len; r->sqes->rw_flags = rwf;
	((uint32_t *)(r->sq + r->p.sq_off[6]))[*tail & (r->p.sq_entries - 1)] = 0;
	__atomic_store_n(tail, *tail + 1, __ATOMIC_RELEASE);
	while (syscall(SYS_io_uring_enter, r->fd, 1, 1, 1, NULL, 0) < 0) if (errno != EINTR) return -1;
	while (*head == __atomic_load_n((uint32_t *)(r->cq + r->p.cq_off[1]), __ATOMIC_ACQUIRE)) sched_yield();
	int res = ((struct cqe *)(r->cq + r->p.cq_off[5]))[*head & (r->p.cq_entries - 1)].res;
	__atomic_store_n(head, *head + 1, __ATOMIC_RELEASE);
	if (res < 0) { errno = -res; return -1; }
	return res;
}

static long pwv2(int fd, const struct iovec *v, int n, long off, int flags)
{
	return syscall(SYS_pwritev2, fd, v, n, off, 0L, flags);
}

/* ── records: who, how long, which one, and bytes that follow from these ── */
typedef struct { uint8_t who, mark; uint16_t len; uint32_t seq; } rec_t;
#define MOST 6000
static uint8_t rec_byte(const rec_t *r, int i) { return (uint8_t)(1 + (r->who * 7u + r->seq * 13u + (unsigned)i) % 251u); }

static void rec_make(uint8_t *b, int who, uint32_t seq, int len)
{
	rec_t r = { (uint8_t)who, 0xA5, (uint16_t)len, seq };
	memcpy(b, &r, sizeof r);
	for (int i = sizeof r; i < len; i++) b[i] = rec_byte(&r, i);
}

enum { WRITE, WRITEV, PWRITE, RWF, URING, URINGV, URING_RWF, WAYS };
static const char *way_name[WAYS + 1] = { "write", "writev", "pwrite", "RWF_APPEND", "io_uring", "io_uring writev", "io_uring RWF_APPEND", "all ways" };
static int have_ring, have_rwf;

static long put(int way, ring_t *r, int fd, const uint8_t *b, int len)
{
	/* a head, the middle, and the rest: pieces of one record */
	int a = len < 100 ? 3 : 4096 - 17, c = len < 100 ? 2 : 900;
	struct iovec v[3] = { { (void *)b, (size_t)a }, { (void *)(b + a), (size_t)c }, { (void *)(b + a + c), (size_t)(len - a - c) } };
	switch (way) {
	case WRITE:  return write(fd, b, (size_t)len);
	case WRITEV: return writev(fd, v, 3);
	case PWRITE: return pwrite(fd, b, (size_t)len, 0);
	case RWF:    return pwv2(fd, v, 3, 0, RWF_APPEND);
	case URING:  return ring_do(r, OP_WRITE, fd, 0, b, (uint32_t)len, 0);
	case URINGV: return ring_do(r, OP_WRITEV, fd, 0, v, 3, 0);
	default:     return ring_do(r, OP_WRITEV, fd, 0, v, 3, RWF_APPEND);
	}
}

static int way_there(int way) { return way < RWF || (way == RWF ? have_rwf : way == URING_RWF ? have_ring && have_rwf : have_ring); }

/* ── many at once ────────────────────────────────────────── */
#define TASKS 6
typedef struct { const char *path; int way, who, n, len, fd; } job_t;
static pthread_barrier_t *gate;

static void *writer(void *arg)
{
	job_t *j = arg;
	uint8_t b[MOST];
	ring_t r;
	int way = j->way == WAYS ? j->who % WAYS : j->way, bad = 0;
	while (!way_there(way)) way = (way + 1) % WAYS;
	int fd = j->fd >= 0 ? j->fd : open(j->path, O_WRONLY | (way == RWF || way == URING_RWF ? 0 : O_APPEND));
	if (way >= URING && ring_open(&r)) bad = 1;
	pthread_barrier_wait(gate);
	for (int i = 0; i < j->n && !bad; i++) {
		int len = j->len ? j->len : i % 3 ? 8 : MOST;
		rec_make(b, j->who, (uint32_t)i, len);
		if (put(way, &r, fd, b, len) != len) bad = 1;
	}
	if (way >= URING) close(r.fd);
	if (j->fd < 0) close(fd);
	return bad ? (void *)1 : NULL;
}

/* The records of f from its start: each whole, each writer's in order. How many; -1: one is not. */
static long records(const char *f, uint32_t next[TASKS], int gaps)
{
	static uint8_t b[1 << 16];
	int fd = open(f, O_RDONLY);
	long n = 0, at = 0;
	size_t have = 0;
	for (;;) {
		ssize_t r = pread(fd, b + have, sizeof b - have, at + (long)have);
		if (r > 0) have += (size_t)r;
		if (!have) break;
		size_t i = 0;
		while (have - i >= sizeof(rec_t)) {
			rec_t h;
			memcpy(&h, b + i, sizeof h);
			if (h.who >= TASKS || h.mark != 0xA5 || (h.len != 8 && h.len != MOST) || (gaps ? h.seq < next[h.who] : h.seq != next[h.who])) {
				T(0, "at %ld, after %ld records: not a record (who %d mark %x len %d seq %u, due %u)", at + (long)i, n, h.who, h.mark, h.len, h.seq,
				  h.who < TASKS ? next[h.who] : 0);
				close(fd);
				return -1;
			}
			if (have - i < h.len) break;
			for (int k = sizeof h; k < h.len; k++)
				if (b[i + (size_t)k] != rec_byte(&h, k)) { T(0, "record %u of %d is torn at byte %d", h.seq, h.who, k); close(fd); return -1; }
			next[h.who] = h.seq + 1;
			i += h.len;
			n++;
		}
		if (!i) { T(0, "%zu bytes at the end are no record", have); n = -1; break; }
		memmove(b, b + i, have - i);
		have -= i;
		at += (long)i;
	}
	close(fd);
	return n;
}

enum { PROCESSES, THREADS, ONE_FD };
static void together(const char *dir, int way, int how, int len, int n)
{
	static const char *hows[] = { "processes", "threads", "one descriptor" };
	char f[300], tag[400];
	const char *was = where;
	snprintf(f, sizeof f, "%s/append.%d", dir, (int)getpid());
	snprintf(tag, sizeof tag, "%s: %s, %s, records of %d", dir, way_name[way], hows[how], len);
	where = tag;
	int fd = open(f, O_CREAT | O_TRUNC | O_RDWR | O_APPEND, 0644);
	job_t j[TASKS];
	pthread_t t[TASKS];
	long bad = 0;
	fflush(stdout);
	for (int i = 0; i < TASKS; i++) {
		j[i] = (job_t){ f, way, i, n, len, how == ONE_FD ? fd : -1 };
		if (how != PROCESSES) { pthread_create(&t[i], NULL, writer, &j[i]); continue; }
		if (!fork()) _exit(writer(&j[i]) != NULL);
	}
	for (int i = 0; i < TASKS; i++) {
		void *r = NULL;
		int st = 0;
		if (how != PROCESSES) pthread_join(t[i], &r);
		else wait(&st);
		bad += r != NULL || st;
	}
	uint32_t next[TASKS] = { 0 };
	long got = records(f, next, 0);
	T(!bad && (got < 0 || got == (long)TASKS * n), "%ld writers failed, %ld records of %ld", bad, got, (long)TASKS * n);
	close(fd);
	unlink(f);
	where = was;
}

/* Emptied again and again while others append: what is there is records from the start on. */
static void emptied(const char *dir, int by)
{
	static const char *bys[] = { "ftruncate", "truncate", "O_TRUNC" };
	char f[300], tag[400];
	const char *was = where;
	snprintf(f, sizeof f, "%s/cut.%d", dir, (int)getpid());
	snprintf(tag, sizeof tag, "%s: emptied by %s", dir, bys[by]);
	where = tag;
	for (int round = 0; round < 12 && !fails; round++) {
		int fd = open(f, O_CREAT | O_TRUNC | O_RDWR | O_APPEND, 0644);
		job_t j[3];
		pthread_t t[3];
		pthread_barrier_t g;
		pthread_barrier_init(&g, NULL, 4);
		pthread_barrier_t *all = gate;
		gate = &g;
		for (int i = 0; i < 3; i++) { j[i] = (job_t){ f, i ? WRITE : WRITEV, i, 200, 0, -1 }; pthread_create(&t[i], NULL, writer, &j[i]); }
		pthread_barrier_wait(&g);
		for (int i = 0; i < 60; i++) {
			int c = by == 0 ? ftruncate(fd, 0) : by == 1 ? truncate(f, 0) : open(f, O_WRONLY | O_TRUNC);
			T(c >= 0, "round %d", i);
			if (by == 2) close(c);
			sched_yield();
		}
		for (int i = 0; i < 3; i++) { void *r; pthread_join(t[i], &r); T(!r, "a writer failed"); }
		gate = all;
		uint32_t next[TASKS] = { 0 };
		records(f, next, 1);
		close(fd);
	}
	unlink(f);
	where = was;
}

/* ── one at a time ───────────────────────────────────────── */
static const char *text(const char *f)
{
	static char b[64];
	int fd = open(f, O_RDONLY);
	ssize_t n = read(fd, b, sizeof b - 1);
	close(fd);
	b[n > 0 ? n : 0] = 0;
	return b;
}
#define POS(fd) lseek(fd, 0, SEEK_CUR)

static void alone(const char *dir)
{
	char f[300], g[300], tag[320];
	const char *was = where;
	snprintf(f, sizeof f, "%s/one.%d", dir, (int)getpid());
	snprintf(g, sizeof g, "%s/two.%d", dir, (int)getpid());
	snprintf(tag, sizeof tag, "%s: alone", dir);
	where = tag;
	ring_t r;
	int ring = have_ring && !ring_open(&r);
	int a = open(f, O_CREAT | O_TRUNC | O_RDWR | O_APPEND, 0644), p = open(f, O_RDWR);
	struct iovec v[2] = { { "c", 1 }, { "d", 1 } }, e = { "E", 1 };

	T(write(a, "ab", 2) == 2 && POS(a) == 2, "write: at %ld", (long)POS(a));
	T(write(p, "AB", 2) == 2 && POS(p) == 2, "write in place: at %ld", (long)POS(p));
	T(pwrite(p, "..", 2, 2) == 2 && writev(a, v, 2) == 2 && POS(a) == 6, "writev after another's: at %ld", (long)POS(a));
	T(!strcmp(text(f), "AB..cd"), "\"%s\"", text(f));
	lseek(a, 1, SEEK_SET);
	T(pwrite(a, "P", 1, 0) == 1 && POS(a) == 1, "pwrite on O_APPEND: at %ld", (long)POS(a));
	T(pwritev(a, v, 2, 3) == 2 && POS(a) == 1, "pwritev on O_APPEND: at %ld", (long)POS(a));
	T(!strcmp(text(f), "AB..cdPcd"), "\"%s\"", text(f));
	if (have_rwf) {
		T(pwv2(p, &e, 1, 0, RWF_APPEND) == 1 && POS(p) == 2, "RWF_APPEND at an offset: at %ld", (long)POS(p));
		T(pwv2(p, &e, 1, -1, RWF_APPEND) == 1 && POS(p) == 11, "RWF_APPEND at the position: at %ld", (long)POS(p));
		T(!strcmp(text(f), "AB..cdPcdEE"), "\"%s\"", text(f));
	}
	long here = lseek(p, 0, SEEK_END);
	if (ring) {
		T(ring_do(&r, OP_WRITE, a, 0, "u", 1, 0) == 1 && POS(a) == 1, "io_uring on O_APPEND: at %ld", (long)POS(a));
		T(ring_do(&r, OP_WRITEV, a, (uint64_t)-1, v, 2, 0) == 2 && POS(a) == here + 3, "io_uring writev at the position: at %ld", (long)POS(a));
		if (have_rwf) T(ring_do(&r, OP_WRITE, p, 0, "v", 1, RWF_APPEND) == 1 && POS(p) == here, "io_uring RWF_APPEND: at %ld", (long)POS(p));
		T(!strcmp(text(f) + here, have_rwf ? "ucdv" : "ucd"), "\"%s\"", text(f));
		if (have_rwf) ENDS(ring_do(&r, OP_WRITE, p, 0, "x", 1, 0x40000000), EOPNOTSUPP);
		close(r.fd);
	}
	/* RWF_NOAPPEND is Linux 6.9's */
	if (pwv2(a, &e, 1, 0, RWF_NOAPPEND) == 1) {
		T(text(f)[0] == 'E' && lseek(a, 1, SEEK_SET) == 1 && pwv2(a, &e, 1, -1, RWF_NOAPPEND) == 1 && POS(a) == 2 && text(f)[1] == 'E',
		  "RWF_NOAPPEND: at %ld, \"%s\"", (long)POS(a), text(f));
		ENDS(pwv2(a, &e, 1, 0, RWF_APPEND | RWF_NOAPPEND), EINVAL);
	} else T(errno == EOPNOTSUPP, "RWF_NOAPPEND");

	/* sendfile and splice write at a position, and an O_APPEND file has none for them */
	int s = open(g, O_CREAT | O_TRUNC | O_RDWR, 0644), pi[2];
	T(write(s, "0123456789", 10) == 10 && !pipe(pi) && write(pi[1], "zz", 2) == 2, "a source");
	long size = lseek(a, 0, SEEK_END);
	lseek(s, 0, SEEK_SET);
	ENDS(sendfile(a, s, NULL, 4), EINVAL);
	ENDS(splice(pi[0], NULL, a, NULL, 2, 0), EINVAL);
	T(lseek(a, 0, SEEK_END) == size && POS(s) == 0, "a refused sendfile moved something");
	T(sendfile(p, s, NULL, 4) == 4 && POS(p) == here + 4, "sendfile in place: at %ld", (long)POS(p));

	/* emptied, and shorter than it was */
	int cut = open(g, O_WRONLY | O_TRUNC);
	T(cut >= 0 && !strcmp(text(g), "") && write(cut, "new", 3) == 3 && !strcmp(text(g), "new"), "O_TRUNC: \"%s\"", text(g));
	T(write(s, "!", 1) == 1 && lseek(s, 0, SEEK_END) == 5, "a write past the new end");
	close(cut); close(s); close(a); close(p); close(pi[0]); close(pi[1]);
	unlink(f);
	unlink(g);
	where = was;
}

/* ── a FAT disk ──────────────────────────────────────────── */
#define SEC     512
#define SECTORS 65536   /* 32 MB, FAT16 with clusters of 2 KB */
#define FATSEC  64
static void le16(uint8_t *p, unsigned v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }

static int fat_mount(const char *img, const char *dir)
{
	uint8_t b[SEC] = { 0xEB, 0x3C, 0x90, 'M', 'S', 'D', 'O', 'S', '5', '.', '0' };
	le16(b + 11, SEC); b[13] = 4; le16(b + 14, 1); b[16] = 2; le16(b + 17, 512); b[21] = 0xF8; le16(b + 22, FATSEC);
	le16(b + 24, 32); le16(b + 26, 2); le16(b + 32, SECTORS & 0xFFFF); le16(b + 34, SECTORS >> 16);
	b[36] = 0x80; b[38] = 0x29; b[39] = 1;
	memcpy(b + 43, "APPEND     FAT16   ", 19);
	b[510] = 0x55; b[511] = 0xAA;
	uint8_t head[4] = { 0xF8, 0xFF, 0xFF, 0xFF };
	int fd = open(img, O_CREAT | O_RDWR | O_TRUNC, 0600), c = open("/dev/loop-control", O_RDWR);
	int n = c < 0 ? -1 : ioctl(c, LOOP_CTL_GET_FREE), d;
	char dev[32];
	snprintf(dev, sizeof dev, "/dev/loop%d", n);
	if (ftruncate(fd, (off_t)SECTORS * SEC) || pwrite(fd, b, SEC, 0) != SEC || pwrite(fd, head, 4, SEC) != 4 ||
	    pwrite(fd, head, 4, (1 + FATSEC) * SEC) != 4 || n < 0 || (d = open(dev, O_RDWR)) < 0 || ioctl(d, LOOP_SET_FD, fd)) return -1;
	struct loop_info64 li = { .lo_flags = LO_FLAGS_AUTOCLEAR };
	ioctl(d, LOOP_SET_STATUS64, &li);
	mkdir(dir, 0755);
	int r = mount(dev, dir, "vfat", 0, "");
	close(d); close(fd); close(c);
	unlink(img);
	return r;
}

static int overlay_mount(const char *at)
{
	char l[64], u[64], w[64], o[256];
	snprintf(l, sizeof l, "%s.l", at); snprintf(u, sizeof u, "%s.u", at); snprintf(w, sizeof w, "%s.w", at);
	mkdir(l, 0755); mkdir(u, 0755); mkdir(w, 0755); mkdir(at, 0755);
	snprintf(o, sizeof o, "lowerdir=%s,upperdir=%s,workdir=%s", l, u, w);
	return mount("overlay", at, "overlay", 0, o);
}

static void all_of(const char *dir)
{
	alone(dir);
	for (int len = 8; len; len = len == 8 ? MOST : 0) {
		int n = len == 8 ? 700 : 40;
		for (int w = 0; w <= WAYS; w++) if (w == WAYS || way_there(w)) together(dir, w, PROCESSES, len, n);
		together(dir, WAYS, THREADS, len, n);
		together(dir, WRITEV, ONE_FD, len, n);
	}
	together(dir, WAYS, PROCESSES, 0, 90);
	for (int by = 0; by < 3; by++) emptied(dir, by);
}

/* ── speed ───────────────────────────────────────────────── */
static void speed(const char *dir)
{
	static uint8_t b[MOST];
	char f[300];
	snprintf(f, sizeof f, "%s/speed.%d", dir, (int)getpid());
	for (int k = 0; k < 4; k++) {
		int len = k & 1 ? MOST : 8, n = len == 8 ? 40000 : 4000, flag = k < 2 ? O_APPEND : 0;
		long best = 0;
		for (int round = 0; round < 9; round++) {
			int fd = open(f, O_CREAT | O_TRUNC | O_WRONLY | flag, 0644);
			struct timespec x, y;
			clock_gettime(CLOCK_MONOTONIC, &x);
			for (int i = 0; i < n; i++) if (write(fd, b, (size_t)len) != len) { puts("FAIL speed"); return; }
			clock_gettime(CLOCK_MONOTONIC, &y);
			long ns = ((y.tv_sec - x.tv_sec) * 1000000000L + y.tv_nsec - x.tv_nsec) / n;
			if (!best || ns < best) best = ns;
			close(fd);
		}
		printf("SPEED %s %s %d bytes: %ld ns\n", dir, flag ? "append" : "extend", len, best);
	}
	unlink(f);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc > 2 && !strcmp(argv[1], "speed")) { for (int i = 2; i < argc; i++) speed(argv[i]); return fails; }
	pthread_barrierattr_t at;
	pthread_barrierattr_init(&at);
	pthread_barrierattr_setpshared(&at, PTHREAD_PROCESS_SHARED);
	gate = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	pthread_barrier_init(gate, &at, TASKS);
	ring_t r;
	have_ring = !ring_open(&r);
	if (have_ring) close(r.fd);
	struct iovec one = { "x", 1 };
	FILE *tf = tmpfile();
	have_rwf = tf && pwv2(fileno(tf), &one, 1, 0, RWF_APPEND) == 1;
	if (tf) fclose(tf);
	if (!have_ring || !have_rwf) printf("without: %s %s\n", have_ring ? "" : "io_uring", have_rwf ? "" : "RWF_APPEND");
	int any = 0;
	for (int i = 1; i < argc; i++) {
		any = 1;
		int fat = !strcmp(argv[i], "fat");
		if (!fat && strcmp(argv[i], "overlay")) { all_of(argv[i]); continue; }
		const char *dir = fat ? "/tmp/append.fat" : "/tmp/append.ovl";
		if (fat ? fat_mount("/tmp/append.img", dir) : overlay_mount(dir)) { printf("FAIL no %s (errno %d)\n", argv[i], errno); fails++; continue; }
		all_of(dir);
		T(!umount(dir), "umount");
		rmdir(dir);
	}
	if (!any) all_of("/tmp");
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
