/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── nl80211 ────────────────────────────────────────────────────────────
 * The generic netlink family "nl80211": Linux's Wi-Fi configuration ABI, as
 * NetworkManager, wpa_supplicant, iwd and iw speak it, answered from the
 * Wi-Fi core's radios and interfaces (kernel/net/wifi.c). Every radio is
 * described the same way from its wiphy_t: nothing here knows a driver.
 *
 * Commands answered here (joining, keys, peers and frames: nl80211_mlme.c):
 *   GET_PROTOCOL_FEATURES   none: a radio's description is one message
 *   GET_WIPHY               one radio (IFINDEX, WDEV or WIPHY) or a dump
 *   GET_INTERFACE           one interface or a dump
 *   SET_INTERFACE           station or access point, what the radio offers
 *   SET_WIPHY               the channel, of an interface that is on none yet
 *   SET_WIPHY_NETNS         the radio to another network namespace
 *   SET/GET_POWER_SAVE      kept per interface
 *   GET_REG                 the world domain ("00"): Ranix keeps no country
 *   TRIGGER_SCAN, ABORT_SCAN a scan by the core; TRIGGER_SCAN, NEW_SCAN_RESULTS
 *                           and SCAN_ABORTED go to the "scan" group
 *   GET_SCAN                the radio's BSS table, one message per network
 *   START_AP, SET_BEACON, STOP_AP
 *                           beaconing from the template hostapd (or iw) gives
 * Every other command is EOPNOTSUPP, as Linux answers one a driver lacks.
 * Attribute numbers: include/uapi/nl80211.h.
 * ───────────────────────────────────────────────────────────────────────── */

#include "nl80211_core.h"
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/time.h>
#include <kernel/errno.h>
#include <kernel/proc.h>
#include <kernel/vfs.h>
#include <kernel/capabilities.h>

static int nl80211_handle(genl_req_t *r);

#define DO    GENL_CMD_CAP_DO
#define DUMP  GENL_CMD_CAP_DUMP
#define ADMIN GENL_UNS_ADMIN_PERM   /* CAP_NET_ADMIN over the socket's network namespace */
static const genl_op_t nl80211_ops[] = {
    { NL80211_CMD_GET_WIPHY,             DO | DUMP },
    { NL80211_CMD_GET_INTERFACE,         DO | DUMP },
    { NL80211_CMD_SET_INTERFACE,         DO | ADMIN },
    { NL80211_CMD_GET_PROTOCOL_FEATURES, DO },
    { NL80211_CMD_SET_POWER_SAVE,        DO | ADMIN },
    { NL80211_CMD_GET_POWER_SAVE,        DO },
    { NL80211_CMD_GET_REG,               DO | DUMP },
    { NL80211_CMD_SET_WIPHY,             DO | ADMIN },
    { NL80211_CMD_SET_WIPHY_NETNS,       DO | ADMIN },
    { NL80211_CMD_REGISTER_FRAME,        DO | ADMIN },
    { NL80211_CMD_UNEXPECTED_FRAME,      DO | ADMIN },
    { NL80211_CMD_REGISTER_BEACONS,      DO | ADMIN },
    { NL80211_CMD_FRAME,                 DO | ADMIN },
    { NL80211_CMD_PROBE_CLIENT,          DO | ADMIN },
    { NL80211_CMD_AUTHENTICATE,          DO | ADMIN },
    { NL80211_CMD_ASSOCIATE,             DO | ADMIN },
    { NL80211_CMD_DEAUTHENTICATE,        DO | ADMIN },
    { NL80211_CMD_DISASSOCIATE,          DO | ADMIN },
    { NL80211_CMD_GET_KEY,               DO | ADMIN },
    { NL80211_CMD_SET_KEY,               DO | ADMIN },
    { NL80211_CMD_NEW_KEY,               DO | ADMIN },
    { NL80211_CMD_DEL_KEY,               DO | ADMIN },
    { NL80211_CMD_GET_STATION,           DO | DUMP },
    { NL80211_CMD_SET_STATION,           DO | ADMIN },
    { NL80211_CMD_NEW_STATION,           DO | ADMIN },
    { NL80211_CMD_DEL_STATION,           DO | ADMIN },
    { NL80211_CMD_SET_BSS,               DO | ADMIN },
    { NL80211_CMD_SET_BEACON,            DO | ADMIN },
    { NL80211_CMD_TRIGGER_SCAN,          DO | ADMIN },
    { NL80211_CMD_ABORT_SCAN,            DO | ADMIN },
    { NL80211_CMD_GET_SCAN,              DUMP },
    { NL80211_CMD_START_AP,              DO | ADMIN },
    { NL80211_CMD_STOP_AP,               DO | ADMIN },
};
/* Linux's groups, in its order */
static const char *const nl80211_groups[] = { "config", "scan", "regulatory", "mlme", "vendor", "nan" };
genl_family_t nl80211_family = {
    .name = "nl80211", .version = 1, .maxattr = 330,
    .ops = nl80211_ops, .nops = sizeof nl80211_ops / sizeof nl80211_ops[0],
    .mcgrps = nl80211_groups, .nmcgrps = 6, .handle = nl80211_handle,
    .gone = nl80211_port_gone,
};

