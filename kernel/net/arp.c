/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/sync.h>
#include <kernel/net/arp.h>
#include <kernel/net/neighq.h>
#include <kernel/net/eth.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/tick.h>
#include <kernel/board.h>
#include <kernel/time.h>
#include <kernel/net/icmp.h>

#define ARP_HW_ETH   1
#define ARP_OP_REQ   1
#define ARP_OP_REPLY 2

typedef struct {
    uint16_t htype, ptype;
    uint8_t  hlen, plen;
    uint16_t oper;
    uint8_t  sha[6]; uint32_t spa;
    uint8_t  tha[6]; uint32_t tpa;
} __attribute__((packed)) arp_pkt_t;

/* ── ARP table ───────────────────────────────────────────────
 * One table for every device, keyed by (device, address). An entry is
 * INCOMPLETE from the moment we ask for an address until the answer comes,
 * then COMPLETE. As Linux's arp_process, a frame only creates an entry when
 * it asks for one of our addresses; anything else may refresh an entry that
 * exists (one we asked about, or one already known), never add one. */

#define ARP_TABLE_SIZE 64
#define ARP_INCOMPLETE 1
#define ARP_COMPLETE   2
#define ARP_LOCKTIME   TIMER_HZ   /* a new address within a second of the last is ignored (Linux locktime) */

typedef struct {
    netdev_t *dev; uint32_t ip; uint8_t mac[6]; uint8_t state;
    uint32_t age; uint64_t updated;
} arp_entry_t;
static arp_entry_t arp_table[ARP_TABLE_SIZE];
static uint32_t    arp_clock;
static spinlock_t  arp_tab_lock = SPINLOCK_INIT;

/* under arp_tab_lock */
static int tab_find(netdev_t *dev, uint32_t ip)
{
    for (int i = 0; i < ARP_TABLE_SIZE; i++)
        if (arp_table[i].state && arp_table[i].ip == ip && arp_table[i].dev == dev) return i;
    return -1;
}

/* under arp_tab_lock: a free slot, else the least recently used one */
static int tab_slot(void)
{
    int oldest = 0;
    for (int i = 0; i < ARP_TABLE_SIZE; i++) {
        if (!arp_table[i].state) return i;
        if (arp_table[i].age < arp_table[oldest].age) oldest = i;
    }
    return oldest;
}

/* Record ip -> mac on dev. An entry that exists takes it (a complete one
 * only past the lock time, or when the address is the same); a missing one is
 * made only when create says so. 1 when the entry is complete afterwards. */
static int arp_learn(netdev_t *dev, uint32_t ip, const uint8_t *mac, int create)
{
    uint64_t f = spin_lock_irq(&arp_tab_lock);
    int i = tab_find(dev, ip), ok = 0;
    if (i < 0 && create) {
        i = tab_slot();
        arp_table[i].dev = dev; arp_table[i].ip = ip; arp_table[i].state = 0;
    }
    if (i >= 0) {
        arp_entry_t *e = &arp_table[i];
        int same = e->state == ARP_COMPLETE && !memcmp(e->mac, mac, 6);
        if (e->state != ARP_COMPLETE || same || kernel_ticks >= e->updated + ARP_LOCKTIME) {
            memcpy(e->mac, mac, 6);
            e->state = ARP_COMPLETE;
            e->updated = kernel_ticks;
            e->age = ++arp_clock;
            ok = 1;
        }
    }
    spin_unlock_irq(&arp_tab_lock, f);
    return ok;
}

/* A request goes out for ip: hold an incomplete entry for the answer. */
static void arp_want(netdev_t *dev, uint32_t ip)
{
    uint64_t f = spin_lock_irq(&arp_tab_lock);
    if (tab_find(dev, ip) < 0) {
        int i = tab_slot();
        arp_table[i].dev = dev; arp_table[i].ip = ip;
        arp_table[i].state = ARP_INCOMPLETE;
        memset(arp_table[i].mac, 0, 6);
        arp_table[i].updated = 0;
        arp_table[i].age = ++arp_clock;
    }
    spin_unlock_irq(&arp_tab_lock, f);
}

