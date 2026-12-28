/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/net/net.h>
#include <kernel/hal.h>
#include <kernel/fdt.h>
#include <kernel/mm/vm.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/pmm.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/irq.h>
#include <drivers/irqchip/irqchip.h>
#include <asm/mmu.h>
#include <kernel/lib/fwcheck.h>
#include <kernel/time.h>
#include <drivers/net/virtio_net.h>

#if defined(__x86_64__)
#include <kernel/pci.h>
#include <asm/io.h>
#include <kernel/init.h>
#endif

/*
 * virtio-net MMIO (legacy transport, spec 0.9/1.0 MMIO).
 * One device per MMIO node found in FDT with DeviceID=1.
 */

/* ── MMIO register offsets (32-bit each) ─────────────────── */
#define VNET_MAGIC       0x000
#define VNET_VERSION     0x004
#define VNET_DEVICE_ID   0x008
#define VNET_VENDOR_ID   0x00C
#define VNET_HOST_FEAT   0x010
#define VNET_HOST_SEL    0x014
#define VNET_GUEST_FEAT  0x020
#define VNET_GUEST_SEL   0x024
#define VNET_GUEST_PG_SZ 0x028
#define VNET_QUEUE_SEL   0x030
#define VNET_QUEUE_MAX   0x034
#define VNET_QUEUE_NUM   0x038
#define VNET_QUEUE_ALIGN 0x03C
#define VNET_QUEUE_PFN   0x040
#define VNET_QUEUE_NTFY  0x050
#define VNET_IRQ_STATUS  0x060
#define VNET_IRQ_ACK     0x064
#define VNET_STATUS      0x070
#define VNET_CONFIG      0x100

#define VNET_MAGIC_VAL   0x74726976u
#define VNET_DEV_NET     1

#define VIRTIO_STATUS_ACK     0x01
#define VIRTIO_STATUS_DRIVER  0x02
#define VIRTIO_STATUS_OK      0x04
#define VIRTIO_STATUS_FAILED  0x80

/* The features taken: what this driver acts on, nothing else. It used to take
 * the whole offer less a few bits, bit 30 with it, which QEMU offers to tell a
 * driver that does not choose: such a one gets a fixed old set without the event
 * index (virtio 1.x 2.7.7), and has to notify the device of every buffer.
 * Left out on purpose: GUEST_CSUM and the large receives (GUEST_TSO4/TSO6/ECN/
 * UFO), so the device hands over whole frames with complete checksums (5.1.6.4),
 * which the stack checks itself (ip_l4_csum_ok); and CTRL_VQ, without which the
 * device delivers every frame, the solicited-node multicast NDP needs too. */
#define VNET_F_MAC        (1u << 5)
#define VNET_F_MRG_RXBUF  (1u << 15)
#define VNET_F_ANY_LAYOUT (1u << 27)   /* header and frame in one descriptor */
#define VNET_F_EVENT_IDX  (1u << 29)

/* ── vring ───────────────────────────────────────────────── */
#define VNET_Q  64   /* buffers posted at most, power-of-two */

typedef struct {
    uint64_t addr;
    uint32_t len;
    uint16_t flags;
    uint16_t next;
} __attribute__((packed)) vring_desc_t;

typedef struct {
    uint16_t flags;
    uint16_t idx;
    uint16_t ring[];             /* the queue's size, as the device has it */
} __attribute__((packed)) vring_avail_t;

typedef struct {
    uint32_t id;
    uint32_t len;
} __attribute__((packed)) vring_used_elem_t;

typedef struct {
    uint16_t flags;
    uint16_t idx;
    vring_used_elem_t ring[];
} __attribute__((packed)) vring_used_t;

#define VRING_DESC_F_NEXT  1
#define VRING_DESC_F_WRITE 2
#define VRING_AVAIL_F_NO_INTERRUPT 1
#define VRING_USED_F_NO_NOTIFY     1

#if defined(__aarch64__)
#define vnet_mb()  __asm__ volatile("dsb sy" ::: "memory")
#define vnet_wmb() vnet_mb()
#else
#define vnet_mb()  smp_mb()                             /* a store, then a load of what the device wrote */
#define vnet_wmb() __asm__ volatile("" ::: "memory")   /* x86 keeps stores in order, and loads */
#endif

/* The device was never asked to filter (VIRTIO_NET_F_CTRL_RX is not taken): it hands
 * over whatever reaches it, which is what a bridge's port needs. */
static int vnet_promisc(netdev_t *dev, int on) { (void)dev; (void)on; return 0; }

/* The event index (virtio 1.x 2.7.7 and 2.7.10): past each ring lies the index
 * its reader wants to be told at. The driver's is behind the avail ring, for
 * interrupts; the device's behind the used ring, for notifies. Without the
 * feature a flag of the ring says never or always. */
