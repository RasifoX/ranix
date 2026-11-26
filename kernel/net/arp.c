/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/sync.h>
#include <kernel/net/arp.h>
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

/* ── ARP table ───────────────────────────────────────────── */

#define ARP_TABLE_SIZE 64

typedef struct { uint32_t ip; uint8_t mac[6]; int valid; uint32_t age; } arp_entry_t;
static arp_entry_t arp_table[ARP_TABLE_SIZE];
static uint32_t    arp_clock;

static void arp_table_update(uint32_t ip, const uint8_t *mac)
{
    arp_clock++;
    /* update existing */
    for (int i = 0; i < ARP_TABLE_SIZE; i++) {
        if (arp_table[i].valid && arp_table[i].ip == ip) {
            memcpy(arp_table[i].mac, mac, 6);
            arp_table[i].age = arp_clock;
            return;
        }
    }
    /* insert into free slot */
    for (int i = 0; i < ARP_TABLE_SIZE; i++) {
        if (!arp_table[i].valid) {
            arp_table[i].ip = ip; arp_table[i].age = arp_clock;
            memcpy(arp_table[i].mac, mac, 6);
            arp_table[i].valid = 1;
            return;
        }
    }
    /* evict oldest entry (LRU) */
    int oldest = 0;
    for (int i = 1; i < ARP_TABLE_SIZE; i++)
        if (arp_table[i].age < arp_table[oldest].age) oldest = i;
    arp_table[oldest].ip = ip; arp_table[oldest].age = arp_clock;
    memcpy(arp_table[oldest].mac, mac, 6);
    arp_table[oldest].valid = 1;
}

/* ── packets waiting on a reply ──────────────────────────────────
 * RFC 1122 2.3.2.2: keep at least the latest packet for an unresolved address.
 * Dropping it costs a passive open its SYN-ACK. */
#define ARP_HOLD_SIZE 8
static struct { netdev_t *dev; uint32_t ip; skb_t *skb; } arp_held[ARP_HOLD_SIZE];
static unsigned    arp_hold_next;
static spinlock_t  arp_hold_lock = SPINLOCK_INIT;

void arp_hold(netdev_t *dev, uint32_t ip, skb_t *skb)
{
    skb_t *old = NULL;
    uint64_t f = spin_lock_irq(&arp_hold_lock);
    int slot = -1;
    for (int i = 0; i < ARP_HOLD_SIZE; i++) {
        if (arp_held[i].skb && arp_held[i].ip == ip && arp_held[i].dev == dev) { slot = i; break; }
        if (!arp_held[i].skb && slot < 0) slot = i;
    }
    if (slot < 0) slot = (int)(arp_hold_next++ % ARP_HOLD_SIZE);
    old = arp_held[slot].skb;
    arp_held[slot].dev = dev; arp_held[slot].ip = ip; arp_held[slot].skb = skb;
    spin_unlock_irq(&arp_hold_lock, f);
    if (old) skb_free(old);
}

static void arp_flush(netdev_t *dev, uint32_t ip, const uint8_t *mac)
{
    for (int i = 0; i < ARP_HOLD_SIZE; i++) {
        uint64_t f = spin_lock_irq(&arp_hold_lock);
        skb_t *skb = NULL;
        if (arp_held[i].skb && arp_held[i].ip == ip && arp_held[i].dev == dev) {
            skb = arp_held[i].skb;
            arp_held[i].skb = NULL;
        }
        spin_unlock_irq(&arp_hold_lock, f);
        if (!skb) continue;
        eth_hdr_t *eh = (eth_hdr_t *)skb_push(skb, sizeof(eth_hdr_t));
        memcpy(eh->dst, mac, 6);
        memcpy(eh->src, dev->mac, 6);
        eh->type = htons(ETH_P_IP);
        netdev_tx(dev, skb);
    }
}

static void arp_request(netdev_t *dev, uint32_t ip);

