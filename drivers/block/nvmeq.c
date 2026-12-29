/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* An NVMe controller's queues (NVM Express base specification 1.4, 3.1, 4 to 7),
 * written to run in the kernel or outside it (drivers/block/disk.h): the admin
 * pair, one pair for requests, and one request at a time, looked at and not
 * waited for. drivers/block/nvme.c, which finds the disks, runs it too.
 *
 * A controller may take seconds to come out of a reset (CAP.TO), longer than a
 * start in a domain may last. So the start is steps, and every look takes the
 * next one that is due; a request asked meanwhile is given to it when it can. */
#include <drivers/block/nvmeq.h>
#include <kernel/errno.h>

/* controller registers */
#define R_CAP     0x00                   /* MQES 15:0, DSTRD 35:32, MPSMIN 51:48 */
#define R_CC      0x14
#define R_CSTS    0x1C
#define R_AQA     0x24
#define R_ASQ     0x28
#define R_ACQ     0x30
#define R_BELLS   0x1000

#define CC_EN     1u
#define CC_SIZES  (6u << 16 | 4u << 20)  /* 64 and 16 bytes an entry; memory pages of 4 KB */
#define CSTS_RDY  1u
#define CSTS_CFS  2u                     /* it cannot go on without a reset; a device that is gone reads all ones */
#define READS     100000                 /* looks at the status in one start */

#define ADM_CREATE_SQ 0x01
#define ADM_CREATE_CQ 0x05
#define ADM_IDENTIFY  0x06
#define ADM_FEATURES  0x09               /* Set Features */
#define FEATURE_POWER 0x02
#define NVM_FLUSH     0x00
#define NVM_WRITE     0x01
#define NVM_READ      0x02

#define STATUS_CODE   0x7FFu             /* and its type */
#define STATUS_DNR    0x4000u            /* asking again is of no use */
#define NS_NOT_READY  0x82u              /* the controller is up before the namespace is */

/* What is where in the memory for the queues, each on a page of its own */
#define PAGE       4096u
#define AT_ASQ     0
#define AT_ACQ     PAGE
#define AT_SQ      (2 * PAGE)
#define AT_CQ      (3 * PAGE)
#define AT_PAGES   (AT_CQ + PAGE / 4)    /* the addresses of the pool's pages from the second on */
#define AT_END     (4 * PAGE)
#define ADMIN_DEPTH 8
#define DEPTH      64                    /* a page of commands, a quarter of one of answers */
#define POOL_MAX   (((AT_END - AT_PAGES) / 8 + 1) * PAGE)

enum { OFF = 0, WAKING, MAKES_CQ, MAKES_SQ, READY };

struct nvmeq_sqe {
	uint32_t cdw0;                   /* opcode, and the command's number from bit 16 on */
	uint32_t nsid;
	uint64_t rsvd, mptr, prp1, prp2;
	uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
};
struct nvmeq_cqe {
	uint32_t dw0, dw1;
	uint16_t sq_head, sq_id, cid;
	uint16_t status;                 /* phase in bit 0 */
};

#ifndef HOST_TEST                        /* tests/host_nvmeq.c is the controller there */
static uint32_t rd(const disk_env_t *e, uint32_t o) { return *(volatile uint32_t *)(e->reg[DISK_REG_COMMON] + o); }
static void wr(const disk_env_t *e, uint32_t o, uint32_t x) { *(volatile uint32_t *)(e->reg[DISK_REG_COMMON] + o) = x; }
#endif
static void wr64(const disk_env_t *e, uint32_t o, uint64_t x) { wr(e, o, (uint32_t)x); wr(e, o + 4, (uint32_t)(x >> 32)); }

static void ring_set(nvmeq_t *v, nvmeq_ring_t *q, uint32_t nr, uint32_t sq, uint32_t cq, uint32_t depth)
{
	*q = (nvmeq_ring_t){ .sq = (struct nvmeq_sqe *)(v->env->mem + sq), .cq = (volatile struct nvmeq_cqe *)(v->env->mem + cq),
	                     .bell = R_BELLS + 2 * nr * v->stride, .depth = (uint16_t)depth, .phase = 1 };
}

static void give(nvmeq_t *v, nvmeq_ring_t *q, struct nvmeq_sqe c)
{
	c.cdw0 |= (uint32_t)++q->cid << 16;
	q->sq[q->tail] = c;
	if (++q->tail == q->depth) q->tail = 0;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (!v->deaf) wr(v->env, q->bell, q->tail);
}

