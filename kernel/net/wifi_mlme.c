/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── the Wi-Fi core: joining a network, and the table of peers ──────────
 * A station: the supplicant chooses the network and says each step
 * (AUTHENTICATE, ASSOCIATE); the core builds the frames, repeats them, checks
 * the answers against what it asked and hands them up. IEEE 802.11-2020 11.3
 * (the states), 9.3.3.5 to 9.3.3.12 (the frames), 9.4.2 (the elements).
 *
 * An answer counts only from the network asked, to our address, while it is
 * waited for; everything else is dropped. An access point's side of all this is
 * hostapd's: its management frames go up as they are (nl80211_rx_frame), and
 * what it decides comes back as peers (NEW_STATION, SET_STATION, DEL_STATION).
 * ───────────────────────────────────────────────────────────────────────── */

#include "wifi_core.h"
#include <kernel/net/net.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/mm/heap.h>
#include <kernel/time.h>
#include <kernel/errno.h>
#include <uapi/nl80211.h>

#define MS             1000000ull
#define ANSWER_NS      (200 * MS)     /* for an authentication or association response */
#define TRIES          3
#define ASSOC_WAIT_NS  (5000 * MS)    /* authenticated: the association must be asked for by then */
#define BEACON_LOST_NS (3000 * MS)
#define STATUS_NS      (500 * MS)
#define STAS_MAX       64

/* ── elements ─────────────────────────────────────────────────────────── */

int wifi_ies_ok(const uint8_t *ies, uint32_t len)
{
    uint32_t o = 0;
    while (o < len) {
        if (len - o < 2 || ies[o + 1] > len - o - 2) return 0;
        o += 2u + ies[o + 1];
    }
    return 1;
}

const uint8_t *wifi_ie(const uint8_t *ies, uint32_t len, uint8_t id, uint8_t *n)
{
    for (uint32_t o = 0; len - o >= 2 && ies[o + 1] <= len - o - 2; o += 2u + ies[o + 1])
        if (ies[o] == id) { *n = ies[o + 1]; return ies + o + 2; }
    return NULL;
}

/* the WMM parameter element's 24 bytes (WMM 1.1, 2.2.2), or NULL */
static const uint8_t *wmm_param(const uint8_t *ies, uint32_t len)
{
    static const uint8_t oui[6] = { 0x00, 0x50, 0xf2, 2, 1, 1 };
    for (uint32_t o = 0; len - o >= 2 && ies[o + 1] <= len - o - 2; o += 2u + ies[o + 1])
        if (ies[o] == 221 && ies[o + 1] >= 24 && !memcmp(ies + o + 2, oui, 6)) return ies + o + 2;
    return NULL;
}

static const uint8_t rate_500k[12] = { 2, 4, 11, 22, 12, 18, 24, 36, 48, 72, 96, 108 };

uint16_t wifi_rates_bits(const uint8_t *r, uint32_t n, uint16_t *basic)
{
    uint16_t m = 0;
    for (uint32_t i = 0; i < n; i++)
        for (int k = 0; k < 12; k++)
            if ((r[i] & 0x7f) == rate_500k[k]) {
                m |= (uint16_t)(1u << k);
                if (basic && (r[i] & 0x80)) *basic |= (uint16_t)(1u << k);
            }
    return m;
}

uint16_t wifi_rates_of(const uint8_t *ies, uint32_t len, uint16_t *basic)
{
    uint8_t n;
    uint16_t m = 0;
    const uint8_t *r = wifi_ie(ies, len, 1, &n);
    if (r) m |= wifi_rates_bits(r, n, basic);
    if ((r = wifi_ie(ies, len, 50, &n))) m |= wifi_rates_bits(r, n, basic);
    return m;
}