/* ── a neighbour that does not answer ──────────────────────────────
 * Linux asks three times a second apart (mcast_solicit, retrans_time), then
 * gives up on the neighbour: what waits on it is dropped and its sender told
 * "no route to host" (a connect() fails in 3 s). Asked once and then never
 * again, a connect to a dead address waited out every SYN retry. */
#define ARP_PROBES       3
#define ARP_RETRANS_TICK TIMER_HZ
static struct { netdev_t *dev; uint32_t ip; uint64_t next; int sent; } arp_pend[ARP_HOLD_SIZE];

/* under arp_hold_lock */
static int pend_find(netdev_t *dev, uint32_t ip)
{
    for (int i = 0; i < ARP_HOLD_SIZE; i++)
        if (arp_pend[i].sent && arp_pend[i].ip == ip && arp_pend[i].dev == dev) return i;
    return -1;
}

/* a request for ip, unless one is out already; 1 when the caller sends it */
static int pend_start(netdev_t *dev, uint32_t ip)
{
    uint64_t f = spin_lock_irq(&arp_hold_lock);
    int i = pend_find(dev, ip), send = 0;
    if (i < 0) {
        for (i = 0; i < ARP_HOLD_SIZE && arp_pend[i].sent; i++) ;
        if (i < ARP_HOLD_SIZE) {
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
    for (int i = 0; i < ARP_HOLD_SIZE; i++) {
        uint64_t f = spin_lock_irq(&arp_hold_lock);
        netdev_t *dev = arp_pend[i].dev;
        uint32_t ip = arp_pend[i].ip;
        int act = 0;   /* 1: ask again, 2: give up */
        skb_t *held = NULL;
        if (arp_pend[i].sent && kernel_ticks >= arp_pend[i].next) {
            if (arp_pend[i].sent < ARP_PROBES) {
                arp_pend[i].sent++;
                arp_pend[i].next = kernel_ticks + ARP_RETRANS_TICK;
                act = 1;
            } else {
                arp_pend[i].sent = 0;
                for (int h = 0; h < ARP_HOLD_SIZE; h++)
                    if (arp_held[h].skb && arp_held[h].ip == ip && arp_held[h].dev == dev) {
                        held = arp_held[h].skb;
                        arp_held[h].skb = NULL;
                        break;
                    }
                act = 2;
            }
        }
        spin_unlock_irq(&arp_hold_lock, f);
        if (act == 1) arp_request(dev, ip);
        if (held) {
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

    for (int i = 0; i < ARP_TABLE_SIZE; i++) {
        if (arp_table[i].valid && arp_table[i].ip == ip) {
            memcpy(mac_out, arp_table[i].mac, 6);
            return 0;
        }
    }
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

void arp_rx(netdev_t *dev, skb_t *skb)
{
    if (skb->len < (uint16_t)sizeof(arp_pkt_t)) { skb_free(skb); return; }
    arp_pkt_t *a = (arp_pkt_t *)skb->data;

    if (ntohs(a->htype) != ARP_HW_ETH || ntohs(a->ptype) != ETH_P_IP) {
        skb_free(skb); return;
    }

    uint32_t spa = ntohl(a->spa);
    uint32_t tpa = ntohl(a->tpa);

    arp_table_update(spa, a->sha);
    pend_done(dev, spa);
    arp_flush(dev, spa, a->sha);

    if (ntohs(a->oper) == ARP_OP_REQ && tpa == dev->ip) {
        /* send reply */
        arp_pkt_t *r = (arp_pkt_t *)skb->data;
        r->oper = htons(ARP_OP_REPLY);
        memcpy(r->tha, a->sha, 6);
        r->tpa = a->spa;
        memcpy(r->sha, dev->mac, 6);
        r->spa = htonl(dev->ip);

        /* r and a are one buffer: sha is ours by now, tha holds the asker's */
        eth_hdr_t *eh = (eth_hdr_t *)skb_push(skb, sizeof(eth_hdr_t));
        memcpy(eh->dst, r->tha, 6);
        memcpy(eh->src, dev->mac, 6);
        eh->type = htons(ETH_P_ARP);
        netdev_tx(dev, skb);
    } else {
        skb_free(skb);
    }
}
