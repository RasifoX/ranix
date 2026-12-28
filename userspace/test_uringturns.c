/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Two threads that submit to one io_uring at the same moment: each entry is
 * taken once, by one of them, and a linked chain stays whole and in order.
 *   turns:  8 writes a round; the two calls say 8 together, 8 completions
 *           come, one for each entry, and the file has grown by 8 bytes.
 *   chains: 8 linked writes, the first on a bad fd: all the others are
 *           cancelled, and the file has not grown.
 * Last line OK, or the number of failures. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define N 8
#define ROUNDS 4000
struct sqe { uint8_t opcode, flags; uint16_t ioprio; int32_t fd; uint64_t off, addr; uint32_t len, rw_flags;
             uint64_t user_data; uint64_t pad[3]; };
struct cqe { uint64_t user_data; int32_t res; uint32_t flags; };
struct params { uint32_t sq_entries, cq_entries, flags, cpu, idle, features, wq_fd, resv[3], sq_off[10], cq_off[10]; };

static int ring, fails;
static uint32_t *sq_head, *sq_tail, *sq_mask, *sq_array, *cq_head, *cq_tail, *cq_mask;
static struct sqe *sqes;
static struct cqe *cqes;
static volatile int go, done, stop;
static int got[2];
#define FAIL(...) do { if (fails++ < 12) { printf("FAIL " __VA_ARGS__); printf("\n"); } } while (0)

static void turn(int me, int round)
{
	while (go != round && !stop) ;
	if (stop) return;
	got[me] = (int)syscall(426, ring, N, 0, 0, NULL, 0);
	__sync_fetch_and_add(&done, 1);
}

static void *other(void *a)
{
	(void)a;
	for (int r = 1; !stop; r++) turn(1, r);
	return NULL;
}

int main(void)
{
	struct params p;
	memset(&p, 0, sizeof p);
	ring = (int)syscall(425, 16, &p);
	if (ring < 0) { printf("FAIL io_uring_setup: %s\n", strerror(errno)); return 1; }
	uint8_t *s = mmap(NULL, p.sq_off[6] + p.sq_entries * 4, 3, MAP_SHARED, ring, 0);
	uint8_t *c = mmap(NULL, p.cq_off[5] + p.cq_entries * sizeof *cqes, 3, MAP_SHARED, ring, 0x8000000);
	sqes = mmap(NULL, p.sq_entries * sizeof *sqes, 3, MAP_SHARED, ring, 0x10000000);
	if (s == MAP_FAILED || c == MAP_FAILED || sqes == MAP_FAILED) { puts("FAIL mmap"); return 1; }
	sq_head = (void *)(s + p.sq_off[0]); sq_tail = (void *)(s + p.sq_off[1]); sq_mask = (void *)(s + p.sq_off[2]);
	sq_array = (void *)(s + p.sq_off[6]);
	cq_head = (void *)(c + p.cq_off[0]); cq_tail = (void *)(c + p.cq_off[1]); cq_mask = (void *)(c + p.cq_off[2]);
	cqes = (void *)(c + p.cq_off[5]);
	int f = memfd_create("turns", 0);
	fcntl(f, F_SETFL, O_APPEND);
	alarm(40);
	pthread_t t;
	pthread_create(&t, NULL, other, NULL);
	off_t size = 0;
	for (int r = 1; r <= ROUNDS && fails < 12; r++) {
		int chain = !(r & 1), seen[N] = { 0 }, n = 0;
		uint32_t tail = *sq_tail;
		for (int i = 0; i < N; i++) {
			uint32_t k = (tail + i) & *sq_mask;
			sqes[k] = (struct sqe){ .opcode = 23 /* WRITE */, .flags = chain && i < N - 1 ? 4 /* IO_LINK */ : 0,
				.fd = chain && !i ? -1 : f, .off = (uint64_t)-1, .addr = (uintptr_t)"x", .len = 1, .user_data = (uint64_t)r << 8 | i };
			sq_array[k] = k;
		}
		__atomic_store_n(sq_tail, tail + N, __ATOMIC_RELEASE);
		done = 0;
		__sync_synchronize();
		go = r;
		turn(0, r);
		while (done != 2) ;
		int sum = (got[0] > 0 ? got[0] : 0) + (got[1] > 0 ? got[1] : 0);
		if (sum != N) FAIL("round %d: the two calls took %d and %d of %d", r, got[0], got[1], N);
		for (int w = 0; w < 2000 && *(volatile uint32_t *)cq_tail - *cq_head < N; w++) usleep(100);
		uint32_t h = *cq_head;
		for (; h != __atomic_load_n(cq_tail, __ATOMIC_ACQUIRE); h++, n++) {
			struct cqe *e = &cqes[h & *cq_mask];
			unsigned i = e->user_data & 255;
			int want = !chain ? 1 : i ? -ECANCELED : -EBADF;
			if (e->user_data >> 8 != (uint64_t)r || i >= N || seen[i]++) FAIL("round %d: a completion of round %d, entry %u, again", r, (int)(e->user_data >> 8), i);
			else if (e->res != want) FAIL("round %d, %s, entry %u: %d, want %d", r, chain ? "a chain" : "single", i, e->res, want);
		}
		__atomic_store_n(cq_head, h, __ATOMIC_RELEASE);
		if (n != N) FAIL("round %d: %d completions", r, n);
		if (*sq_head != tail + N) FAIL("round %d: the head stands at %u of %u", r, *sq_head - tail, N);
		struct stat st;
		fstat(f, &st);
		if (st.st_size != size + (chain ? 0 : N)) FAIL("round %d, %s: the file grew by %d", r, chain ? "a chain" : "single", (int)(st.st_size - size));
		size = st.st_size;
	}
	stop = 1;
	pthread_join(t, NULL);
	if (fails) printf("FAILED %d\n", fails); else printf("OK\n");
	return fails != 0;
}