static inline volatile uint16_t *vring_used_event(vring_avail_t *a, uint16_t qsz)
{
    return &a->ring[qsz];
}

static inline uint16_t vring_avail_event(const vring_used_t *u, uint16_t qsz)
{
    return *(const volatile uint16_t *)&u->ring[qsz];
}

static inline uint16_t vring_used_idx(const vring_used_t *u) { return ((const volatile vring_used_t *)u)->idx; }
static inline void vring_avail_store(vring_avail_t *a, uint16_t idx) { ((volatile vring_avail_t *)a)->idx = idx; }

/* going from old to new passes event: whoever waits for it is told */
static inline int vring_need_event(uint16_t event, uint16_t new, uint16_t old)
{
    return (uint16_t)(new - event - 1) < (uint16_t)(new - old);
}

/* Ask for an interrupt at the next used entry past last, or for none. */
static void vring_irq(vring_avail_t *a, uint16_t qsz, int event, uint16_t last, int on)
{
    if (event) *vring_used_event(a, qsz) = on ? last : (uint16_t)(last - 1);
    else       a->flags = on ? 0 : VRING_AVAIL_F_NO_INTERRUPT;
}

/* The avail index went from old to new and is stored: must the device be told? */
static int vring_need_notify(const vring_used_t *u, uint16_t qsz, int event, uint16_t new, uint16_t old)
{
    vnet_mb();
    return event ? vring_need_event(vring_avail_event(u, qsz), new, old)
                 : !(((const volatile vring_used_t *)u)->flags & VRING_USED_F_NO_NOTIFY);
}

/* ── virtio-net header (prepended to each packet) ────────── */
typedef struct {
    uint8_t  flags;
    uint8_t  gso_type;
    uint16_t hdr_len;
    uint16_t gso_size;
    uint16_t csum_start;
    uint16_t csum_offset;
    uint16_t num_buffers;
} __attribute__((packed)) virtio_net_hdr_t;

#define VNET_HDR_SZ      sizeof(virtio_net_hdr_t)   /* 12, with MRG_RXBUF */
#define VNET_HDR_SZ_OLD  10                          /* a legacy device without it */
#define VNET_BUF_SZ      (VNET_HDR_SZ + 1514)

/* ── transmit queue ──────────────────────────────────────────
 * One for both transports. Every packet has its own pair of descriptors, the
 * (empty) virtio header and the skb itself, which the device reads in place and
 * which is freed once the device is done with it. Any CPU sends, so the ring is
 * only touched under its lock. The device raises no interrupt for a finished
 * packet: the next send and the RX thread's poll collect them. */
#define VNET_TX_SPINS 100000   /* a full ring is waited on this long, then the packet is dropped */

typedef struct {
    spinlock_t     lock;
    vring_desc_t  *desc;
    vring_avail_t *avail;
    vring_used_t  *used;
    skb_t        **skb;    /* by slot: descriptors 2 * slot and the one after */
    uint16_t      *free;   /* slots not in use, a stack */
    uint16_t       qsz, slots, nfree, last;
    uint16_t       told;   /* the avail index the device was last told of */
    uint8_t        event;  /* VNET_F_EVENT_IDX was agreed */
    uint8_t        gone;   /* the device has another driver now: nothing more goes on the ring */
    void         (*notify)(void *card);   /* the transport's */
    void          *card;
} vnet_txq_t;

static const virtio_net_hdr_t vnet_tx_hdr;   /* no offload asked for: all zero */

/* the ring is set up (desc, avail, used, qsz): the rest; 0, -1 when it cannot be had */
static int vnet_txq_init(vnet_txq_t *q, void (*notify)(void *card), void *card)
{
    q->lock = (spinlock_t)SPINLOCK_INIT;
    q->notify = notify;
    q->card = card;
    q->slots = q->qsz / 2;
    q->last = q->told = 0;
    q->skb = q->slots ? kmalloc(q->slots * (sizeof(*q->skb) + sizeof(*q->free))) : NULL;
    if (!q->skb) return -1;
    q->free = (uint16_t *)(q->skb + q->slots);
    for (uint16_t i = 0; i < q->slots; i++) { q->skb[i] = NULL; q->free[i] = i; }
    q->nfree = q->slots;
    vring_irq(q->avail, q->qsz, q->event, q->last, 0);
    return 0;
}

/* under q->lock: what the device has sent, as a list. An entry that names no
 * packet of ours is passed over. */
static skb_t *vnet_txq_done(vnet_txq_t *q)
{
    skb_t *done = NULL;
    uint16_t end = vring_used_idx(q->used);
    if (end == q->last) return NULL;
    vnet_mb();   /* the entries after the index that covers them */
    for (; q->last != end; q->last++) {
        uint32_t id = q->used->ring[q->last % q->qsz].id, slot = id / 2;
        if ((id & 1) || slot >= q->slots || !q->skb[slot]) continue;
        q->skb[slot]->next = done;
        done = q->skb[slot];
        q->skb[slot] = NULL;
        q->free[q->nfree++] = (uint16_t)slot;
    }
    vring_irq(q->avail, q->qsz, q->event, q->last, 0);
    return done;
}