/* The answer to the command given last: 0 none yet, 1 done, -EIO refused, -EAGAIN
 * to be given again. The controller is told only now and then how far the answers
 * are read: that is a register write, and it needs none while it has room. */
static int take(nvmeq_t *v, nvmeq_ring_t *q)
{
	for (;;) {
		volatile struct nvmeq_cqe *c = &q->cq[q->head];
		uint16_t st = __atomic_load_n(&c->status, __ATOMIC_ACQUIRE);
		if ((st & 1) != q->phase) return 0;
		uint16_t cid = c->cid;
		if (++q->head == q->depth) { q->head = 0; q->phase ^= 1; }
		if (++q->untold >= q->depth / 2) {
			q->untold = 0;
			wr(v->env, q->bell + v->stride, q->head);
		}
		if (cid != q->cid) continue;
		st >>= 1;
		if (!(st & STATUS_CODE)) return 1;
		return (st & (STATUS_CODE | STATUS_DNR)) == NS_NOT_READY ? -EAGAIN : -EIO;
	}
}

int nvmeq_off(const disk_env_t *e)
{
	uint32_t cc = rd(e, R_CC);
	/* one that is waking up may not be told to stop before it is awake; one that never is, is told */
	for (int i = 0; (cc & CC_EN) && !(rd(e, R_CSTS) & (CSTS_RDY | CSTS_CFS)) && i < READS; i++) ;
	if (cc & CC_EN) wr(e, R_CC, cc & ~CC_EN);
	for (int i = 0; rd(e, R_CSTS) & CSTS_RDY; i++)
		if (i == READS) return -EAGAIN;
	return 0;
}

int nvmeq_start(nvmeq_t *v, const disk_env_t *e)
{
	if (e->reg_len[DISK_REG_COMMON] < NVMEQ_REGS_LEN || e->mem_len < AT_END || e->pool_len > POOL_MAX) return -ENXIO;
	uint32_t cap = rd(e, R_CAP), high = rd(e, R_CAP + 4), depth = (cap & 0xFFFF) + 1;
	*v = (nvmeq_t){ .env = e, .stride = 4u << (high & 15) };
	if (R_BELLS + 4 * v->stride > NVMEQ_REGS_LEN || (high >> 16 & 15) || depth < 2) return -EOPNOTSUPP;
	int r = nvmeq_off(e);
	if (r) return r;
	for (uint32_t i = 0; i < AT_END / 8; i++) ((volatile uint64_t *)e->mem)[i] = 0;
	for (uint32_t i = 1; i < e->pool_len / PAGE; i++) ((uint64_t *)(e->mem + AT_PAGES))[i - 1] = e->pool_bus + (uint64_t)i * PAGE;
	ring_set(v, &v->admin, 0, AT_ASQ, AT_ACQ, ADMIN_DEPTH);
	ring_set(v, &v->io, 1, AT_SQ, AT_CQ, depth < DEPTH ? depth : DEPTH);
	wr(e, R_AQA, (ADMIN_DEPTH - 1) << 16 | (ADMIN_DEPTH - 1));
	wr64(e, R_ASQ, e->mem_bus + AT_ASQ);
	wr64(e, R_ACQ, e->mem_bus + AT_ACQ);
	if ((r = (int)e->dma_on(e->cookie))) return r;
	wr(e, R_CC, CC_SIZES | CC_EN);
	v->state = WAKING;
	for (int i = 0; i < READS && !r; i++) r = nvmeq_ready(v);
	return r < 0 ? r : 0;
}

int nvmeq_ready(nvmeq_t *v)
{
	const disk_env_t *e = v->env;
	uint32_t size = (uint32_t)(v->io.depth - 1) << 16 | 1;     /* and the queue's number */
	if (v->state == READY) return 1;
	if (v->state == OFF) return -EPIPE;
	if (v->state == WAKING) {
		uint32_t s = rd(e, R_CSTS);
		if (s & CSTS_CFS) return -EPIPE;
		if (!(s & CSTS_RDY)) return 0;
		give(v, &v->admin, (struct nvmeq_sqe){ .cdw0 = ADM_CREATE_CQ, .prp1 = e->mem_bus + AT_CQ, .cdw10 = size, .cdw11 = 1 });
		v->state = MAKES_CQ;
		return 0;
	}
	int r = take(v, &v->admin);
	if (r <= 0) return r ? -EPIPE : 0;
	if (v->state == MAKES_CQ) {
		give(v, &v->admin, (struct nvmeq_sqe){ .cdw0 = ADM_CREATE_SQ, .prp1 = e->mem_bus + AT_SQ, .cdw10 = size, .cdw11 = 1u << 16 | 1 });
		v->state = MAKES_SQ;
		return 0;
	}
	v->state = READY;
	return 1;
}

