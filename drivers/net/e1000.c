/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Intel 8254x (e1000) PCI gigabit Ethernet: polled driver.
 *
 * Why: this is the NIC QEMU and VirtualBox give a PC guest unless told
 * otherwise (82540EM, 8086:100e), so a Ranix ISO someone boots with a plain
 * "qemu-system-x86_64 -cdrom" had no network at all. 82545EM (8086:100f), the
 * same MAC with a PCI-X bus, is accepted too. The PCIe parts (82571 and later,
 * "e1000e") are a different register model and are not.
 *
 * Provenance. Original code; no GPL source was read for it (in particular not
 * Linux e1000). Register map, descriptor layout and the bring-up order come
 * from Intel's PCI/PCI-X Family of Gigabit Ethernet Controllers Software
 * Developer's Manual (8254x, 317453): 13.4 registers, 3.2/3.3 legacy receive
 * and transmit descriptors, 14.3-14.5 general, receive and transmit
 * initialization. FreeBSD sys/dev/e1000 (BSD) was used to check the TIPG value
 * for copper and that EERD carries the address on 82540/82545.
 *
 * Model. Legacy descriptors, one 2048-byte buffer per descriptor (a frame never
 * spans two), no checksum or segmentation offload, interrupts masked: net_rx
 * polls, as for the rtl8168 families without MSI. */
#include <kernel/net/net.h>
#include <kernel/pci.h>
#include <kernel/sync.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/vm.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/init.h>
#include <asm/mmu.h>
#include <asm/io.h>

#define VENDOR_INTEL    0x8086

/* registers (SDM 13.4) */
#define REG_CTRL        0x0000
#define REG_STATUS      0x0008
#define REG_EERD        0x0014
#define REG_ICR         0x00C0
#define REG_IMC         0x00D8
#define REG_RCTL        0x0100
#define REG_TCTL        0x0400
#define REG_TIPG        0x0410
#define REG_RDBAL       0x2800
#define REG_RDBAH       0x2804
#define REG_RDLEN       0x2808
#define REG_RDH         0x2810
#define REG_RDT         0x2818
#define REG_TDBAL       0x3800
#define REG_TDBAH       0x3804
#define REG_TDLEN       0x3808
#define REG_TDH         0x3810
#define REG_TDT         0x3818
#define REG_MPC         0x4010      /* missed packets, clears on read */
#define REG_MTA         0x5200      /* 128 dwords of multicast hash */
#define REG_RAL0        0x5400
#define REG_RAH0        0x5404

#define CTRL_ASDE       (1u << 5)
#define CTRL_SLU        (1u << 6)
#define CTRL_RST        (1u << 26)
#define CTRL_PHY_RST    (1u << 31)

#define STATUS_FD       (1u << 0)
#define STATUS_LU       (1u << 1)
#define STATUS_SPEED(s) (((s) >> 6) & 3)

#define EERD_START      (1u << 0)
#define EERD_DONE       (1u << 4)

#define RCTL_EN         (1u << 1)
#define RCTL_UPE        (1u << 3)   /* every unicast frame: a bridge's port */
#define RCTL_MPE        (1u << 4)   /* every multicast: IPv6 RA, NDP; the stack filters */
#define RCTL_BAM        (1u << 15)  /* accept broadcast: DHCP offers, ARP */
#define RCTL_SECRC      (1u << 26)  /* strip the FCS */
#define RCTL_ON         (RCTL_EN | RCTL_MPE | RCTL_BAM | RCTL_SECRC)
/* BSIZE 00 with BSEX 0: 2048-byte buffers */

#define TCTL_EN         (1u << 1)
#define TCTL_PSP        (1u << 3)
#define TCTL_CT(x)      ((uint32_t)(x) << 4)
#define TCTL_COLD(x)    ((uint32_t)(x) << 12)

#define TIPG_COPPER     (10u | (8u << 10) | (6u << 20))   /* IPGT, IPGR1, IPGR2 */

#define RAH_AV          (1u << 31)

