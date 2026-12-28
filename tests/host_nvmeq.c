/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* drivers/block/nvmeq.c against a controller made of C, which has a cache that a
 * loss of power would empty and is slow, not ready, refusing or broken at random:
 * every request is answered with the right data, a flush that was answered has
 * everything answered before it on the medium, and none is given out before the
 * one before it was answered, however often the driver is ended, at any register
 * it touches or between two looks, and another started. The controller checks
 * what it is told: the order of its start, addresses, block numbers, its queues. */
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define TYPES_H                       /* the host's are there already */
#include <uapi/domain.h>
#include <drivers/block/nvmeq.h>

static uint32_t rd(const disk_env_t *e, uint32_t o);
static void wr(const disk_env_t *e, uint32_t o, uint32_t x);
#include "../drivers/block/nvmeq.c"

#define MEM_BUS  0x110000000ull
#define POOL_BUS 0x220000000ull
#define POOL     (4096u << NVMEQ_POOL_ORDER)
#define DISK     (1u << 18)
static _Alignas(4096) uint8_t mem[AT_END], pool[POOL], cache[DISK], medium[DISK], model[DISK];
static struct {
	uint32_t cc, csts, aqa, mqes, stride, shift;
	uint64_t asq, acq, sq, cq;               /* the last two: 0 until they are made */
	uint32_t tail[2], head[2], depth[2], told[2], put[2], phase[2];
	int wakes, wake_ticks, busy, dma, not_ready, refuse, die, end_in;
	unsigned long done;
} c;
static jmp_buf ended;
static int fails;
#define BAD(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); if (++fails > 20) exit(1); } while (0)
static uint32_t rnd(uint32_t n) { static uint64_t s = 88172645463325252ull; s ^= s << 13; s ^= s >> 7; s ^= s << 17; return (uint32_t)(s >> 20) % n; }

static uint8_t *bus(uint64_t a, uint32_t len)
{
	if (!c.dma) BAD("memory reached before it may be");
	if (a >= MEM_BUS && a + len <= MEM_BUS + sizeof mem) return mem + (a - MEM_BUS);
	if (a >= POOL_BUS && a + len <= POOL_BUS + sizeof pool) return pool + (a - POOL_BUS);
	BAD("address %llx is nobody's", (unsigned long long)a);
	exit(1);
}

static void answer(int q, uint16_t cid, uint32_t status)
{
	uint32_t next = (c.put[q] + 1) % c.depth[q];
	if (next == c.told[q]) BAD("no room for an answer in queue %d", q);
	volatile struct nvmeq_cqe *e = (volatile void *)bus((q ? c.cq : c.acq) + c.put[q] * 16ull, 16);
	e->cid = cid;
	e->status = (uint16_t)(status << 1 | c.phase[q]);
	c.put[q] = next;
	if (!next) c.phase[q] ^= 1;
}

static uint32_t admin(const struct nvmeq_sqe *s)
{
	uint32_t depth = (s->cdw10 >> 16) + 1;
	if ((s->cdw0 & 0xFF) == ADM_IDENTIFY) { memset(bus(s->prp1, 4096), 0x40 + (int)s->cdw10, 4096); return 0; }
	if ((s->cdw10 & 0xFFFF) != 1 || depth > c.mqes + 1 || (s->prp1 & 4095) || !(s->cdw11 & 1)) BAD("queue made wrong");
	if ((s->cdw0 & 0xFF) == ADM_CREATE_CQ) { c.cq = s->prp1; c.depth[1] = depth; c.phase[1] = 1; return 0; }
	if ((s->cdw0 & 0xFF) != ADM_CREATE_SQ || !c.cq || s->cdw11 >> 16 != 1) BAD("submission queue before the other");
	c.sq = s->prp1;
	return 0;
}

static uint32_t request(const struct nvmeq_sqe *s)
{
	uint32_t op = s->cdw0 & 0xFF, n = (s->cdw12 + 1) << c.shift;
	uint64_t at = ((uint64_t)s->cdw11 << 32 | s->cdw10) << c.shift;
	if (s->nsid != 7) BAD("namespace %u", s->nsid);
	if (c.not_ready > 0) { c.not_ready--; return NS_NOT_READY; }
	if (c.refuse) { c.refuse = 0; return 0x281; }
	if (op == NVM_FLUSH) { memcpy(medium, cache, DISK); return 0; }
	if (n > POOL || at + n > DISK) { BAD("request of %u at %llu", n, (unsigned long long)at); return 0x80; }
	for (uint32_t i = 0; i * PAGE < n; i++) {
		uint64_t a = !i ? s->prp1 : n <= 2 * PAGE ? s->prp2 : *(uint64_t *)bus(s->prp2 + 8 * (i - 1), 8);
		uint32_t l = n - i * PAGE < PAGE ? n - i * PAGE : PAGE;
		if (op == NVM_WRITE) memcpy(cache + at + i * PAGE, bus(a, l), l);
		else memcpy(bus(a, l), cache + at + i * PAGE, l);
	}
	return 0;
}

