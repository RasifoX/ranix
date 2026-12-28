/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── the Wi-Fi core: keys and CCMP ──────────────────────────────────────
 * The keys the supplicant installs (NEW_KEY), CCMP-128 around a frame (IEEE
 * 802.11-2020 12.5.3) and its packet numbers.
 *
 * A packet number must never be used twice with one key: the same key stream
 * would cover two frames. So the number is not the installer's business. The
 * same key put where it already is changes nothing (a replayed handshake message
 * makes a supplicant do that, "KRACK", 2017), and every radio remembers its last
 * keys, by a salted hash, with the numbers they reached: one that comes back,
 * after a DEL_KEY or for another peer, goes on from there, in both directions.
 * A key that sends is in one place at a time.
 * ───────────────────────────────────────────────────────────────────────── */

#include "wifi_core.h"
#include <kernel/net/net.h>
#include <kernel/csprng.h>
#include <kernel/lib/sha256.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/mm/heap.h>
#include <kernel/time.h>
#include <kernel/errno.h>
#include <uapi/nl80211.h>

#define PN_MAX    ((1ull << 48) - 1)
#define PAST_KEYS 32

struct past_key { uint8_t h[16]; uint64_t used, tx_pn, rx_pn[WIFI_NTID]; };
struct wifi_key_past { uint8_t salt[16]; uint64_t n; struct past_key k[PAST_KEYS]; };

void wifi_key_put(wifi_key_t *k)
{
    if (!k || __atomic_sub_fetch(&k->refs, 1, __ATOMIC_ACQ_REL)) return;
    wifi_wipe(k, sizeof(*k));
    kfree(k);
}

/* ── the numbers of keys that were here before ────────────────────────── */

static int past_hash(wiphy_t *w, const uint8_t *tk, uint8_t out[16])
{
    if (!w->past) {
        w->past = kmalloc(sizeof(*w->past));
        if (!w->past) return -ENOMEM;
        memset(w->past, 0, sizeof(*w->past));
        csprng_bytes(w->past->salt, sizeof w->past->salt);
    }
    sha256_t c;
    uint8_t d[SHA256_DIGEST_SIZE];
    sha256_init(&c);
    sha256_update(&c, w->past->salt, sizeof w->past->salt);
    sha256_update(&c, tk, WIFI_TK_LEN);
    sha256_final(&c, d);
    memcpy(out, d, 16);
    wifi_wipe(&c, sizeof c);
    return 0;
}

static struct past_key *past_find(wiphy_t *w, const uint8_t h[16])
{
    for (int i = 0; i < PAST_KEYS; i++)
        if (w->past->k[i].used && !memcmp(w->past->k[i].h, h, 16)) return &w->past->k[i];
    return NULL;
}

static void past_store(wiphy_t *w, const wifi_key_t *k)
{
    uint8_t h[16];
    if (!w->past || past_hash(w, k->tk, h)) return;   /* made when k came */
    struct past_key *p = past_find(w, h);
    if (!p) {
        p = &w->past->k[0];
        for (int i = 1; i < PAST_KEYS; i++) if (w->past->k[i].used < p->used) p = &w->past->k[i];
        memset(p, 0, sizeof(*p));
        memcpy(p->h, h, 16);
    }
    p->used = ++w->past->n;
    if (k->tx_pn > p->tx_pn) p->tx_pn = k->tx_pn;
    for (int t = 0; t < WIFI_NTID; t++) if (k->rx_pn[t] > p->rx_pn[t]) p->rx_pn[t] = k->rx_pn[t];
}

/* ── install and remove ───────────────────────────────────────────────── */

/* where a key of that peer and number is kept; NULL: no such place */
static wifi_key_t **key_slot(wifi_if_t *wif, const uint8_t *addr, int idx, wifi_sta_t **psta)
{
    if (!addr) return idx >= 0 && idx < 4 ? &wif->gkey[idx] : NULL;
    wifi_sta_t *sta = wifi_sta_find(wif, addr);
    if (psta) *psta = sta;
    return sta && idx == 0 ? &sta->key : NULL;
}

wifi_key_t *wifi_key_find(wifi_if_t *wif, const uint8_t *addr, int idx)
{
    wifi_key_t **s = key_slot(wif, addr, idx, NULL);
    return s ? *s : NULL;
}

/* the peer a driver is told for a group key: a station's access point */
static wifi_sta_t *group_sta(wifi_if_t *wif)
{
    return wif->iftype == NL80211_IFTYPE_STATION ? wif->stas : NULL;
}

/* *slot empties. Data is held by the caller. */
static void key_remove(wifi_if_t *wif, wifi_key_t **slot, wifi_sta_t *sta)
{
    wifi_key_t *k = *slot;
    if (!k) return;
    uint64_t f = spin_lock_irq(&wif->lock);
    *slot = NULL;
    k->dead = 1;
    spin_unlock_irq(&wif->lock, f);
    if (k->hw) wif->phy->ops->set_key(wif->phy, sta, k, 0);
    past_store(wif->phy, k);
    /* what was put together under it does not go on under another */
    for (wifi_sta_t *s = wif->stas; s; s = s->next) wifi_frag_purge(s);
    wifi_key_put(k);
}

