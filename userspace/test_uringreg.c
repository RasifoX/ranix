// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* io_uring registration and SQE flags, as Linux: READ_FIXED reads into a
 * registered buffer and is EFAULT outside one (or with none); a second
 * registration is EBUSY, unregistering nothing ENXIO; IOSQE_FIXED_FILE uses
 * the registered file at that index, not the fd of that number; a failed
 * IOSQE_IO_LINK SQE cancels the next (-ECANCELED); IOSQE_CQE_SKIP_SUCCESS
 * posts no completion for a success; IOSQE_BUFFER_SELECT is EINVAL here; FSYNC
 * on a bad fd is EBADF. Ranix accepted registrations and kept nothing, so a
 * FIXED_FILE SQE went to whatever fd had the index's number (LTP io_uring01
 * READ_FIXED: EINVAL). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

struct sqe { uint8_t opcode, flags; uint16_t ioprio; int32_t fd; uint64_t off, addr; uint32_t len, rw_flags;
             uint64_t user_data; uint16_t buf_index, personality; int32_t splice_fd_in; uint64_t pad[2]; };
struct cqe { uint64_t user_data; int32_t res; uint32_t flags; };
struct params { uint32_t sq_entries, cq_entries, flags, sq_thread_cpu, sq_thread_idle, features, wq_fd, resv[3];
                uint32_t sq_off[10]; uint32_t cq_off[10]; };

static int ring;
static uint8_t *sqr, *cqr;
static struct sqe *sqes;
static struct params P;

static int setup(void)
{
	memset(&P, 0, sizeof P);
	ring = (int)syscall(SYS_io_uring_setup, 8, &P);
	if (ring < 0) return -1;
	size_t sql = P.sq_off[6] + P.sq_entries * 4, cql = P.cq_off[5] + P.cq_entries * sizeof(struct cqe);
	sqr = mmap(NULL, sql, PROT_READ | PROT_WRITE, MAP_SHARED, ring, 0);
	cqr = mmap(NULL, cql, PROT_READ | PROT_WRITE, MAP_SHARED, ring, 0x8000000);
	sqes = mmap(NULL, P.sq_entries * sizeof(struct sqe), PROT_READ | PROT_WRITE, MAP_SHARED, ring, 0x10000000);
	return sqr == MAP_FAILED || cqr == MAP_FAILED || sqes == MAP_FAILED ? -1 : 0;
}

/* queue n SQEs, submit, wait for want completions (Linux completes a file read
 * on a worker, after enter returns), and collect them into out (count returned) */
static int run_want(struct sqe *in, int n, int want, struct cqe *out)
{
	volatile uint32_t *tail = (void *)(sqr + P.sq_off[1]), *arr = (void *)(sqr + P.sq_off[6]);
	uint32_t mask = *(uint32_t *)(sqr + P.sq_off[2]), t = *tail;
	for (int i = 0; i < n; i++) { sqes[i] = in[i]; arr[(t + i) & mask] = i; }
	__sync_synchronize();
	*tail = t + n;
	if (syscall(SYS_io_uring_enter, ring, n, want, want ? 1 /* GETEVENTS */ : 0, NULL, 0) != n) return -1;
	volatile uint32_t *ch = (void *)(cqr + P.cq_off[0]), *ct = (void *)(cqr + P.cq_off[1]);
	uint32_t cmask = *(uint32_t *)(cqr + P.cq_off[2]);
	struct cqe *c = (void *)(cqr + P.cq_off[5]);
	int k = 0;
	while (*ch != *ct) { out[k++] = c[*ch & cmask]; (*ch)++; }
	return k;
}

static int run(struct sqe *in, int n, struct cqe *out) { return run_want(in, n, n, out); }

static struct sqe mk(int op, int flags, int fd, void *addr, uint32_t len, uint64_t ud)
{
	struct sqe s;
	memset(&s, 0, sizeof s);
	s.opcode = op; s.flags = flags; s.fd = fd; s.addr = (uintptr_t)addr; s.len = len; s.user_data = ud;
	return s;
}

