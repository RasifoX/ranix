/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── the Wi-Fi core: scanning, the BSS table, access-point beacons ──────
 * One kernel thread ("wifi") runs every radio's timed work: a scan steps
 * through its channels (tune, send probe requests where the channel allows
 * transmitting, listen for the dwell time), and an access point sends its
 * beacon every beacon interval. Received beacons and probe responses go into
 * the radio's BSS table while a scan runs, newest first, and leave it 30 s
 * after they were last heard (Linux's lifetime, which NetworkManager and
 * wpa_supplicant expect).
 *
 * The frame layouts are IEEE 802.11-2020: 9.3.3.3 (beacon), 9.3.3.9/9.3.3.10
 * (probe request/response), 9.4.2.2 (SSID), 9.4.2.3/9.4.2.13 (rates), 9.4.2.4
 * (DS parameter set). The sequence and timing follow FreeBSD's ieee80211_scan
 * (active dwell short, passive long), not any Linux code.
 * ───────────────────────────────────────────────────────────────────────── */

#include <kernel/net/wifi.h>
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
#define IDLE_NS           (50ull * 1000000)

#define FC_PROBE_REQ  0x40
#define FC_PROBE_RESP 0x50
#define FC_BEACON     0x80
#define HDR_LEN       24
#define FIXED_LEN     12    /* timestamp, beacon interval, capability */

static process_t *wifi_task;
static volatile int wifi_task_started;

static void wifi_kick(void)
{
    if (wifi_task) task_wake(wifi_task);
}

/* ── the BSS table ────────────────────────────────────────────────────── */

static void bss_free(wifi_bss_t *b)
{
    if (b->ies) kfree(b->ies);
    kfree(b);
}

/* drop what was heard too long ago, and everything with flush (bss_lock held) */
static void bss_expire(wiphy_t *w, uint64_t now, int flush)
{
    wifi_bss_t **pp = &w->bss;
    while (*pp) {
        wifi_bss_t *b = *pp;
        if (flush || now - b->seen_ns > BSS_LIFETIME_NS) {
            *pp = b->next;
            bss_free(b);
            w->nbss--;
            w->bss_generation++;
        } else {
            pp = &b->next;
        }
    }
}