static void edca_of(wifi_bss_conf_t *c, const uint8_t *wmm)
{
    static const uint8_t def[4][3] = { { 3, 4, 10 }, { 7, 4, 10 }, { 2, 3, 4 }, { 2, 2, 3 } };
    memset(c->edca, 0, sizeof c->edca);
    for (int i = 0; i < 4; i++) {
        c->edca[i].aifsn = def[i][0]; c->edca[i].cwmin = def[i][1]; c->edca[i].cwmax = def[i][2];
    }
    if (!wmm) return;
    for (int i = 0; i < 4; i++) {
        const uint8_t *r = wmm + 8 + 4 * i;
        int ac = r[0] >> 5 & 3;
        c->edca[ac].acm = r[0] >> 4 & 1;
        if ((r[0] & 15) >= 2) c->edca[ac].aifsn = r[0] & 15;
        c->edca[ac].cwmin = r[1] & 15;
        c->edca[ac].cwmax = r[1] >> 4;
        c->edca[ac].txop = get16(r + 2);
    }
}

/* ── peers ────────────────────────────────────────────────────────────── */

wifi_sta_t *wifi_sta_find(wifi_if_t *wif, const uint8_t *addr)
{
    for (wifi_sta_t *s = wif->stas; s; s = s->next) if (mac_eq(s->addr, addr)) return s;
    return NULL;
}

void wifi_sta_put(wifi_sta_t *sta)
{
    if (!__atomic_sub_fetch(&sta->refs, 1, __ATOMIC_ACQ_REL)) kfree(sta);
}

int wifi_sta_add(wifi_if_t *wif, const uint8_t *addr, wifi_sta_t **out)
{
    if (mac_group(addr) || mac_eq(addr, wif->dev->mac)) return -EINVAL;
    if (wifi_sta_find(wif, addr)) return -EEXIST;
    if (wif->nstas >= STAS_MAX) return -ENOSPC;
    wifi_sta_t *s = kmalloc(sizeof(*s));
    if (!s) return -ENOMEM;
    memset(s, 0, sizeof(*s));
    s->refs = 1;
    memcpy(s->addr, addr, 6);
    s->since_ns = s->rx_ns = mono_ns();
    uint64_t f = spin_lock_irq(&wif->lock);
    s->next = wif->stas;
    wif->stas = s;
    wif->nstas++;
    spin_unlock_irq(&wif->lock, f);
    *out = s;
    return 0;
}

/* one state after the other; on the way down the core stops first, on the way
 * up the driver is ready first */
int wifi_sta_move(wifi_if_t *wif, wifi_sta_t *sta, int to)
{
    wiphy_t *w = wif->phy;
    while (sta->state != to) {
        int from = sta->state, next = to > from ? from + 1 : from - 1;
        if (next < from) sta->state = (uint8_t)next;
        int err = w->ops->sta_state ? w->ops->sta_state(w, sta, from, next) : 0;
        if (next > from) {
            if (err) return err;
            __atomic_store_n(&sta->state, (uint8_t)next, __ATOMIC_RELEASE);
        }
    }
    return 0;
}

void wifi_sta_del(wifi_if_t *wif, wifi_sta_t *sta)
{
    wifi_hold(wif, WIFI_HOLD_PEER);
    wifi_key_drop_sta(wif, sta);
    wifi_sta_move(wif, sta, WIFI_STA_NONE);
    wifi_frag_purge(sta);
    uint64_t f = spin_lock_irq(&wif->lock);
    for (wifi_sta_t **pp = &wif->stas; *pp; pp = &(*pp)->next)
        if (*pp == sta) { *pp = sta->next; wif->nstas--; break; }
    spin_unlock_irq(&wif->lock, f);
    wifi_sta_put(sta);
    wifi_unhold(wif, WIFI_HOLD_PEER);
}

/* ── management frames out ────────────────────────────────────────────── */

int wifi_send_mgmt(wifi_if_t *wif, const uint8_t *frame, uint32_t len, uint32_t token)
{
    wiphy_t *w = wif->phy;
    wifi_tx_t t = { .tid = WIFI_TID_NONE, .token = token, .sta = wifi_sta_find(wif, frame + 4),
                    .flags = (uint8_t)(WIFI_TX_MGMT | (token ? WIFI_TX_STATUS : 0) |
                                       (mac_group(frame + 4) ? WIFI_TX_NOACK : 0)) };
    return w->ops->tx(w, frame, len, &t);
}