/* a key that sends, with these bytes, anywhere on this radio but in slot */
static int tk_in_use(wifi_if_t *wif, const uint8_t *tk, wifi_key_t *const *slot, int sends)
{
    int ap = wif->iftype != NL80211_IFTYPE_STATION;
    for (wifi_sta_t *s = wif->stas; s; s = s->next)
        if (&s->key != slot && s->key && !memcmp(s->key->tk, tk, WIFI_TK_LEN)) return 1;
    for (int i = 0; i < 4; i++)
        if ((ap || sends) && &wif->gkey[i] != slot && wif->gkey[i] && !memcmp(wif->gkey[i]->tk, tk, WIFI_TK_LEN)) return 1;
    return 0;
}

int wifi_key_add(wifi_if_t *wif, const wifi_key_req_t *q)
{
    wiphy_t *w = wif->phy;
    wifi_sta_t *sta = NULL;
    if (q->cipher != WLAN_CIPHER_SUITE_CCMP) return -EOPNOTSUPP;
    if (q->tk_len != WIFI_TK_LEN) return -EINVAL;
    if (q->pairwise != (q->addr != NULL)) return -EINVAL;
    if (wif->iftype == NL80211_IFTYPE_STATION ? wif->mlme != WIFI_JOINED : !wif->ap_on) return -ENOLINK;
    wifi_key_t **slot = key_slot(wif, q->addr, q->idx, &sta);
    if (!slot) return q->addr && !sta ? -ENOENT : -EINVAL;
    if (!q->addr) sta = group_sta(wif);
    if (*slot && !memcmp((*slot)->tk, q->tk, WIFI_TK_LEN)) return 0;   /* it is there: its numbers go on */
    int sends = q->pairwise || wif->iftype != NL80211_IFTYPE_STATION;
    if (tk_in_use(wif, q->tk, slot, sends)) return -EEXIST;

    uint8_t h[16];
    int err = past_hash(w, q->tk, h);
    if (err) return err;
    wifi_key_t *k = kmalloc(sizeof(*k));
    if (!k) return -ENOMEM;
    memset(k, 0, sizeof(*k));
    k->refs = 1;
    k->idx = (uint8_t)q->idx;
    k->pairwise = (uint8_t)q->pairwise;
    k->cipher = q->cipher;
    memcpy(k->tk, q->tk, WIFI_TK_LEN);
    aes128_expand(k->rk, k->tk);
    struct past_key *p = past_find(w, h);
    uint64_t seq = q->seq & PN_MAX;
    if (p) k->tx_pn = p->tx_pn;
    for (int t = 0; t < WIFI_NTID; t++) k->rx_pn[t] = p && p->rx_pn[t] > seq ? p->rx_pn[t] : seq;
    /* a station's group key may be told again under another number */
    for (int i = 0; !sends && i < 4; i++) {
        wifi_key_t *o = wif->gkey[i];
        if (!o || memcmp(o->tk, k->tk, WIFI_TK_LEN)) continue;
        for (int t = 0; t < WIFI_NTID; t++) if (o->rx_pn[t] > k->rx_pn[t]) k->rx_pn[t] = o->rx_pn[t];
    }

    wifi_hold(wif, WIFI_HOLD_KEYS);
    key_remove(wif, slot, sta);
    if (w->ops->set_key && w->ops->set_key(w, sta, k, 1)) k->hw = 0;
    past_store(w, k);             /* from now on it is known */
    uint64_t f = spin_lock_irq(&wif->lock);
    *slot = k;
    wif->privacy = 1;             /* nothing in clear from here on, whatever becomes of the key */
    spin_unlock_irq(&wif->lock, f);
    wifi_unhold(wif, WIFI_HOLD_KEYS);
    return 0;
}

int wifi_key_del(wifi_if_t *wif, const uint8_t *addr, int idx)
{
    wifi_sta_t *sta = NULL;
    wifi_key_t **slot = key_slot(wif, addr, idx, &sta);
    if (!slot || !*slot) return -ENOENT;
    wifi_hold(wif, WIFI_HOLD_KEYS);
    key_remove(wif, slot, addr ? sta : group_sta(wif));
    wifi_unhold(wif, WIFI_HOLD_KEYS);
    return 0;
}

void wifi_key_drop_sta(wifi_if_t *wif, wifi_sta_t *sta)
{
    if (!sta->key) return;
    wifi_hold(wif, WIFI_HOLD_KEYS);
    key_remove(wif, &sta->key, sta);
    wifi_unhold(wif, WIFI_HOLD_KEYS);
}

