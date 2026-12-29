/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── the Wi-Fi core: scanning, the BSS table, access-point beacons ──────
 * One kernel thread ("wifi") does every radio's work that no system call does:
 * the frames the driver heard (wifi_rx only queues them), a join's timers
 * (wifi_mlme.c), data that had to wait, and what is timed here: a scan steps
 * through its channels (tune, send probe requests where the channel allows
 * transmitting, listen for the dwell time), unless the firmware scans; an access
 * point sends its beacon every beacon interval. A joined station returns to its
 * own channel after each other one, for a beacon and the data. Received beacons and probe responses go into
 * the radio's BSS table while a scan runs, newest first, and leave it 30 s
 * after they were last heard (Linux's lifetime, which NetworkManager and
 * wpa_supplicant expect).
 *
 * The frame layouts are IEEE 802.11-2020: 9.3.3.3 (beacon), 9.3.3.9/9.3.3.10
 * (probe request/response), 9.4.2.2 (SSID), 9.4.2.3/9.4.2.13 (rates), 9.4.2.4
 * (DS parameter set). The sequence and timing follow FreeBSD's ieee80211_scan
 * (active dwell short, passive long), not any Linux code.
 * ───────────────────────────────────────────────────────────────────────── */

#include "wifi_core.h"
#include <kernel/net/net.h>
#include <kernel/proc.h>
#include <kernel/time.h>
#include <kernel/board.h>
#include <kernel/kprintf.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>
#include <kernel/errno.h>
#include <uapi/nl80211.h>

#define DWELL_ACTIVE_NS   (30ull * 1000000)    /* a probe answered within ~10 ms */
#define DWELL_PASSIVE_NS  (110ull * 1000000)   /* one beacon interval and a little */
#define BSS_LIFETIME_NS   (30ull * 1000000000)
#define BSS_MAX           64
#define TU_NS             1024000ull            /* one time unit: 1024 us */
#define IDLE_NS           (1000ull * 1000000)

#define DWELL_HOME_NS     (120ull * 1000000)   /* between two channels while joined */
#define RXQ_MAX           1024
#define HDR_LEN           WIFI_HDR_LEN
#define FIXED_LEN     12    /* timestamp, beacon interval, capability */

static process_t *wifi_task;
static volatile int wifi_task_started, wifi_work;

void wifi_kick(void)
{
    __atomic_store_n(&wifi_work, 1, __ATOMIC_SEQ_CST);
    if (wifi_task) task_wake(wifi_task);
}

/* ── the BSS table ────────────────────────────────────────────────────── */

static void bss_free(wifi_bss_t *b)
{
    if (b->ies) kfree(b->ies);
    kfree(b);
}

/* drop what was heard too long ago, and everything with flush, but never the
 * network this radio is in (bss_lock held) */
static void bss_expire(wiphy_t *w, uint64_t now, int flush)
{
    wifi_bss_t **pp = &w->bss;
    while (*pp) {
        wifi_bss_t *b = *pp;
        if ((flush || now - b->seen_ns > BSS_LIFETIME_NS) &&
            !(w->wif->mlme != WIFI_IDLE && mac_eq(b->bssid, w->wif->conf.bssid))) {
            *pp = b->next;
            bss_free(b);
            w->nbss--;
            w->bss_generation++;
        } else {
            pp = &b->next;
        }
    }
}

/* The channel a network says it is on. At 2.4 GHz a channel is wider than the
 * step to the next, so a beacon is heard on the neighbours too, and a join on
 * one of those fails. The DSSS parameter set names it, or the primary channel
 * of the HT operation (802.11-2020, 9.4.2.4 and 9.4.2.56). */