/* No answer came: forget the address we asked about. */
static void arp_unwant(netdev_t *dev, uint32_t ip)
{
    uint64_t f = spin_lock_irq(&arp_tab_lock);
    int i = tab_find(dev, ip);
    if (i >= 0 && arp_table[i].state == ARP_INCOMPLETE) arp_table[i].state = 0;
    spin_unlock_irq(&arp_tab_lock, f);
}

void arp_forget_dev(netdev_t *dev)
{
    neighq_forget_dev(dev);
    uint64_t f = spin_lock_irq(&arp_tab_lock);
    for (int i = 0; i < ARP_TABLE_SIZE; i++)
        if (arp_table[i].dev == dev) arp_table[i].state = 0;
    spin_unlock_irq(&arp_tab_lock, f);
}

int arp_neigh_get(int i, arp_neigh_t *out)
{
    if (i < 0 || i >= ARP_TABLE_SIZE) return -1;
    uint64_t f = spin_lock_irq(&arp_tab_lock);
    int st = arp_table[i].state;
    if (st) {
        out->dev = arp_table[i].dev; out->ip = arp_table[i].ip;
        memcpy(out->mac, arp_table[i].mac, 6);
        out->complete = st == ARP_COMPLETE;
    }
    spin_unlock_irq(&arp_tab_lock, f);
    return st ? 0 : 1;
}

/* ── packets waiting on a reply ──────────────────────────────────
 * Held in the neighbour queue (neighq.c), every one of them, in order: keeping
 * only the latest sent a fragmented datagram's last fragment alone. */
static spinlock_t  arp_hold_lock = SPINLOCK_INIT;   /* the probes below */

static void arp_flush(netdev_t *dev, uint32_t ip, const uint8_t *mac) { neighq_flush(dev, &ip, 4, mac, ETH_P_IP); }

/* The answer may come between the caller's lookup and the packet's place in the
 * queue: its flush then found nothing, so the table is read once more here (the
 * answer completes the entry before it flushes). */
void arp_hold(netdev_t *dev, uint32_t ip, skb_t *skb)
{
    uint8_t mac[6];
    neighq_hold(dev, &ip, 4, skb);
    uint64_t f = spin_lock_irq(&arp_tab_lock);
    int i = tab_find(dev, ip), hit = i >= 0 && arp_table[i].state == ARP_COMPLETE;
    if (hit) memcpy(mac, arp_table[i].mac, 6);
    spin_unlock_irq(&arp_tab_lock, f);
    if (hit) arp_flush(dev, ip, mac);
}

static void arp_request(netdev_t *dev, uint32_t ip);

/* ── a neighbour that does not answer ──────────────────────────────
 * Linux asks three times a second apart (mcast_solicit, retrans_time), then
 * gives up on the neighbour: what waits on it is dropped and its sender told
 * "no route to host" (a connect() fails in 3 s). Asked once and then never
 * again, a connect to a dead address waited out every SYN retry. */
#define ARP_PROBES       3
#define ARP_RETRANS_TICK TIMER_HZ
#define ARP_PEND_SIZE    8
static struct { netdev_t *dev; uint32_t ip; uint64_t next; int sent; } arp_pend[ARP_PEND_SIZE];

/* under arp_hold_lock */
static int pend_find(netdev_t *dev, uint32_t ip)
{
    for (int i = 0; i < ARP_PEND_SIZE; i++)
        if (arp_pend[i].sent && arp_pend[i].ip == ip && arp_pend[i].dev == dev) return i;
    return -1;
}

/* a request for ip, unless one is out already; 1 when the caller sends it */
static int pend_start(netdev_t *dev, uint32_t ip)
{
    uint64_t f = spin_lock_irq(&arp_hold_lock);
    int i = pend_find(dev, ip), send = 0;
    if (i < 0) {
        for (i = 0; i < ARP_PEND_SIZE && arp_pend[i].sent; i++) ;
        if (i < ARP_PEND_SIZE) {
            arp_pend[i].dev = dev; arp_pend[i].ip = ip; arp_pend[i].sent = 1;
            arp_pend[i].next = kernel_ticks + ARP_RETRANS_TICK;
        }
        send = 1;   /* a full table asks anyway, as before, untracked */
    }
    spin_unlock_irq(&arp_hold_lock, f);
    return send;
}

