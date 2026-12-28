/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef DRIVERS_BLOCK_DISK_H
#define DRIVERS_BLOCK_DISK_H

/* What a disk driver that may run on either side of the wall is given
 * (docs/DOMAINS.md), and all it uses: its device's registers, memory the device
 * may reach, and a page that says what is wanted. It calls nothing of the
 * kernel's, so the same source is built into the kernel and into a domain image.
 *
 * The block layer has one request at a time on its way to a disk, and that one
 * belongs to the kernel (drivers/block/disk.c), never to the driver. The driver
 * may end between any two of its instructions: the next one knows of no request,
 * says so (-ESTALE), and is asked for the same thing again under a new number. */

#ifdef HOST_TEST
#include <stdint.h>
#include <stddef.h>
#else
#include <uapi/types.h>
#include <uapi/domain.h>
#endif

enum { DISK_READ = 0, DISK_WRITE, DISK_FLUSH };

/* The kernel writes it, the driver only reads it */
typedef struct {
	uint32_t          seq;          /* this request's number, never 0 and never used again */
	uint32_t          op;           /* DISK_* */
	uint64_t          sector;       /* of 512 bytes, whatever the disk's own are */
	uint32_t          bytes;        /* in the pool, from its start on; 0 for a flush */
	/* the same for every request: what is in disk_env_t */
	uint32_t          notify_mul;
	uint64_t          pool_bus;
	uint32_t          pool_len;
	uint32_t          unit;         /* which of the disks behind the device, where there are several: NVMe's namespace */
	uint32_t          shift;        /* log2 of the disk's own block's bytes: a request is whole ones of them */
} disk_ask_t;

/* where the device's registers are, by what they are for; NVMe has them all in one place */
enum { DISK_REG_COMMON = 0, DISK_REG_NOTIFY, DISK_REG_DEVICE, DISK_REGS };

typedef struct disk_env {
	const volatile disk_ask_t *ask;
	uint64_t                   pool_bus;    /* the device's address for the data, which the driver itself has no way to */
	uint32_t                   pool_len;
	uint32_t                   mem_len;
	uint8_t                   *mem;         /* for the device's own rings */
	uint64_t                   mem_bus;
	volatile uint8_t          *reg[DISK_REGS];
	uint32_t                   reg_len[DISK_REGS];
	uint32_t                   notify_mul;  /* virtio: bytes between two queues' doorbells */
	/* the device is reset and knows no address of an earlier driver: let it reach memory */
	long                     (*dma_on)(void *cookie);
	void                      *cookie;
} disk_env_t;

/* A driver in a domain: what its grants are called, and its operations */
enum { DISK_TAG_ASK = 1, DISK_TAG_MEM, DISK_TAG_REG };   /* DISK_TAG_REG + DISK_REG_* */
#define DISK_OP_ASK   16         /* DOM_OP_FIRST: (seq), give the request in disk_ask_t to the device; then as DISK_OP_LOOK */
#define DISK_OP_LOOK  17         /* (seq): 0 the device is at it, 1 it is done, -EIO the device refused it, -ESTALE
                                  * this driver was not asked for it. Nothing else is an answer: it says
                                  * that the device must be started again */
/* DOM_OP_LIE, for a test of who reads it: an answer that is none from now on; the
 * device never hears of a request again; it was not asked, always. Any other: -EINVAL */
enum { DISK_LIE_ANSWER = 0, DISK_LIE_SILENT, DISK_LIE_STALE };

/* A driver, whose state is at drv: these operations and DOM_OP_INIT, which resets the
 * device and sets it going. The kernel and the image call the same one. */
typedef long disk_driver_t(void *drv, const disk_env_t *env, uint32_t op, uint64_t arg);

/* The next piece of a transfer of count sectors from lba on, for a disk whose blocks
 * are 1 << shift bytes: the bytes to ask for, whole blocks and at most max. The first
 * *skip sectors of them are not wanted, the *take after those are. */
static inline uint32_t disk_piece(uint64_t lba, uint64_t count, uint32_t shift, uint32_t max, uint32_t *skip, uint32_t *take)
{
	uint32_t per = 1u << (shift - 9);
	*skip = (uint32_t)lba & (per - 1);
	uint64_t want = *skip + count;
	if (want > max / 512) want = max / 512;
	*take = (uint32_t)want - *skip;
	return ((uint32_t)want + per - 1) / per * per * 512;
}

#endif