static uint16_t bss_freq(const wiphy_t *w, const uint8_t *ies, uint32_t len, uint16_t heard)
{
    uint8_t n;
    const uint8_t *c = wifi_ie(ies, len, 3, &n);
    if (heard > 2484) return heard;
    if (!c || n != 1) c = wifi_ie(ies, len, 61, &n);
    if (!c || !n || !*c || *c > 14) return heard;
    uint16_t f = (uint16_t)(*c == 14 ? 2484 : 2407 + 5 * *c);
    return wifi_chan_find(w, f) ? f : heard;
}

/* a beacon or probe response: its sender into the table, or refreshed */
static void bss_update(wiphy_t *w, const uint8_t *f, uint32_t len, uint16_t freq, int dbm)
{
    if (len < HDR_LEN + FIXED_LEN || len > HDR_LEN + FIXED_LEN + 2304 || !mac_eq(f + 10, f + 16) || mac_group(f + 10)) return;
    if (!wifi_ies_ok(f + HDR_LEN + FIXED_LEN, len - HDR_LEN - FIXED_LEN)) return;
    uint32_t ielen = len - HDR_LEN - FIXED_LEN;
    freq = bss_freq(w, f + HDR_LEN + FIXED_LEN, ielen, freq);
    uint8_t *ies = kmalloc(ielen ? ielen : 1);
    wifi_bss_t *nb = kmalloc(sizeof(*nb));
    if (!ies || !nb) { if (ies) kfree(ies); if (nb) kfree(nb); return; }
    memcpy(ies, f + HDR_LEN + FIXED_LEN, ielen);
    memset(nb, 0, sizeof(*nb));
    memcpy(nb->bssid, f + 16, 6);
    nb->freq = freq;
    nb->tsf = get64(f + HDR_LEN);
    memcpy(&nb->beacon_int, f + HDR_LEN + 8, 2);
    memcpy(&nb->capab, f + HDR_LEN + 10, 2);
    nb->signal_mbm = dbm * 100;
    nb->seen_ns = mono_ns();
    nb->ies = ies;
    nb->ies_len = (uint16_t)ielen;
    nb->from_beacon = f[0] == FC_BEACON;

    uint64_t fl = spin_lock_irq(&w->bss_lock);
    wifi_bss_t **pp = &w->bss;
    for (; *pp; pp = &(*pp)->next)
        if (!memcmp((*pp)->bssid, nb->bssid, 6) && (*pp)->freq == freq) break;
    wifi_bss_t *old = *pp;
    if (old) { *pp = old->next; w->nbss--; }
    if (w->nbss >= BSS_MAX) bss_expire(w, nb->seen_ns, 0);
    if (w->nbss < BSS_MAX) {
        nb->next = w->bss;
        w->bss = nb;
        w->nbss++;
        nb = NULL;
    }
    w->bss_generation++;
    spin_unlock_irq(&w->bss_lock, fl);
    if (old) bss_free(old);
    if (nb) bss_free(nb);
}

int wifi_bss_snapshot(wiphy_t *w, wifi_bss_t **out)
{
    for (int tries = 0; tries < 4; tries++) {
        uint64_t fl = spin_lock_irq(&w->bss_lock);
        bss_expire(w, mono_ns(), 0);
        size_t need = 0;
        int n = 0;
        for (wifi_bss_t *b = w->bss; b; b = b->next) { need += b->ies_len; n++; }
        spin_unlock_irq(&w->bss_lock, fl);
        uint8_t *buf = kmalloc(n * sizeof(wifi_bss_t) + need + 1);
        if (!buf) return -ENOMEM;
        fl = spin_lock_irq(&w->bss_lock);
        size_t need2 = 0;
        int n2 = 0;
        for (wifi_bss_t *b = w->bss; b; b = b->next) { need2 += b->ies_len; n2++; }
        if (n2 != n || need2 != need) {   /* changed meanwhile: size it again */
            spin_unlock_irq(&w->bss_lock, fl);
            kfree(buf);
            continue;
        }
        wifi_bss_t *arr = (wifi_bss_t *)buf;
        uint8_t *ie = buf + n * sizeof(wifi_bss_t);
        int i = 0;
        for (wifi_bss_t *b = w->bss; b; b = b->next, i++) {
            arr[i] = *b;
            memcpy(ie, b->ies, b->ies_len);
            arr[i].ies = ie;
            arr[i].next = NULL;
            ie += b->ies_len;
        }
        spin_unlock_irq(&w->bss_lock, fl);
        *out = arr;
        return n;
    }
    return -EAGAIN;
}

