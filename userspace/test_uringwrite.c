// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* io_uring writes and rings, as Linux:
 *   A. WRITE, WRITEV and WRITE_FIXED to a memfd with F_SEAL_WRITE are EPERM
 *      and leave it as it was; with F_SEAL_GROW one past the end is EPERM and
 *      one inside it works.
 *   B. on an O_APPEND file a WRITE or WRITEV at offset 0 lands at the end.
 *   C. under RLIMIT_FSIZE 4096 (SIGXFSZ ignored) a WRITE at 4096 is EFBIG and
 *      one across the limit is cut to it.
 *   D. WRITE on an O_RDONLY file is EBADF; READV/WRITEV with more than
 *      UIO_MAXIOV (1024) vectors is EINVAL.
 *   E. a tail far past the head over invalid SQ indices consumes at most
 *      sq_entries slots in one io_uring_enter (sq_dropped counts them).
 *   F. ring pages go back once the ring and its mappings are gone, whichever
 *      goes first; a mapping that outlives the fd still reads the ring, and a
 *      fork child's copy of the mappings leaves the parent's ring working.
 * Ranix wrote straight to the file under io_uring (seals, O_APPEND and the
 * limit not applied), spun over 2^32 invalid slots with interrupts off, and
 * kept every mapped ring's pages for good. Prints FAIL lines, then OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_io_uring_setup
#define SYS_io_uring_setup 425
#define SYS_io_uring_enter 426
#define SYS_io_uring_register 427
#endif
#ifndef F_ADD_SEALS
#define F_ADD_SEALS 1033
#define F_SEAL_GROW 0x0004
#define F_SEAL_WRITE 0x0008
#endif
#ifndef MFD_ALLOW_SEALING
#define MFD_ALLOW_SEALING 2
#endif
#define OP_READV 1
#define OP_WRITEV 2
#define OP_WRITE_FIXED 5
#define OP_WRITE 23

static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fails++; } while (0)

struct sqe { uint8_t opcode, flags; uint16_t ioprio; int32_t fd; uint64_t off, addr; uint32_t len, rw_flags;
             uint64_t user_data; uint16_t buf_index, personality; int32_t splice_fd_in; uint64_t pad[2]; };
struct cqe { uint64_t user_data; int32_t res; uint32_t flags; };
struct params { uint32_t sq_entries, cq_entries, flags, sq_thread_cpu, sq_thread_idle, features, wq_fd, resv[3];
                uint32_t sq_off[10]; uint32_t cq_off[10]; };
/* sq_off: head tail mask entries flags dropped array; cq_off: head tail mask entries overflow cqes */

typedef struct { int fd; struct params p; uint8_t *sq, *cq; struct sqe *sqes; size_t sql, cql, sqel; } ring_t;

static int ring_open(ring_t *r, unsigned entries)
{
	memset(r, 0, sizeof *r);
	r->fd = (int)syscall(SYS_io_uring_setup, entries, &r->p);
	if (r->fd < 0) return -1;
	r->sql = r->p.sq_off[6] + r->p.sq_entries * 4;
	r->cql = r->p.cq_off[5] + r->p.cq_entries * sizeof(struct cqe);
	r->sqel = r->p.sq_entries * sizeof(struct sqe);
	r->sq = mmap(NULL, r->sql, PROT_READ | PROT_WRITE, MAP_SHARED, r->fd, 0);
	r->cq = mmap(NULL, r->cql, PROT_READ | PROT_WRITE, MAP_SHARED, r->fd, 0x8000000);
	r->sqes = mmap(NULL, r->sqel, PROT_READ | PROT_WRITE, MAP_SHARED, r->fd, 0x10000000);
	return r->sq == MAP_FAILED || r->cq == MAP_FAILED || r->sqes == MAP_FAILED ? -1 : 0;
}

static void ring_unmap(ring_t *r)
{
	munmap(r->sq, r->sql);
	munmap(r->cq, r->cql);
	munmap(r->sqes, r->sqel);
}

#define SQ(r, i) ((volatile uint32_t *)((r)->sq + (r)->p.sq_off[i]))
#define CQ(r, i) ((volatile uint32_t *)((r)->cq + (r)->p.cq_off[i]))

static ring_t R;