uint32_t wifi_txst_new(wiphy_t *w, const uint8_t *frame, uint32_t len, int probe)
{
    wifi_txst_t *t = kmalloc(sizeof(*t) + len);
    if (!t) return 0;
    memset(t, 0, sizeof(*t));
    t->probe = (uint8_t)probe;
    t->len = (uint16_t)len;
    t->end_ns = mono_ns() + STATUS_NS;
    memcpy(t->frame, frame, len);
    uint64_t f = spin_lock_irq(&w->rxq_lock);
    if (!++w->tx_token) w->tx_token = 1;
    uint32_t token = t->token = w->tx_token;
    t->next = w->txst;
    w->txst = t;
    spin_unlock_irq(&w->rxq_lock, f);
    return token;
}

void wifi_tx_status(wiphy_t *w, uint32_t token, int acked)
{
    uint64_t f = spin_lock_irq(&w->rxq_lock);
    for (wifi_txst_t *t = w->txst; t; t = t->next)
        if (t->token == token) { t->acked = acked != 0; t->done = 1; }
    spin_unlock_irq(&w->rxq_lock, f);
    wifi_kick();
}

/* tell userspace the outcomes that are known; when the next one is overdue */
static uint64_t txst_step(wifi_if_t *wif, uint64_t now)
{
    wiphy_t *w = wif->phy;
    uint64_t next = ~0ull;
    for (;;) {
        uint64_t f = spin_lock_irq(&w->rxq_lock);
        wifi_txst_t **pp = &w->txst, **hit = NULL;
        next = ~0ull;
        for (; *pp; pp = &(*pp)->next) {
            if ((*pp)->done || now >= (*pp)->end_ns) hit = pp;   /* the oldest is last */
            else if ((*pp)->end_ns < next) next = (*pp)->end_ns;
        }
        wifi_txst_t *t = hit ? *hit : NULL;
        if (t) *hit = t->next;
        spin_unlock_irq(&w->rxq_lock, f);
        if (!t) return next;
        nl80211_tx_done(wif, t);
        kfree(t);
    }
}

static void send_auth(wifi_if_t *wif)
{
    uint8_t f[WIFI_HDR_LEN + 6];
    wifi_put_hdr(wif, f, FC_AUTH, wif->conf.bssid, wif->conf.bssid);
    put16(f + 24, 0);                /* open system */
    put16(f + 26, 1);
    put16(f + 28, 0);
    wifi_send_mgmt(wif, f, sizeof f, 0);
}

static void send_assoc(wifi_if_t *wif)
{
    uint32_t cap = WIFI_HDR_LEN + 10 + wif->req_ie_len, n;
    uint8_t *f = kmalloc(cap);
    if (!f) return;                  /* the next try */
    int re = wif->join->reassoc;
    n = wifi_put_hdr(wif, f, re ? FC_REASSOC_REQ : FC_ASSOC_REQ, wif->conf.bssid, wif->conf.bssid);
    put16(f + n, 0x0001u | (wif->conf.capab & 0x0010) | (wif->conf.freq < 4000 ? wif->conf.capab & 0x0420 : 0));
    put16(f + n + 2, 10);            /* listen interval */
    n += 4;
    if (re) { memcpy(f + n, wif->join->prev_bssid, 6); n += 6; }
    memcpy(f + n, wif->req_ie, wif->req_ie_len);
    wifi_send_mgmt(wif, f, n + wif->req_ie_len, 0);
    kfree(f);
}

/* ── a station joins ──────────────────────────────────────────────────── */

static int drv_join(wifi_if_t *wif)
{
    wiphy_t *w = wif->phy;
    if (!w->ops->join) return wifi_tune(w, wif->conf.freq);
    int err = w->ops->join(w, &wif->conf, 400);
    if (!err) w->freq = wif->conf.freq;
    return err;
}

