/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* virtio-net through the modern PCI registers (virtio 1.2, 4.1.4 and 5.1),
 * written to run in the kernel or outside it (drivers/net/nic.h): registers,
 * memory and a ring of packets come in, and nothing of the kernel is called.
 *
 * Packets stay where they are: a slot of the pool is one descriptor, the virtio
 * header in the room before a packet to send and in front of one received. The
 * device is told once for all the packets of a run, and not at all while it says
 * it is looking anyway. It interrupts for receive only, and not while a run is
 * on; what it has sent is collected at the next run.
 *
 * A driver starts where the one before it ended, wherever that was (take_over).
 * So the order in which a run writes things down matters: each line of it leaves
 * something the next driver can go on from. */
#include <drivers/net/vnet.h>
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
#define NO_SLOT       0xFFFF             /* rx_slot: the device named no buffer it had */

#define F_NET_MAC     (1u << 5)
#define F_VERSION_1   1u                 /* bit 32: the low bit of the second word */

#define DESC_WRITE    2                  /* the device writes this buffer */
#define AVAIL_NO_INTERRUPT 1
#define USED_NO_NOTIFY     1
#define HDR           12                 /* struct virtio_net_hdr with num_buffers, always there in virtio 1.x */
#define RESET_READS   1000000            /* the reset is over when the status reads 0 */

struct vnet_desc { uint64_t addr; uint32_t len; uint16_t flags, next; };

#ifndef HOST_TEST   /* tests/host_vnet.c puts a device of its own in place of these */
static uint16_t r16(const nic_env_t *e, int o) { return *(volatile uint16_t *)(e->reg[NIC_REG_COMMON] + o); }
static uint32_t r32(const nic_env_t *e, int o) { return *(volatile uint32_t *)(e->reg[NIC_REG_COMMON] + o); }
static uint8_t  r8(const nic_env_t *e, int o)  { return *(e->reg[NIC_REG_COMMON] + o); }
static void w8(const nic_env_t *e, int o, uint8_t x)   { *(e->reg[NIC_REG_COMMON] + o) = x; }
static void w16(const nic_env_t *e, int o, uint16_t x) { *(volatile uint16_t *)(e->reg[NIC_REG_COMMON] + o) = x; }
static void w32(const nic_env_t *e, int o, uint32_t x) { *(volatile uint32_t *)(e->reg[NIC_REG_COMMON] + o) = x; }
static void ring_bell(vnet_queue_t *q)                 { *q->doorbell = q->index; }
#endif
static void w64(const nic_env_t *e, int o, uint64_t x) { w32(e, o, (uint32_t)x); w32(e, o + 4, (uint32_t)(x >> 32)); }

static uint16_t used_idx(const vnet_queue_t *q)
{
	return __atomic_load_n((volatile uint16_t *)(q->used + 2), __ATOMIC_ACQUIRE);
}

/* buffers written to the available ring up to q->given: the device's */
static void publish(vnet_queue_t *q)
{
	if (q->avail[1] == (uint16_t)q->given) return;
	__atomic_store_n(&q->avail[1], (uint16_t)q->given, __ATOMIC_RELEASE);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);     /* the index before the look at whether it wants to be told */
	if (!(*(volatile uint16_t *)q->used & USED_NO_NOTIFY)) ring_bell(q);
}

static void give(vnet_queue_t *q, uint32_t id)
{
	q->avail[2 + (q->given++ & (q->size - 1))] = (uint16_t)id;
}

static void rx_give(vnet_t *v, uint32_t id)
{
	v->rx_given[id] = 1;
	give(&v->rx, id);
}

/* The next used entry of q: its descriptor and length; 0 when there is none */
static int take(vnet_queue_t *q, uint32_t *id, uint32_t *len)
{
	if (used_idx(q) == (uint16_t)q->seen) return 0;
	volatile uint32_t *e = (volatile uint32_t *)(q->used + 4 + 8 * (q->seen & (q->size - 1)));
	*id = e[0];
	*len = e[1];
	q->seen++;
	return 1;
}