/* Some time goes by: now and then the controller does something */
static void tick(void)
{
	if (c.wakes && c.wake_ticks-- <= 0) { c.wakes = 0; c.csts |= CSTS_RDY; }
	if (!(c.csts & CSTS_RDY) || (c.csts & CSTS_CFS) || c.busy-- > 0) return;
	for (int q = 0; q < 2; q++) {
		uint64_t at = q ? c.sq : c.asq;
		if (!at || c.head[q] == c.tail[q]) continue;
		c.busy = (int)rnd(6);
		if (!c.dma || (c.die && !rnd(3))) { c.csts |= CSTS_CFS; return; }
		struct nvmeq_sqe s = *(struct nvmeq_sqe *)bus(at + c.head[q] * 64ull, 64);
		c.head[q] = (c.head[q] + 1) % c.depth[q];
		if (q && c.head[q] != c.tail[q]) BAD("two requests at once");
		answer(q, (uint16_t)(s.cdw0 >> 16), q ? request(&s) : admin(&s));
		c.done++;
		return;
	}
}

static void may_end(void) { if (c.end_in && !--c.end_in) longjmp(ended, 1); }

static uint32_t rd(const disk_env_t *e, uint32_t o)
{
	(void)e;
	may_end();
	tick();
	return o == R_CAP ? c.mqes : o == R_CAP + 4 ? c.stride : o == R_CC ? c.cc : o == R_CSTS ? c.csts : 0;
}

static void wr(const disk_env_t *e, uint32_t o, uint32_t x)
{
	(void)e;
	may_end();
	uint32_t step = 4u << c.stride, b = (o - R_BELLS) / step;
	if (o == R_CC) {
		if (x & ~c.cc & CC_EN) {
			if (c.csts & CSTS_RDY) BAD("woken before it was off");
			if (!c.dma) BAD("woken before it may reach memory");
			c.depth[0] = (c.aqa & 0xFFF) + 1; c.phase[0] = 1;
			c.csts = 0; c.wakes = 1;
			c.wake_ticks = rnd(500) ? (int)rnd(20) : (int)(READS * 2 + rnd(READS));
			c.not_ready = rnd(4) ? 0 : (int)rnd(9);
		} else if (c.cc & ~x & CC_EN) {
			c.csts = 0; c.wakes = 0; c.sq = c.cq = 0;
			memset(c.tail, 0, sizeof c.tail); memset(c.head, 0, sizeof c.head);
			memset(c.told, 0, sizeof c.told); memset(c.put, 0, sizeof c.put);
		}
		c.cc = x;
	} else if (o < R_BELLS) {
		if (c.cc & CC_EN) BAD("register %x written while it runs", o);
		if (o == R_AQA) c.aqa = x;
		uint64_t *a = o < R_ACQ ? &c.asq : &c.acq;
		if (o >= R_ASQ) *a = o & 4 ? (*a & 0xffffffffu) | (uint64_t)x << 32 : x;
	} else if ((o - R_BELLS) % step || b > 3 || !(c.csts & CSTS_RDY)) {
		if (!(c.csts & CSTS_CFS)) BAD("doorbell at %x", o);
	} else if (b & 1) c.told[b / 2] = x;
	else c.tail[b / 2] = x;
}

static long dma_on(void *k) { (void)k; if (c.csts & CSTS_RDY) BAD("let to memory while it runs"); c.dma = 1; return 0; }

static disk_ask_t ask = { .unit = 7, .pool_bus = POOL_BUS, .pool_len = POOL };
static disk_env_t env = { .ask = &ask, .pool_bus = POOL_BUS, .pool_len = POOL, .mem_len = sizeof mem, .mem = mem,
	.mem_bus = MEM_BUS, .reg_len = { NVMEQ_REGS_LEN }, .dma_on = dma_on };
static nvmeq_t drv;
static int up;
static unsigned long starts, asked;