static void vnet_free_list(skb_t *s)
{
    while (s) { skb_t *n = s->next; skb_free(s); s = n; }
}

static void vnet_txq_reap(vnet_txq_t *q)
{
    uint64_t f = spin_lock_irq(&q->lock);
    skb_t *done = vnet_txq_done(q);
    spin_unlock_irq(&q->lock, f);
    vnet_free_list(done);
}

/* under q->lock: are there frames on the ring the device was not told of, and must it
 * be? Not when it is at work on the ring and will see them. Whoever gets a 1 notifies
 * it, for everybody's frames up to here: a notify leaves the guest, 8 to 24 us on a
 * nested host. */
static int vnet_txq_untold(vnet_txq_t *q)
{
    uint16_t now = q->avail->idx, old = q->told;
    q->told = now;
    return now != old && vring_need_notify(q->used, q->qsz, q->event, now, old);
}

static void vnet_txq_tell(vnet_txq_t *q)
{
    uint64_t f = spin_lock_irq(&q->lock);
    int notify = vnet_txq_untold(q);
    spin_unlock_irq(&q->lock, f);
    if (notify) q->notify(q->card);
}

#define VNET_GONE 2
/* skb goes on the ring with a hdr-byte header before it, and the device is told
 * unless vnet_txq_tell is to come. 0, or -1 when it was dropped. VNET_GONE: the
 * device has another driver, and skb is still the caller's. */
static int vnet_txq_put(vnet_txq_t *q, skb_t *skb, uint32_t hdr)
{
    if (skb->len + VNET_HDR_SZ > VNET_BUF_SZ) { skb_free(skb); return -1; }
    int hold = net_tx_hold();
    for (int i = 0; i < VNET_TX_SPINS; i++) {
        uint64_t f = spin_lock_irq(&q->lock);
        if (q->gone) { spin_unlock_irq(&q->lock, f); return VNET_GONE; }
        skb_t *done = vnet_txq_done(q);
        int room = q->nfree > 0;
        if (room) {
            uint16_t slot = q->free[--q->nfree], d = (uint16_t)(2 * slot);
            q->skb[slot] = skb;
            q->desc[d] = (vring_desc_t){ VIRT_TO_PHYS((uint64_t)&vnet_tx_hdr), hdr, VRING_DESC_F_NEXT, (uint16_t)(d + 1) };
            q->desc[d + 1] = (vring_desc_t){ VIRT_TO_PHYS((uint64_t)skb->data), skb->len, 0, 0 };
            uint16_t was = q->avail->idx;
            q->avail->ring[was % q->qsz] = d;
            vnet_wmb();
            vring_avail_store(q->avail, (uint16_t)(was + 1));
        }
        int notify = (!hold || !room) && vnet_txq_untold(q);   /* to wait for room is to wait for the device */
        spin_unlock_irq(&q->lock, f);
        if (notify) q->notify(q->card);
        vnet_free_list(done);
        if (room) return 0;
        cpu_relax();
    }
    skb_free(skb);
    return -1;
}

/* ── receive queue ───────────────────────────────────────────
 * One for both transports: only the RX thread's poll (net_poll_run's single
 * runner) touches it once the device runs. */
typedef struct {
    vring_desc_t  *desc;
    vring_avail_t *avail;
    vring_used_t  *used;
    uint8_t      (*bufs)[VNET_BUF_SZ];
    uint16_t       qsz;     /* entries of the ring */
    uint16_t       nbuf;    /* buffers posted, at most qsz */
    uint16_t       last;    /* used entries taken */
    uint16_t       hdr;     /* bytes of virtio header before each frame */
    uint8_t        event;   /* VNET_F_EVENT_IDX was agreed */
} vnet_rxq_t;

/* A finished RX buffer as the device reports it (used ring id and length):
 * taken only when it names one of the nbuf buffers posted and fits it
 * (kernel/lib/fwcheck.c), its packet after the hdr-byte header. 1 when the
 * buffer goes back on the ring; 0 for an entry naming none of ours, which is
 * dropped and said once. Both transports take their buffers here. */