int wifi_bss_get(wiphy_t *w, const uint8_t *bssid, uint16_t freq, wifi_bss_t *out)
{
    int err = -ENOENT;
    uint64_t fl = spin_lock_irq(&w->bss_lock);
    for (wifi_bss_t *b = w->bss; b; b = b->next) {
        if (!mac_eq(b->bssid, bssid) || (freq && b->freq != freq)) continue;
        *out = *b;
        out->next = NULL;
        out->ies = kmalloc(b->ies_len ? b->ies_len : 1);
        err = out->ies ? 0 : -ENOMEM;
        if (!err) memcpy(out->ies, b->ies, b->ies_len);
        break;
    }
    spin_unlock_irq(&w->bss_lock, fl);
    return err;
}

/* ── frames ───────────────────────────────────────────────────────────── */

static int chan_of(uint16_t freq)
{
    if (freq == 2484) return 14;
    if (freq < 4000) return (freq - 2407) / 5;
    return (freq - 5000) / 5;
}

uint32_t wifi_put_ie(uint8_t *p, uint8_t id, const void *data, uint8_t n)
{
    p[0] = id;
    p[1] = n;
    memcpy(p + 2, data, n);
    return 2u + n;
}

/* the management header: to da, from us, BSSID bssid */
uint32_t wifi_put_hdr(wifi_if_t *wif, uint8_t *p, uint8_t fc, const uint8_t *da, const uint8_t *bssid)
{
    memset(p, 0, HDR_LEN);
    p[0] = fc;
    memcpy(p + 4, da, 6);
    memcpy(p + 10, wif->dev->mac, 6);
    memcpy(p + 16, bssid, 6);
    uint16_t sc = (uint16_t)(__atomic_fetch_add(&wif->seq, 1, __ATOMIC_RELAXED) << 4);
    memcpy(p + 22, &sc, 2);
    return HDR_LEN;
}