/* As disk.c: a start until one goes well, and then the request again under a new number */
static int run(uint32_t op, uint64_t at, uint32_t bytes, const uint8_t *data, int sure)
{
	volatile int tries = 0;
	for (;;) {
		if (++tries > 3000) { BAD("op %u is never answered", op); exit(1); }
		if (!sure && !rnd(4)) c.end_in = 1 + (int)rnd(40);
		c.die = !sure && !rnd(9);
		if (setjmp(ended)) { up = 0; continue; }
		if (!up) {
			c.dma = 0;
			ask.seq = 0;
			starts++;
			if (nvmeq_start(&drv, &env)) continue;
			up = 1;
		}
		ask.seq = (uint32_t)++asked; ask.op = op; ask.sector = at / 512; ask.bytes = bytes;
		memset(pool, 0xEE, POOL);
		if (op == DISK_WRITE) memcpy(pool, data, bytes);
		int r = nvmeq_ask(&drv, ask.seq);
		for (int i = 0; !r && i < (int)READS * 4; i++) {
			tick();
			may_end();
			r = nvmeq_look(&drv, ask.seq);
			if ((c.csts & CSTS_CFS) && i > 200) break;      /* the clock of the kernel's half */
		}
		if (r == 1 || r == -EIO) { c.end_in = 0; return r; }
		if (r && r != -EPIPE) BAD("answer %d", r);
		up = 0;
	}
}

static void one(uint32_t shift, uint32_t mqes, uint32_t stride)
{
	static uint8_t data[POOL];
	memset(&c, 0, sizeof c);
	memset(cache, 0, DISK); memset(medium, 0, DISK); memset(model, 0, DISK);
	up = 0;
	c.shift = ask.shift = shift; c.mqes = mqes; c.stride = stride;
	for (int i = 0; i < 3000; i++) {
		uint32_t n = (1 + rnd(rnd(3) ? PAGE >> shift : POOL >> shift)) << shift;
		if (!rnd(3)) n = (n + 4095) & ~4095u;
		uint64_t at = (uint64_t)rnd((DISK - n) >> shift) << shift;
		int op = (int)rnd(5), refuse = !rnd(50);
		if (op == 4) {
			if (run(DISK_FLUSH, 0, 0, NULL, 0) != 1) BAD("flush refused");
			if (memcmp(medium, model, DISK)) BAD("a flush was answered, and something written before is not on the medium");
		} else if (op & 1) {
			for (uint32_t k = 0; k < n; k += 4) *(uint32_t *)(data + k) = rnd(~0u);
			if (run(DISK_WRITE, at, n, data, 0) != 1) BAD("write refused");
			memcpy(model + at, data, n);
		} else {
			if (refuse && up && !c.not_ready) {
				c.refuse = 1;
				if (run(DISK_READ, at, n, NULL, 1) != -EIO) BAD("a refusal is not told");
			}
			if (run(DISK_READ, at, n, NULL, 0) != 1) BAD("read refused");
			if (memcmp(pool, model + at, n)) BAD("read of %u at %llu: wrong data", n, (unsigned long long)at);
		}
	}
	if (memcmp(cache, model, DISK)) BAD("the disk does not hold what was written");
}

static void rules(void)
{
	memset(&c, 0, sizeof c);
	c.shift = ask.shift = 12; c.mqes = 63; c.cc = 0;
	if (nvmeq_start(&drv, &env)) BAD("no start");
	while (!nvmeq_ready(&drv)) tick();
	ask.seq = 5; ask.op = DISK_READ; ask.sector = 1; ask.bytes = 4096;
	if (nvmeq_ask(&drv, 5) != -EINVAL) BAD("a part of a block is asked for");
	ask.sector = 8;
	if (nvmeq_ask(&drv, 4) != -ESTALE || nvmeq_look(&drv, 5) != -ESTALE) BAD("it answers for a request it was not asked");
	nvmeq_identify(&drv, 1, 0);
	int r;
	while (!(r = nvmeq_identified(&drv))) tick();
	if (r != 1 || pool[0] != 0x41) BAD("identify");
	for (uint32_t l = 0; l < 4; l++) {
		if (nvmeq_start(&drv, &env)) BAD("no start");
		if ((nvmeq_run(&drv, &env, DOM_OP_LIE, l) == 0) != (l < 3)) BAD("lie %u", l);
		if (l == DISK_LIE_SILENT) for (int i = 0; i < 1000; i++) { tick(); if (nvmeq_ask(&drv, 5) == 1 || nvmeq_look(&drv, 5)) BAD("it is not silent"); }
		else if (l < 3 && (r = nvmeq_ask(&drv, 5), r == 0 || r == 1 || r == -EIO)) BAD("lie %u cannot be seen", l);
	}
	c.stride = 15;
	if (nvmeq_start(&drv, &env) != -EOPNOTSUPP) BAD("doorbells outside what is granted");
}

int main(void)
{
	for (uint32_t i = 0; i < 6; i++) one(i & 1 ? 12 : 9, i < 2 ? 63 : i < 4 ? 1 : 2047, i % 3);
	rules();
	printf("nvmeq: %lu requests asked, %lu starts\n", asked, starts);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