static int vnet_rx_take(netdev_t *dev, vnet_rxq_t *q, uint32_t id, uint32_t len)
{
    static int said;
    uint32_t hdr = q->hdr;
    if (!fw_vring_used_ok(id, len, q->nbuf, VNET_BUF_SZ)) {
        if (!said++) kprintf(KERN_WARN "%s: device returned buffer %u of %u bytes, not one posted: dropped\n",
                             dev->name, id, len);
        netdev_rx_drop(dev);
        return 0;
    }
    if (len <= hdr) return 1;
    uint32_t pkt_len = len - hdr;
    if (pkt_len > SKB_DATA_MAX) pkt_len = SKB_DATA_MAX;
    skb_t *skb = skb_alloc();
    if (!skb) { netdev_rx_drop(dev); return 1; }
    memcpy(skb->data, q->bufs[id] + hdr, pkt_len);
    skb->len = (uint16_t)pkt_len;
    netdev_rx_enqueue(dev, skb);
    return 1;
}

/* Every buffer to the device, before it is told to run. */
static void vnet_rxq_fill(vnet_rxq_t *q)
{
    for (uint16_t i = 0; i < q->nbuf; i++) {
        q->desc[i] = (vring_desc_t){ VIRT_TO_PHYS((uint64_t)q->bufs[i]), VNET_BUF_SZ, VRING_DESC_F_WRITE, 0 };
        q->avail->ring[i] = i;
    }
    vring_irq(q->avail, q->qsz, q->event, q->last, 1);
    vnet_wmb();
    q->avail->idx = q->nbuf;
    vnet_mb();
}

/* Take what has arrived by now and give the buffers back in one go: 1 when the
 * device waits to hear of them (it does only when it had run out). Frames that
 * arrive meanwhile are the next round's, asked for here, so no interrupt is
 * needed until a round finds nothing: then the device is asked for one at the
 * next frame. */
static int vnet_rxq_drain(netdev_t *dev, vnet_rxq_t *q)
{
    uint16_t end = vring_used_idx(q->used), was = q->avail->idx, now = was;
    if (q->last == end) {
        vring_irq(q->avail, q->qsz, q->event, q->last, 1);
        vnet_mb();
        if (vring_used_idx(q->used) != q->last) net_rx_wake();   /* one came in between */
        return 0;
    }
    vnet_mb();   /* the entries after the index that covers them */
    for (; q->last != end; q->last++) {
        vring_used_elem_t *u = &q->used->ring[q->last % q->qsz];
        uint32_t id = u->id;
        if (vnet_rx_take(dev, q, id, u->len)) q->avail->ring[now++ % q->qsz] = (uint16_t)id;
    }
    if (!q->event) vring_irq(q->avail, q->qsz, 0, q->last, 0);   /* the index passed by asks for no more by itself */
    net_rx_wake();
    if (now == was) return 0;
    vnet_wmb();
    vring_avail_store(q->avail, now);
    return vring_need_notify(q->used, q->qsz, q->event, now, was);
}

#ifndef __x86_64__

typedef struct {
    volatile uint32_t *regs;
    uint8_t        rx_bufs[VNET_Q][VNET_BUF_SZ];
    vnet_rxq_t     rx;
    vnet_txq_t     tx;
    uint32_t       irq;
    irq_action_t   act;
    netdev_t       dev;
} vnet_priv_t;

/* ── register accessors ──────────────────────────────────── */