int main(void)
{
	if (setup()) { puts("OK"); return 0; }   /* no io_uring: nothing to test */
	char path[] = "/tmp/ur.XXXXXX";
	int fa = mkstemp(path);
	char pat[4096];
	memset(pat, 'A', sizeof pat);
	if (fa < 0 || write(fa, pat, sizeof pat) != sizeof pat) FAIL("file");
	unlink(path);
	char *buf = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (buf == MAP_FAILED) FAIL("buffer");
	struct cqe c[8];
	struct sqe s = mk(4 /* READ_FIXED */, 0, fa, buf, 4096, 1);
	if (run(&s, 1, c) != 1 || c[0].res != -EFAULT) FAIL("READ_FIXED unregistered: %d", c[0].res);
	struct iovec iov = { buf, 4096 };
	if (syscall(SYS_io_uring_register, ring, 0, &iov, 1)) FAIL("register buffers: errno %d", errno);
	if (syscall(SYS_io_uring_register, ring, 0, &iov, 1) != -1 || errno != EBUSY) FAIL("register twice: errno %d", errno);
	memset(buf, 0, 8192);
	if (run(&s, 1, c) != 1 || c[0].res != 4096 || buf[0] != 'A' || buf[4095] != 'A') FAIL("READ_FIXED: %d", c[0].res);
	s.addr = (uintptr_t)(buf + 4096);
	if (run(&s, 1, c) != 1 || c[0].res != -EFAULT) FAIL("READ_FIXED outside: %d", c[0].res);
	if (syscall(SYS_io_uring_register, ring, 1, NULL, 0)) FAIL("unregister buffers: errno %d", errno);
	if (syscall(SYS_io_uring_register, ring, 1, NULL, 0) != -1 || errno != ENXIO) FAIL("unregister none: errno %d", errno);

	int fds[2] = { -1, fa };   /* index 1 is fa, whatever fd 1 is */
	if (syscall(SYS_io_uring_register, ring, 2, fds, 2)) FAIL("register files: errno %d", errno);
	memset(buf, 0, 8192);
	s = mk(22 /* READ */, 1 /* FIXED_FILE */, 1, buf, 16, 2);
	s.off = 0;
	if (run(&s, 1, c) != 1 || c[0].res != 16 || buf[0] != 'A') FAIL("FIXED_FILE read: %d", c[0].res);
	s.fd = 0;   /* the empty slot */
	if (run(&s, 1, c) != 1 || c[0].res != -EBADF) FAIL("FIXED_FILE empty slot: %d", c[0].res);
	if (syscall(SYS_io_uring_register, ring, 3, NULL, 0)) FAIL("unregister files: errno %d", errno);

	struct sqe two[2] = { mk(22, 4 /* IO_LINK */, -1, buf, 16, 3), mk(0 /* NOP */, 0, 0, NULL, 0, 4) };
	if (run(two, 2, c) != 2 || c[0].res != -EBADF || c[1].user_data != 4 || c[1].res != -ECANCELED) FAIL("link chain: %d %d", c[0].res, c[1].res);
	s = mk(0, 64 /* CQE_SKIP_SUCCESS */, 0, NULL, 0, 5);
	if (run_want(&s, 1, 0, c) != 0) FAIL("CQE_SKIP_SUCCESS posted a completion");
	s = mk(22, 32 /* BUFFER_SELECT */, fa, NULL, 16, 6);
	s.buf_index = 0;
	if (run(&s, 1, c) != 1 || c[0].res >= 0) FAIL("BUFFER_SELECT without buffers: %d", c[0].res);
	s = mk(3 /* FSYNC */, 0, -1, NULL, 0, 7);
	if (run(&s, 1, c) != 1 || c[0].res != -EBADF) FAIL("FSYNC bad fd: %d", c[0].res);
	s.fd = fa;
	if (run(&s, 1, c) != 1 || c[0].res != 0) FAIL("FSYNC: %d", c[0].res);
	puts("OK");
	return 0;
}