void nvmeq_identify(nvmeq_t *v, uint32_t what, uint32_t unit)
{
	give(v, &v->admin, (struct nvmeq_sqe){ .cdw0 = ADM_IDENTIFY, .nsid = unit, .prp1 = v->env->pool_bus, .cdw10 = what });
}

void nvmeq_power(nvmeq_t *v, uint32_t state)
{
	give(v, &v->admin, (struct nvmeq_sqe){ .cdw0 = ADM_FEATURES, .cdw10 = FEATURE_POWER, .cdw11 = state });
}

int nvmeq_identified(nvmeq_t *v)
{
	int r = take(v, &v->admin);
	return r == -EAGAIN ? -EIO : r;
}

/* The request in disk_ask_t to the controller */
static void send(nvmeq_t *v)
{
	const disk_env_t *e = v->env;
	uint32_t op = e->ask->op, bytes = e->ask->bytes, shift = e->ask->shift;
	uint64_t block = e->ask->sector >> (shift - 9);
	struct nvmeq_sqe c = { .cdw0 = op == DISK_FLUSH ? NVM_FLUSH : op == DISK_WRITE ? NVM_WRITE : NVM_READ, .nsid = e->ask->unit };
	if (op != DISK_FLUSH) {
		c.prp1 = e->pool_bus;
		c.prp2 = bytes > 2 * PAGE ? e->mem_bus + AT_PAGES : bytes > PAGE ? e->pool_bus + PAGE : 0;
		c.cdw10 = (uint32_t)block;
		c.cdw11 = (uint32_t)(block >> 32);
		c.cdw12 = (bytes >> shift) - 1;
	}
	v->sent = 1;
	give(v, &v->io, c);
}

int nvmeq_look(nvmeq_t *v, uint32_t seq)
{
	int r;
	if (v->lies) return v->lies == 1 ? 2 : -ESTALE;
	if (!seq || seq != v->asked) return -ESTALE;
	if (v->state != READY && (r = nvmeq_ready(v)) <= 0) return r;
	if (!v->sent) send(v);
	r = take(v, &v->io);
	if (r == -EAGAIN) return (int)(v->sent = 0);
	if (r) v->asked = 0;
	return r;
}

int nvmeq_ask(nvmeq_t *v, uint32_t seq)
{
	const volatile disk_ask_t *a = v->env->ask;
	if (v->lies) return nvmeq_look(v, seq);
	if (!seq || a->seq != seq) return -ESTALE;          /* it was meant for the driver before */
	uint32_t bytes = a->bytes, shift = a->shift;
	if (v->asked || shift < 9 || shift > 12 || bytes > v->env->pool_len) return -EINVAL;
	if (a->op != DISK_FLUSH && (!bytes || ((bytes | a->sector << 9) & ((1u << shift) - 1)))) return -EINVAL;
	v->asked = seq;
	v->sent = 0;
	return nvmeq_look(v, seq);
}

/* For a test of who reads it: disk.h, DISK_LIE_* */
static int nvmeq_lie(nvmeq_t *v, uint64_t which)
{
	switch (which) {
	case DISK_LIE_ANSWER: v->lies = 1; return 0;
	case DISK_LIE_SILENT: v->deaf = 1; return 0;
	case DISK_LIE_STALE:  v->lies = 2; return 0;
	}
	return -EINVAL;
}

long nvmeq_run(void *drv, const disk_env_t *env, uint32_t op, uint64_t arg)
{
	switch (op) {
	case DOM_OP_INIT:  return nvmeq_start(drv, env);
	case DISK_OP_ASK:  return nvmeq_ask(drv, (uint32_t)arg);
	case DISK_OP_LOOK: return nvmeq_look(drv, (uint32_t)arg);
	case DOM_OP_LIE:   return nvmeq_lie(drv, arg);
	}
	return -ENOSYS;
}