/* everything of the network goes: what userspace is told is the caller's */
void wifi_leave(wifi_if_t *wif)
{
    wiphy_t *w = wif->phy;
    if (wif->mlme == WIFI_IDLE) return;
    int was = wif->conf.assoc;
    wifi_carrier(wif, 0);
    wifi_hold(wif, WIFI_HOLD_PEER);
    wif->mlme = WIFI_IDLE;
    wifi_txq_purge(wif);
    if (wif->stas) {
        wifi_key_drop_sta(wif, wif->stas);
        wifi_key_drop_group(wif);
        wifi_sta_del(wif, wif->stas);
    }
    wif->conf.assoc = 0;
    if (was && w->ops->bss_changed) w->ops->bss_changed(w, &wif->conf);
    if (w->ops->leave) w->ops->leave(w);
    memset(&wif->conf, 0, sizeof wif->conf);
    wif->privacy = wif->no_encrypt = 0;
    if (wif->join) { kfree(wif->join); wif->join = NULL; }
    if (wif->req_ie) { kfree(wif->req_ie); wif->req_ie = NULL; wif->req_ie_len = 0; }
    wifi_unhold(wif, WIFI_HOLD_PEER);
}

static int can_transmit(wifi_if_t *wif)
{
    if (wif->dev->admin_down) return -ENETDOWN;
    if (wif->phy->rfkill_soft || wif->phy->rfkill_hard) return -ERFKILL;
    return 0;
}

int wifi_auth(wifi_if_t *wif, const wifi_join_req_t *q)
{
    wiphy_t *w = wif->phy;
    int err = can_transmit(wif);
    if (wif->iftype != NL80211_IFTYPE_STATION) return -EOPNOTSUPP;
    if (err) return err;
    if (wif->mlme == WIFI_JOINED) return -EALREADY;   /* the supplicant leaves first */
    wifi_bss_t b;
    if ((err = wifi_bss_get(w, q->bssid, q->freq, &b))) return err;
    const wifi_chan_t *ch = wifi_chan_find(w, b.freq);
    if (!ch || (ch->flags & WIFI_CHAN_DISABLED)) { kfree(b.ies); return -EINVAL; }
    wifi_leave(wif);
    wifi_scan_stop_now(wif);

    wifi_bss_conf_t *c = &wif->conf;
    memset(c, 0, sizeof(*c));
    memcpy(c->bssid, b.bssid, 6);
    c->freq = b.freq;
    c->beacon_int = b.beacon_int;
    c->capab = b.capab;
    c->tsf = b.tsf;
    c->tsf_ns = b.seen_ns;
    c->rates = wifi_rates_of(b.ies, b.ies_len, &c->basic_rates);
    if (b.freq >= 4900) c->rates &= 0xff0;            /* no CCK at 5 GHz */
    if (!c->rates) c->rates = b.freq >= 4900 ? 0x150 : 0x003;   /* the mandatory ones */
    if (!(c->basic_rates &= c->rates)) c->basic_rates = c->rates & (b.freq >= 4900 ? 0x150 : 0x00f);
    uint8_t n;
    const uint8_t *tim = wifi_ie(b.ies, b.ies_len, 5, &n);
    if (tim && n >= 2) c->dtim = tim[1];
    edca_of(c, wmm_param(b.ies, b.ies_len));
    c->qos = wmm_param(b.ies, b.ies_len) != NULL;     /* until the answer says */
    c->ssid_len = q->ssid_len;
    memcpy(c->ssid, q->ssid, q->ssid_len);
    kfree(b.ies);

    wif->mlme = WIFI_AUTHING;                         /* wifi_leave undoes the rest from here */
    wifi_sta_t *sta;
    err = drv_join(wif);
    if (!err) err = wifi_sta_add(wif, c->bssid, &sta);
    if (!err) {
        sta->rates = c->rates;
        err = wifi_sta_move(wif, sta, WIFI_STA_AUTH);
    }
    if (err) { wifi_leave(wif); return err; }
    wif->tries = 1;
    wif->mlme_end = mono_ns() + ANSWER_NS;
    send_auth(wif);
    wifi_kick();
    return 0;
}

