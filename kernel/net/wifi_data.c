/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── the Wi-Fi core: the data path ──────────────────────────────────────
 * Sending: the stack's 802.3 frames wait in the interface's queue and one
 * sender at a time takes them, so packet numbers and sequence numbers leave in
 * order without a lock held over the cipher. The header, the LLC/SNAP of
 * RFC 1042, CCMP, the driver's tx.
 *
 * Receiving: in the core's thread, one frame after the other. A frame is hostile
 * until shown otherwise: each length is checked before it is used, and what is
 * wrong is dropped without an answer. The rules against the known attacks:
 * - once the network has a key (or said it wants one), only EAPOL is taken in
 *   clear, whole, and only to our own address or the PAE group;
 * - fragments go together only if all were encrypted, with one key, and their
 *   packet numbers follow each other; a cache is emptied with its key (the 2021
 *   "FragAttacks"); at most WIFI_FRAGS at once per peer, 2 s, 2304 bytes;
 * - an aggregate whose first address is an LLC header was a plain frame with
 *   its (unprotected) aggregate bit turned on: dropped;
 * - to a group: never fragments or aggregates, and only the group key opens it;
 *   to one station: only the pairwise key.
 * ───────────────────────────────────────────────────────────────────────── */

#include "wifi_core.h"
#include <kernel/net/net.h>
#include <kernel/proc.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/time.h>
#include <kernel/errno.h>
#include <uapi/nl80211.h>

#define TXQ_MAX      512
#define FRAG_NS      (2ull * 1000000000)
#define MSDU_MAX     2304
#define ETHERTYPE_PAE 0x888e
#define PN_LAST      ((1ull << 48) - 1)

static const uint8_t snap[6] = { 0xaa, 0xaa, 0x03, 0, 0, 0 };          /* RFC 1042 */
static const uint8_t snap_bridge[6] = { 0xaa, 0xaa, 0x03, 0, 0, 0xf8 };   /* 802.1H */

/* ── the queue ────────────────────────────────────────────────────────── */

int wifi_dev_tx(netdev_t *d, skb_t *skb)
{
    wifi_if_t *wif = d->wif;
    skb->next = NULL;
    uint64_t f = spin_lock_irq(&wif->txq_lock);
    int ok = d->link_up && wif->txq_len < TXQ_MAX && skb->len >= 14;
    if (ok) {
        if (wif->txq_tail) wif->txq_tail->next = skb;
        else               wif->txq_head = skb;
        wif->txq_tail = skb;
        wif->txq_len++;
    }
    spin_unlock_irq(&wif->txq_lock, f);
    if (ok) return 0;
    skb_free(skb);
    return -ENETDOWN;
}

static skb_t *txq_take(wifi_if_t *wif)
{
    uint64_t f = spin_lock_irq(&wif->txq_lock);
    skb_t *s = wif->txq_head;
    if (s) {
        wif->txq_head = s->next;
        if (!wif->txq_head) wif->txq_tail = NULL;
        wif->txq_len--;
    }
    spin_unlock_irq(&wif->txq_lock, f);
    return s;
}

void wifi_txq_purge(wifi_if_t *wif)
{
    skb_t *s;
    while ((s = txq_take(wif))) skb_free(s);
}

/* ── one frame out ────────────────────────────────────────────────────── */

/* the TID of an 802.3 frame: the class of its DSCP; one the network wants an
 * admission for goes as best effort */
static uint8_t tid_of(const wifi_if_t *wif, const uint8_t *e, uint32_t len, uint16_t type)
{
    static const uint8_t ac[8] = { 0, 1, 1, 0, 2, 2, 3, 3 };
    uint8_t t = 0;
    if (type == 0x0800 && len >= 16) t = e[15] >> 5;
    else if (type == 0x86dd && len >= 15) t = (e[14] & 0x0f) >> 1;
    else if (type == ETHERTYPE_PAE) t = 7;
    return wif->iftype == NL80211_IFTYPE_STATION && wif->conf.edca[ac[t]].acm ? 0 : t;
}

/* what the header needs, taken under wif->lock */
typedef struct { wifi_sta_t *sta; wifi_key_t *key; uint64_t pn; uint16_t seq; uint8_t tid; } tx_plan_t;