/* What a radio of the core offers, the same for every driver: the commands
 * of the station model (authentication and association by the supplicant, keys,
 * scans), an access point's, and the ciphers. No CONNECT: the core has no
 * supplicant of its own. */
static const uint8_t wiphy_cmds[] = {
    NL80211_CMD_SET_INTERFACE, NL80211_CMD_NEW_KEY, NL80211_CMD_AUTHENTICATE,
    NL80211_CMD_ASSOCIATE, NL80211_CMD_DEAUTHENTICATE, NL80211_CMD_DISASSOCIATE,
    NL80211_CMD_TRIGGER_SCAN, NL80211_CMD_FRAME, NL80211_CMD_SET_WIPHY, NL80211_CMD_SET_WIPHY_NETNS,
    NL80211_CMD_START_AP, NL80211_CMD_PROBE_CLIENT,
};
static const uint32_t wiphy_ciphers[] = { WLAN_CIPHER_SUITE_CCMP };
/* the legacy rates of each band, in 100 kb/s (802.11-2020 15.4 and 17.3): the
 * DSSS/CCK four only at 2.4 GHz */
static const uint16_t rates_2g[] = { 10, 20, 55, 110, 60, 90, 120, 180, 240, 360, 480, 540 };
static const uint16_t rates_5g[] = { 60, 90, 120, 180, 240, 360, 480, 540 };

#define MAX_SCAN_SSIDS  4
#define MAX_SCAN_IE_LEN 256

/* ── finding what a request names ─────────────────────────────────────── */

/* the radio and interface a request names by IFINDEX, WDEV or WIPHY, in the
 * asker's namespace; -ENODEV if it names one that is not there, -EINVAL if none */
int nl80211_target(const genl_req_t *r, wiphy_t **pw, wifi_if_t **pwif)
{
    uint32_t v32;
    uint64_t v64;
    wifi_if_t *wif = NULL;
    wiphy_t *w = NULL;
    if (genl_attr_u32(r->attrs, r->alen, NL80211_ATTR_IFINDEX, &v32) == 0) {
        netdev_t *d = net_dev_by_index(r->s->net_ns, (int)v32);
        if (!d || !(wif = wifi_if_of(d))) return -ENODEV;
        w = wif->phy;
    } else if (genl_attr_u64(r->attrs, r->alen, NL80211_ATTR_WDEV, &v64) == 0) {
        if (!(wif = wifi_if_by_wdev(v64))) return -ENODEV;
        w = wif->phy;
    } else if (genl_attr_u32(r->attrs, r->alen, NL80211_ATTR_WIPHY, &v32) == 0) {
        if (!(w = wiphy_get((int)v32))) return -ENODEV;
        wif = w->wif;
    } else {
        return -EINVAL;
    }
    if (!wif || wif->dev->net_ns != r->s->net_ns) return -ENODEV;
    *pw = w;
    if (pwif) *pwif = wif;
    return 0;
}

/* ── GET_WIPHY ────────────────────────────────────────────────────────── */