void wifi_key_drop_group(wifi_if_t *wif)
{
    wifi_hold(wif, WIFI_HOLD_KEYS);
    for (int i = 0; i < 4; i++) key_remove(wif, &wif->gkey[i], group_sta(wif));
    wifi_unhold(wif, WIFI_HOLD_KEYS);
}

/* SET_KEY: the group key an access point sends with. A pairwise key is its
 * peer's only one, so there is nothing to choose. */
int wifi_key_default(wifi_if_t *wif, int idx, int multicast)
{
    if (idx < 0 || idx > 3) return -EINVAL;
    if (!multicast) return 0;
    if (!wif->gkey[idx]) return -ENOENT;
    uint64_t f = spin_lock_irq(&wif->lock);
    wif->gtx = (uint8_t)idx;
    spin_unlock_irq(&wif->lock, f);
    return 0;
}

/* ── CCMP ─────────────────────────────────────────────────────────────── */

void wifi_ccmp_put_hdr(uint8_t *p, uint8_t keyid, uint64_t pn)
{
    p[0] = (uint8_t)pn;
    p[1] = (uint8_t)(pn >> 8);
    p[2] = 0;
    p[3] = (uint8_t)(0x20 | keyid << 6);   /* ExtIV */
    p[4] = (uint8_t)(pn >> 16);
    p[5] = (uint8_t)(pn >> 24);
    p[6] = (uint8_t)(pn >> 32);
    p[7] = (uint8_t)(pn >> 40);
}

/* the additional data and the nonce of a data frame (12.5.3.3.3, 12.5.3.3.4):
 * the header without what a retry changes; three addresses */
static uint32_t ccmp_aad(const uint8_t *f, uint64_t pn, uint8_t aad[24], uint8_t nonce[13])
{
    int qos = (f[0] & 0x8c) == (FC_DATA | FC_QOS);
    uint8_t tid = qos ? f[24] & 0x0f : 0;
    aad[0] = f[0] & 0x8f;
    aad[1] = (uint8_t)((f[1] & ~(0x38 | (qos ? FC1_ORDER : 0))) | FC1_PROTECTED);
    memcpy(aad + 2, f + 4, 18);
    aad[20] = f[22] & 0x0f;
    aad[21] = 0;
    aad[22] = tid;
    aad[23] = 0;
    nonce[0] = tid;
    memcpy(nonce + 1, f + 10, 6);
    for (int i = 0; i < 6; i++) nonce[7 + i] = (uint8_t)(pn >> (40 - 8 * i));
    return qos ? 24 : 22;
}

void wifi_ccmp_seal(const wifi_key_t *k, uint64_t pn, uint8_t *f, uint32_t hl, uint32_t n)
{
    uint8_t aad[24], nonce[13], *b = f + hl + WIFI_CCMP_HDR;
    uint32_t al = ccmp_aad(f, pn, aad, nonce);
    wifi_ccmp_put_hdr(f + hl, k->idx, pn);
    aes128_ccm_seal(k->rk, nonce, aad, al, b, n, b + n);
}

int wifi_ccmp_open(wifi_key_t *k, int tid, uint8_t *f, uint32_t hl, uint32_t len, const wifi_rx_t *rx,
                   uint8_t **body, uint32_t *blen, uint64_t *ppn)
{
    uint8_t *p = f + hl;
    uint32_t n = len - hl;
    uint64_t pn;
    int hw = rx->flags & WIFI_RX_DECRYPTED;
    if (rx->flags & WIFI_RX_BAD_MIC) return -1;
    if (hw && (rx->flags & WIFI_RX_NO_CCMP_HDR)) {
        if (rx->keyid != k->idx) return -1;
        pn = rx->pn;
    } else {
        if (n < WIFI_CCMP_HDR || !(p[3] & 0x20) || p[3] >> 6 != k->idx) return -1;
        pn = (uint64_t)p[7] << 40 | (uint64_t)p[6] << 32 | (uint64_t)p[5] << 24 | (uint64_t)p[4] << 16 |
             (uint64_t)p[1] << 8 | p[0];
        p += WIFI_CCMP_HDR;
        n -= WIFI_CCMP_HDR;
    }
    if (!(hw && (rx->flags & WIFI_RX_NO_MIC))) {
        if (n < WIFI_CCMP_MIC) return -1;
        n -= WIFI_CCMP_MIC;
    }
    if (pn <= k->rx_pn[tid]) return -1;      /* a replay */
    if (!hw) {
        uint8_t aad[24], nonce[13];
        uint32_t al = ccmp_aad(f, pn, aad, nonce);
        if (aes128_ccm_open(k->rk, nonce, aad, al, p, n, p + n)) return -1;
    }
    k->rx_pn[tid] = pn;                      /* only now: a forged one moves nothing */
    *body = p;
    *blen = n;
    *ppn = pn;
    return 0;
}