static void pend_done(netdev_t *dev, uint32_t ip)
{
    uint64_t f = spin_lock_irq(&arp_hold_lock);
    int i = pend_find(dev, ip);
    if (i >= 0) arp_pend[i].sent = 0;
    spin_unlock_irq(&arp_hold_lock, f);
}

/* Every tick: ask again, or give up on, the neighbours with no answer yet */
static void arp_tick(void)
{
    for (int i = 0; i < ARP_PEND_SIZE; i++) {
        uint64_t f = spin_lock_irq(&arp_hold_lock);
        netdev_t *dev = arp_pend[i].dev;
        uint32_t ip = arp_pend[i].ip;
        int act = 0;   /* 1: ask again, 2: give up */
        if (arp_pend[i].sent && kernel_ticks >= arp_pend[i].next) {
            if (arp_pend[i].sent < ARP_PROBES) {
                arp_pend[i].sent++;
                arp_pend[i].next = kernel_ticks + ARP_RETRANS_TICK;
                act = 1;
            } else {
                arp_pend[i].sent = 0;
                act = 2;
            }
        }
        spin_unlock_irq(&arp_hold_lock, f);
        if (act == 1) { arp_want(dev, ip); arp_request(dev, ip); }   /* the entry may have been evicted */
        if (act != 2) continue;
        arp_unwant(dev, ip);
        skb_t *held;   /* each sender of what waited is told, as Linux's arp_error_report */
        while ((held = neighq_take(dev, &ip, 4))) {
            ip_report_unreachable(dev->net_ns, held->data, held->len, 113 /* EHOSTUNREACH */);
            skb_free(held);
        }
    }
}

void arp_init(void) { tick_register(arp_tick); }

int arp_lookup(netdev_t *dev, uint32_t ip, uint8_t *mac_out)
{
    /* loopback / self */
    if (ip == dev->ip) { memcpy(mac_out, dev->mac, 6); return 0; }

    uint64_t f = spin_lock_irq(&arp_tab_lock);
    int i = tab_find(dev, ip), hit = i >= 0 && arp_table[i].state == ARP_COMPLETE;
    if (hit) {
        memcpy(mac_out, arp_table[i].mac, 6);
        arp_table[i].age = ++arp_clock;
    }
    spin_unlock_irq(&arp_tab_lock, f);
    if (hit) return 0;
    arp_want(dev, ip);
    if (pend_start(dev, ip)) arp_request(dev, ip);
    return -1;
}

static void arp_request(netdev_t *dev, uint32_t ip)
{
    skb_t *skb = skb_alloc();
    if (!skb) return;
    arp_pkt_t *a = (arp_pkt_t *)skb->data;
    skb->len = sizeof(arp_pkt_t);
    a->htype = htons(ARP_HW_ETH);
    a->ptype = htons(ETH_P_IP);
    a->hlen  = 6; a->plen = 4;
    a->oper  = htons(ARP_OP_REQ);
    memcpy(a->sha, dev->mac, 6);
    a->spa = htonl(dev->ip);
    memset(a->tha, 0, 6);
    a->tpa = htonl(ip);

    /* prepend ethernet header */
    eth_hdr_t *eh = (eth_hdr_t *)skb_push(skb, sizeof(eth_hdr_t));
    memcpy(eh->dst, eth_bcast, 6);
    memcpy(eh->src, dev->mac, 6);
    eh->type = htons(ETH_P_ARP);

    netdev_tx(dev, skb);
}

