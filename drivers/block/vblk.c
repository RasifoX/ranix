/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* virtio-blk through the modern PCI registers (virtio 1.2, 4.1.4 and 5.2),
 * written to run in the kernel or outside it (drivers/block/disk.h). One request
 * at a time, looked at and not waited for: whoever wants it does the waiting. */
#include <drivers/block/vblk.h>
#include <kernel/errno.h>

/* common configuration, byte offsets (4.1.4.3) */
#define C_DFSELECT   0x00
#define C_DF         0x04
#define C_GFSELECT   0x08
#define C_GF         0x0C
#define C_MSIX       0x10
#define C_STATUS     0x14
#define C_QSELECT    0x16
#define C_QSIZE      0x18
#define C_QMSIX      0x1A
#define C_QENABLE    0x1C
#define C_QNOTIFYOFF 0x1E
#define C_QDESC      0x20
#define C_QDRIVER    0x28
#define C_QDEVICE    0x30
#define C_END        0x38

#define S_ACK         1
#define S_DRIVER      2
#define S_DRIVER_OK   4
#define S_FEATURES_OK 8
#define S_FAILED      0x80
#define NO_VECTOR     0xFFFF
#define RESET_READS   1000000            /* the reset is over when the status reads 0 */

#define F_BLK_FLUSH   (1u << 9)
#define F_VERSION_1   1u                 /* bit 32: the low bit of the second word */

#define DESC_NEXT     1
#define DESC_WRITE    2                  /* the device writes this buffer */
#define AVAIL_NO_INTERRUPT 1

#define T_IN          0
#define T_OUT         1
#define T_FLUSH       4

/* What is where in the memory for the rings: at most QSIZE entries, and one
 * request's head and status */
#define QSIZE         8
#define AT_DESC       0
#define AT_AVAIL      128
#define AT_USED       192
#define AT_HEAD       320
#define AT_STATUS     384
#define AT_END        448

struct vblk_desc { uint64_t addr; uint32_t len; uint16_t flags, next; };
struct vblk_head { uint32_t type, prio; uint64_t sector; };

static uint16_t r16(const disk_env_t *e, int o) { return *(volatile uint16_t *)(e->reg[DISK_REG_COMMON] + o); }
static uint32_t r32(const disk_env_t *e, int o) { return *(volatile uint32_t *)(e->reg[DISK_REG_COMMON] + o); }
static uint8_t  r8(const disk_env_t *e, int o)  { return *(e->reg[DISK_REG_COMMON] + o); }
static void w8(const disk_env_t *e, int o, uint8_t x)   { *(e->reg[DISK_REG_COMMON] + o) = x; }
static void w16(const disk_env_t *e, int o, uint16_t x) { *(volatile uint16_t *)(e->reg[DISK_REG_COMMON] + o) = x; }
static void w32(const disk_env_t *e, int o, uint32_t x) { *(volatile uint32_t *)(e->reg[DISK_REG_COMMON] + o) = x; }
static void w64(const disk_env_t *e, int o, uint64_t x) { w32(e, o, (uint32_t)x); w32(e, o + 4, (uint32_t)(x >> 32)); }

/* The one queue: empty, and the device told where it is. 0 or a negative errno. */
static int queue_set(vblk_t *v)
{
	const disk_env_t *e = v->env;
	for (uint32_t i = 0; i < AT_END; i++) e->mem[i] = 0;
	w16(e, C_QSELECT, 0);
	uint32_t max = r16(e, C_QSIZE), bell = r16(e, C_QNOTIFYOFF) * e->notify_mul;
	v->size = QSIZE;
	while (v->size > max) v->size >>= 1;
	if (v->size < 4 || bell > e->reg_len[DISK_REG_NOTIFY] - 2) return -ENXIO;   /* a request takes three */
	v->doorbell = (volatile uint16_t *)(e->reg[DISK_REG_NOTIFY] + bell);
	*(volatile uint16_t *)(e->mem + AT_AVAIL) = AVAIL_NO_INTERRUPT;
	w16(e, C_QSIZE, (uint16_t)v->size);
	w16(e, C_QMSIX, NO_VECTOR);
	w64(e, C_QDESC, e->mem_bus + AT_DESC);
	w64(e, C_QDRIVER, e->mem_bus + AT_AVAIL);
	w64(e, C_QDEVICE, e->mem_bus + AT_USED);
	w16(e, C_QENABLE, 1);
	return 0;
}