/* legacy descriptors (SDM 3.2.3, 3.3.3) */
typedef struct {
    volatile uint64_t addr;
    volatile uint16_t length;
    volatile uint16_t csum;
    volatile uint8_t  status;
    volatile uint8_t  errors;
    volatile uint16_t special;
} e1k_rx_desc_t;

typedef struct {
    volatile uint64_t addr;
    volatile uint16_t length;
    volatile uint8_t  cso;
    volatile uint8_t  cmd;
    volatile uint8_t  status;
    volatile uint8_t  css;
    volatile uint16_t special;
} e1k_tx_desc_t;

_Static_assert(sizeof(e1k_rx_desc_t) == 16, "8254x receive descriptors are 16 bytes");
_Static_assert(sizeof(e1k_tx_desc_t) == 16, "8254x transmit descriptors are 16 bytes");

#define RXD_DD          (1u << 0)
#define RXD_EOP         (1u << 1)
#define RXE_MASK        0xE7u       /* CE SE SEQ CXE RXE; not TCPE/IPE (no offload) */

#define TXD_CMD_EOP     (1u << 0)
#define TXD_CMD_IFCS    (1u << 1)
#define TXD_CMD_RS      (1u << 3)
#define TXD_DD          (1u << 0)

#define RX_COUNT        256         /* ring 4 KiB: a multiple of 128 bytes, as RDLEN wants */
#define TX_COUNT        64
#define BUF_SIZE        2048
#define ETH_MIN_FRAME   60          /* without the FCS the chip appends */
#define ETH_HDR_LEN     14
#define TX_MAX_FRAME    1518        /* with a VLAN tag, without FCS */

#define RESET_TRIES     10000       /* x 1 us */
#define EERD_TRIES      10000       /* x 1 us */
#define TX_SLOT_TRIES   1000        /* x 1 us, under tx_lock */

typedef struct {
    uint8_t *virt;
    uint64_t phys;
    int      order;
} e1k_dma_t;

typedef struct {
    volatile uint8_t *regs;
    uint8_t  bus, dev, fn;

    e1k_dma_t rx_ring_mem, tx_ring_mem, rx_buf_mem, tx_buf_mem;
    e1k_rx_desc_t *rx_ring;
    e1k_tx_desc_t *tx_ring;

    /* dhcp.c calls dev->poll directly, outside net_poll's single runner */
    volatile uint32_t poll_busy;
    uint32_t rx_cur;
    int promisc;                /* a bridge's port: REG_RCTL has RCTL_UPE */

    spinlock_t tx_lock;
    uint32_t tx_cur;
    int      tx_stalled;

    volatile int dead;
    int      link_state;
    netdev_t nd;
} e1k_t;

static inline uint32_t rd32(e1k_t *e, uint32_t off)
{
    return *(volatile uint32_t *)(e->regs + off);
}

static inline void wr32(e1k_t *e, uint32_t off, uint32_t v)
{
    *(volatile uint32_t *)(e->regs + off) = v;
}

static inline void dma_wmb(void)
{
    __asm__ volatile("sfence" ::: "memory");
}

/* A port 0x80 read takes about 1 us on the legacy bus; a rough delay, as in
 * rtl8168.c, since Ranix has no calibrated udelay this early. */
static void e1k_udelay(uint32_t us)
{
    while (us--)
        (void)inb(0x80);
}

static int e1k_dma_alloc(e1k_dma_t *d, size_t bytes)
{
    int order = 0;
    while ((4096UL << order) < bytes) order++;
    void *phys = buddy_alloc(order);
    if (!phys) return -1;
    d->phys  = (uint64_t)phys;
    d->order = order;
    d->virt  = (uint8_t *)PHYS_TO_VIRT(d->phys);
    memset(d->virt, 0, 4096UL << order);
    return 0;
}

static void e1k_dma_free(e1k_dma_t *d)
{
    if (!d->virt) return;
    buddy_free(d->phys, d->order);
    d->virt = NULL;
}