int wifi_assoc(wifi_if_t *wif, const wifi_join_req_t *q)
{
    static const uint8_t wmm_info[7] = { 0x00, 0x50, 0xf2, 2, 0, 1, 0 };
    int err = can_transmit(wif);
    if (err) return err;
    if (wif->mlme != WIFI_AUTHED || !mac_eq(q->bssid, wif->conf.bssid)) return wif->mlme == WIFI_JOINED ? -EALREADY : -ENOTCONN;
    if (!q->ssid_len || !wifi_ies_ok(q->ie, q->ie_len)) return -EINVAL;
    wifi_join_req_t *j = kmalloc(sizeof(*j));
    uint8_t *e = kmalloc(2 + WIFI_SSID_MAX + 2 + 12 + 2 + 12 + q->ie_len + 9u);
    if (!j || !e) { if (j) kfree(j); if (e) kfree(e); return -ENOMEM; }
    *j = *q;
    /* our elements: the SSID, the rates both have, the supplicant's, WMM */
    uint8_t r[12];
    uint8_t nr = 0;
    for (int k = 0; k < 12; k++)
        if (wif->conf.rates & (1u << k))
            r[nr++] = (uint8_t)(rate_500k[k] | (wif->conf.basic_rates & (1u << k) ? 0x80 : 0));
    uint32_t n = wifi_put_ie(e, 0, q->ssid, q->ssid_len);
    n += wifi_put_ie(e + n, 1, r, nr > 8 ? 8 : nr);
    if (nr > 8) n += wifi_put_ie(e + n, 50, r + 8, (uint8_t)(nr - 8));
    memcpy(e + n, q->ie, q->ie_len);
    n += q->ie_len;
    if (wif->conf.qos) n += wifi_put_ie(e + n, 221, wmm_info, sizeof wmm_info);
    if (wif->join) kfree(wif->join);
    if (wif->req_ie) kfree(wif->req_ie);
    wif->join = j;
    wif->req_ie = e;
    wif->req_ie_len = (uint16_t)n;
    memcpy(wif->conf.ssid, q->ssid, q->ssid_len);
    wif->conf.ssid_len = q->ssid_len;
    wif->mlme = WIFI_ASSOCING;
    wif->tries = 1;
    wif->mlme_end = mono_ns() + ANSWER_NS;
    if (wif->phy->ops->join) drv_join(wif);           /* the channel is held for the exchange */
    send_assoc(wif);
    wifi_kick();
    return 0;
}

/* the reason goes out, the network goes, and userspace hears of the frame */
static void say_goodbye(wifi_if_t *wif, uint16_t reason, int disassoc, int quiet)
{
    uint8_t f[WIFI_HDR_LEN + 2], fc = disassoc ? FC_DISASSOC : FC_DEAUTH;
    wifi_put_hdr(wif, f, fc, wif->conf.bssid, wif->conf.bssid);
    put16(f + 24, reason);
    if (!quiet && !can_transmit(wif)) wifi_send_mgmt(wif, f, sizeof f, 0);
    wifi_leave(wif);
    nl80211_mlme_event(wif, disassoc ? NL80211_CMD_DISASSOCIATE : NL80211_CMD_DEAUTHENTICATE, f, sizeof f);
}

int wifi_deauth(wifi_if_t *wif, const uint8_t *bssid, uint16_t reason, int disassoc, int quiet)
{
    if (wif->iftype != NL80211_IFTYPE_STATION) return -EOPNOTSUPP;
    if (wif->mlme == WIFI_IDLE || !mac_eq(bssid, wif->conf.bssid)) return -ENOTCONN;
    if (disassoc && wif->mlme != WIFI_JOINED) return -ENOTCONN;
    say_goodbye(wif, reason, disassoc, quiet);
    return 0;
}

/* ── management frames in ─────────────────────────────────────────────── */