/* one SQE, submitted and reaped: its res (or a large positive on a ring error) */
static int run1(int op, int fd, uint64_t off, const void *addr, uint32_t len, uint16_t buf)
{
	uint32_t t = *SQ(&R, 1), mask = *SQ(&R, 2);
	struct sqe *s = &R.sqes[0];
	memset(s, 0, sizeof *s);
	s->opcode = (uint8_t)op; s->fd = fd; s->off = off; s->addr = (uintptr_t)addr; s->len = len;
	s->buf_index = buf;
	((volatile uint32_t *)(R.sq + R.p.sq_off[6]))[t & mask] = 0;
	__sync_synchronize();
	*SQ(&R, 1) = t + 1;
	if (syscall(SYS_io_uring_enter, R.fd, 1, 1, 1, NULL, 0) != 1) return 1000000;
	uint32_t h = *CQ(&R, 0);
	if (h == *CQ(&R, 1)) return 1000001;
	int res = ((struct cqe *)(R.cq + R.p.cq_off[5]))[h & *CQ(&R, 2)].res;
	*CQ(&R, 0) = h + 1;
	return res;
}

static void want_content(int fd, const char *want, const char *step)
{
	char b[64] = {0};
	ssize_t n = pread(fd, b, sizeof b - 1, 0);
	if (n != (ssize_t)strlen(want) || memcmp(b, want, (size_t)n)) FAIL("%s: content %.20s, want %s", step, b, want);
}

static int mkmemfd(const char *data, int seals)
{
	int m = (int)syscall(SYS_memfd_create, "uw", MFD_ALLOW_SEALING);
	if (m < 0 || write(m, data, strlen(data)) != (ssize_t)strlen(data) || fcntl(m, F_ADD_SEALS, seals)) return -1;
	return m;
}

static long memfree_kb(void)
{
	FILE *f = fopen("/proc/meminfo", "r");
	char l[128];
	long v = -1;
	while (f && fgets(l, sizeof l, f))
		if (sscanf(l, "MemFree: %ld", &v) == 1) break;
	if (f) fclose(f);
	return v;
}

static char fixed[64];

static void seals(void)
{
	struct iovec v = { (void *)"XXXX", 4 };
	int m = mkmemfd("SEAL", F_SEAL_WRITE);
	if (m < 0) { FAIL("A memfd"); return; }
	int r = run1(OP_WRITE, m, 0, "XXXX", 4, 0);
	if (r != -EPERM) FAIL("A WRITE to F_SEAL_WRITE memfd: %d, want %d", r, -EPERM);
	r = run1(OP_WRITEV, m, 0, &v, 1, 0);
	if (r != -EPERM) FAIL("A WRITEV to F_SEAL_WRITE memfd: %d, want %d", r, -EPERM);
	memcpy(fixed, "XXXX", 4);
	r = run1(OP_WRITE_FIXED, m, 0, fixed, 4, 0);
	if (r != -EPERM) FAIL("A WRITE_FIXED to F_SEAL_WRITE memfd: %d, want %d", r, -EPERM);
	want_content(m, "SEAL", "A F_SEAL_WRITE");
	close(m);

	m = mkmemfd("GROW", F_SEAL_GROW);
	if (m < 0) { FAIL("A memfd grow"); return; }
	r = run1(OP_WRITE, m, 0, "12345678", 8, 0);
	if (r != -EPERM) FAIL("A WRITE past F_SEAL_GROW: %d, want %d", r, -EPERM);
	r = run1(OP_WRITE, m, 0, "abcd", 4, 0);
	if (r != 4) FAIL("A WRITE inside F_SEAL_GROW: %d, want 4", r);
	want_content(m, "abcd", "A F_SEAL_GROW");
	close(m);
}

static void append(void)
{
	const char *p = "/tmp/uringwrite_app";
	int a = open(p, O_CREAT | O_TRUNC | O_WRONLY, 0644);
	if (a < 0 || write(a, "AAAA", 4) != 4) { FAIL("B prep"); return; }
	close(a);
	a = open(p, O_WRONLY | O_APPEND);
	int r = run1(OP_WRITE, a, 0, "BB", 2, 0);
	if (r != 2) FAIL("B WRITE O_APPEND: %d, want 2", r);
	struct iovec v = { (void *)"CC", 2 };
	r = run1(OP_WRITEV, a, 0, &v, 1, 0);
	if (r != 2) FAIL("B WRITEV O_APPEND: %d, want 2", r);
	close(a);
	a = open(p, O_RDONLY);
	want_content(a, "AAAABBCC", "B O_APPEND");
	r = run1(OP_WRITE, a, 0, "ZZ", 2, 0);
	if (r != -EBADF) FAIL("D WRITE to O_RDONLY file: %d, want %d", r, -EBADF);
	close(a);
	unlink(p);
}