static void e1k_free_all(e1k_t *e)
{
    e1k_dma_free(&e->rx_ring_mem);
    e1k_dma_free(&e->tx_ring_mem);
    e1k_dma_free(&e->rx_buf_mem);
    e1k_dma_free(&e->tx_buf_mem);
}

/* ── bring-up ────────────────────────────────────────────── */

static int e1k_reset(e1k_t *e)
{
    wr32(e, REG_IMC, 0xFFFFFFFFu);
    wr32(e, REG_RCTL, 0);
    wr32(e, REG_TCTL, TCTL_PSP);
    (void)rd32(e, REG_STATUS);          /* flush the writes before the reset */
    e1k_udelay(10000);                  /* SDM 14.5: let pending DMA finish */

    wr32(e, REG_CTRL, rd32(e, REG_CTRL) | CTRL_RST);
    e1k_udelay(5);                      /* SDM: no access for 1 us after RST */
    for (int t = 0; t < RESET_TRIES; t++) {
        if (!(rd32(e, REG_CTRL) & CTRL_RST)) {
            wr32(e, REG_IMC, 0xFFFFFFFFu);   /* the reset unmasked nothing, but be sure */
            (void)rd32(e, REG_ICR);
            return 0;
        }
        e1k_udelay(1);
    }
    return -1;
}

static int e1k_eeprom_word(e1k_t *e, uint8_t addr, uint16_t *out)
{
    wr32(e, REG_EERD, EERD_START | ((uint32_t)addr << 8));
    for (int t = 0; t < EERD_TRIES; t++) {
        uint32_t v = rd32(e, REG_EERD);
        if (v & EERD_DONE) {
            *out = (uint16_t)(v >> 16);
            return 0;
        }
        e1k_udelay(1);
    }
    return -1;
}

static int mac_valid(const uint8_t *m)
{
    int zero = 1;
    for (int i = 0; i < 6; i++) if (m[i]) zero = 0;
    return !zero && !(m[0] & 1);        /* not all zero, not multicast */
}

/* The chip loads RAL0/RAH0 from the EEPROM at reset (SDM 13.4.62); the EEPROM
 * words 0-2 are the fallback when it did not. */
static int e1k_read_mac(e1k_t *e, uint8_t *mac)
{
    uint32_t lo = rd32(e, REG_RAL0), hi = rd32(e, REG_RAH0);
    if (hi & RAH_AV) {
        for (int i = 0; i < 4; i++) mac[i] = (uint8_t)(lo >> (8 * i));
        mac[4] = (uint8_t)hi;
        mac[5] = (uint8_t)(hi >> 8);
        if (mac_valid(mac)) return 0;
    }
    for (int w = 0; w < 3; w++) {
        uint16_t v;
        if (e1k_eeprom_word(e, (uint8_t)w, &v) != 0) return -1;
        mac[2 * w]     = (uint8_t)v;
        mac[2 * w + 1] = (uint8_t)(v >> 8);
    }
    if (!mac_valid(mac)) return -1;
    wr32(e, REG_RAL0, (uint32_t)mac[0] | (uint32_t)mac[1] << 8 |
                      (uint32_t)mac[2] << 16 | (uint32_t)mac[3] << 24);
    wr32(e, REG_RAH0, (uint32_t)mac[4] | (uint32_t)mac[5] << 8 | RAH_AV);
    return 0;
}