static void put_band(genl_msg_t *m, const wiphy_t *w, int band)
{
    int any = 0;
    for (int i = 0; i < w->nchans; i++) any |= wifi_freq_band(w->chans[i].freq) == band;
    if (!any) return;
    genl_nest(m, (uint16_t)band);
    genl_nest(m, NL80211_BAND_ATTR_FREQS);
    for (int i = 0, k = 0; i < w->nchans; i++) {
        const wifi_chan_t *c = &w->chans[i];
        if (wifi_freq_band(c->freq) != band) continue;
        genl_nest(m, (uint16_t)k++);
        genl_put_u32(m, NL80211_FREQUENCY_ATTR_FREQ, c->freq);
        if (c->flags & WIFI_CHAN_DISABLED) genl_put_flag(m, NL80211_FREQUENCY_ATTR_DISABLED);
        if (c->flags & WIFI_CHAN_NO_IR)    genl_put_flag(m, NL80211_FREQUENCY_ATTR_NO_IR);
        if (c->flags & WIFI_CHAN_RADAR)    genl_put_flag(m, NL80211_FREQUENCY_ATTR_RADAR);
        genl_put_u32(m, NL80211_FREQUENCY_ATTR_MAX_TX_POWER, (uint32_t)c->max_dbm * 100);
        genl_nest_end(m);
    }
    genl_nest_end(m);
    const uint16_t *rates = band == NL80211_BAND_2GHZ ? rates_2g : rates_5g;
    int nr = band == NL80211_BAND_2GHZ ? (int)(sizeof rates_2g / 2) : (int)(sizeof rates_5g / 2);
    genl_nest(m, NL80211_BAND_ATTR_RATES);
    for (int i = 0; i < nr; i++) {
        genl_nest(m, (uint16_t)i);
        genl_put_u32(m, NL80211_BITRATE_ATTR_RATE, rates[i]);
        if (band == NL80211_BAND_2GHZ && rates[i] > 10 && rates[i] <= 110)
            genl_put_flag(m, NL80211_BITRATE_ATTR_2GHZ_SHORTPREAMBLE);
        genl_nest_end(m);
    }
    genl_nest_end(m);
    genl_nest_end(m);
}

/* the whole description in one message (no split: GET_PROTOCOL_FEATURES says so) */
static int put_wiphy(genl_req_t *r, const wiphy_t *w)
{
    genl_msg_t m;
    if (genl_msg_init(&m, 2048)) return -ENOMEM;
    genl_reply_begin(&m, r, &nl80211_family, NL80211_CMD_NEW_WIPHY);
    genl_put_u32(&m, NL80211_ATTR_WIPHY, (uint32_t)w->idx);
    genl_put_str(&m, NL80211_ATTR_WIPHY_NAME, w->name);
    genl_put_u32(&m, NL80211_ATTR_GENERATION, w->generation);
    genl_put_u8(&m, NL80211_ATTR_WIPHY_RETRY_SHORT, 7);
    genl_put_u8(&m, NL80211_ATTR_WIPHY_RETRY_LONG, 4);
    genl_put_u32(&m, NL80211_ATTR_WIPHY_FRAG_THRESHOLD, 0xffffffffu);   /* off */
    genl_put_u32(&m, NL80211_ATTR_WIPHY_RTS_THRESHOLD, 0xffffffffu);
    genl_put_u8(&m, NL80211_ATTR_WIPHY_COVERAGE_CLASS, 0);
    genl_put_u8(&m, NL80211_ATTR_MAX_NUM_SCAN_SSIDS, MAX_SCAN_SSIDS);
    genl_put_u16(&m, NL80211_ATTR_MAX_SCAN_IE_LEN, MAX_SCAN_IE_LEN);
    genl_put(&m, NL80211_ATTR_CIPHER_SUITES, wiphy_ciphers, sizeof wiphy_ciphers);
    genl_nest(&m, NL80211_ATTR_SUPPORTED_IFTYPES);
    for (uint16_t t = 0; t < 16; t++)
        if (w->iftypes & (1u << t)) genl_put_flag(&m, t);
    genl_nest_end(&m);
    genl_nest(&m, NL80211_ATTR_WIPHY_BANDS);
    put_band(&m, w, NL80211_BAND_2GHZ);
    put_band(&m, w, NL80211_BAND_5GHZ);
    genl_nest_end(&m);
    genl_nest(&m, NL80211_ATTR_SUPPORTED_COMMANDS);
    for (unsigned i = 0; i < sizeof wiphy_cmds; i++) genl_put_u32(&m, (uint16_t)(i + 1), wiphy_cmds[i]);
    genl_nest_end(&m);
    /* hostapd gets its frames' outcome (FRAME_TX_STATUS), so it needs no monitor interface */
    genl_put_u32(&m, NL80211_ATTR_FEATURE_FLAGS, NL80211_FEATURE_SK_TX_STATUS | NL80211_FEATURE_SCAN_FLUSH);
    int err = genl_reply(r, &m);
    genl_msg_free(&m);
    return err;
}