/* a beacon or probe response: its sender into the table, or refreshed */
static void bss_update(wiphy_t *w, const uint8_t *f, uint32_t len, uint16_t freq, int dbm)
{
    if (len < HDR_LEN + FIXED_LEN) return;
    uint32_t ielen = len - HDR_LEN - FIXED_LEN;
    uint8_t *ies = kmalloc(ielen ? ielen : 1);
    wifi_bss_t *nb = kmalloc(sizeof(*nb));
    if (!ies || !nb) { if (ies) kfree(ies); if (nb) kfree(nb); return; }
    memcpy(ies, f + HDR_LEN + FIXED_LEN, ielen);
    memset(nb, 0, sizeof(*nb));
    memcpy(nb->bssid, f + 16, 6);
    nb->freq = freq;
    memcpy(&nb->tsf, f + HDR_LEN, 8);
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

/* ── frames ───────────────────────────────────────────────────────────── */

static int chan_of(uint16_t freq)
{
    if (freq == 2484) return 14;
    if (freq < 4000) return (freq - 2407) / 5;
    return (freq - 5000) / 5;
}

static uint32_t put_ie(uint8_t *p, uint8_t id, const void *data, uint8_t n)
{
    p[0] = id;
    p[1] = n;
    memcpy(p + 2, data, n);
    return 2u + n;
}

/* the management header: to da, from us, BSSID bssid */
static uint32_t put_hdr(wifi_if_t *wif, uint8_t *p, uint8_t fc, const uint8_t *da, const uint8_t *bssid)
{
    memset(p, 0, HDR_LEN);
    p[0] = fc;
    memcpy(p + 4, da, 6);
    memcpy(p + 10, wif->dev->mac, 6);
    memcpy(p + 16, bssid, 6);
    uint16_t sc = (uint16_t)(wif->seq++ << 4);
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
    uint32_t n = put_hdr(wif, f, FC_PROBE_REQ, bcast, bcast);
    n += put_ie(f + n, 0, ssid, slen);
    if (freq < 4000) {
        n += put_ie(f + n, 1, r2, sizeof r2);
        n += put_ie(f + n, 50, x2, sizeof x2);
    } else {
        n += put_ie(f + n, 1, r5, sizeof r5);
    }
    uint8_t ch = (uint8_t)chan_of(freq);
    n += put_ie(f + n, 3, &ch, 1);
    if (wif->scan && wif->scan->ie_len) {
        memcpy(f + n, wif->scan->ie, wif->scan->ie_len);
        n += wif->scan->ie_len;
    }
    wif->phy->ops->tx(wif->phy, f, n);
}

void wifi_rx(wiphy_t *w, const uint8_t *frame, uint32_t len, uint16_t freq, int signal_dbm)
{
    if (len < HDR_LEN) return;
    wifi_if_t *wif = w->wif;
    if (!wif) return;
    if ((frame[0] == FC_BEACON || frame[0] == FC_PROBE_RESP) && wif->scan)
        bss_update(w, frame, len, freq, signal_dbm);
}

/* ── scanning ─────────────────────────────────────────────────────────── */

static const wifi_chan_t *chan_find(const wiphy_t *w, uint16_t freq)
{
    for (int i = 0; i < w->nchans; i++) if (w->chans[i].freq == freq) return &w->chans[i];
    return NULL;
}

int wifi_scan_start(wifi_if_t *wif, const wifi_scan_req_t *req)
{
    wiphy_t *w = wif->phy;
    if (wif->dev->admin_down) return -ENETDOWN;
    if (w->rfkill_soft || w->rfkill_hard) return -ERFKILL;
    for (int i = 0; i < req->nfreqs; i++) {
        const wifi_chan_t *c = chan_find(w, req->freqs[i]);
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
    nl80211_scan_event(wif, NL80211_CMD_TRIGGER_SCAN, s);
    wifi_kick();
    return 0;
}

int wifi_scan_abort(wifi_if_t *wif)
{
    if (!wif->scan) return -ENOENT;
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
    if (wif->phy->ops->set_channel && wif->scan_home) wif->phy->ops->set_channel(wif->phy, wif->scan_home);
    nl80211_scan_event(wif, aborted ? NL80211_CMD_SCAN_ABORTED : NL80211_CMD_NEW_SCAN_RESULTS, s);
    kfree(s);
}

/* the next step of wif's scan, if its dwell is over; the time it next needs */
static uint64_t scan_step(wifi_if_t *wif, uint64_t now)
{
    wifi_scan_req_t *s = wif->scan;
    if (!s) return ~0ull;
    if (wif->scan_abort || wif->dev->admin_down) { scan_finish(wif, 1); return ~0ull; }
    if (now < wif->scan_dwell_end) return wif->scan_dwell_end;
    if (wif->scan_idx >= s->nfreqs) { scan_finish(wif, 0); return ~0ull; }
    wiphy_t *w = wif->phy;
    uint16_t f = s->freqs[wif->scan_idx++];
    const wifi_chan_t *c = chan_find(w, f);
    if (w->ops->set_channel) w->ops->set_channel(w, f);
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
    wif->iftype = type;
    wif->phy->generation++;
    return 0;
}

int wifi_ap_start(wifi_if_t *wif, const wifi_ap_conf_t *conf)
{
    if (wif->iftype != NL80211_IFTYPE_AP) return -EOPNOTSUPP;
    if (wif->ap_on) return -EALREADY;
    if (conf->len < HDR_LEN + FIXED_LEN || !conf->interval || !chan_find(wif->phy, conf->freq)) return -EINVAL;
    wif->ap = *conf;
    if (wif->phy->ops->set_channel) wif->phy->ops->set_channel(wif->phy, conf->freq);
    wif->ap_start_ns = mono_ns();
    wif->ap_next_beacon = wif->ap_start_ns;
    wif->ap_on = 1;
    kprintf(KERN_INFO "wifi: %s: access point on %u MHz, beacon every %u TU\n",
            wif->dev->name, (unsigned)conf->freq, (unsigned)conf->interval);
    wifi_kick();
    return 0;
}

int wifi_ap_stop(wifi_if_t *wif)
{
    if (!wif->ap_on) return -ENOENT;
    wif->ap_on = 0;
    return 0;
}

/* the beacon, if it is time: its timestamp is the time since the AP started */
static uint64_t ap_step(wifi_if_t *wif, uint64_t now)
{
    if (!wif->ap_on) return ~0ull;
    if (now < wif->ap_next_beacon) return wif->ap_next_beacon;
    uint8_t f[WIFI_BEACON_MAX];
    uint16_t n = wif->ap.len;
    memcpy(f, wif->ap.frame, n);
    uint64_t tsf = (now - wif->ap_start_ns) / 1000;
    memcpy(f + HDR_LEN, &tsf, 8);
    uint16_t sc = (uint16_t)(wif->seq++ << 4);
    memcpy(f + 22, &sc, 2);
    wif->phy->ops->tx(wif->phy, f, n);
    wif->ap_next_beacon += (uint64_t)wif->ap.interval * TU_NS;
    if (wif->ap_next_beacon < now) wif->ap_next_beacon = now + (uint64_t)wif->ap.interval * TU_NS;
    return wif->ap_next_beacon;
}

/* ── the thread ───────────────────────────────────────────────────────── */

static void wifi_thread(void)
{
    wifi_task = task_current();
    for (;;) {
        uint64_t now = mono_ns(), next = now + IDLE_NS;
        for (int i = 0; wiphy_get(i); i++) {
            wifi_if_t *wif = wiphy_get(i)->wif;
            if (!wif) continue;
            uint64_t t = scan_step(wif, now);
            if (t < next) next = t;
            t = ap_step(wif, now);
            if (t < next) next = t;
        }
        now = mono_ns();
        if (next > now) task_sleep_until(kernel_ticks + (next - now + 999999) / 1000000 * TIMER_HZ / 1000);
    }
}

void wifi_core_start(void)
{
    if (wifi_task_started) return;
    wifi_task_started = 1;
    proc_create("wifi", wifi_thread);
}