static int e1k_rings_init(e1k_t *e)
{
    if (e1k_dma_alloc(&e->rx_ring_mem, RX_COUNT * sizeof(e1k_rx_desc_t)) ||
        e1k_dma_alloc(&e->tx_ring_mem, TX_COUNT * sizeof(e1k_tx_desc_t)) ||
        e1k_dma_alloc(&e->rx_buf_mem,  (size_t)RX_COUNT * BUF_SIZE) ||
        e1k_dma_alloc(&e->tx_buf_mem,  (size_t)TX_COUNT * BUF_SIZE))
        return -1;
    e->rx_ring = (e1k_rx_desc_t *)e->rx_ring_mem.virt;
    e->tx_ring = (e1k_tx_desc_t *)e->tx_ring_mem.virt;

    for (uint32_t i = 0; i < RX_COUNT; i++)
        e->rx_ring[i].addr = e->rx_buf_mem.phys + (uint64_t)i * BUF_SIZE;
    for (uint32_t i = 0; i < TX_COUNT; i++) {
        e->tx_ring[i].addr   = e->tx_buf_mem.phys + (uint64_t)i * BUF_SIZE;
        e->tx_ring[i].status = TXD_DD;   /* free: nothing of ours is pending there */
    }
    e->rx_cur = 0;
    e->tx_cur = 0;
    return 0;
}

static void e1k_start(e1k_t *e)
{
    /* SDM 14.3: link up from the PHY's auto-negotiation */
    uint32_t ctrl = rd32(e, REG_CTRL);
    ctrl &= ~CTRL_PHY_RST;
    wr32(e, REG_CTRL, ctrl | CTRL_SLU | CTRL_ASDE);

    for (int i = 0; i < 128; i++)
        wr32(e, REG_MTA + 4 * i, 0);

    /* SDM 14.4: receive */
    wr32(e, REG_RDBAL, (uint32_t)e->rx_ring_mem.phys);
    wr32(e, REG_RDBAH, (uint32_t)(e->rx_ring_mem.phys >> 32));
    wr32(e, REG_RDLEN, RX_COUNT * sizeof(e1k_rx_desc_t));
    wr32(e, REG_RDH, 0);
    wr32(e, REG_RDT, RX_COUNT - 1);     /* all but one descriptor to the chip */
    wr32(e, REG_RCTL, RCTL_ON | (e->promisc ? RCTL_UPE : 0));

    /* SDM 14.5: transmit */
    wr32(e, REG_TDBAL, (uint32_t)e->tx_ring_mem.phys);
    wr32(e, REG_TDBAH, (uint32_t)(e->tx_ring_mem.phys >> 32));
    wr32(e, REG_TDLEN, TX_COUNT * sizeof(e1k_tx_desc_t));
    wr32(e, REG_TDH, 0);
    wr32(e, REG_TDT, 0);
    wr32(e, REG_TIPG, TIPG_COPPER);
    wr32(e, REG_TCTL, TCTL_EN | TCTL_PSP | TCTL_CT(0x0F) | TCTL_COLD(0x40));
    (void)rd32(e, REG_STATUS);
}

/* ── data path ───────────────────────────────────────────── */

static int e1k_tx_fill(e1k_t *e, const void *frame, uint32_t len, int quiet)
{
    uint32_t i = e->tx_cur;
    e1k_tx_desc_t *d = &e->tx_ring[i];

    if (!(d->status & TXD_DD)) {
        if (!e->tx_stalled)
            for (int t = 0; t < TX_SLOT_TRIES && !(d->status & TXD_DD); t++)
                e1k_udelay(1);
        if (!(d->status & TXD_DD)) {
            if (!e->tx_stalled && !quiet)
                kprintf(KERN_WARN "e1000: tx ring full, dropping until it drains\n");
            e->tx_stalled = 1;
            return 1;
        }
    }
    e->tx_stalled = 0;

    uint8_t *buf = e->tx_buf_mem.virt + (size_t)i * BUF_SIZE;
    memcpy(buf, frame, len);
    if (len < ETH_MIN_FRAME) {
        memset(buf + len, 0, ETH_MIN_FRAME - len);  /* no stale bytes on the wire */
        len = ETH_MIN_FRAME;
    }
    d->length  = (uint16_t)len;
    d->cso     = 0;
    d->css     = 0;
    d->special = 0;
    d->status  = 0;
    d->cmd     = TXD_CMD_EOP | TXD_CMD_IFCS | TXD_CMD_RS;
    dma_wmb();
    e->tx_cur = (i + 1) % TX_COUNT;
    wr32(e, REG_TDT, e->tx_cur);
    return 0;
}