/* Queue index of the device with n entries or fewer, its rings at *at in the
 * memory for them: the same place for every driver, so what is in it stays for
 * take_over to look at. 0 or a negative errno. */
static int queue_find(const nic_env_t *e, vnet_queue_t *q, uint16_t index, uint32_t n, uint32_t *at)
{
	w16(e, C_QSELECT, index);
	uint32_t max = r16(e, C_QSIZE);
	while (n > max) n >>= 1;
	uint32_t avail = 16 * n, used = (avail + 6 + 2 * n + 63) & ~63u, end = (used + 6 + 8 * n + 63) & ~63u;
	uint32_t bell = r16(e, C_QNOTIFYOFF) * e->notify_mul;
	if (!n || *at + end > e->mem_len || bell > e->reg_len[NIC_REG_NOTIFY] - 2) return -ENXIO;
	uint8_t *m = e->mem + *at;
	*q = (vnet_queue_t){ .size = n, .index = index, .bytes = end, .bus = e->mem_bus + *at,
	                     .desc = (struct vnet_desc *)m, .avail = (volatile uint16_t *)(m + avail), .used = m + used,
	                     .doorbell = (volatile uint16_t *)(e->reg[NIC_REG_NOTIFY] + bell) };
	*at += end;
	return 0;
}

/* Its rings empty, and the device told where they are and which MSI-X entry is
 * its interrupt. 0 or a negative errno. */
static int queue_set(const nic_env_t *e, vnet_queue_t *q, uint16_t vector)
{
	for (uint32_t i = 0; i < q->bytes; i++) ((uint8_t *)q->desc)[i] = 0;
	q->given = q->seen = 0;
	w16(e, C_QSELECT, q->index);
	w16(e, C_QSIZE, (uint16_t)q->size);
	w16(e, C_QMSIX, vector);
	if (r16(e, C_QMSIX) != vector) return -EIO;   /* it has no room for the vector */
	w64(e, C_QDESC, q->bus);
	w64(e, C_QDRIVER, q->bus + (uint64_t)((volatile uint8_t *)q->avail - (volatile uint8_t *)q->desc));
	w64(e, C_QDEVICE, q->bus + (uint64_t)(q->used - (volatile uint8_t *)q->desc));
	w16(e, C_QENABLE, 1);
	return 0;
}

/* What the device sent, off its ring and into tx_tail */
static void tx_collect(vnet_t *v)
{
	nic_ring_t *r = v->env->ring;
	vnet_queue_t *q = &v->tx;
	uint32_t id, len, tail = r->tx_tail;
	while (take(q, &id, &len)) {               /* only what is with the device can be done */
		if (id < q->size && ((id - tail) & (q->size - 1)) < v->tx_next - tail && !v->tx_done[id]) v->tx_done[id] = 1;
		else r->bad++;
	}
	while (tail != v->tx_next && v->tx_done[tail & (q->size - 1)]) v->tx_done[tail++ & (q->size - 1)] = 0;
	__atomic_store_n(&r->tx_tail, tail, __ATOMIC_RELEASE);
	__atomic_store_n(&r->tx_seen, q->seen, __ATOMIC_RELEASE);   /* in between, the next driver meets entries it takes for bad ones */
}

/* What the device received, off its ring and onto the kernel's: an entry there
 * for each one here, whatever it says. There is room for all it was given
 * buffers for; it may say more. */
static void rx_collect(vnet_t *v)
{
	nic_ring_t *r = v->env->ring;
	vnet_queue_t *q = &v->rx;
	uint32_t mask = v->env->nrx - 1, id, len, head = r->rx_head;
	while (head - r->rx_tail < v->env->nrx && take(q, &id, &len)) {
		int ours = id < q->size && v->rx_given[id], good = ours && len > HDR && len <= NIC_SLOT;
		if (ours) v->rx_given[id] = 0;
		if (!good) r->bad++;
		v->rx_slot[head & mask] = ours ? (uint16_t)id : NO_SLOT;
		r->rx[head & mask].slot = good ? (uint16_t)id : 0;
		r->rx[head & mask].off = HDR;
		r->rx[head & mask].len = good ? (uint16_t)(len - HDR) : 0;
		head++;
	}
	__atomic_store_n(&r->rx_head, head, __ATOMIC_RELEASE);
}

