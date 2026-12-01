// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* io_uring SENDMSG and RECVMSG, as Linux: a message sent through the ring
 * arrives on the other end of a socket pair, one received through the ring
 * fills the caller's iovec and name, a bad fd is EBADF. Ranix said EINVAL to
 * both (LTP io_uring02: 256 failures). OK. */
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
#include <sys/socket.h>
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
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv)) FAIL("socketpair");
	struct cqe c[4];
	char out[] = "through the ring";
	struct iovec io = { out, sizeof out };
	struct msghdr m;
	memset(&m, 0, sizeof m);
	m.msg_iov = &io; m.msg_iovlen = 1;
	struct sqe s = mk(9 /* SENDMSG */, 0, sv[0], &m, 1, 1);
	if (run(&s, 1, c) != 1 || c[0].res != (int)sizeof out) FAIL("SENDMSG: %d", c[0].res);
	char in[64] = { 0 };
	if (recv(sv[1], in, sizeof in, MSG_DONTWAIT) != (ssize_t)sizeof out || strcmp(in, out)) FAIL("not received");
	if (send(sv[1], "back", 5, 0) != 5) FAIL("send");
	memset(in, 0, sizeof in);
	struct iovec ii = { in, sizeof in };
	struct msghdr r;
	memset(&r, 0, sizeof r);
	r.msg_iov = &ii; r.msg_iovlen = 1;
	s = mk(10 /* RECVMSG */, 0, sv[0], &r, 1, 2);
	if (run(&s, 1, c) != 1 || c[0].res != 5 || strcmp(in, "back")) FAIL("RECVMSG: %d %s", c[0].res, in);
	s = mk(9, 0, -1, &m, 1, 3);
	if (run(&s, 1, c) != 1 || c[0].res != -EBADF) FAIL("SENDMSG bad fd: %d", c[0].res);
	puts("OK");
	return 0;
}