static int get_wiphy(genl_req_t *r)
{
    wiphy_t *w;
    int err = nl80211_target(r, &w, NULL);
    if (!r->dump) return err ? err : put_wiphy(r, w);
    if (err != -EINVAL) return err ? err : put_wiphy(r, w);   /* a dump filtered to one */
    for (int i = 0; (w = wiphy_get(i)); i++) {
        if (!w->wif || w->wif->dev->net_ns != r->s->net_ns) continue;
        if ((err = put_wiphy(r, w))) return err;
    }
    return 0;
}

/* ── GET_INTERFACE / SET_INTERFACE ────────────────────────────────────── */

static int put_interface(genl_req_t *r, wifi_if_t *wif)
{
    genl_msg_t m;
    netdev_t *d = wif->dev;
    if (genl_msg_init(&m, 256)) return -ENOMEM;
    genl_reply_begin(&m, r, &nl80211_family, NL80211_CMD_NEW_INTERFACE);
    genl_put_u32(&m, NL80211_ATTR_IFINDEX, (uint32_t)net_ifindex(d));
    genl_put_str(&m, NL80211_ATTR_IFNAME, d->name);
    genl_put_u32(&m, NL80211_ATTR_IFTYPE, wif->iftype);
    genl_put_u32(&m, NL80211_ATTR_WIPHY, (uint32_t)wif->phy->idx);
    genl_put_u64(&m, NL80211_ATTR_WDEV, wif->wdev_id);
    genl_put(&m, NL80211_ATTR_MAC, d->mac, 6);
    genl_put_u32(&m, NL80211_ATTR_GENERATION, wif->phy->generation);
    genl_put_u8(&m, NL80211_ATTR_4ADDR, 0);
    if (wif->ap_on || wif->conf.assoc) {
        uint16_t freq = wif->ap_on ? wif->ap.freq : wif->conf.freq;
        uint8_t sl = wif->ap_on ? wif->ap.ssid_len : wif->conf.ssid_len;
        genl_put_u32(&m, NL80211_ATTR_WIPHY_FREQ, freq);
        genl_put_u32(&m, NL80211_ATTR_CHANNEL_WIDTH, NL80211_CHAN_WIDTH_20_NOHT);
        genl_put_u32(&m, NL80211_ATTR_WIPHY_CHANNEL_TYPE, NL80211_CHAN_NO_HT);
        genl_put_u32(&m, NL80211_ATTR_CENTER_FREQ1, freq);
        if (sl <= WIFI_SSID_MAX) genl_put(&m, NL80211_ATTR_SSID, wif->ap_on ? wif->ap.ssid : wif->conf.ssid, sl);
    }
    int err = genl_reply(r, &m);
    genl_msg_free(&m);
    return err;
}

static int get_interface(genl_req_t *r)
{
    wiphy_t *w;
    wifi_if_t *wif;
    int err = nl80211_target(r, &w, &wif);
    if (!r->dump || err != -EINVAL) return err ? err : put_interface(r, wif);
    for (int i = 0; (w = wiphy_get(i)); i++) {
        if (!w->wif || w->wif->dev->net_ns != r->s->net_ns) continue;
        if ((err = put_interface(r, w->wif))) return err;
    }
    return 0;
}

static int set_interface(genl_req_t *r)
{
    wiphy_t *w;
    wifi_if_t *wif;
    uint32_t type;
    int err = nl80211_target(r, &w, &wif);
    if (err) return err;
    if (genl_attr_u32(r->attrs, r->alen, NL80211_ATTR_IFTYPE, &type) != 0) return 0;
    return wifi_set_iftype(wif, type);
}

/* The channel of an access point to be; the rest of SET_WIPHY (RTS threshold,
 * queue parameters) is not there, and hostapd goes on without */
static int set_wiphy(genl_req_t *r, wifi_if_t *wif)
{
    uint32_t freq, width;
    if (genl_attr_u32(r->attrs, r->alen, NL80211_ATTR_WIPHY_FREQ, &freq) != 0) return -EOPNOTSUPP;
    if (genl_attr_u32(r->attrs, r->alen, NL80211_ATTR_CHANNEL_WIDTH, &width) == 0 && width > NL80211_CHAN_WIDTH_20) return -EINVAL;
    return freq > 0xffff ? -EINVAL : wifi_set_freq(wif, (uint16_t)freq);
}