/* Go on from the driver before: the device is reset and changes its rings no
 * more, the kernel has taken what was on its own. What the device had received
 * goes there now, what it had sent is counted, and the rest is sent again. */
static void take_over(vnet_t *v)
{
	nic_ring_t *r = v->env->ring;
	uint32_t bad = r->bad;
	v->tx_next = r->tx_given;
	v->rx_back = r->rx_head;
	for (uint32_t i = 0; i < NIC_RING_MAX; i++) { v->tx_done[i] = 0; v->rx_given[i] = 1; }
	v->tx.seen = r->tx_seen;
	v->rx.seen = r->rx_head - r->rx_base;
	if (r->live && (uint16_t)(used_idx(&v->tx) - v->tx.seen) <= v->tx.size) tx_collect(v);
	if (r->live && (uint16_t)(used_idx(&v->rx) - v->rx.seen) <= v->rx.size) rx_collect(v);
	r->live = 0;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);     /* before anything of theirs is cleared (queue_set) */
	r->bad = bad;
	for (uint32_t i = r->tx_tail; i != v->tx_next; i++) { r->again++; r->again_bytes += r->tx_len[i & (v->env->ntx - 1)]; }
	for (uint32_t i = 0; i < NIC_RING_MAX; i++) v->tx_done[i] = 0;
	v->tx_next = r->tx_given = r->tx_tail;
}

int vnet_start(vnet_t *v, const nic_env_t *e)
{
	nic_ring_t *ring = e->ring;
	uint32_t at = 0;
	int r;
	if (e->reg_len[NIC_REG_COMMON] < C_END || e->reg_len[NIC_REG_DEVICE] < 6 || e->reg_len[NIC_REG_NOTIFY] < 2) return -ENXIO;
	w8(e, C_STATUS, 0);
	for (int i = 0; r8(e, C_STATUS); i++)
		if (i == RESET_READS) return -EIO;
	w8(e, C_STATUS, S_ACK);
	w8(e, C_STATUS, S_ACK | S_DRIVER);
	w32(e, C_DFSELECT, 0);
	uint32_t f0 = r32(e, C_DF) & F_NET_MAC;
	w32(e, C_DFSELECT, 1);
	uint32_t f1 = r32(e, C_DF) & F_VERSION_1;
	w32(e, C_GFSELECT, 0);
	w32(e, C_GF, f0);
	w32(e, C_GFSELECT, 1);
	w32(e, C_GF, f1);
	w8(e, C_STATUS, S_ACK | S_DRIVER | S_FEATURES_OK);
	r = -EOPNOTSUPP;
	if (!f1 || !(r8(e, C_STATUS) & S_FEATURES_OK)) goto fail;
	for (int i = 0; i < 6; i++) ring->mac[i] = f0 ? e->reg[NIC_REG_DEVICE][i] : (uint8_t)(i ? i : 2);

	v->env = e;
	w16(e, C_MSIX, NO_VECTOR);
	if ((r = queue_find(e, &v->rx, 0, e->nrx, &at)) || (r = queue_find(e, &v->tx, 1, e->ntx, &at))) goto fail;
	take_over(v);
	if ((r = queue_set(e, &v->rx, 0)) || (r = queue_set(e, &v->tx, NO_VECTOR))) goto fail;
	v->tx.avail[0] = AVAIL_NO_INTERRUPT;
	ring->tx_seen = 0;
	ring->rx_base = ring->rx_head;
	__atomic_store_n(&ring->live, 1, __ATOMIC_RELEASE);
	for (uint32_t i = 0; i < e->ntx; i++)      /* no offload asked for: the header is all zero, for every packet */
		for (int k = 1; k <= HDR; k++) e->pool[i * NIC_SLOT + NIC_TX_OFF - k] = 0;
	if ((r = (int)e->dma_on(e->cookie))) goto fail;
	for (uint32_t i = 0; i < v->rx.size; i++) {
		v->rx.desc[i] = (struct vnet_desc){ e->pool_bus + (uint64_t)(e->ntx + i) * NIC_SLOT, NIC_SLOT, DESC_WRITE, 0 };
		if (v->rx_given[i]) rx_give(v, i);     /* the others hold what take_over put on the kernel's ring */
	}
	w8(e, C_STATUS, S_ACK | S_DRIVER | S_FEATURES_OK | S_DRIVER_OK);
	publish(&v->rx);
	return 0;
fail:
	w8(e, C_STATUS, S_FAILED);
	return r;
}