static int e1k_tx(netdev_t *dev, skb_t *skb)
{
    e1k_t *e = (e1k_t *)dev->priv;
    uint32_t len = skb->len;

    if (e->dead || len == 0 || len > TX_MAX_FRAME) {
        skb_free(skb);
        return -1;
    }
    uint64_t f = spin_lock_irq(&e->tx_lock);
    int full = e1k_tx_fill(e, skb->data, len, 0);
    spin_unlock_irq(&e->tx_lock, f);
    skb_free(skb);
    return full ? -1 : 0;
}

/* netconsole's send: the lock tried, never waited for; a panic (force) goes
 * without it */
static int e1k_promisc(netdev_t *dev, int on)
{
    e1k_t *e = dev->priv;
    e->promisc = on;
    wr32(e, REG_RCTL, RCTL_ON | (on ? RCTL_UPE : 0));
    return 0;
}

static int e1k_poll_xmit(netdev_t *dev, const void *frame, uint32_t len, int force)
{
    e1k_t *e = (e1k_t *)dev->priv;
    if (!e || e->dead || len == 0 || len > TX_MAX_FRAME) return -1;
    if (force) return e1k_tx_fill(e, frame, len, 1) ? -1 : 0;
    uint64_t f;
    if (!spin_trylock_irq(&e->tx_lock, &f)) return -1;
    int full = e1k_tx_fill(e, frame, len, 1);
    spin_unlock_irq(&e->tx_lock, f);
    return full ? -1 : 0;
}

static void e1k_rx_frame(netdev_t *dev, e1k_t *e, uint32_t i)
{
    e1k_rx_desc_t *d = &e->rx_ring[i];
    uint32_t len = d->length;           /* FCS already stripped (SECRC) */

    if (!(d->status & RXD_EOP) || (d->errors & RXE_MASK) ||
        len < ETH_HDR_LEN || len > BUF_SIZE || len > SKB_DATA_MAX) {
        netdev_rx_drop(dev);            /* never deliver a piece or a truncated frame */
        return;
    }
    skb_t *skb = skb_alloc();
    if (!skb) {
        netdev_rx_drop(dev);
        return;
    }
    memcpy(skb->data, e->rx_buf_mem.virt + (size_t)i * BUF_SIZE, len);
    skb->len = (uint16_t)len;
    netdev_rx_enqueue(dev, skb);
}

static void e1k_poll(netdev_t *dev)
{
    e1k_t *e = (e1k_t *)dev->priv;
    if (!e || e->dead) return;
    if (atomic_cmpxchg32(&e->poll_busy, 0, 1) != 0) return;

    /* a device that fell off the bus reads as all ones */
    if (rd32(e, REG_STATUS) == 0xFFFFFFFFu) {
        e->dead = 1;
        kprintf(KERN_ERR "e1000: device stopped responding, nic disabled\n");
        e->poll_busy = 0;
        return;
    }
    (void)rd32(e, REG_ICR);             /* masked, but clear what latched */

    uint32_t missed = rd32(e, REG_MPC);
    if (missed)
        atomic_fetch_add64(&dev->rx_dropped, missed);

    /* at most one lap, so this ends even if frames arrive as fast as we drain */
    for (int n = 0; n < RX_COUNT; n++) {
        uint32_t i = e->rx_cur;
        e1k_rx_desc_t *d = &e->rx_ring[i];
        if (!(d->status & RXD_DD)) break;
        __asm__ volatile("" ::: "memory");  /* the frame after its status */
        e1k_rx_frame(dev, e, i);
        d->status = 0;
        d->errors = 0;
        dma_wmb();
        wr32(e, REG_RDT, i);            /* this one back to the chip */
        e->rx_cur = (i + 1) % RX_COUNT;
    }

    __asm__ volatile("" ::: "memory");
    e->poll_busy = 0;
}