/* ── power save, regulatory ───────────────────────────────────── */

static int power_save(genl_req_t *r)
{
    wiphy_t *w;
    wifi_if_t *wif;
    int err = nl80211_target(r, &w, &wif);
    if (err) return err;
    if (r->cmd == NL80211_CMD_SET_POWER_SAVE) {
        uint32_t ps;
        if (genl_attr_u32(r->attrs, r->alen, NL80211_ATTR_PS_STATE, &ps) != 0) return -EINVAL;
        if (ps != NL80211_PS_DISABLED && ps != NL80211_PS_ENABLED) return -EINVAL;
        wif->ps = (int)ps;
        return 0;
    }
    genl_msg_t m;
    if (genl_msg_init(&m, 64)) return -ENOMEM;
    genl_reply_begin(&m, r, &nl80211_family, NL80211_CMD_GET_POWER_SAVE);
    genl_put_u32(&m, NL80211_ATTR_PS_STATE, (uint32_t)wif->ps);
    err = genl_reply(r, &m);
    genl_msg_free(&m);
    return err;
}

/* The world domain, as Linux's built-in one: 2.4 GHz channels 1-11 free,
 * 12-14 and all of 5 GHz listen-only, the middle 5 GHz bands with DFS. In kHz. */
static const struct { uint32_t start, end, bw, flags; } world_rules[] = {
    { 2402000, 2472000, 40000, 0 },
    { 2457000, 2482000, 20000, NL80211_RRF_NO_IR },
    { 5170000, 5250000, 80000, NL80211_RRF_NO_IR },
    { 5250000, 5330000, 80000, NL80211_RRF_NO_IR | NL80211_RRF_DFS },
    { 5490000, 5730000, 160000, NL80211_RRF_NO_IR | NL80211_RRF_DFS },
    { 5735000, 5835000, 80000, NL80211_RRF_NO_IR },
};

static int get_reg(genl_req_t *r)
{
    genl_msg_t m;
    if (genl_msg_init(&m, 512)) return -ENOMEM;
    genl_reply_begin(&m, r, &nl80211_family, NL80211_CMD_GET_REG);
    genl_put_str(&m, NL80211_ATTR_REG_ALPHA2, "00");
    genl_put_u8(&m, NL80211_ATTR_DFS_REGION, 0);
    genl_nest(&m, NL80211_ATTR_REG_RULES);
    for (unsigned i = 0; i < sizeof world_rules / sizeof world_rules[0]; i++) {
        genl_nest(&m, (uint16_t)(i + 1));
        genl_put_u32(&m, NL80211_ATTR_REG_RULE_FLAGS, world_rules[i].flags);
        genl_put_u32(&m, NL80211_ATTR_FREQ_RANGE_START, world_rules[i].start);
        genl_put_u32(&m, NL80211_ATTR_FREQ_RANGE_END, world_rules[i].end);
        genl_put_u32(&m, NL80211_ATTR_FREQ_RANGE_MAX_BW, world_rules[i].bw);
        genl_put_u32(&m, NL80211_ATTR_POWER_RULE_MAX_ANT_GAIN, 0);
        genl_put_u32(&m, NL80211_ATTR_POWER_RULE_MAX_EIRP, 2000);   /* 20 dBm */
        genl_nest_end(&m);
    }
    genl_nest_end(&m);
    int err = genl_reply(r, &m);
    genl_msg_free(&m);
    return err;
}

/* ── scanning ─────────────────────────────────────────────────────────── */

/* the scan's SSIDs and frequencies, as Linux puts them in its scan events */
static void put_scan_req(genl_msg_t *m, const wifi_scan_req_t *q)
{
    genl_nest(m, NL80211_ATTR_SCAN_SSIDS);
    for (int i = 0; i < q->nssids; i++) genl_put(m, (uint16_t)i, q->ssid[i], q->ssid_len[i]);
    genl_nest_end(m);
    genl_nest(m, NL80211_ATTR_SCAN_FREQUENCIES);
    for (int i = 0; i < q->nfreqs; i++) genl_put_u32(m, (uint16_t)i, q->freqs[i]);
    genl_nest_end(m);
    if (q->ie_len) genl_put(m, NL80211_ATTR_IE, q->ie, q->ie_len);
    if (q->flags) genl_put_u32(m, NL80211_ATTR_SCAN_FLAGS, q->flags);
}