static void rx_auth(wifi_if_t *wif, const uint8_t *f, uint32_t len)
{
    if (wif->mlme != WIFI_AUTHING || len < WIFI_HDR_LEN + 6) return;
    if (get16(f + 24) != 0 || get16(f + 26) != 2) return;      /* not the answer to ours */
    if (!wifi_ies_ok(f + 30, len - 30)) return;
    if (get16(f + 28)) {             /* refused */
        wifi_leave(wif);
    } else {
        wif->mlme = WIFI_AUTHED;
        wif->mlme_end = mono_ns() + ASSOC_WAIT_NS;
    }
    nl80211_mlme_event(wif, NL80211_CMD_AUTHENTICATE, f, len);
}

static void rx_assoc(wifi_if_t *wif, const uint8_t *f, uint32_t len)
{
    if (wif->mlme != WIFI_ASSOCING || len < WIFI_HDR_LEN + 6) return;
    if ((f[0] == FC_REASSOC_RESP) != (wif->join->reassoc != 0)) return;
    const uint8_t *ies = f + 30;
    uint32_t n = len - 30;
    if (!wifi_ies_ok(ies, n)) return;
    uint16_t aid = get16(f + 28) & 0x3fff;
    wifi_sta_t *sta = wif->stas;
    int refused = get16(f + 26) != 0, bad = 0;
    if (!refused) {
        const uint8_t *wmm = wmm_param(ies, n);
        uint16_t basic = 0, r = wifi_rates_of(ies, n, &basic) & wif->conf.rates;
        bad = !aid || aid > 2007;
        if (!bad) {
            sta->aid = wif->conf.aid = aid;
            if (r) sta->rates = wif->conf.rates = r;
            sta->qos = wif->conf.qos = wif->conf.qos && wmm;
            if (wmm) edca_of(&wif->conf, wmm);
            wif->privacy = wif->join->privacy;
            wif->no_encrypt = wif->join->no_encrypt;
            bad = wifi_sta_move(wif, sta, WIFI_STA_ASSOC) != 0;
        }
        if (bad) { say_goodbye(wif, 1, 0, 0); return; }
        sta->since_ns = wif->beacon_ns = mono_ns();
        wif->conf.assoc = 1;
        wif->mlme = WIFI_JOINED;
        if (wif->phy->ops->bss_changed) wif->phy->ops->bss_changed(wif->phy, &wif->conf);
        wifi_carrier(wif, 1);
    }
    nl80211_mlme_event(wif, NL80211_CMD_ASSOCIATE, f, len);
    if (refused) wifi_leave(wif);
    else if (!wif->join->control_port && !wif->privacy) wifi_port_open(wif, 1);
}

/* the access point sends us away (or somebody in its name: without management
 * frame protection nobody can tell) */
static void rx_goodbye(wifi_if_t *wif, const uint8_t *f, uint32_t len)
{
    if (len < WIFI_HDR_LEN + 2 || wif->mlme == WIFI_IDLE) return;
    int dis = f[0] == FC_DISASSOC;
    if (dis && wif->mlme != WIFI_JOINED) return;
    wifi_leave(wif);
    nl80211_mlme_event(wif, dis ? NL80211_CMD_DISASSOCIATE : NL80211_CMD_DEAUTHENTICATE, f, len);
}