/* An address no host may use as its own (Linux's martian sources) */
static int arp_bad_sender(netdev_t *dev, uint32_t spa)
{
    if ((spa >> 28) == 0xe || spa == 0xffffffffu) return 1;   /* multicast, broadcast */
    if ((spa >> 24) == 127 || (spa >> 24) == 0) return 1;
    if (dev->ip && dev->mask != 0xffffffffu && dev->mask != 0xfffffffeu &&
        spa == ((dev->ip & dev->mask) | ~dev->mask)) return 1;   /* the subnet's broadcast */
    return 0;
}

/* Someone else says it has our address. Linux keeps quiet here; a line in the
 * log (one every 10 s at most) helps find the other host. */
static void arp_conflict(netdev_t *dev, const uint8_t *sha)
{
    static uint64_t last;
    if (last && kernel_ticks < last + 10ULL * TIMER_HZ) return;
    last = kernel_ticks;
    kprintf(KERN_WARN "arp: %s: %u.%u.%u.%u is also used by %02x:%02x:%02x:%02x:%02x:%02x\n",
            dev->name, dev->ip >> 24, (dev->ip >> 16) & 255, (dev->ip >> 8) & 255, dev->ip & 255,
            sha[0], sha[1], sha[2], sha[3], sha[4], sha[5]);
}

/* Answer a request for one of our addresses: the frame becomes the reply. */
static void arp_reply(netdev_t *dev, skb_t *skb)
{
    arp_pkt_t *r = (arp_pkt_t *)skb->data;
    r->oper = htons(ARP_OP_REPLY);
    memcpy(r->tha, r->sha, 6);
    r->tpa = r->spa;
    memcpy(r->sha, dev->mac, 6);
    r->spa = htonl(dev->ip);
    skb->len = sizeof(arp_pkt_t);   /* no trailing padding back */

    eth_hdr_t *eh = (eth_hdr_t *)skb_push(skb, sizeof(eth_hdr_t));
    memcpy(eh->dst, r->tha, 6);
    memcpy(eh->src, dev->mac, 6);
    eh->type = htons(ETH_P_ARP);
    netdev_tx(dev, skb);
}

/* As Linux's arp_process: an Ethernet/IPv4 request or reply, from a sender
 * that may hold the address it gives; an entry is made only for a host that
 * asks for us, others only refresh what we already know or asked about. */
void arp_rx(netdev_t *dev, skb_t *skb)
{
    arp_pkt_t *a = (arp_pkt_t *)skb->data;
    uint16_t op = skb->len >= (uint16_t)sizeof(arp_pkt_t) ? ntohs(a->oper) : 0;
    static const uint8_t zero_mac[6];
    if ((op != ARP_OP_REQ && op != ARP_OP_REPLY) || dev == &dev->net_ns->lo ||   /* lo: Linux's IFF_NOARP */
        ntohs(a->htype) != ARP_HW_ETH || ntohs(a->ptype) != ETH_P_IP ||
        a->hlen != 6 || a->plen != 4 || (a->sha[0] & 1) || !memcmp(a->sha, zero_mac, 6)) {
        skb_free(skb); return;
    }

    uint32_t spa = ntohl(a->spa);
    uint32_t tpa = ntohl(a->tpa);
    int for_us = dev->ip && tpa == dev->ip;

    if ((tpa >> 28) == 0xe || (tpa >> 24) == 127) { skb_free(skb); return; }
    if (spa == 0) {                       /* an address probe (RFC 5227): answer, learn nothing */
        if (op == ARP_OP_REQ && for_us) arp_reply(dev, skb);
        else skb_free(skb);
        return;
    }
    if (arp_bad_sender(dev, spa)) { skb_free(skb); return; }
    if (dev->ip && spa == dev->ip) {      /* our own address from another host */
        if (memcmp(a->sha, dev->mac, 6)) arp_conflict(dev, a->sha);
        skb_free(skb); return;
    }

    if (arp_learn(dev, spa, a->sha, op == ARP_OP_REQ && for_us)) {
        pend_done(dev, spa);
        arp_flush(dev, spa, a->sha);
    }

    if (op == ARP_OP_REQ && for_us) arp_reply(dev, skb);
    else skb_free(skb);
}