void nl80211_scan_event(wifi_if_t *wif, uint8_t cmd, const wifi_scan_req_t *req)
{
    genl_msg_t m;
    if (genl_msg_init(&m, 1024)) return;
    genl_event_begin(&m, &nl80211_family, cmd);
    genl_put_u32(&m, NL80211_ATTR_WIPHY, (uint32_t)wif->phy->idx);
    genl_put_u32(&m, NL80211_ATTR_IFINDEX, (uint32_t)net_ifindex(wif->dev));
    genl_put_u64(&m, NL80211_ATTR_WDEV, wif->wdev_id);
    if (req) put_scan_req(&m, req);
    genl_multicast(&nl80211_family, 1 /* scan */, wif->dev->net_ns, &m);
    genl_msg_free(&m);
}

/* TRIGGER_SCAN's attributes into a request: -EINVAL on a malformed one */
static int parse_scan(const genl_req_t *r, wifi_scan_req_t *q)
{
    uint16_t n, t, l;
    uint32_t off;
    const uint8_t *d, *v;
    memset(q, 0, sizeof(*q));
    if ((d = genl_attr(r->attrs, r->alen, NL80211_ATTR_SCAN_FREQUENCIES, &n)))
        for (off = 0; genl_attr_next(d, n, &off, &t, &v, &l) == 0;) {
            uint32_t f;
            if (l < 4 || q->nfreqs >= WIFI_SCAN_FREQS) return -EINVAL;
            memcpy(&f, v, 4);
            q->freqs[q->nfreqs++] = (uint16_t)f;
        }
    if ((d = genl_attr(r->attrs, r->alen, NL80211_ATTR_SCAN_SSIDS, &n)))
        for (off = 0; genl_attr_next(d, n, &off, &t, &v, &l) == 0;) {
            if (l > WIFI_SSID_MAX || q->nssids >= WIFI_SCAN_SSIDS) return -EINVAL;
            memcpy(q->ssid[q->nssids], v, l);
            q->ssid_len[q->nssids++] = (uint8_t)l;
        }
    if ((d = genl_attr(r->attrs, r->alen, NL80211_ATTR_IE, &n))) {
        if (n > WIFI_SCAN_IE_MAX) return -EINVAL;
        memcpy(q->ie, d, n);
        q->ie_len = n;
    }
    genl_attr_u32(r->attrs, r->alen, NL80211_ATTR_SCAN_FLAGS, &q->flags);
    return 0;
}

static int trigger_scan(genl_req_t *r)
{
    wiphy_t *w;
    wifi_if_t *wif;
    int err = nl80211_target(r, &w, &wif);
    if (err) return err;
    if (r->cmd == NL80211_CMD_ABORT_SCAN) return wifi_scan_abort(wif);
    wifi_scan_req_t *q = kmalloc(sizeof(*q));
    if (!q) return -ENOMEM;
    err = parse_scan(r, q);
    if (!err) err = wifi_scan_start(wif, q);
    kfree(q);
    return err;
}