/* May this frame leave, to whom and with what? 0, or -1: it is dropped. */
static int tx_plan(wifi_if_t *wif, const uint8_t *e, uint32_t len, uint16_t type, tx_plan_t *p)
{
    int eapol = type == ETHERTYPE_PAE, ap = wif->iftype == NL80211_IFTYPE_AP, group = 0;
    wifi_sta_t *sta;
    if (ap) {
        if (!wif->ap_on) return -1;
        group = mac_group(e);
        sta = group ? NULL : wifi_sta_find(wif, e);
        if (group && eapol) return -1;
    } else {
        sta = wif->mlme == WIFI_JOINED ? wif->stas : NULL;
    }
    if (!sta && !group) return -1;
    if (sta && sta->state < WIFI_STA_ASSOC) return -1;
    if (sta && !eapol && sta->state != WIFI_STA_AUTHORIZED) return -1;
    wifi_key_t *k = sta ? sta->key : wif->gkey[wif->gtx];
    if (eapol && wif->no_encrypt) k = NULL;
    else if (!k && wif->privacy && !eapol) return -1;
    if (k) {
        if (k->tx_pn >= PN_LAST) return -1;   /* the key is used up: a new one must come */
        if (!(k->hw & WIFI_KEY_HW_TX_HDR)) p->pn = ++k->tx_pn;
        __atomic_add_fetch(&k->refs, 1, __ATOMIC_RELAXED);
    }
    p->key = k;
    p->sta = sta;
    p->tid = sta && sta->qos ? tid_of(wif, e, len, type) : WIFI_TID_NONE;
    if (sta) {
        __atomic_add_fetch(&sta->refs, 1, __ATOMIC_RELAXED);
        sta->tx_packets++;
        sta->tx_bytes += len;
    }
    p->seq = p->tid == WIFI_TID_NONE ? __atomic_fetch_add(&wif->seq, 1, __ATOMIC_RELAXED) : sta->tx_seq[p->tid]++;
    return 0;
}

static int tx_one(wifi_if_t *wif, const uint8_t *e, uint32_t len)
{
    wiphy_t *w = wif->phy;
    uint16_t type = (uint16_t)(e[12] << 8 | e[13]);
    tx_plan_t p = { 0 };
    uint32_t n = len - 14;
    if (n > MSDU_MAX - 8) return -EMSGSIZE;
    if (type < 0x600) {              /* 802.3: a length, and LLC follows */
        if (type > n) return -EINVAL;
        n = type;
    }
    uint64_t fl = spin_lock_irq(&wif->lock);
    int no = tx_plan(wif, e, len, type, &p);
    spin_unlock_irq(&wif->lock, fl);
    if (no) return -ENETDOWN;

    uint8_t *f = wif->tx_buf;
    uint32_t hl = WIFI_HDR_LEN;
    int ap = wif->iftype == NL80211_IFTYPE_AP;
    memset(f, 0, 26);
    f[0] = FC_DATA;
    f[1] = (uint8_t)((ap ? FC1_FROMDS : FC1_TODS) | (p.key ? FC1_PROTECTED : 0));
    memcpy(f + 4,  ap ? e : p.sta->addr, 6);
    memcpy(f + 10, wif->dev->mac, 6);
    memcpy(f + 16, ap ? e + 6 : e, 6);
    put16(f + 22, (uint32_t)p.seq << 4);
    if (p.tid != WIFI_TID_NONE) {
        f[0] |= FC_QOS;
        f[24] = p.tid;
        hl += 2;
    }
    int hdr = p.key && !(p.key->hw & WIFI_KEY_HW_TX_HDR);
    uint8_t *b = f + hl + (hdr ? WIFI_CCMP_HDR : 0);
    uint32_t bl = 0;
    if (type >= 0x600) {
        memcpy(b, type == 0x8137 || type == 0x80f3 ? snap_bridge : snap, 6);
        memcpy(b + 6, e + 12, 2);
        bl = 8;
    }
    memcpy(b + bl, e + 14, n);
    bl += n;
    uint32_t total = (uint32_t)(b - f) + bl;
    wifi_tx_t t = { .sta = p.sta, .tid = p.tid };
    if (p.key && (p.key->hw & WIFI_KEY_HW_TX)) {
        t.key = p.key;
        if (hdr) wifi_ccmp_put_hdr(f + hl, p.key->idx, p.pn);
    } else if (p.key) {
        wifi_ccmp_seal(p.key, p.pn, f, hl, bl);
        total += WIFI_CCMP_MIC;
    }
    if (type == ETHERTYPE_PAE) t.flags |= WIFI_TX_EAPOL;
    if (!p.sta) t.flags |= WIFI_TX_NOACK;
    int err = w->ops->tx(w, f, total, &t);
    if (err && p.sta) p.sta->tx_failed++;
    wifi_key_put(p.key);
    if (p.sta) wifi_sta_put(p.sta);
    return err;
}