/* a probe request for one SSID (len 0: any) on freq */
static void send_probe(wifi_if_t *wif, uint16_t freq, const uint8_t *ssid, uint8_t slen)
{
    static const uint8_t bcast[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
    static const uint8_t r2[] = { 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24 };   /* 1 2 5.5 11 basic, 6 9 12 18 */
    static const uint8_t x2[] = { 0x30, 0x48, 0x60, 0x6c };                           /* 24 36 48 54 */
    static const uint8_t r5[] = { 0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c };   /* 6 9 12 18 24 36 48 54 */
    uint8_t f[HDR_LEN + 2 + WIFI_SSID_MAX + 10 + 6 + 3 + WIFI_SCAN_IE_MAX];
    uint32_t n = wifi_put_hdr(wif, f, FC_PROBE_REQ, bcast, bcast);
    n += wifi_put_ie(f + n, 0, ssid, slen);
    if (freq < 4000) {
        n += wifi_put_ie(f + n, 1, r2, sizeof r2);
        n += wifi_put_ie(f + n, 50, x2, sizeof x2);
    } else {
        n += wifi_put_ie(f + n, 1, r5, sizeof r5);
    }
    uint8_t ch = (uint8_t)chan_of(freq);
    n += wifi_put_ie(f + n, 3, &ch, 1);
    if (wif->scan && wif->scan->ie_len) {
        memcpy(f + n, wif->scan->ie, wif->scan->ie_len);
        n += wif->scan->ie_len;
    }
    wifi_tx_t t = { .tid = WIFI_TID_NONE, .flags = WIFI_TX_MGMT | WIFI_TX_NOACK };
    wif->phy->ops->tx(wif->phy, f, n, &t);
}

/* a driver's frame: into the queue, for the thread. What cannot be a frame, and
 * what nobody here waits for, does not get that far. */
void wifi_rx(wiphy_t *w, const uint8_t *frame, uint32_t len, const wifi_rx_t *rx)
{
    if (len < HDR_LEN || len > WIFI_RX_MAX || !w->wif || (frame[0] & 3)) return;
    if (w->rxq_len >= RXQ_MAX) return;
    skb_t *s = skb_alloc_big(sizeof(*rx) + len);
    if (!s) return;
    memcpy(s->data, rx, sizeof(*rx));
    memcpy(s->data + sizeof(*rx), frame, len);
    s->len = (uint16_t)(sizeof(*rx) + len);
    s->next = NULL;
    uint64_t fl = spin_lock_irq(&w->rxq_lock);
    if (w->rxq_tail) w->rxq_tail->next = s;
    else             w->rxq_head = s;
    w->rxq_tail = s;
    w->rxq_len++;
    spin_unlock_irq(&w->rxq_lock, fl);
    wifi_kick();
}

static void rx_one(wifi_if_t *wif, uint8_t *f, uint32_t len, const wifi_rx_t *rx)
{
    if (wif->dev->admin_down) return;
    switch (f[0] & 0x0c) {
    case 0x00:                       /* management */
        if ((f[0] == FC_BEACON || f[0] == FC_PROBE_RESP) &&
            (wif->scan || (wif->mlme != WIFI_IDLE && mac_eq(f + 16, wif->conf.bssid))))
            bss_update(wif->phy, f, len, rx->freq, rx->signal_dbm);
        wifi_rx_mgmt(wif, f, len, rx);
        break;
    case 0x08:
        wifi_rx_data(wif, f, len, rx);
        break;
    }
}

/* the frames queued, a round of them at most: 1 if some are left */
static int rx_step(wifi_if_t *wif)
{
    wiphy_t *w = wif->phy;
    for (int i = 0; i < 64; i++) {
        uint64_t fl = spin_lock_irq(&w->rxq_lock);
        skb_t *s = w->rxq_head;
        if (s) {
            w->rxq_head = s->next;
            if (!w->rxq_head) w->rxq_tail = NULL;
            w->rxq_len--;
        }
        spin_unlock_irq(&w->rxq_lock, fl);
        if (!s) return 0;
        wifi_rx_t rx;
        memcpy(&rx, s->data, sizeof rx);
        rx_one(wif, s->data + sizeof rx, s->len - (uint32_t)sizeof rx, &rx);
        skb_free(s);
    }
    return 1;
}

/* ── scanning ─────────────────────────────────────────────────────────── */

const wifi_chan_t *wifi_chan_find(const wiphy_t *w, uint16_t freq)
{
    for (int i = 0; i < w->nchans; i++) if (w->chans[i].freq == freq) return &w->chans[i];
    return NULL;
}

int wifi_tune(wiphy_t *w, uint16_t freq)
{
    int err = w->ops->set_channel(w, freq);
    if (!err) w->freq = freq;
    return err;
}

int wifi_scan_start(wifi_if_t *wif, const wifi_scan_req_t *req)
{
    wiphy_t *w = wif->phy;
    if (wif->dev->admin_down) return -ENETDOWN;
    if (w->rfkill_soft || w->rfkill_hard) return -ERFKILL;
    if (wif->mlme != WIFI_IDLE && wif->mlme != WIFI_JOINED) return -EBUSY;   /* an answer is due on this channel */
    for (int i = 0; i < req->nfreqs; i++) {
        const wifi_chan_t *c = wifi_chan_find(w, req->freqs[i]);
        if (!c || (c->flags & WIFI_CHAN_DISABLED)) return -EINVAL;
    }
    wifi_scan_req_t *s = kmalloc(sizeof(*s));
    if (!s) return -ENOMEM;
    *s = *req;
    if (!s->nfreqs)
        for (int i = 0; i < w->nchans && s->nfreqs < WIFI_SCAN_FREQS; i++)
            if (!(w->chans[i].flags & WIFI_CHAN_DISABLED)) s->freqs[s->nfreqs++] = w->chans[i].freq;
    uint64_t fl = spin_lock_irq(&wif->lock);
    if (wif->scan) { spin_unlock_irq(&wif->lock, fl); kfree(s); return -EBUSY; }
    wif->scan = s;
    wif->scan_idx = 0;
    wif->scan_abort = 0;
    wif->scan_dwell_end = 0;
    wif->scan_home = w->freq;
    spin_unlock_irq(&wif->lock, fl);
    if (s->flags & NL80211_SCAN_FLAG_FLUSH) {
        fl = spin_lock_irq(&w->bss_lock);
        bss_expire(w, mono_ns(), 1);
        spin_unlock_irq(&w->bss_lock, fl);
    }
    w->scan_ended = 0;
    if (w->ops->scan) {
        int err = w->ops->scan(w, s);
        if (err) { wif->scan = NULL; kfree(s); return err; }
    }
    nl80211_scan_event(wif, NL80211_CMD_TRIGGER_SCAN, s);
    wifi_kick();
    return 0;
}

int wifi_scan_abort(wifi_if_t *wif)
{
    if (!wif->scan) return -ENOENT;
    if (!wif->scan_abort && wif->phy->ops->scan_abort) wif->phy->ops->scan_abort(wif->phy);
    wif->scan_abort = 1;
    wifi_kick();
    return 0;
}

static void scan_finish(wifi_if_t *wif, int aborted)
{
    uint64_t fl = spin_lock_irq(&wif->lock);
    wifi_scan_req_t *s = wif->scan;
    wif->scan = NULL;
    spin_unlock_irq(&wif->lock, fl);
    if (!s) return;
    if (!wif->phy->ops->scan) {
        if (wif->scan_home) wifi_tune(wif->phy, wif->scan_home);
        wifi_unhold(wif, WIFI_HOLD_CHAN);
    }
    nl80211_scan_event(wif, aborted ? NL80211_CMD_SCAN_ABORTED : NL80211_CMD_NEW_SCAN_RESULTS, s);
    kfree(s);
}

void wifi_scan_stop_now(wifi_if_t *wif)
{
    if (!wif->scan) return;
    if (wif->phy->ops->scan_abort) wif->phy->ops->scan_abort(wif->phy);
    scan_finish(wif, 1);
}

void wifi_scan_done(wiphy_t *w, int aborted)
{
    w->scan_ended = aborted ? 2 : 1;
    wifi_kick();
}

/* the next step of wif's scan, if its dwell is over; the time it next needs */
static uint64_t scan_step(wifi_if_t *wif, uint64_t now)
{
    wifi_scan_req_t *s = wif->scan;
    if (!s) return ~0ull;
    if (wif->phy->ops->scan) {       /* the firmware's */
        int e = __atomic_exchange_n(&wif->phy->scan_ended, 0, __ATOMIC_ACQ_REL);
        if (e || wif->dev->admin_down) scan_finish(wif, e != 1);
        return ~0ull;
    }
    if (wif->scan_abort || wif->dev->admin_down) { scan_finish(wif, 1); return ~0ull; }
    if (now < wif->scan_dwell_end) return wif->scan_dwell_end;
    if (wif->scan_idx >= s->nfreqs) { scan_finish(wif, 0); return ~0ull; }
    wiphy_t *w = wif->phy;
    if ((wif->mlme == WIFI_JOINED || wif->ap_on) && wif->scan_idx && w->freq != wif->scan_home) {
        wifi_tune(w, wif->scan_home);
        wifi_unhold(wif, WIFI_HOLD_CHAN);
        return wif->scan_dwell_end = now + DWELL_HOME_NS;
    }
    uint16_t f = s->freqs[wif->scan_idx++];
    if (f != w->freq) wifi_hold(wif, WIFI_HOLD_CHAN);
    const wifi_chan_t *c = wifi_chan_find(w, f);
    wifi_tune(w, f);
    int active = s->nssids && c && !(c->flags & WIFI_CHAN_NO_IR);
    if (active)
        for (int i = 0; i < s->nssids; i++) send_probe(wif, f, s->ssid[i], s->ssid_len[i]);
    wif->scan_dwell_end = now + (active ? DWELL_ACTIVE_NS : DWELL_PASSIVE_NS);
    return wif->scan_dwell_end;
}

/* ── access point ─────────────────────────────────────────────────────── */

int wifi_set_iftype(wifi_if_t *wif, uint32_t type)
{
    if (type == wif->iftype) return 0;
    if (type >= 16 || !(wif->phy->iftypes & (1u << type))) return -EOPNOTSUPP;
    if (wif->ap_on || wif->scan) return -EBUSY;
    wifi_leave(wif);
    wif->iftype = type;
    wif->phy->generation++;
    return 0;
}

int wifi_set_freq(wifi_if_t *wif, uint16_t freq)
{
    const wifi_chan_t *c = wifi_chan_find(wif->phy, freq);
    if (!c || (c->flags & WIFI_CHAN_DISABLED)) return -EINVAL;
    if (wif->mlme != WIFI_IDLE || wif->ap_on || wif->scan) return wif->phy->freq == freq ? 0 : -EBUSY;
    return wifi_tune(wif->phy, freq);
}

static int ap_conf_ok(const wifi_ap_conf_t *c)
{
    if (c->len < HDR_LEN + FIXED_LEN || c->frame[0] != FC_BEACON || !c->interval) return 0;
    if (c->head_len && (c->head_len < HDR_LEN + FIXED_LEN || c->head_len > c->len)) return 0;
    return wifi_ies_ok(c->frame + HDR_LEN + FIXED_LEN, c->len - HDR_LEN - FIXED_LEN);
}

int wifi_ap_start(wifi_if_t *wif, const wifi_ap_conf_t *conf)
{
    const wifi_chan_t *c = wifi_chan_find(wif->phy, conf->freq);
    if (wif->iftype != NL80211_IFTYPE_AP) return -EOPNOTSUPP;
    if (wif->ap_on) return -EALREADY;
    if (wif->dev->admin_down) return -ENETDOWN;
    if (wif->phy->rfkill_soft || wif->phy->rfkill_hard) return -ERFKILL;
    if (!ap_conf_ok(conf) || !c || (c->flags & (WIFI_CHAN_DISABLED | WIFI_CHAN_NO_IR | WIFI_CHAN_RADAR))) return -EINVAL;
    wifi_scan_stop_now(wif);
    int err = wifi_tune(wif->phy, conf->freq);
    if (err) return err;
    wif->ap = *conf;
    wif->ap_start_ns = mono_ns();
    wif->ap_next_beacon = wif->ap_start_ns;
    wif->ap_dtim = 0;
    wif->gtx = 1;
    wif->privacy = conf->privacy;
    wif->ap_on = 1;
    wifi_carrier(wif, 1);
    wifi_port_open(wif, 1);
    kprintf(KERN_INFO "wifi: %s: access point on %u MHz, beacon every %u TU\n",
            wif->dev->name, (unsigned)conf->freq, (unsigned)conf->interval);
    wifi_kick();
    return 0;
}

int wifi_ap_update(wifi_if_t *wif, const wifi_ap_conf_t *conf)
{
    if (!wif->ap_on) return -ENOENT;
    if (!ap_conf_ok(conf)) return -EINVAL;
    memcpy(wif->ap.frame, conf->frame, conf->len);
    wif->ap.len = conf->len;
    wif->ap.head_len = conf->head_len;
    return 0;
}

int wifi_ap_stop(wifi_if_t *wif)
{
    if (!wif->ap_on) return -ENOENT;
    wifi_carrier(wif, 0);
    wif->ap_on = 0;
    wifi_txq_purge(wif);
    while (wif->stas) {
        nl80211_sta_event(wif, NL80211_CMD_DEL_STATION, wif->stas);
        wifi_sta_del(wif, wif->stas);
    }
    wifi_key_drop_group(wif);
    wif->privacy = 0;
    return 0;
}

/* the beacon, if it is time: its timestamp is the time since the AP started;
 * the TIM (which stations sleep: none, nobody is let to) goes in at head_len */
static uint64_t ap_step(wifi_if_t *wif, uint64_t now)
{
    if (!wif->ap_on) return ~0ull;
    if (now < wif->ap_next_beacon) return wif->ap_next_beacon;
    if (!(wif->tx_hold & WIFI_HOLD_CHAN)) {
        uint8_t f[WIFI_BEACON_MAX + 6];
        uint32_t n = wif->ap.head_len ? wif->ap.head_len : wif->ap.len;
        memcpy(f, wif->ap.frame, n);
        if (wif->ap.head_len) {
            const uint8_t tim[4] = { wif->ap_dtim, wif->ap.dtim, 0, 0 };
            n += wifi_put_ie(f + n, 5, tim, 4);
            memcpy(f + n, wif->ap.frame + wif->ap.head_len, wif->ap.len - wif->ap.head_len);
            n += (uint32_t)wif->ap.len - wif->ap.head_len;
            wif->ap_dtim = wif->ap_dtim ? wif->ap_dtim - 1 : (uint8_t)(wif->ap.dtim - 1);
        }
        uint64_t tsf = (now - wif->ap_start_ns) / 1000;
        for (int i = 0; i < 8; i++) f[HDR_LEN + i] = (uint8_t)(tsf >> (8 * i));
        put16(f + 22, (uint32_t)__atomic_fetch_add(&wif->seq, 1, __ATOMIC_RELAXED) << 4);
        wifi_tx_t t = { .tid = WIFI_TID_NONE, .flags = WIFI_TX_MGMT | WIFI_TX_NOACK };
        wif->phy->ops->tx(wif->phy, f, n, &t);
    }
    wif->ap_next_beacon += (uint64_t)wif->ap.interval * TU_NS;
    if (wif->ap_next_beacon < now) wif->ap_next_beacon = now + (uint64_t)wif->ap.interval * TU_NS;
    return wif->ap_next_beacon;
}

/* ── the thread ───────────────────────────────────────────────────────── */

static void wifi_thread(void)
{
    wifi_task = task_current();
    for (;;) {
        __atomic_store_n(&wifi_work, 0, __ATOMIC_SEQ_CST);
        uint64_t now = mono_ns(), next = now + IDLE_NS;
        for (int i = 0; wiphy_get(i); i++) {
            wiphy_t *w = wiphy_get(i);
            wifi_if_t *wif = w->wif;
            if (!wif || !wif->tx_buf || w->asleep) continue;
            mutex_lock(&w->mtx);
            wifi_settle(wif);
            if (rx_step(wif)) wifi_work = 1;
            now = mono_ns();
            uint64_t t[3] = { scan_step(wif, now), ap_step(wif, now), wifi_mlme_step(wif, now) };
            mutex_unlock(&w->mtx);
            for (int k = 0; k < 3; k++) if (t[k] < next) next = t[k];
            if (wif->txq_len) wifi_dev_flush(wif->dev);
        }
        task_sleep_flag_until_ns(&wifi_work, next);
    }
}

void wifi_core_start(void)
{
    if (wifi_task_started) return;
    wifi_task_started = 1;
    proc_create("wifi", wifi_thread);
}