static int e1k_link_check(netdev_t *dev)
{
    e1k_t *e = (e1k_t *)dev->priv;
    if (e->dead) return 0;
    uint32_t st = rd32(e, REG_STATUS);
    int up = st != 0xFFFFFFFFu && (st & STATUS_LU);
    if (up && !e->link_state) {
        static const int mbps[4] = { 10, 100, 1000, 1000 };
        kprintf(KERN_INFO "e1000: link %d Mb/s %s duplex\n", mbps[STATUS_SPEED(st)],
                (st & STATUS_FD) ? "full" : "half");
    }
    if (!up && e->link_state)
        kprintf(KERN_WARN "e1000: link down\n");
    e->link_state = up;
    return up;
}

/* ── probe ───────────────────────────────────────────────── */

/* One card: its state is its own allocation, so any number of them work */
static int e1k_probe(const pci_fn_t *f)
{
    uint32_t bar = pci_read32(f->bus, f->dev, f->fn, PCI_BAR0);
    if (bar & 1) {
        kprintf(KERN_ERR "e1000: bar0 is not memory (0x%x), giving up\n", bar);
        return -1;
    }
    uint64_t base = bar & ~0xFUL;
    if ((bar & 0x6) == 0x4)
        base |= (uint64_t)pci_read32(f->bus, f->dev, f->fn, PCI_BAR0 + 4) << 32;
    if (!base) {
        kprintf(KERN_ERR "e1000: bar0 is unassigned, giving up\n");
        return -1;
    }
    e1k_t *e = kmalloc(sizeof(*e));
    if (!e) return -1;
    memset(e, 0, sizeof(*e));
    netdev_t *dev = &e->nd;
    e->bus = f->bus; e->dev = f->dev; e->fn = f->fn;

    uint16_t cmd = pci_read16(e->bus, e->dev, e->fn, PCI_COMMAND);
    pci_write16(e->bus, e->dev, e->fn, PCI_COMMAND, cmd | PCI_CMD_MEM | PCI_CMD_MASTER);

    e->regs = ioremap(base, 0x20000, VM_READ | VM_WRITE | VM_NOCACHE | VM_DEVICE);
    if (!e->regs) {
        kprintf(KERN_WARN "e1000: ioremap failed\n");
        goto fail;
    }
    if (e1k_reset(e) != 0) {
        kprintf(KERN_ERR "e1000: chip reset timed out, giving up\n");
        goto fail;
    }
    if (e1k_read_mac(e, dev->mac) != 0) {
        kprintf(KERN_ERR "e1000: no valid mac address, giving up\n");
        goto fail;
    }
    if (e1k_rings_init(e) != 0) {
        kprintf(KERN_ERR "e1000: out of memory for rings, giving up\n");
        goto fail;
    }
    e->tx_lock = (spinlock_t)SPINLOCK_INIT;
    e1k_start(e);

    netdev_alloc_name(dev, "eth");
    dev->ip         = 0;                /* DHCP/SLAAC through the net_link watcher */
    dev->tx         = e1k_tx;
    dev->poll_xmit  = e1k_poll_xmit;
    dev->promisc    = e1k_promisc;
    dev->poll       = e1k_poll;
    dev->link_check = e1k_link_check;
    dev->priv       = e;
    dev->rx_lock    = (spinlock_t)SPINLOCK_INIT;
    dev->sysfs_pci  = 1 + ((e->bus << 8) | (e->dev << 3) | e->fn);
    net_register(dev);

    kprintf(KERN_INFO "e1000: 8086:%04x at %02x:%02x.%u is %s, polled\n",
            f->device, e->bus, e->dev, e->fn, dev->name);
    return 0;
fail:
    e1k_free_all(e);
    kfree(e);
    return -1;
}

void e1000_init(void)
{
    static const pci_id_t ids[] = { { VENDOR_INTEL, 0x100E }, /* 82540EM */
                                    { VENDOR_INTEL, 0x100F }, /* 82545EM */ { 0, 0 } };
    static const pci_driver_t drv = { "e1000", ids, e1k_probe };
    pci_register_driver(&drv);          /* none: the normal case on real hardware */
}