/* the one sender: takes what is queued unless data is held */
int wifi_dev_flush(netdev_t *d)
{
    wifi_if_t *wif = d->wif;
    /* Between "queued" and "is one sending?" here, and between "done" and "is there
     * more?" below, a full barrier: else both could look before the other wrote, and
     * the frame would lie there. */
    do {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (__atomic_exchange_n(&wif->tx_busy, 1, __ATOMIC_SEQ_CST)) return 0;   /* that one takes ours */
        skb_t *s;
        while (!__atomic_load_n(&wif->tx_hold, __ATOMIC_SEQ_CST) && !wif->phy->tx_stopped && (s = txq_take(wif))) {
            if (tx_one(wif, s->data, s->len)) atomic_fetch_add64(&d->tx_dropped, 1);
            skb_free(s);
        }
        __atomic_store_n(&wif->tx_busy, 0, __ATOMIC_SEQ_CST);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
    } while (__atomic_load_n(&wif->txq_len, __ATOMIC_SEQ_CST) && !__atomic_load_n(&wif->tx_hold, __ATOMIC_SEQ_CST) &&
             !__atomic_load_n(&wif->phy->tx_stopped, __ATOMIC_SEQ_CST));
    return 0;
}

void wifi_hold(wifi_if_t *wif, uint32_t why)
{
    __atomic_fetch_or(&wif->tx_hold, why, __ATOMIC_SEQ_CST);
    while (__atomic_load_n(&wif->tx_busy, __ATOMIC_SEQ_CST)) task_sleep_until(kernel_ticks + 1);
}

void wifi_unhold(wifi_if_t *wif, uint32_t why)
{
    __atomic_fetch_and(&wif->tx_hold, ~why, __ATOMIC_SEQ_CST);
    wifi_kick();                     /* the thread sends what waited */
}

void wifi_tx_stop(wiphy_t *w) { w->tx_stopped = 1; }
void wifi_tx_wake(wiphy_t *w)
{
    w->tx_stopped = 0;
    wifi_kick();
}

int wifi_send_null(wifi_if_t *wif, wifi_sta_t *sta, uint32_t token)
{
    uint8_t f[WIFI_HDR_LEN];
    int ap = wif->iftype == NL80211_IFTYPE_AP;
    wifi_put_hdr(wif, f, FC_NULL, sta->addr, ap ? wif->dev->mac : sta->addr);
    f[1] = ap ? FC1_FROMDS : FC1_TODS;
    wifi_tx_t t = { .sta = sta, .tid = WIFI_TID_NONE, .flags = token ? WIFI_TX_STATUS : 0, .token = token };
    return wif->phy->ops->tx(wif->phy, f, sizeof f, &t);
}

/* ── one frame in ─────────────────────────────────────────────────────── */

static void frag_drop(wifi_frag_t *g)
{
    if (g->skb) skb_free(g->skb);
    memset(g, 0, sizeof(*g));
}

void wifi_frag_purge(wifi_sta_t *sta)
{
    for (int i = 0; i < WIFI_FRAGS; i++) frag_drop(&sta->frag[i]);
}