static inline uint32_t vr(vnet_priv_t *p, uint32_t off)
{
    return p->regs[off / 4];
}
static inline void vw(vnet_priv_t *p, uint32_t off, uint32_t val)
{
    p->regs[off / 4] = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

/* ── vring layout helpers ────────────────────────────────── */

/* Queue qidx with the most entries both sides take (at most VNET_Q, a power
 * of two the device allows): its size, or 0 when it cannot be had. */
static uint16_t setup_queue(vnet_priv_t *p, int qidx,
                            vring_desc_t **desc_out,
                            vring_avail_t **avail_out,
                            vring_used_t **used_out)
{
    vw(p, VNET_QUEUE_SEL, (uint32_t)qidx);
    uint32_t max = vr(p, VNET_QUEUE_MAX), qsz = VNET_Q;
    while (qsz > max) qsz >>= 1;
    uint32_t used_off, sz = fw_vring_bytes(qsz, 4096, &used_off);
    if (!sz) { kprintf(KERN_ERR "virtio_net: queue %d: device allows %u entries\n", qidx, max); return 0; }

    /* allocate contiguous pages for vring */
    uint32_t pages = (sz + 4095) / 4096;
    int ord = 0; while ((1u << ord) < pages) ord++;
    void *phys = buddy_alloc(ord);
    if (!phys) { kprintf(KERN_ERR "virtio_net: out of memory for queue %d\n", qidx); return 0; }
    void *virt = (void *)PHYS_TO_VIRT(phys);
    memset(virt, 0, (size_t)pages * 4096);

    *desc_out  = (vring_desc_t *)virt;
    *avail_out = (vring_avail_t *)((uint8_t *)virt + qsz * sizeof(vring_desc_t));
    *used_out  = (vring_used_t *)((uint8_t *)virt + used_off);

    vw(p, VNET_QUEUE_NUM,   qsz);
    vw(p, VNET_QUEUE_ALIGN, 4096);
    vw(p, VNET_QUEUE_PFN,   (uint32_t)((uint64_t)phys / 4096));
    return (uint16_t)qsz;
}

/* ── TX ──────────────────────────────────────────────────── */

static void vnet_tx_notify(void *card) { vw(card, VNET_QUEUE_NTFY, 1); }   /* TX queue (index 1) */

static int vnet_tx(netdev_t *dev, skb_t *skb)
{
    vnet_priv_t *p = (vnet_priv_t *)dev->priv;
    return vnet_txq_put(&p->tx, skb, p->rx.hdr);
}

static void vnet_tx_tell(netdev_t *dev) { vnet_txq_tell(&((vnet_priv_t *)dev->priv)->tx); }

/* ── RX poll ─────────────────────────────────────────────── */

static void vnet_poll(netdev_t *dev)
{
    vnet_priv_t *p = (vnet_priv_t *)dev->priv;
    if (!p) return;
    vnet_txq_reap(&p->tx);
    if (vnet_rxq_drain(dev, &p->rx)) vw(p, VNET_QUEUE_NTFY, 0);
}

/* ── RX interrupt ────────────────────────────────────────── */

/* Top half: ack the device and hand off to the RX softirq thread, which drains
 * the ring via vnet_poll (serialised by net_poll's single-runner guard — running
 * the drain here too would race it on the ring). */
static void vnet_irq_handler(void *arg)
{
    vnet_priv_t *p = arg;
    vw(p, VNET_IRQ_ACK, vr(p, VNET_IRQ_STATUS));
    net_rx_wake();
}

/* ── probe ───────────────────────────────────────────────── */

static int virtio_net_setup(volatile uint32_t *regs, uint32_t irq)
{
    int order = 0;
    while ((4096u << order) < sizeof(vnet_priv_t)) order++;
    void *mem = buddy_alloc(order);            /* its RX buffers are the device's to write: contiguous */
    if (!mem) return -1;
    vnet_priv_t *p = (vnet_priv_t *)PHYS_TO_VIRT((uint64_t)mem);
    memset(p, 0, sizeof(*p));
    netdev_t *dev = &p->dev;
    p->regs = regs;
    p->irq  = irq;

    /* reset */
    vw(p, VNET_STATUS, 0);
    vw(p, VNET_STATUS, VIRTIO_STATUS_ACK);
    vw(p, VNET_STATUS, VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER);

    vw(p, VNET_HOST_SEL, 0);
    uint32_t feat = vr(p, VNET_HOST_FEAT) & (VNET_F_MAC | VNET_F_MRG_RXBUF | VNET_F_ANY_LAYOUT | VNET_F_EVENT_IDX);
    vw(p, VNET_GUEST_SEL, 0);
    vw(p, VNET_GUEST_FEAT, feat);
    vw(p, VNET_GUEST_PG_SZ, 4096);
    p->rx.event = p->tx.event = (feat & VNET_F_EVENT_IDX) != 0;
    p->rx.hdr   = (feat & VNET_F_MRG_RXBUF) ? VNET_HDR_SZ : VNET_HDR_SZ_OLD;

    /* setup queues */
    p->rx.qsz = setup_queue(p, 0, &p->rx.desc, &p->rx.avail, &p->rx.used);
    p->tx.qsz = setup_queue(p, 1, &p->tx.desc, &p->tx.avail, &p->tx.used);
    if (!p->rx.qsz || !p->tx.qsz || vnet_txq_init(&p->tx, vnet_tx_notify, p)) {
        vw(p, VNET_STATUS, VIRTIO_STATUS_FAILED);
        buddy_free((uint64_t)mem, order);
        return -1;
    }
    p->rx.nbuf = p->rx.qsz;
    p->rx.bufs = p->rx_bufs;

    /* driver OK */
    vw(p, VNET_STATUS, VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_OK);

    /* read MAC from Config */
    volatile uint8_t *cfg = (volatile uint8_t *)(regs) + VNET_CONFIG;
    for (int i = 0; i < 6; i++) dev->mac[i] = cfg[i];

    vnet_rxq_fill(&p->rx);
    vw(p, VNET_QUEUE_NTFY, 0);

    /* register netdev */
    netdev_alloc_name(dev, "eth");
    dev->tx   = vnet_tx;
    dev->tx_tell = vnet_tx_tell;
    dev->promisc = vnet_promisc;
    dev->poll = vnet_poll;   /* also the IRQ fallback: net_rx polls every ~10ms */
    dev->priv = p;
    dev->rx_lock = (spinlock_t)SPINLOCK_INIT;
    net_register(dev);

    if (irq) {
        p->act = (irq_action_t){ .fn = vnet_irq_handler, .arg = p, .name = "virtio-net" };
        irq_register_shared(irq, &p->act);
        irqchip_enable_irq(irq);
    }
    return 0;
}

/* QEMU virt: virtio_mmio @ 0x0a000000 + 0x200*n → GIC SPI 16+n → INTID 48+n. */
#define VNET_MMIO_BASE  0x0a000000UL
#define VNET_MMIO_IRQ0  48

static void probe_mmio(uint64_t phys, uint64_t size, void *ud)
{
    int *found = ud;
    (void)size;

    volatile uint32_t *r = (volatile uint32_t *)ioremap(
        phys, 0x200, VM_READ | VM_WRITE | VM_NOCACHE | VM_DEVICE);
    if (!r) return;

    __asm__ volatile("dsb sy" ::: "memory");
    uint32_t magic = r[VNET_MAGIC / 4];
    uint32_t devid = r[VNET_DEVICE_ID / 4];

    if (magic != VNET_MAGIC_VAL) return;
    if (devid != VNET_DEV_NET) return;

    uint32_t irq = 0;
    if (phys >= VNET_MMIO_BASE && phys < VNET_MMIO_BASE + 0x200 * 32 &&
        ((phys - VNET_MMIO_BASE) % 0x200) == 0)
        irq = VNET_MMIO_IRQ0 + (uint32_t)((phys - VNET_MMIO_BASE) / 0x200);

    kprintf(KERN_INFO "virtio_net: found at 0x%llx irq=%u\n", phys, irq);
    if (virtio_net_setup(r, irq) == 0) (*found)++;
}

void virtio_net_init(void)
{
    int found = 0;
    fdt_foreach_node("virtio_mmio", probe_mmio, &found);
    if (!found)
        kprintf(KERN_DEBUG "virtio_net: no device found\n");
}

#endif /* !__x86_64__ */

/* ── PCI (legacy) init for x86_64 ───────────────────────── */
#if defined(__x86_64__)

/* virtio legacy PCI I/O register offsets */
#define VIO_DEV_FEATURES  0x00
#define VIO_DRV_FEATURES  0x04
#define VIO_QUEUE_ADDR    0x08
#define VIO_QUEUE_SIZE    0x0C
#define VIO_QUEUE_SEL     0x0E
#define VIO_QUEUE_NOTIFY  0x10
#define VIO_STATUS        0x12
#define VIO_ISR           0x13
#define VIO_NET_MAC       0x14   /* 6 bytes, device-specific region; 4 on once MSI-X is on, for: */
#define VIO_MSIX_CONFIG   0x14   /* MSI-X entry for configuration changes */
#define VIO_MSIX_QUEUE    0x16   /* and for the selected queue */
#define VIO_MSIX_NONE     0xFFFF
#define VNET_MSIX_RX      0      /* the entry the receive queue sends */

#define VNET_Q_PCI  64

/* One virtio-net PCI function: its queues (VNET_Q_PCI receive buffers), its netdev. */
typedef struct {
    uint16_t       iobase;
    int            msix;     /* the receive queue's vector; -1: the shared line */
    uint32_t       irq;
    vnet_rxq_t     rx;
    vnet_txq_t     tx;
    irq_action_t   act;
    netdev_t       dev;
} vnet_pci_priv_t;

static void vnet_pci_tx_notify(void *card)
{
    outw((uint16_t)(((vnet_pci_priv_t *)card)->iobase + VIO_QUEUE_NOTIFY), 1);
}

static int vnet_pci_tx(netdev_t *dev, skb_t *skb)
{
    vnet_pci_priv_t *p = (vnet_pci_priv_t *)dev->priv;
    int r = vnet_txq_put(&p->tx, skb, p->rx.hdr);
    return r == VNET_GONE ? dev->tx(dev, skb) : r;   /* the driver that has the device now */
}

static void vnet_pci_tx_tell(netdev_t *dev) { vnet_txq_tell(&((vnet_pci_priv_t *)dev->priv)->tx); }

static void vnet_pci_poll(netdev_t *dev)
{
    vnet_pci_priv_t *p = (vnet_pci_priv_t *)dev->priv;
    if (!p) return;
    vnet_txq_reap(&p->tx);
    if (vnet_rxq_drain(dev, &p->rx)) outw((uint16_t)(p->iobase + VIO_QUEUE_NOTIFY), 0);
}

/* Top half: reading the ISR acks/clears the line; the drain runs in the RX
 * softirq thread (vnet_pci_poll via net_poll's single-runner guard). Several
 * devices may share the line; zero in the ISR says it was not this one. */
static void vnet_pci_irq_handler(void *arg)
{
    vnet_pci_priv_t *p = arg;
    if (inb((uint16_t)(p->iobase + VIO_ISR))) net_rx_wake();
}

/* The receive queue gets a message of its own (virtio 1.x 4.1.5.1) instead of
 * the shared line, whose every interrupt costs a read of the ISR and the
 * interrupt controller's acknowledgement, all of them exits to the host. Before
 * the device runs: the vector, or -1 when it is left to the line. */
static int vnet_pci_msix(vnet_pci_priv_t *p, uint8_t bus, uint8_t devn, uint8_t fn)
{
    int vec = pci_msix_attach(bus, devn, fn, VNET_MSIX_RX, net_rx_wake, "virtio-net");
    if (vec < 0) return -1;
    outw((uint16_t)(p->iobase + VIO_MSIX_CONFIG), VIO_MSIX_NONE);
    outw((uint16_t)(p->iobase + VIO_QUEUE_SEL), 1);
    outw((uint16_t)(p->iobase + VIO_MSIX_QUEUE), VIO_MSIX_NONE);
    outw((uint16_t)(p->iobase + VIO_QUEUE_SEL), 0);
    outw((uint16_t)(p->iobase + VIO_MSIX_QUEUE), VNET_MSIX_RX);
    if (inw((uint16_t)(p->iobase + VIO_MSIX_QUEUE)) == VNET_MSIX_RX) return vec;
    pci_msix_detach(bus, devn, fn, vec);   /* the device had no room for it */
    return -1;
}

/* Legacy PCI: QUEUE_SIZE is read-only, the driver takes the device's size.
 * The ring is allocated for that size (fw_vring_bytes), as Linux does; 0 when
 * the device's size is not one a split ring can have or no memory. */
static uint16_t setup_pci_queue(uint16_t iobase, int qidx,
                                 vring_desc_t **desc_out,
                                 vring_avail_t **avail_out,
                                 vring_used_t  **used_out)
{
    outw((uint16_t)(iobase + VIO_QUEUE_SEL), (uint16_t)qidx);
    uint16_t qsz = inw((uint16_t)(iobase + VIO_QUEUE_SIZE));
    uint32_t used_off, bytes = fw_vring_bytes(qsz, 4096, &used_off);
    if (!bytes) {
        kprintf(KERN_ERR "virtio_net: queue %d: device size %u is not a ring size\n", qidx, qsz);
        return 0;
    }
    int order = 0;
    while ((4096u << order) < bytes) order++;
    void *phys = buddy_alloc(order);
    if (!phys) { kprintf(KERN_ERR "virtio_net: out of memory for queue %d\n", qidx); return 0; }
    uint8_t *vring_buf = (uint8_t *)PHYS_TO_VIRT((uint64_t)phys);
    memset(vring_buf, 0, 4096u << order);

    /* virtio legacy PCI layout (4096-byte page aligned):
     *   desc  at offset 0
     *   avail right after desc
     *   used  at next 4096-aligned offset after avail         */
    *desc_out  = (vring_desc_t  *)(vring_buf);
    *avail_out = (vring_avail_t *)(vring_buf + (uint32_t)qsz * sizeof(vring_desc_t));
    *used_out  = (vring_used_t  *)(vring_buf + used_off);

    outl((uint16_t)(iobase + VIO_QUEUE_ADDR), (uint32_t)((uint64_t)phys / 4096));
    return qsz;
}

/* Bring up one virtio-net function. */
static int vnet_pci_probe(const pci_fn_t *pf)
{
    uint8_t bus = pf->bus, devn = pf->dev, fn = pf->fn;
    vnet_pci_priv_t *p = kmalloc(sizeof(*p));
    if (!p) return -1;
    memset(p, 0, sizeof(*p));
    int order = 0;
    while ((4096u << order) < VNET_Q_PCI * VNET_BUF_SZ) order++;
    void *bufs = buddy_alloc(order);
    if (!bufs) { kfree(p); return -1; }
    p->rx.bufs = (uint8_t (*)[VNET_BUF_SZ])PHYS_TO_VIRT((uint64_t)bufs);

    uint16_t cmd = pci_read16(bus, devn, fn, PCI_COMMAND);
    pci_write16(bus, devn, fn, PCI_COMMAND, cmd | PCI_CMD_IO | PCI_CMD_MASTER);

    uint32_t bar0 = pci_read32(bus, devn, fn, PCI_BAR0);
    uint16_t iobase = (uint16_t)(bar0 & 0xFFFC);

    outb((uint16_t)(iobase + VIO_STATUS), 0);
    outb((uint16_t)(iobase + VIO_STATUS), VIRTIO_STATUS_ACK);
    outb((uint16_t)(iobase + VIO_STATUS), VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER);

    /* no MRG_RXBUF: a frame fits one buffer, and the header stays at 10 bytes */
    uint32_t feat = inl((uint16_t)(iobase + VIO_DEV_FEATURES)) & (VNET_F_MAC | VNET_F_ANY_LAYOUT | VNET_F_EVENT_IDX);
    outl((uint16_t)(iobase + VIO_DRV_FEATURES), feat);

    netdev_t *dev = &p->dev;
    p->iobase = iobase;
    p->rx.event = p->tx.event = (feat & VNET_F_EVENT_IDX) != 0;
    p->rx.hdr = VNET_HDR_SZ_OLD;
    p->rx.qsz = setup_pci_queue(iobase, 0, &p->rx.desc, &p->rx.avail, &p->rx.used);
    p->tx.qsz = setup_pci_queue(iobase, 1, &p->tx.desc, &p->tx.avail, &p->tx.used);
    if (!p->rx.qsz || !p->tx.qsz || vnet_txq_init(&p->tx, vnet_pci_tx_notify, p)) {
        outb((uint16_t)(iobase + VIO_STATUS), VIRTIO_STATUS_FAILED);   /* a reset device: nothing of p is in its hands */
        buddy_free((uint64_t)bufs, order);
        kfree(p);
        return -1;
    }
    p->rx.nbuf = p->rx.qsz < VNET_Q_PCI ? p->rx.qsz : VNET_Q_PCI;

    for (int i = 0; i < 6; i++)   /* MSI-X moves it */
        dev->mac[i] = inb((uint16_t)(iobase + VIO_NET_MAC + i));
    p->msix = vnet_pci_msix(p, bus, devn, fn);

    outb((uint16_t)(iobase + VIO_STATUS),
         VIRTIO_STATUS_ACK | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_OK);

    kprintf(KERN_INFO "virtio_net: pci iobase=0x%x mac=%02x:%02x:%02x:%02x:%02x:%02x%s\n",
            iobase,
            dev->mac[0], dev->mac[1], dev->mac[2],
            dev->mac[3], dev->mac[4], dev->mac[5], p->msix >= 0 ? " msi-x" : "");

    vnet_rxq_fill(&p->rx);
    outw((uint16_t)(iobase + VIO_QUEUE_NOTIFY), 0);

    netdev_alloc_name(dev, "eth");
    dev->tx   = vnet_pci_tx;
    dev->tx_tell = vnet_pci_tx_tell;
    dev->promisc = vnet_promisc;
    dev->poll = vnet_pci_poll;   /* also the IRQ fallback: net_rx polls every ~10ms */
    dev->priv = p;
    dev->rx_lock = (spinlock_t)SPINLOCK_INIT;
    dev->sysfs_pci = 1 + ((bus << 8) | (devn << 3) | fn);
    dev->driver = "virtio_net";
    net_register(dev);

    uint8_t line = (uint8_t)pci_read16(bus, devn, fn, PCI_INT_LINE);
    if (p->msix < 0 && line < 16) {
        p->irq = 0x20 + line;
        p->act = (irq_action_t){ .fn = vnet_pci_irq_handler, .arg = p, .name = "virtio-net" };
        irq_register_shared(p->irq, &p->act);
        irqchip_enable_irq(p->irq);
    }
    return 0;
}

int virtio_net_pci_owns(const netdev_t *dev) { return dev->tx == vnet_pci_tx; }

/* Give dev's PCI function up for another driver (drivers/net/nic.c), whose tx()
 * is dev's by now. In the net thread, no poll running. The device finishes what
 * it was given to send, within reason, and what it has received is taken. */
#define VNET_LAST_NS 10000000ULL
void virtio_net_pci_release(netdev_t *dev)
{
    vnet_pci_priv_t *p = (vnet_pci_priv_t *)dev->priv;
    uint64_t f = spin_lock_irq(&p->tx.lock);
    p->tx.gone = 1;
    spin_unlock_irq(&p->tx.lock, f);
    dev->tx_tell = NULL;
    vnet_pci_tx_notify(p);   /* who put the last frame on the ring may not have come to this yet */
    uint64_t end = mono_ns() + VNET_LAST_NS;
    do vnet_txq_reap(&p->tx); while (p->tx.nfree < p->tx.slots && mono_ns() < end);
    outb((uint16_t)(p->iobase + VIO_STATUS), 0);    /* reset: it reads and writes no memory after this */
    (void)inb((uint16_t)(p->iobase + VIO_STATUS));
    int at = dev->sysfs_pci - 1;
    pci_msix_detach((uint8_t)(at >> 8), (uint8_t)(at >> 3) & 31, (uint8_t)at & 7, p->msix);
    vnet_pci_poll(dev);
    for (uint16_t s = 0; s < p->tx.slots; s++) if (p->tx.skb[s]) { skb_free(p->tx.skb[s]); p->tx.skb[s] = NULL; }
}

void virtio_net_pci_init(void)
{
    static const pci_id_t ids[] = { { 0x1AF4, 0x1000 }, { 0, 0 } };
    static const pci_driver_t drv = { "virtio-pci", ids, vnet_pci_probe };
    if (!pci_register_driver(&drv)) kprintf(KERN_DEBUG "virtio_net: not found on pci\n");
}
#endif /* __x86_64__ */