void wifi_rx_mgmt(wifi_if_t *wif, uint8_t *f, uint32_t len, const wifi_rx_t *rx)
{
    const uint8_t *a1 = f + 4, *a2 = f + 10, *a3 = f + 16;
    int ours = mac_eq(a1, wif->dev->mac);
    if (mac_group(a2) || (!ours && !mac_group(a1))) return;
    if (wif->iftype == NL80211_IFTYPE_AP) {
        if (!wif->ap_on || (f[1] & (FC1_PROTECTED | FC1_MOREFRAG)) || (get16(f + 22) & 15)) return;
        if (f[0] == FC_BEACON) { nl80211_rx_frame(wif, f, len, rx); return; }   /* a neighbour */
        wifi_sta_t *sta = wifi_sta_find(wif, a2);
        if (sta) {
            uint16_t sc = get16(f + 22);
            if ((f[1] & FC1_RETRY) && sta->rx_seen[WIFI_TID_NONE] && sta->rx_last[WIFI_TID_NONE] == sc) return;
            sta->rx_last[WIFI_TID_NONE] = sc;
            sta->rx_seen[WIFI_TID_NONE] = 1;
            sta->rx_ns = mono_ns();
        }
        if (f[0] != FC_PROBE_REQ && !mac_eq(a3, wif->dev->mac)) return;
        nl80211_rx_frame(wif, f, len, rx);
        return;
    }
    int from_bss = wif->mlme != WIFI_IDLE && mac_eq(a2, wif->conf.bssid) && mac_eq(a3, wif->conf.bssid);
    if (f[0] == FC_BEACON) {
        if (from_bss && len >= WIFI_HDR_LEN + 12) {
            wif->beacon_ns = mono_ns();
            if (wif->stas) wif->stas->signal_dbm = rx->signal_dbm;
            uint8_t n;
            const uint8_t *tim = wifi_ie(f + 36, len - 36, 5, &n);
            /* once: a forged beacon could have the firmware told of a new one each time */
            if (wif->conf.assoc && tim && n >= 2 && tim[1] && !wif->conf.dtim) {
                wif->conf.dtim = tim[1];
                wif->conf.tsf = get64(f + 24);
                wif->conf.tsf_ns = wif->beacon_ns;
                if (wif->phy->ops->bss_changed) wif->phy->ops->bss_changed(wif->phy, &wif->conf);
            }
        }
        return;
    }
    if (!from_bss || (f[1] & (FC1_PROTECTED | FC1_MOREFRAG)) || (get16(f + 22) & 15)) return;
    switch (f[0]) {
    case FC_AUTH:         if (ours) rx_auth(wif, f, len); break;
    case FC_ASSOC_RESP:
    case FC_REASSOC_RESP: if (ours) rx_assoc(wif, f, len); break;
    case FC_DEAUTH:
    case FC_DISASSOC:     rx_goodbye(wif, f, len); break;
    case FC_ACTION:       if (ours) nl80211_rx_frame(wif, f, len, rx); break;
    }
}

/* ── time ─────────────────────────────────────────────────────────────── */

void wifi_conn_lost(wiphy_t *w)
{
    w->conn_lost = 1;
    wifi_kick();
}

/* what is due; when to come back */
uint64_t wifi_mlme_step(wifi_if_t *wif, uint64_t now)
{
    uint64_t next = txst_step(wif, now), t = ~0ull;
    int lost = __atomic_exchange_n(&wif->phy->conn_lost, 0, __ATOMIC_ACQ_REL);
    switch (wif->mlme) {
    case WIFI_IDLE: break;
    case WIFI_AUTHING:
    case WIFI_ASSOCING:
        if (now >= wif->mlme_end) {
            int auth = wif->mlme == WIFI_AUTHING;
            if (wif->tries++ < TRIES && !(wif->phy->ops->join && drv_join(wif))) {
                if (auth) send_auth(wif); else send_assoc(wif);
                wif->mlme_end = now + ANSWER_NS;
            } else {
                uint8_t a[6];
                memcpy(a, wif->conf.bssid, 6);
                wifi_leave(wif);
                nl80211_mlme_timeout(wif, auth ? NL80211_CMD_AUTHENTICATE : NL80211_CMD_ASSOCIATE, a);
                break;
            }
        }
        t = wif->mlme_end;
        break;
    case WIFI_AUTHED:
        if (now >= wif->mlme_end) { wifi_leave(wif); break; }   /* nobody went on */
        t = wif->mlme_end;
        break;
    case WIFI_JOINED:
        if (!(wif->phy->hw_flags & WIFI_HW_WATCHES_BSS)) {
            t = wif->beacon_ns + BEACON_LOST_NS;
            lost |= now >= t;
        }
        if (lost) {
            kprintf(KERN_INFO "wifi: %s: the access point is gone\n", wif->dev->name);
            say_goodbye(wif, 4, 0, 0);          /* inactivity */
            t = ~0ull;
        }
        break;
    }
    return t < next ? t : next;
}