/* One MSDU (LLC and payload) from sa to da to the stack, if the port lets it */
static void deliver(wifi_if_t *wif, wifi_sta_t *sta, const uint8_t *da, const uint8_t *sa,
                    const uint8_t *p, uint32_t n, int clear, int agg)
{
    static const uint8_t pae_group[6] = { 0x01, 0x80, 0xc2, 0, 0, 0x03 };
    netdev_t *d = wif->dev;
    uint16_t type = 0;
    int ap = wif->iftype == NL80211_IFTYPE_AP;
    if (n > MSDU_MAX) goto drop;
    if (n >= 8 && (!memcmp(p, snap, 6) || !memcmp(p, snap_bridge, 6))) {
        type = (uint16_t)(p[6] << 8 | p[7]);
        if (type >= 0x600) { p += 8; n -= 8; }
        else type = 0;
    }
    if (type == ETHERTYPE_PAE) {
        if (agg || !(mac_eq(da, d->mac) || mac_eq(da, pae_group))) goto drop;
    } else if (clear || sta->state != WIFI_STA_AUTHORIZED) {
        goto drop;
    }
    if (!ap && mac_group(da) && mac_eq(sa, d->mac)) return;   /* our own, sent on by the access point */

    skb_t *s = skb_alloc_big(14 + n);
    if (!s) goto drop;
    memcpy(s->data, da, 6);
    memcpy(s->data + 6, sa, 6);
    if (!type) type = (uint16_t)n;
    s->data[12] = (uint8_t)(type >> 8);
    s->data[13] = (uint8_t)type;
    memcpy(s->data + 14, p, n);
    s->len = (uint16_t)(14 + n);
    sta->rx_packets++;
    sta->rx_bytes += n;
    /* an access point passes on what is for its other stations; never EAPOL */
    if (ap && type != ETHERTYPE_PAE && !mac_eq(da, d->mac)) {
        wifi_sta_t *to = mac_group(da) ? NULL : wifi_sta_find(wif, da);
        if (to || mac_group(da)) {
            skb_t *c = to ? s : skb_alloc_big(s->len);
            if (c && c != s) { memcpy(c->data, s->data, s->len); c->len = s->len; }
            if (c) { wifi_dev_tx(d, c); wifi_kick(); }
            if (to) return;
        }
    }
    netdev_rx_enqueue(d, s);
    return;
drop:
    sta->rx_dropped++;
}

/* an A-MSDU: subframes of DA, SA, length (big-endian), MSDU, padded to 4 */
static void deliver_amsdu(wifi_if_t *wif, wifi_sta_t *sta, const uint8_t *p, uint32_t n)
{
    int ap = wif->iftype == NL80211_IFTYPE_AP;
    /* all of it is looked at before any of it is taken */
    for (uint32_t o = 0; o < n;) {
        if (n - o < 14) { sta->rx_dropped++; return; }
        uint32_t l = (uint32_t)p[o + 12] << 8 | p[o + 13];
        if (l > n - o - 14 || l > MSDU_MAX || (!o && !memcmp(p, snap, 6))) { sta->rx_dropped++; return; }
        o += (14 + l + 3) & ~3u;
    }
    for (uint32_t o = 0; o < n;) {
        const uint8_t *s = p + o;
        uint32_t l = (uint32_t)s[12] << 8 | s[13];
        /* the inner addresses must be ones the outer header could have had */
        int ok = ap ? mac_eq(s + 6, sta->addr) : mac_eq(s, wif->dev->mac) || mac_group(s);
        if (ok) deliver(wif, sta, s, s + 6, s + 14, l, 0, 1);
        else sta->rx_dropped++;
        o += (14 + l + 3) & ~3u;
    }
}

/* A fragment: the whole MSDU in *p, *n when it was the last one (then the slot
 * returned holds it: the caller drops it), NULL while some are missing or when it
 * does not fit. */
static wifi_frag_t *defrag(wifi_sta_t *sta, int tid, uint16_t sc, int more, wifi_key_t *key, uint64_t pn,
                           const uint8_t **p, uint32_t *n)
{
    uint64_t now = mono_ns();
    uint8_t no = sc & 15;
    uint32_t sn = sc >> 4;
    wifi_frag_t *g = NULL, *old = &sta->frag[0];
    for (int i = 0; i < WIFI_FRAGS; i++) {
        wifi_frag_t *e = &sta->frag[i];
        if (e->skb && now - e->t0 > FRAG_NS) frag_drop(e);
        if (e->skb && e->tid == tid && e->sn == sn) g = e;
        if (!e->skb || (old->skb && e->t0 < old->t0)) old = e;
    }
    if (!no) {
        if (g) old = g;
        frag_drop(old);
        old->skb = skb_alloc_big(MSDU_MAX);
        if (!old->skb) return NULL;
        old->skb->len = 0;
        old->sn = sn;
        old->tid = (uint8_t)tid;
        old->key = key;
        old->t0 = now;
        g = old;
    } else {
        if (!g) return NULL;
        if (no != g->next || key != g->key || (key && pn != g->pn + 1) || !*n) { frag_drop(g); return NULL; }
    }
    if (g->skb->len + *n > MSDU_MAX) { frag_drop(g); return NULL; }
    memcpy(g->skb->data + g->skb->len, *p, *n);
    g->skb->len = (uint16_t)(g->skb->len + *n);
    g->next = (uint8_t)(no + 1);
    g->pn = pn;
    if (more) return NULL;
    *p = g->skb->data;
    *n = g->skb->len;
    return g;
}

