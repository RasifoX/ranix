/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── packets waiting on a neighbour ──────────────────────────────
 * Every packet for a next hop whose link address is not known yet is kept, in
 * the order it was sent, and all of them leave in that order once the answer
 * comes (RFC 1122 2.3.2.2 asks for at least the latest; Linux's arp_queue keeps
 * them all up to unres_qlen_bytes). A datagram cut into fragments therefore
 * leaves whole: keeping only the latest packet sent a large UDP datagram's last
 * fragment alone. One model for ARP and neighbour discovery, keyed by device
 * and address bytes.
 * Bounds: NQ_BYTES per neighbour (Linux unres_qlen_bytes; the neighbour's
 * oldest goes first), NQ_SLOTS in all (the oldest anywhere goes first), and
 * NQ_TTL: a packet nobody answered for is dropped (ARP gives up on its own
 * after its probes, reporting to the sender; ND relies on this). */
#include <kernel/net/neighq.h>
#include <kernel/net/eth.h>
#include <kernel/sync.h>
#include <kernel/tick.h>
#include <kernel/time.h>
#include <kernel/lib/string.h>

#define NQ_SLOTS 256
#define NQ_BYTES 212992u            /* Linux's default unres_qlen_bytes */
#define NQ_TTL   (5ULL * TIMER_HZ)  /* past ARP's three probes a second apart */

typedef struct {
    netdev_t *dev;
    skb_t    *skb;
    uint64_t  seq, at;
    uint8_t   addr[16];
    uint8_t   alen;
} nq_ent_t;

static nq_ent_t   nq[NQ_SLOTS];
static uint64_t   nq_seq;
static spinlock_t nq_lock = SPINLOCK_INIT;

static int nq_match(const nq_ent_t *e, netdev_t *dev, const void *addr, int alen)
{
    return e->skb && e->dev == dev && e->alen == alen && !memcmp(e->addr, addr, (size_t)alen);
}

/* under nq_lock: the oldest held packet for addr (all of them: addr NULL), -1 none */
static int nq_oldest(netdev_t *dev, const void *addr, int alen)
{
    int best = -1;
    for (int i = 0; i < NQ_SLOTS; i++) {
        if (!nq[i].skb || (addr && !nq_match(&nq[i], dev, addr, alen))) continue;
        if (best < 0 || nq[i].seq < nq[best].seq) best = i;
    }
    return best;
}

static skb_t *nq_out(int i)
{
    skb_t *s = nq[i].skb;
    nq[i].skb = NULL;
    return s;
}

void neighq_hold(netdev_t *dev, const void *addr, int alen, skb_t *skb)
{
    if (alen <= 0 || alen > 16) { skb_free(skb); return; }
    skb_t *drop[2] = { NULL, NULL };
    int nd = 0;
    uint64_t f = spin_lock_irq(&nq_lock);
    uint32_t bytes = skb->len;
    for (int i = 0; i < NQ_SLOTS; i++)
        if (nq_match(&nq[i], dev, addr, alen)) bytes += nq[i].skb->len;
    if (bytes > NQ_BYTES) {   /* over this neighbour's share: its oldest goes */
        int o = nq_oldest(dev, addr, alen);
        if (o >= 0) drop[nd++] = nq_out(o);
    }
    int slot = -1;
    for (int i = 0; i < NQ_SLOTS && slot < 0; i++) if (!nq[i].skb) slot = i;
    if (slot < 0) { slot = nq_oldest(dev, NULL, 0); drop[nd++] = nq_out(slot); }
    nq[slot].dev = dev; nq[slot].skb = skb; nq[slot].seq = ++nq_seq; nq[slot].at = kernel_ticks;
    memcpy(nq[slot].addr, addr, (size_t)alen);
    nq[slot].alen = (uint8_t)alen;
    spin_unlock_irq(&nq_lock, f);
    for (int i = 0; i < nd; i++) skb_free(drop[i]);
}

skb_t *neighq_take(netdev_t *dev, const void *addr, int alen)
{
    uint64_t f = spin_lock_irq(&nq_lock);
    int i = nq_oldest(dev, addr, alen);
    skb_t *s = i >= 0 ? nq_out(i) : NULL;
    spin_unlock_irq(&nq_lock, f);
    return s;
}

void neighq_flush(netdev_t *dev, const void *addr, int alen, const uint8_t *mac, uint16_t ethertype)
{
    skb_t *s;
    while ((s = neighq_take(dev, addr, alen))) {
        eth_hdr_t *eh = (eth_hdr_t *)skb_push(s, sizeof(eth_hdr_t));
        memcpy(eh->dst, mac, 6);
        memcpy(eh->src, dev->mac, 6);
        eh->type = htons(ethertype);
        netdev_tx(dev, s);
    }
}

/* under nq_lock nothing is freed: each packet is taken out, then let go */
static void nq_drop_if(netdev_t *dev, uint64_t older_than)
{
    for (int i = 0; i < NQ_SLOTS; i++) {
        uint64_t f = spin_lock_irq(&nq_lock);
        skb_t *s = NULL;
        if (nq[i].skb && (dev ? nq[i].dev == dev : nq[i].at + NQ_TTL <= older_than)) s = nq_out(i);
        spin_unlock_irq(&nq_lock, f);
        if (s) skb_free(s);
    }
}

void neighq_forget_dev(netdev_t *dev) { if (dev) nq_drop_if(dev, 0); }

static void neighq_tick(void)
{
    static uint64_t last;
    if (kernel_ticks < last + TIMER_HZ) return;   /* once a second is enough */
    last = kernel_ticks;
    nq_drop_if(NULL, kernel_ticks);
}

void neighq_init(void) { tick_register(neighq_tick); }