int vblk_start(vblk_t *v, const disk_env_t *e)
{
	int r = -EOPNOTSUPP;
	if (e->reg_len[DISK_REG_COMMON] < C_END || e->reg_len[DISK_REG_NOTIFY] < 2 || e->mem_len < AT_END) return -ENXIO;
	*v = (vblk_t){ .env = e };
	w8(e, C_STATUS, 0);
	for (int i = 0; r8(e, C_STATUS); i++)
		if (i == RESET_READS) return -EIO;
	w8(e, C_STATUS, S_ACK);
	w8(e, C_STATUS, S_ACK | S_DRIVER);
	w32(e, C_DFSELECT, 0);
	v->flushes = r32(e, C_DF) & F_BLK_FLUSH;     /* a device that has none writes through */
	w32(e, C_DFSELECT, 1);
	uint32_t f1 = r32(e, C_DF) & F_VERSION_1;
	w32(e, C_GFSELECT, 0);
	w32(e, C_GF, v->flushes);
	w32(e, C_GFSELECT, 1);
	w32(e, C_GF, f1);
	w8(e, C_STATUS, S_ACK | S_DRIVER | S_FEATURES_OK);
	if (!f1 || !(r8(e, C_STATUS) & S_FEATURES_OK)) goto fail;
	w16(e, C_MSIX, NO_VECTOR);
	if ((r = queue_set(v)) || (r = (int)e->dma_on(e->cookie))) goto fail;
	w8(e, C_STATUS, S_ACK | S_DRIVER | S_FEATURES_OK | S_DRIVER_OK);
	return 0;
fail:
	w8(e, C_STATUS, S_FAILED);
	return r;
}

int vblk_look(vblk_t *v, uint32_t seq)
{
	const uint8_t *m = v->env->mem;
	if (v->lies) return v->lies == 1 ? 2 : -ESTALE;
	if (!seq || seq != v->asked) return -ESTALE;
	if (__atomic_load_n((volatile uint16_t *)(m + AT_USED + 2), __ATOMIC_ACQUIRE) == v->seen) return 0;
	uint32_t id = *(volatile uint32_t *)(m + AT_USED + 4 + 8 * (v->seen & (v->size - 1)));
	v->seen++;
	v->asked = 0;
	return id == 0 && *(volatile uint8_t *)(m + AT_STATUS) == 0 ? 1 : -EIO;
}

int vblk_ask(vblk_t *v, uint32_t seq)
{
	const disk_env_t *e = v->env;
	if (v->lies) return vblk_look(v, seq);
	uint32_t op = e->ask->op, bytes = e->ask->bytes, n = 1;
	if (!seq || e->ask->seq != seq) return -ESTALE;     /* it was meant for the driver before */
	if (v->asked || bytes > e->pool_len) return -EINVAL;
	if (op == DISK_FLUSH && !v->flushes) return -EIO;
	struct vblk_desc *d = (struct vblk_desc *)(e->mem + AT_DESC);
	*(struct vblk_head *)(e->mem + AT_HEAD) = (struct vblk_head){
		op == DISK_FLUSH ? T_FLUSH : op == DISK_WRITE ? T_OUT : T_IN, 0, e->ask->sector };
	*(volatile uint8_t *)(e->mem + AT_STATUS) = 0xFF;
	d[0] = (struct vblk_desc){ e->mem_bus + AT_HEAD, sizeof(struct vblk_head), DESC_NEXT, 1 };
	if (bytes) {
		d[1] = (struct vblk_desc){ e->pool_bus, bytes, (uint16_t)(DESC_NEXT | (op == DISK_READ ? DESC_WRITE : 0)), 2 };
		n = 2;
	}
	d[n] = (struct vblk_desc){ e->mem_bus + AT_STATUS, 1, DESC_WRITE, 0 };
	volatile uint16_t *avail = (volatile uint16_t *)(e->mem + AT_AVAIL);
	avail[2 + (v->given++ & (v->size - 1))] = 0;
	v->asked = seq;
	__atomic_store_n(&avail[1], v->given, __ATOMIC_RELEASE);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	*v->doorbell = v->zero;
	return vblk_look(v, seq);
}

static int vblk_lie(vblk_t *v, uint64_t which)
{
	switch (which) {
	case DISK_LIE_ANSWER: v->lies = 1; return 0;
	case DISK_LIE_SILENT: v->doorbell = &v->zero; return 0;    /* a doorbell nobody hears: only the clock tells */
	case DISK_LIE_STALE:  v->lies = 2; return 0;
	}
	return -EINVAL;
}

long vblk_run(void *drv, const disk_env_t *env, uint32_t op, uint64_t arg)
{
	switch (op) {
	case DOM_OP_INIT:  return vblk_start(drv, env);
	case DISK_OP_ASK:  return vblk_ask(drv, (uint32_t)arg);
	case DISK_OP_LOOK: return vblk_look(drv, (uint32_t)arg);
	case DOM_OP_LIE:   return vblk_lie(drv, arg);
	}
	return -ENOSYS;
}