static int put_bss(genl_req_t *r, wifi_if_t *wif, const wifi_bss_t *b, uint32_t gen, uint64_t now)
{
    genl_msg_t m;
    if (genl_msg_init(&m, 256u + 2u * b->ies_len)) return -ENOMEM;
    genl_reply_begin(&m, r, &nl80211_family, NL80211_CMD_NEW_SCAN_RESULTS);
    genl_put_u32(&m, NL80211_ATTR_GENERATION, gen);
    genl_put_u32(&m, NL80211_ATTR_IFINDEX, (uint32_t)net_ifindex(wif->dev));
    genl_put_u64(&m, NL80211_ATTR_WDEV, wif->wdev_id);
    genl_nest(&m, NL80211_ATTR_BSS);
    genl_put(&m, NL80211_BSS_BSSID, b->bssid, 6);
    genl_put_u32(&m, NL80211_BSS_FREQUENCY, b->freq);
    genl_put_u64(&m, NL80211_BSS_TSF, b->tsf);
    genl_put_u16(&m, NL80211_BSS_BEACON_INTERVAL, b->beacon_int);
    genl_put_u16(&m, NL80211_BSS_CAPABILITY, b->capab);
    genl_put(&m, NL80211_BSS_INFORMATION_ELEMENTS, b->ies, b->ies_len);
    if (b->from_beacon) genl_put(&m, NL80211_BSS_BEACON_IES, b->ies, b->ies_len);
    genl_put_u32(&m, NL80211_BSS_SIGNAL_MBM, (uint32_t)b->signal_mbm);
    genl_put_u32(&m, NL80211_BSS_SEEN_MS_AGO, (uint32_t)((now - b->seen_ns) / 1000000));
    genl_put_u64(&m, NL80211_BSS_LAST_SEEN_BOOTTIME, b->seen_ns);
    genl_put_u32(&m, NL80211_BSS_CHAN_WIDTH, 0);   /* 20 MHz */
    /* the network this radio is in: a supplicant compares it with its own state */
    if (wif->mlme >= WIFI_AUTHED && mac_eq(b->bssid, wif->conf.bssid) && b->freq == wif->conf.freq)
        genl_put_u32(&m, NL80211_BSS_STATUS, wif->mlme == WIFI_JOINED ? NL80211_BSS_STATUS_ASSOCIATED
                                                                     : NL80211_BSS_STATUS_AUTHENTICATED);
    genl_nest_end(&m);
    int err = genl_reply(r, &m);
    genl_msg_free(&m);
    return err;
}

static int get_scan(genl_req_t *r)
{
    wiphy_t *w;
    wifi_if_t *wif;
    int err = nl80211_target(r, &w, &wif);
    if (err) return err;
    wifi_bss_t *arr;
    uint32_t gen = w->bss_generation;
    int n = wifi_bss_snapshot(w, &arr);
    if (n < 0) return n;
    uint64_t now = mono_ns();
    for (int i = 0; i < n && !err; i++) err = put_bss(r, wif, &arr[i], gen, now);
    kfree(arr);
    return err;
}

/* ── access point ─────────────────────────────────────────────────────── */

static int start_ap(genl_req_t *r)
{
    wiphy_t *w;
    wifi_if_t *wif;
    int err = nl80211_target(r, &w, &wif);
    if (err) return err;
    if (r->cmd == NL80211_CMD_STOP_AP) return wifi_ap_stop(wif);
    uint16_t hl = 0, tl = 0, sl = 0;
    const uint8_t *head = genl_attr(r->attrs, r->alen, NL80211_ATTR_BEACON_HEAD, &hl);
    const uint8_t *tail = genl_attr(r->attrs, r->alen, NL80211_ATTR_BEACON_TAIL, &tl);
    const uint8_t *ssid = genl_attr(r->attrs, r->alen, NL80211_ATTR_SSID, &sl);
    uint32_t interval = 0, freq = w->freq, dtim = 0;
    int set = r->cmd == NL80211_CMD_SET_BEACON;
    if (!head) return -EINVAL;
    if (genl_attr_u32(r->attrs, r->alen, NL80211_ATTR_BEACON_INTERVAL, &interval) != 0 && !set) return -EINVAL;
    if (set) { interval = wif->ap.interval; freq = wif->ap.freq; }
    genl_attr_u32(r->attrs, r->alen, NL80211_ATTR_DTIM_PERIOD, &dtim);
    if (dtim > 255) return -EINVAL;
    genl_attr_u32(r->attrs, r->alen, NL80211_ATTR_WIPHY_FREQ, &freq);
    if ((uint32_t)hl + tl > WIFI_BEACON_MAX || sl > WIFI_SSID_MAX || !interval || interval > 0xffff) return -EINVAL;
    wifi_ap_conf_t *c = kmalloc(sizeof(*c));   /* a kilobyte: not on the stack */
    if (!c) return -ENOMEM;
    memcpy(c->frame, head, hl);
    if (tail) memcpy(c->frame + hl, tail, tl);
    c->len = (uint16_t)(hl + tl);
    c->interval = (uint16_t)interval;
    c->freq = (uint16_t)freq;
    c->dtim = (uint8_t)dtim;
    c->head_len = dtim || (set && wif->ap.dtim) ? hl : 0;   /* the TIM goes between the two */
    c->privacy = (uint8_t)nl80211_flag(r, NL80211_ATTR_PRIVACY);
    c->ssid_len = (uint8_t)sl;
    if (ssid) memcpy(c->ssid, ssid, sl);
    err = set ? wifi_ap_update(wif, c) : wifi_ap_start(wif, c);
    kfree(c);
    return err;
}