static void limits(void)
{
	static struct iovec many[1025];
	char b[8];
	for (int i = 0; i < 1025; i++) { many[i].iov_base = b; many[i].iov_len = 0; }
	int d = open("/tmp/uringwrite_vec", O_CREAT | O_TRUNC | O_RDWR, 0644);
	if (d < 0) { FAIL("D prep"); return; }
	int r = run1(OP_WRITEV, d, 0, many, 1025, 0);
	if (r != -EINVAL) FAIL("D WRITEV 1025 vectors: %d, want %d", r, -EINVAL);
	r = run1(OP_READV, d, 0, many, 1025, 0);
	if (r != -EINVAL) FAIL("D READV 1025 vectors: %d, want %d", r, -EINVAL);
	close(d);
	unlink("/tmp/uringwrite_vec");

	signal(SIGXFSZ, SIG_IGN);
	struct rlimit old, rl = { 4096, 4096 };
	int f = open("/tmp/uringwrite_big", O_CREAT | O_TRUNC | O_RDWR, 0644);
	if (f < 0 || getrlimit(RLIMIT_FSIZE, &old) || setrlimit(RLIMIT_FSIZE, &rl)) { FAIL("C prep"); return; }
	r = run1(OP_WRITE, f, 4096, "0123456789", 10, 0);
	if (r != -EFBIG) FAIL("C WRITE at RLIMIT_FSIZE: %d, want %d", r, -EFBIG);
	r = run1(OP_WRITE, f, 4090, "0123456789", 10, 0);
	struct stat st;
	if (fstat(f, &st) || st.st_size > 4096 || r != 6)
		FAIL("C WRITE across RLIMIT_FSIZE: %d (want 6), size %ld", r, (long)st.st_size);
	setrlimit(RLIMIT_FSIZE, &old);
	close(f);
	unlink("/tmp/uringwrite_big");
}

static void sq_bound(void)
{
	ring_t q;
	if (ring_open(&q, 8)) { FAIL("E ring"); return; }
	uint32_t n = q.p.sq_entries;
	volatile uint32_t *arr = (volatile uint32_t *)(q.sq + q.p.sq_off[6]);
	for (uint32_t i = 0; i < n; i++) arr[i] = 0xffffffffu;
	uint32_t head = *SQ(&q, 0);
	__sync_synchronize();
	*SQ(&q, 1) = head - 1;   /* 2^32 - 1 slots "published" */
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	long r = syscall(SYS_io_uring_enter, q.fd, n, 0, 0, NULL, 0);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
	uint32_t dropped = *SQ(&q, 5), moved = *SQ(&q, 0) - head;
	if (r != 0) FAIL("E enter over invalid indices: %ld, want 0", r);
	if (dropped > n || moved > n) FAIL("E one enter consumed %u slots, dropped %u, %ld ms; want at most %u", moved, dropped, ms, n);
	ring_unmap(&q);
	close(q.fd);
}

/* 64 rings of 4096 entries (about 512 KB of pages each), half unmapped
 * before close and half after: MemFree must come back. */
static void ring_pages(void)
{
	long before = memfree_kb();
	for (int i = 0; i < 64; i++) {
		ring_t q;
		if (ring_open(&q, 4096)) { FAIL("F ring %d", i); return; }
		if (i & 1) {
			close(q.fd);
			uint32_t e = *(volatile uint32_t *)(q.sq + q.p.sq_off[3]);
			if (e != q.p.sq_entries) FAIL("F mapping after close reads %u, want %u", e, q.p.sq_entries);
			ring_unmap(&q);
		} else {
			ring_unmap(&q);
			close(q.fd);
		}
	}
	long after = memfree_kb();
	if (before < 0 || after < 0) { FAIL("F no MemFree"); return; }
	if (before - after > 8192)
		FAIL("F 64 rings closed and unmapped kept %ld KB", before - after);
}

int main(void)
{
	if (ring_open(&R, 8)) { puts("OK"); return 0; }   /* no io_uring: nothing to test */
	int reg_ok = 1;
	struct iovec fv = { fixed, sizeof fixed };
	if (syscall(SYS_io_uring_register, R.fd, 0 /* REGISTER_BUFFERS */, &fv, 1)) reg_ok = 0;
	if (!reg_ok) FAIL("register buffers: %s", strerror(errno));

	/* a fork child holds the mappings too; its exit must leave the ring */
	pid_t c = fork();
	if (c == 0) _exit(0);
	waitpid(c, NULL, 0);

	seals();
	append();
	limits();
	ring_pages();
	sq_bound();   /* last: before Linux's bound this one call ran for seconds */
	if (run1(OP_WRITE, -1, 0, "x", 1, 0) != -EBADF) FAIL("ring after the tests");
	puts(fails ? "FAIL" : "OK");
	return fails ? 1 : 0;
}