void wifi_rx_data(wifi_if_t *wif, uint8_t *f, uint32_t len, const wifi_rx_t *rx)
{
    int ap = wif->iftype == NL80211_IFTYPE_AP;
    uint32_t hl = WIFI_HDR_LEN;
    int qos = f[0] & FC_QOS, tid = WIFI_TID_NONE, agg = 0;
    if ((f[1] & (FC1_TODS | FC1_FROMDS)) != (ap ? FC1_TODS : FC1_FROMDS)) return;   /* no four-address frames */
    if (qos) hl += 2;
    if (qos && (f[1] & FC1_ORDER)) hl += 4;     /* HT control */
    if (len < hl) return;
    if (qos) { tid = f[24] & 15; agg = f[24] >> 7; }
    const uint8_t *a1 = f + 4, *a2 = f + 10, *a3 = f + 16;
    int group = mac_group(a1);
    if (group ? ap : !mac_eq(a1, wif->dev->mac)) return;
    if (ap ? !wif->ap_on : wif->mlme != WIFI_JOINED) return;
    wifi_sta_t *sta = wifi_sta_find(wif, a2);
    if (!sta || sta->state < WIFI_STA_ASSOC) {
        if (ap && !mac_group(a2)) nl80211_unexpected(wif, a2);   /* class 3 from a stranger */
        return;
    }
    sta->rx_ns = mono_ns();
    sta->signal_dbm = rx->signal_dbm;
    if (rx->rate) sta->rx_rate = rx->rate;
    if (!ap) wif->beacon_ns = sta->rx_ns;
    if (f[0] & 0x40) return;                    /* no data in it */
    if (f[0] & 0x30) return;                    /* CF-Ack and the like: nobody sends them */

    uint16_t sc = get16(f + 22);
    int more = f[1] & FC1_MOREFRAG, frag = more || (sc & 15);
    if (!group && (f[1] & FC1_RETRY) && sta->rx_seen[tid] && sta->rx_last[tid] == sc) return;   /* heard already */
    if (frag && (group || agg)) goto drop;

    uint8_t *p = f + hl;
    uint32_t n = len - hl;
    uint64_t pn = 0;
    wifi_key_t *key = NULL;
    if (f[1] & FC1_PROTECTED) {
        if (!group) {
            key = sta->key;
        } else {
            int id = rx->flags & WIFI_RX_NO_CCMP_HDR ? rx->keyid & 3 : n >= WIFI_CCMP_HDR ? p[3] >> 6 : 0;
            key = wif->gkey[id];
        }
        if (!key || wifi_ccmp_open(key, tid, f, hl, len, rx, &p, &n, &pn)) goto drop;
    } else if (wif->privacy || sta->key) {
        /* in clear only a whole EAPOL frame */
        if (frag || agg || group || n < 8 || memcmp(p, snap, 6) || p[6] != 0x88 || p[7] != 0x8e) goto drop;
    }
    if (!group) { sta->rx_last[tid] = sc; sta->rx_seen[tid] = 1; }
    if (agg) { deliver_amsdu(wif, sta, p, n); return; }
    const uint8_t *m = p;
    wifi_frag_t *g = NULL;
    if (frag && !(g = defrag(sta, tid, sc, more, key, pn, &m, &n))) return;
    deliver(wif, sta, ap ? a3 : a1, ap ? a2 : a3, m, n, !key && (wif->privacy || sta->key), 0);
    if (g) frag_drop(g);
    return;
drop:
    sta->rx_dropped++;
}