/* the radio with its interface to the namespace of a process (PID) or a file (NETNS_FD) */
static int set_wiphy_netns(genl_req_t *r, wifi_if_t *wif)
{
    uint32_t v;
    net_namespace_t *ns = NULL;
    if (genl_attr_u32(r->attrs, r->alen, NL80211_ATTR_PID, &v) == 0) {
        ns = proc_get_ns((pid_t)v, PROC_NS_NET);
    } else if (genl_attr_u32(r->attrs, r->alen, NL80211_ATTR_NETNS_FD, &v) == 0) {
        vfs_file_t *f = fget(task_current()->fds, (int)v);
        net_namespace_t *n = f ? nsfile_to_net(f) : NULL;
        if (n) ns = net_ns_get(n);
        if (f) fput(f);
    } else {
        return -EINVAL;
    }
    if (!ns) return -EINVAL;   /* as Linux for either */
    int err = net_capable(ns, CAP_NET_ADMIN) ? 0 : -EPERM;
    if (!err && ns != wif->dev->net_ns) {
        wifi_radio(wif, 0);
        if (net_move(wif->dev, ns, NULL)) err = net_move(wif->dev, ns, "wlan%d");   /* its name is taken there */
    }
    net_ns_put(ns);
    return err;
}

static int protocol_features(genl_req_t *r)
{
    genl_msg_t m;
    if (genl_msg_init(&m, 64)) return -ENOMEM;
    genl_reply_begin(&m, r, &nl80211_family, NL80211_CMD_GET_PROTOCOL_FEATURES);
    genl_put_u32(&m, NL80211_ATTR_PROTOCOL_FEATURES, 0);
    int err = genl_reply(r, &m);
    genl_msg_free(&m);
    return err;
}

static int one_cmd(genl_req_t *r, wifi_if_t *wif)
{
    switch (r->cmd) {
    case NL80211_CMD_GET_WIPHY:             return get_wiphy(r);
    case NL80211_CMD_GET_INTERFACE:         return get_interface(r);
    case NL80211_CMD_SET_INTERFACE:         return set_interface(r);
    case NL80211_CMD_GET_PROTOCOL_FEATURES: return protocol_features(r);
    case NL80211_CMD_SET_POWER_SAVE:
    case NL80211_CMD_GET_POWER_SAVE:        return power_save(r);
    case NL80211_CMD_GET_REG:               return get_reg(r);
    case NL80211_CMD_SET_WIPHY:             return set_wiphy(r, wif);
    case NL80211_CMD_SET_WIPHY_NETNS:       return set_wiphy_netns(r, wif);
    case NL80211_CMD_TRIGGER_SCAN:
    case NL80211_CMD_ABORT_SCAN:            return trigger_scan(r);
    case NL80211_CMD_GET_SCAN:              return get_scan(r);
    case NL80211_CMD_START_AP:
    case NL80211_CMD_SET_BEACON:
    case NL80211_CMD_STOP_AP:               return start_ap(r);
    }
    return nl80211_mlme_handle(r, wif);
}

/* What names one radio runs with that radio's mutex; the rest are the dumps of
 * all radios and what has no radio at all */
static int nl80211_handle(genl_req_t *r)
{
    wiphy_t *w;
    wifi_if_t *wif;
    int err = nl80211_target(r, &w, &wif);
    if (err) {
        int any = r->cmd == NL80211_CMD_GET_REG || r->cmd == NL80211_CMD_GET_PROTOCOL_FEATURES ||
                  ((r->cmd == NL80211_CMD_GET_WIPHY || r->cmd == NL80211_CMD_GET_INTERFACE) && r->dump && err == -EINVAL);
        return any ? one_cmd(r, NULL) : err;
    }
    if (mutex_lock_killable(&w->mtx)) return -EINTR;
    wifi_settle(wif);
    /* it may have gone to another namespace while we waited */
    err = wif->dev->net_ns == r->s->net_ns ? one_cmd(r, wif) : -ENODEV;
    mutex_unlock(&w->mtx);
    return err;
}

void nl80211_init(void)
{
    genl_register(&nl80211_family);
}