static void run_tx(vnet_t *v)
{
	const nic_env_t *e = v->env;
	nic_ring_t *r = e->ring;
	vnet_queue_t *q = &v->tx;
	tx_collect(v);
	uint32_t tail = r->tx_tail, head = __atomic_load_n(&r->tx_head, __ATOMIC_ACQUIRE);
	while (v->tx_next != head && v->tx_next - tail < q->size) {
		uint32_t slot = v->tx_next & (e->ntx - 1), d = v->tx_next & (q->size - 1);
		uint32_t n = r->tx_len[slot];
		if (n > NIC_SLOT - NIC_TX_OFF) n = NIC_SLOT - NIC_TX_OFF;
		q->desc[d] = (struct vnet_desc){ e->pool_bus + (uint64_t)slot * NIC_SLOT + NIC_TX_OFF - HDR, HDR + n, 0, 0 };
		give(q, d);
		v->tx_next++;
	}
	r->tx_given = v->tx_next;                  /* before the device can have them */
	publish(q);
	r->note[0] = q->given;
	r->note[1] = q->seen;
}

static int run_rx(vnet_t *v)
{
	nic_ring_t *r = v->env->ring;
	vnet_queue_t *q = &v->rx;
	q->avail[0] = AVAIL_NO_INTERRUPT;
	rx_collect(v);
	uint32_t mask = v->env->nrx - 1, back = __atomic_load_n(&r->rx_tail, __ATOMIC_ACQUIRE);
	while (v->rx_back != back) {
		uint32_t id = v->rx_slot[v->rx_back++ & mask];
		if (id != NO_SLOT) rx_give(v, id);
	}
	publish(q);
	r->note[2] = q->given;
	r->note[3] = q->seen;
	q->avail[0] = 0;
	__atomic_thread_fence(__ATOMIC_SEQ_CST);     /* interrupts on before the last look */
	return used_idx(q) != (uint16_t)q->seen;
}

int vnet_run(vnet_t *v, uint32_t what)
{
	run_tx(v);
	return (what & NIC_RUN_RX) ? run_rx(v) : 0;
}

int vnet_lie(vnet_t *v, uint32_t which)
{
	nic_ring_t *r = v->env->ring;
	uint32_t i = r->rx_head & (v->env->nrx - 1);
	switch (which) {
	case 0: r->tx_tail = r->tx_head + 1; return 0;             /* more sent than was given */
	case 1: r->tx_tail -= v->env->ntx; return 0;               /* what was sent is not */
	case 2: r->rx_head += v->env->nrx + 1; return 0;           /* more received than there is room for */
	case 3: r->rx[i].slot = 0xffff; break;                     /* in no slot */
	case 4: r->rx[i].slot = 0; r->rx[i].off = NIC_SLOT - 8; break;   /* past the end of its slot */
	case 5: v->tx.doorbell = &v->tx.index; return 0;           /* no lie, but a doorbell nobody hears: only the clock tells */
	default: return -EINVAL;
	}
	r->rx[i].len = 60;
	r->rx_head++;
	return 0;
}
