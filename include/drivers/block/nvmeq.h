/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef DRIVERS_BLOCK_NVMEQ_H
#define DRIVERS_BLOCK_NVMEQ_H

#include <drivers/block/disk.h>

/* The memory it wants for its queues, and the most a request can have */
#define NVMEQ_MEM_ORDER  2
#define NVMEQ_POOL_ORDER 5
#define NVMEQ_SPIN_NS    200000ull      /* flash answers within this, and a sleep would cost as much again */
#define NVMEQ_REGS_LEN   0x2000u         /* the registers and the doorbells of two queue pairs; interrupt tables lie behind */

typedef struct {
	struct nvmeq_sqe          *sq;
	volatile struct nvmeq_cqe *cq;
	uint32_t bell;                  /* of the submission queue, its place in the registers; the other's is a stride on */
	uint16_t depth, tail, head;
	uint16_t phase;                 /* of the next answer */
	uint16_t cid;                   /* of the command given last */
	uint16_t untold;                /* answers taken that the controller was not told of */
} nvmeq_ring_t;

typedef struct {
	const disk_env_t *env;
	uint32_t          asked;        /* the request it is at, 0: none */
	uint32_t          sent;         /* the controller has it */
	uint32_t          lies;         /* for a test: its answers are none */
	uint32_t          deaf;         /* for a test: the controller never hears of a request */
	uint32_t          state;        /* how far the start is */
	uint32_t          stride;       /* bytes from one doorbell to the next */
	nvmeq_ring_t      admin, io;
} nvmeq_t;

/* Reset the controller and set it going. 0: it is on its way, which nvmeq_look
 * goes on with; -EAGAIN: the reset takes longer, call it again; or a negative errno. */
int  nvmeq_start(nvmeq_t *v, const disk_env_t *env);
/* 1: it takes requests; 0: not yet; -EPIPE: it must be started again */
int  nvmeq_ready(nvmeq_t *v);
/* Beside the contract, for whoever finds out what the disk is: 4096 bytes about the
 * controller (what 1) or a namespace (what 0) into the pool. Then until it is not 0:
 * 1 they are there, -EIO refused. No request may be under way. */
void nvmeq_identify(nvmeq_t *v, uint32_t what, uint32_t unit);
void nvmeq_power(nvmeq_t *v, uint32_t state);           /* Set Features; nvmeq_identified says when it is done */
int  nvmeq_identified(nvmeq_t *v);
/* Off, and it knows no address any more: 0, or -EAGAIN when it does not say so yet */
int  nvmeq_off(const disk_env_t *env);
int  nvmeq_ask(nvmeq_t *v, uint32_t seq);
int  nvmeq_look(nvmeq_t *v, uint32_t seq);
long nvmeq_run(void *v, const disk_env_t *env, uint32_t op, uint64_t arg);

#endif
