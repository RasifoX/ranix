/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── nl80211: joining, keys, peers, frames ──────────────────────────────
 *   AUTHENTICATE, ASSOCIATE, DEAUTHENTICATE, DISASSOCIATE
 *                           a station's steps; the answers are events of the same
 *                           names on group "mlme", with the frame
 *   NEW_KEY, DEL_KEY, SET_KEY, GET_KEY
 *                           CCMP keys; GET_KEY tells the packet number, never the key
 *   GET_STATION             the access point, or the clients
 *   NEW_, SET_, DEL_STATION an access point's clients; SET_STATION on a station
 *                           opens and closes the port
 *   SET_BEACON, SET_BSS     an access point's
 *   REGISTER_FRAME, FRAME, PROBE_CLIENT, UNEXPECTED_FRAME, REGISTER_BEACONS
 *                           management frames to and from hostapd
 * An attribute is used only at the length it must have.
 * ───────────────────────────────────────────────────────────────────────── */

#include "nl80211_core.h"
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/time.h>
#include <kernel/errno.h>

typedef struct { uint32_t mask, set; } sta_flags_t;   /* struct nl80211_sta_flag_update */

static int get_u8(const uint8_t *a, uint32_t n, uint16_t type, uint8_t *v)
{
    const uint8_t *p = nl80211_fixed(a, n, type, 1);
    if (p) *v = *p;
    return p ? 0 : -1;
}

static int get_u16(const uint8_t *a, uint32_t n, uint16_t type, uint16_t *v)
{
    const uint8_t *p = nl80211_fixed(a, n, type, 2);
    if (p) memcpy(v, p, 2);
    return p ? 0 : -1;
}

/* ── events ───────────────────────────────────────────────────────────── */

static int event(genl_msg_t *m, const wifi_if_t *wif, uint8_t cmd, uint32_t room)
{
    if (genl_msg_init(m, 256 + room)) return -1;
    genl_event_begin(m, &nl80211_family, cmd);
    genl_put_u32(m, NL80211_ATTR_WIPHY, (uint32_t)wif->phy->idx);
    genl_put_u32(m, NL80211_ATTR_IFINDEX, (uint32_t)net_ifindex(wif->dev));
    genl_put_u64(m, NL80211_ATTR_WDEV, wif->wdev_id);
    return 0;
}

static void event_mlme(genl_msg_t *m, const wifi_if_t *wif)
{
    genl_multicast(&nl80211_family, NL80211_GRP_MLME, wif->dev->net_ns, m);
    genl_msg_free(m);
}

void nl80211_mlme_event(wifi_if_t *wif, uint8_t cmd, const uint8_t *frame, uint32_t len)
{
    genl_msg_t m;
    if (event(&m, wif, cmd, len + wif->req_ie_len)) return;
    genl_put(&m, NL80211_ATTR_FRAME, frame, len);
    if (cmd == NL80211_CMD_ASSOCIATE && wif->req_ie) genl_put(&m, NL80211_ATTR_REQ_IE, wif->req_ie, wif->req_ie_len);
    event_mlme(&m, wif);
}

void nl80211_mlme_timeout(wifi_if_t *wif, uint8_t cmd, const uint8_t *addr)
{
    genl_msg_t m;
    if (event(&m, wif, cmd, 0)) return;
    genl_put_flag(&m, NL80211_ATTR_TIMED_OUT);
    genl_put(&m, NL80211_ATTR_MAC, addr, 6);
    event_mlme(&m, wif);
}

void nl80211_tx_done(wifi_if_t *wif, const wifi_txst_t *t)
{
    genl_msg_t m;
    if (event(&m, wif, t->probe ? NL80211_CMD_PROBE_CLIENT : NL80211_CMD_FRAME_TX_STATUS, t->len)) return;
    if (t->probe) genl_put(&m, NL80211_ATTR_MAC, t->frame, 6);
    else          genl_put(&m, NL80211_ATTR_FRAME, t->frame, t->len);
    genl_put_u64(&m, NL80211_ATTR_COOKIE, t->token);
    if (t->acked) genl_put_flag(&m, NL80211_ATTR_ACK);
    event_mlme(&m, wif);
}

/* ── frames for userspace ─────────────────────────────────────────────── */

#define REG_MAX      256
#define REG_MATCH    32
#define REG_STRANGER 0xffff      /* data from a station that is none (UNEXPECTED_FRAME) */
typedef struct { wifi_if_t *wif; const net_namespace_t *ns; uint32_t port; uint16_t type; uint8_t n, match[REG_MATCH]; } reg_t;
static reg_t regs[REG_MAX];      /* the oldest first */
static int nregs;
static spinlock_t regs_lock = SPINLOCK_INIT;

/* the socket of port in ns closed: what it asked for ends with it */
void nl80211_port_gone(const net_namespace_t *ns, uint32_t port)
{
    uint64_t f = spin_lock_irq(&regs_lock);
    int k = 0;
    for (int i = 0; i < nregs; i++) if (regs[i].port != port || regs[i].ns != ns) regs[k++] = regs[i];
    nregs = k;
    spin_unlock_irq(&regs_lock, f);
}

/* the port that asked last for such a frame, 0: nobody */
static uint32_t regs_find(const wifi_if_t *wif, uint16_t type, const uint8_t *body, uint32_t n)
{
    uint32_t port = 0;
    uint64_t f = spin_lock_irq(&regs_lock);
    for (int i = nregs - 1; i >= 0 && !port; i--)
        if (regs[i].wif == wif && regs[i].ns == wif->dev->net_ns && regs[i].type == type && regs[i].n <= n && !memcmp(regs[i].match, body, regs[i].n))
            port = regs[i].port;
    spin_unlock_irq(&regs_lock, f);
    return port;
}

static int regs_add(wifi_if_t *wif, uint32_t port, uint16_t type, const uint8_t *match, uint32_t n)
{
    if (n > REG_MATCH) return -EINVAL;
    if (!port) return -EINVAL;
    reg_t r = { .wif = wif, .ns = wif->dev->net_ns, .port = port, .type = type, .n = (uint8_t)n };
    if (n) memcpy(r.match, match, n);
    uint64_t f = spin_lock_irq(&regs_lock);
    int k = 0, full;
    for (int i = 0; i < nregs; i++) {      /* the same again: it moves to the end */
        const reg_t *o = &regs[i];
        if (o->wif == wif && o->port == port && o->type == type && o->n == n && !memcmp(o->match, r.match, n)) continue;
        regs[k++] = *o;
    }
    nregs = k;
    full = nregs >= REG_MAX;
    if (!full) regs[nregs++] = r;
    spin_unlock_irq(&regs_lock, f);
    return full ? -ENOSPC : 0;
}

/* m to the one who wants it */
static int to_port(genl_msg_t *m, const wifi_if_t *wif, uint32_t port)
{
    return genl_unicast(wif->dev->net_ns, port, m);
}

int nl80211_rx_frame(wifi_if_t *wif, const uint8_t *f, uint32_t len, const wifi_rx_t *rx)
{
    uint32_t port;
    if ((port = regs_find(wif, f[0] & 0xfc, f + WIFI_HDR_LEN, len - WIFI_HDR_LEN))) {
        genl_msg_t m;
        if (event(&m, wif, NL80211_CMD_FRAME, len)) return 0;
        genl_put_u32(&m, NL80211_ATTR_WIPHY_FREQ, rx->freq);
        genl_put_u32(&m, NL80211_ATTR_RX_SIGNAL_DBM, (uint32_t)(int32_t)rx->signal_dbm);
        genl_put(&m, NL80211_ATTR_FRAME, f, len);
        int err = to_port(&m, wif, port);
        genl_msg_free(&m);
        return !err;
    }
    return 0;
}

void nl80211_unexpected(wifi_if_t *wif, const uint8_t *addr)
{
    static uint64_t next;            /* a stranger may send thousands */
    uint64_t now = mono_ns();
    uint32_t port;
    if (now < next || !(port = regs_find(wif, REG_STRANGER, NULL, 0))) return;
    next = now + 100000000;
    genl_msg_t m;
    if (event(&m, wif, NL80211_CMD_UNEXPECTED_FRAME, 0)) return;
    genl_put(&m, NL80211_ATTR_MAC, addr, 6);
    to_port(&m, wif, port);
    genl_msg_free(&m);
}

static int register_frame(genl_req_t *r, wifi_if_t *wif)
{
    uint16_t type = FC_ACTION, n = 0;
    if (r->cmd == NL80211_CMD_UNEXPECTED_FRAME)
        return wif->iftype == NL80211_IFTYPE_AP ? regs_add(wif, r->s->nl_pid, REG_STRANGER, NULL, 0) : -EINVAL;
    if (r->cmd == NL80211_CMD_REGISTER_BEACONS)   /* the neighbours', for hostapd's protection */
        return regs_add(wif, r->s->nl_pid, FC_BEACON, NULL, 0);
    const uint8_t *match = genl_attr(r->attrs, r->alen, NL80211_ATTR_FRAME_MATCH, &n);
    if (!match) return -EINVAL;
    get_u16(r->attrs, r->alen, NL80211_ATTR_FRAME_TYPE, &type);
    if (type & ~0xf0) return -EINVAL;                       /* management only */
    if (wif->iftype != NL80211_IFTYPE_AP && type != FC_ACTION && type != FC_PROBE_REQ && type != FC_AUTH) return -EINVAL;
    return regs_add(wif, r->s->nl_pid, type, match, n);
}

static int reply_cookie(genl_req_t *r, uint32_t token)
{
    genl_msg_t m;
    if (genl_msg_init(&m, 64)) return -ENOMEM;
    genl_reply_begin(&m, r, &nl80211_family, r->cmd);
    genl_put_u64(&m, NL80211_ATTR_COOKIE, token);
    int err = genl_reply(r, &m);
    genl_msg_free(&m);
    return err;
}

/* A management frame of userspace's own. From our address only, and from a
 * station nothing but action frames to its access point: the rest of a station's
 * frames are the core's. */
static int send_frame(genl_req_t *r, wifi_if_t *wif)
{
    uint16_t n = 0;
    uint32_t freq = wif->phy->freq, token = 0;
    const uint8_t *f = genl_attr(r->attrs, r->alen, NL80211_ATTR_FRAME, &n);
    if (!f || n < WIFI_HDR_LEN || n > WIFI_FRAME_MAX || (f[0] & 0x0f) || f[1]) return -EINVAL;
    if (!mac_eq(f + 10, wif->dev->mac)) return -EINVAL;
    genl_attr_u32(r->attrs, r->alen, NL80211_ATTR_WIPHY_FREQ, &freq);
    if (freq != wif->phy->freq || (wif->tx_hold & WIFI_HOLD_CHAN)) return -EBUSY;   /* no other channel for a frame */
    if (wif->iftype == NL80211_IFTYPE_AP) {
        if (!wif->ap_on) return -ENETDOWN;
        if (!mac_eq(f + 16, wif->dev->mac)) return -EINVAL;
    } else {
        if (f[0] != FC_ACTION) return -EOPNOTSUPP;
        if (wif->mlme != WIFI_JOINED || !mac_eq(f + 4, wif->conf.bssid)) return -ENOTCONN;
    }
    uint8_t *c = kmalloc(n);             /* with a sequence number */
    if (!c) return -ENOMEM;
    memcpy(c, f, n);
    put16(c + 22, (uint32_t)__atomic_fetch_add(&wif->seq, 1, __ATOMIC_RELAXED) << 4);
    int quiet = nl80211_flag(r, NL80211_ATTR_DONT_WAIT_FOR_ACK), err = 0;
    if (!quiet && !(token = wifi_txst_new(wif->phy, c, n, 0))) err = -ENOMEM;
    if (!err && !quiet) err = reply_cookie(r, token);
    if (!err && wifi_send_mgmt(wif, c, n, token) && token) wifi_tx_status(wif->phy, token, 0);
    kfree(c);
    return err;
}

static int probe_client(genl_req_t *r, wifi_if_t *wif)
{
    const uint8_t *mac = nl80211_fixed(r->attrs, r->alen, NL80211_ATTR_MAC, 6);
    if (wif->iftype != NL80211_IFTYPE_AP) return -EOPNOTSUPP;
    if (!mac) return -EINVAL;
    wifi_sta_t *sta = wifi_sta_find(wif, mac);
    if (!sta) return -ENOENT;
    uint32_t token = wifi_txst_new(wif->phy, mac, 6, 1);
    if (!token) return -ENOMEM;
    int err = reply_cookie(r, token);
    if (wifi_send_null(wif, sta, token)) wifi_tx_status(wif->phy, token, 0);
    return err;
}

/* ── a station's steps ────────────────────────────────────────────────── */

static int join_step(genl_req_t *r, wifi_if_t *wif)
{
    uint16_t n = 0;
    uint32_t v = 0;
    const uint8_t *a = r->attrs, *p;
    uint32_t al = r->alen;
    const uint8_t *mac = nl80211_fixed(a, al, NL80211_ATTR_MAC, 6);
    if (!mac) return -EINVAL;
    if (r->cmd == NL80211_CMD_DEAUTHENTICATE || r->cmd == NL80211_CMD_DISASSOCIATE) {
        uint16_t why = 0;
        get_u16(a, al, NL80211_ATTR_REASON_CODE, &why);
        if (!why) return -EINVAL;
        return wifi_deauth(wif, mac, why, r->cmd == NL80211_CMD_DISASSOCIATE,
                           nl80211_flag(r, NL80211_ATTR_LOCAL_STATE_CHANGE));
    }
    wifi_join_req_t *q = kmalloc(sizeof(*q));
    if (!q) return -ENOMEM;
    memset(q, 0, sizeof(*q));
    int err = -EINVAL;
    memcpy(q->bssid, mac, 6);
    if (genl_attr_u32(a, al, NL80211_ATTR_WIPHY_FREQ, &v) == 0) q->freq = (uint16_t)v;
    if ((p = genl_attr(a, al, NL80211_ATTR_SSID, &n))) {
        if (n > WIFI_SSID_MAX) goto out;
        memcpy(q->ssid, p, n);
        q->ssid_len = (uint8_t)n;
    }
    if (r->cmd == NL80211_CMD_AUTHENTICATE) {
        if (genl_attr_u32(a, al, NL80211_ATTR_AUTH_TYPE, &v) != 0) goto out;
        /* open system: also how WPA2 begins. SAE wants protected management
         * frames, which the core does not have; shared key was WEP's. */
        err = v == NL80211_AUTHTYPE_OPEN_SYSTEM ? wifi_auth(wif, q) : -EOPNOTSUPP;
        goto out;
    }
    if ((p = genl_attr(a, al, NL80211_ATTR_IE, &n))) {
        if (n > WIFI_ASSOC_IE_MAX) goto out;
        memcpy(q->ie, p, n);
        q->ie_len = n;
    }
    if (genl_attr_u32(a, al, NL80211_ATTR_USE_MFP, &v) == 0 && v == NL80211_MFP_REQUIRED) { err = -EOPNOTSUPP; goto out; }
    /* only ciphers the core has: never a network joined that cannot be used */
    if ((p = genl_attr(a, al, NL80211_ATTR_CIPHER_SUITES_PAIRWISE, &n))) {
        if (!n || n % 4) goto out;
        for (uint16_t i = 0; i < n; i += 4) {
            memcpy(&v, p + i, 4);
            if (v != WLAN_CIPHER_SUITE_CCMP) goto out;
        }
        q->privacy = 1;
    }
    if (genl_attr_u32(a, al, NL80211_ATTR_CIPHER_SUITE_GROUP, &v) == 0) {
        if (v != WLAN_CIPHER_SUITE_CCMP) goto out;
        q->privacy = 1;
    }
    uint8_t il;
    if (nl80211_flag(r, NL80211_ATTR_PRIVACY) || wifi_ie(q->ie, q->ie_len, 48, &il)) q->privacy = 1;
    q->control_port = (uint8_t)nl80211_flag(r, NL80211_ATTR_CONTROL_PORT);
    q->no_encrypt = (uint8_t)nl80211_flag(r, NL80211_ATTR_CONTROL_PORT_NO_ENCRYPT);
    if ((p = nl80211_fixed(a, al, NL80211_ATTR_PREV_BSSID, 6))) {
        q->reassoc = 1;
        memcpy(q->prev_bssid, p, 6);
    }
    err = wifi_assoc(wif, q);
out:
    kfree(q);
    return err;
}

/* ── keys ─────────────────────────────────────────────────────────────── */

/* the key a request describes: nested in ATTR_KEY, or (older programs) in
 * attributes of its own */
typedef struct { const uint8_t *data, *seq; uint16_t len, seq_len; int idx, def, uni, multi; uint32_t cipher; int type; } nl_key_t;

static int parse_key(const genl_req_t *r, nl_key_t *k)
{
    uint16_t n = 0, tn = 0;
    uint8_t idx;
    uint32_t v;
    memset(k, 0, sizeof(*k));
    k->idx = k->type = -1;
    const uint8_t *a = genl_attr(r->attrs, r->alen, NL80211_ATTR_KEY, &n), *t;
    if (a) {
        k->data = genl_attr(a, n, NL80211_KEY_DATA, &k->len);
        k->seq = genl_attr(a, n, NL80211_KEY_SEQ, &k->seq_len);
        if (get_u8(a, n, NL80211_KEY_IDX, &idx) == 0) k->idx = idx;
        genl_attr_u32(a, n, NL80211_KEY_CIPHER, &k->cipher);
        if (genl_attr_u32(a, n, NL80211_KEY_TYPE, &v) == 0) k->type = (int)v;
        k->def = genl_attr(a, n, NL80211_KEY_DEFAULT, NULL) != NULL;
        t = genl_attr(a, n, NL80211_KEY_DEFAULT_TYPES, &tn);
    } else {
        a = r->attrs;
        k->data = genl_attr(a, r->alen, NL80211_ATTR_KEY_DATA, &k->len);
        k->seq = genl_attr(a, r->alen, NL80211_ATTR_KEY_SEQ, &k->seq_len);
        if (get_u8(a, r->alen, NL80211_ATTR_KEY_IDX, &idx) == 0) k->idx = idx;
        genl_attr_u32(a, r->alen, NL80211_ATTR_KEY_CIPHER, &k->cipher);
        if (genl_attr_u32(a, r->alen, NL80211_ATTR_KEY_TYPE, &v) == 0) k->type = (int)v;
        k->def = nl80211_flag(r, NL80211_ATTR_KEY_DEFAULT);
        t = genl_attr(a, r->alen, NL80211_ATTR_KEY_DEFAULT_TYPES, &tn);
    }
    k->uni = k->multi = 1;
    if (t) {
        k->uni = genl_attr(t, tn, NL80211_KEY_DEFAULT_TYPE_UNICAST, NULL) != NULL;
        k->multi = genl_attr(t, tn, NL80211_KEY_DEFAULT_TYPE_MULTICAST, NULL) != NULL;
    }
    if (k->type > NL80211_KEYTYPE_PAIRWISE) return -EINVAL;
    return k->seq && k->seq_len > 16 ? -EINVAL : 0;
}

static int put_key(genl_req_t *r, const wifi_if_t *wif, const wifi_key_t *k, const uint8_t *mac)
{
    genl_msg_t m;
    uint8_t seq[6];
    uint64_t f = spin_lock_irq((spinlock_t *)&wif->lock);
    uint64_t pn = k->tx_pn;
    spin_unlock_irq((spinlock_t *)&wif->lock, f);
    for (int i = 0; i < 6; i++) seq[i] = (uint8_t)(pn >> (8 * i));
    if (genl_msg_init(&m, 128)) return -ENOMEM;
    genl_reply_begin(&m, r, &nl80211_family, NL80211_CMD_NEW_KEY);
    genl_put_u32(&m, NL80211_ATTR_IFINDEX, (uint32_t)net_ifindex(wif->dev));
    genl_put_u8(&m, NL80211_ATTR_KEY_IDX, k->idx);
    if (mac) genl_put(&m, NL80211_ATTR_MAC, mac, 6);
    genl_put(&m, NL80211_ATTR_KEY_SEQ, seq, 6);
    genl_put_u32(&m, NL80211_ATTR_KEY_CIPHER, k->cipher);
    genl_nest(&m, NL80211_ATTR_KEY);
    genl_put(&m, NL80211_KEY_SEQ, seq, 6);
    genl_put_u32(&m, NL80211_KEY_CIPHER, k->cipher);
    genl_nest_end(&m);
    int err = genl_reply(r, &m);
    genl_msg_free(&m);
    return err;
}

static int key_cmd(genl_req_t *r, wifi_if_t *wif)
{
    nl_key_t k;
    int err = parse_key(r, &k);
    if (err) return err;
    const uint8_t *mac = nl80211_fixed(r->attrs, r->alen, NL80211_ATTR_MAC, 6);
    int pairwise = k.type >= 0 ? k.type == NL80211_KEYTYPE_PAIRWISE : mac != NULL;
    if (pairwise && !mac) return -EINVAL;
    if (!pairwise) mac = NULL;
    if (k.idx < 0) {
        if (!pairwise) return -EINVAL;
        k.idx = 0;
    }
    switch (r->cmd) {
    case NL80211_CMD_NEW_KEY: {
        if (!k.data) return -EINVAL;
        wifi_key_req_t q = { .addr = mac, .idx = k.idx, .pairwise = pairwise, .cipher = k.cipher,
                             .tk = k.data, .tk_len = k.len };
        for (int i = 0; i < 6 && i < k.seq_len; i++) q.seq |= (uint64_t)k.seq[i] << (8 * i);
        return wifi_key_add(wif, &q);
    }
    case NL80211_CMD_DEL_KEY: return wifi_key_del(wif, mac, k.idx);
    case NL80211_CMD_SET_KEY: return k.def ? wifi_key_default(wif, k.idx, k.multi) : -EINVAL;
    default: {
        wifi_key_t *key = wifi_key_find(wif, mac, k.idx);
        return key ? put_key(r, wif, key, mac) : -ENOENT;
    }
    }
}

/* ── peers ────────────────────────────────────────────────────────────── */

static uint32_t flags_of(const wifi_sta_t *s)
{
    return (s->state >= WIFI_STA_AUTH ? 1u << NL80211_STA_FLAG_AUTHENTICATED : 0) |
           (s->state >= WIFI_STA_ASSOC ? 1u << NL80211_STA_FLAG_ASSOCIATED : 0) |
           (s->state >= WIFI_STA_AUTHORIZED ? 1u << NL80211_STA_FLAG_AUTHORIZED : 0) |
           (s->qos ? 1u << NL80211_STA_FLAG_WME : 0);
}

static void put_rate(genl_msg_t *m, uint16_t type, uint16_t rate)
{
    if (!rate) return;
    genl_nest(m, type);
    genl_put_u32(m, NL80211_RATE_INFO_BITRATE32, rate);
    genl_put_u16(m, NL80211_RATE_INFO_BITRATE, rate);
    genl_nest_end(m);
}

static void put_sta(genl_msg_t *m, const wifi_if_t *wif, const wifi_sta_t *s)
{
    uint64_t now = mono_ns();
    sta_flags_t fl = { 0, flags_of(s) };
    fl.mask = 1u << NL80211_STA_FLAG_AUTHENTICATED | 1u << NL80211_STA_FLAG_ASSOCIATED |
              1u << NL80211_STA_FLAG_AUTHORIZED | 1u << NL80211_STA_FLAG_WME | 1u << NL80211_STA_FLAG_MFP;
    genl_put(m, NL80211_ATTR_MAC, s->addr, 6);
    genl_put_u32(m, NL80211_ATTR_GENERATION, wif->phy->generation);
    genl_nest(m, NL80211_ATTR_STA_INFO);
    genl_put_u32(m, NL80211_STA_INFO_CONNECTED_TIME, (uint32_t)((now - s->since_ns) / 1000000000));
    genl_put_u32(m, NL80211_STA_INFO_INACTIVE_TIME, (uint32_t)((now - s->rx_ns) / 1000000));
    genl_put_u32(m, NL80211_STA_INFO_RX_BYTES, (uint32_t)s->rx_bytes);
    genl_put_u32(m, NL80211_STA_INFO_TX_BYTES, (uint32_t)s->tx_bytes);
    genl_put_u64(m, NL80211_STA_INFO_RX_BYTES64, s->rx_bytes);
    genl_put_u64(m, NL80211_STA_INFO_TX_BYTES64, s->tx_bytes);
    genl_put_u32(m, NL80211_STA_INFO_RX_PACKETS, (uint32_t)s->rx_packets);
    genl_put_u32(m, NL80211_STA_INFO_TX_PACKETS, (uint32_t)s->tx_packets);
    genl_put_u32(m, NL80211_STA_INFO_TX_FAILED, (uint32_t)s->tx_failed);
    genl_put_u64(m, NL80211_STA_INFO_RX_DROP_MISC, s->rx_dropped);
    if (s->signal_dbm) {
        genl_put_u8(m, NL80211_STA_INFO_SIGNAL, (uint8_t)(int8_t)s->signal_dbm);
        genl_put_u8(m, NL80211_STA_INFO_SIGNAL_AVG, (uint8_t)(int8_t)s->signal_dbm);
    }
    put_rate(m, NL80211_STA_INFO_TX_BITRATE, s->tx_rate);
    put_rate(m, NL80211_STA_INFO_RX_BITRATE, s->rx_rate);
    if (wif->conf.assoc) {
        genl_nest(m, NL80211_STA_INFO_BSS_PARAM);
        genl_put_u8(m, NL80211_STA_BSS_PARAM_DTIM_PERIOD, wif->conf.dtim);
        genl_put_u16(m, NL80211_STA_BSS_PARAM_BEACON_INTERVAL, wif->conf.beacon_int);
        genl_nest_end(m);
    }
    genl_put(m, NL80211_STA_INFO_STA_FLAGS, &fl, sizeof fl);
    genl_nest_end(m);
}

void nl80211_sta_event(wifi_if_t *wif, uint8_t cmd, const wifi_sta_t *sta)
{
    genl_msg_t m;
    if (event(&m, wif, cmd, 512)) return;
    put_sta(&m, wif, sta);
    event_mlme(&m, wif);
}

static int get_station(genl_req_t *r, wifi_if_t *wif)
{
    const uint8_t *mac = nl80211_fixed(r->attrs, r->alen, NL80211_ATTR_MAC, 6);
    if (!r->dump && !mac) return -EINVAL;
    int seen = 0, err = 0;
    for (wifi_sta_t *s = wif->stas; s && !err; s = s->next) {
        if ((!r->dump && !mac_eq(s->addr, mac)) || s->state < WIFI_STA_ASSOC) continue;
        genl_msg_t m;
        if (genl_msg_init(&m, 512)) return -ENOMEM;
        genl_reply_begin(&m, r, &nl80211_family, NL80211_CMD_NEW_STATION);
        genl_put_u32(&m, NL80211_ATTR_IFINDEX, (uint32_t)net_ifindex(wif->dev));
        put_sta(&m, wif, s);
        err = genl_reply(r, &m);
        genl_msg_free(&m);
        seen++;
    }
    return err ? err : seen || r->dump ? 0 : -ENOENT;
}

static int new_station(genl_req_t *r, wifi_if_t *wif, const uint8_t *mac, const sta_flags_t *fl)
{
    uint16_t aid = 0, n = 0, basic = 0;
    const uint8_t *rates = genl_attr(r->attrs, r->alen, NL80211_ATTR_STA_SUPPORTED_RATES, &n);
    wifi_sta_t *s;
    if (!wif->ap_on) return -ENETDOWN;
    if (get_u16(r->attrs, r->alen, NL80211_ATTR_STA_AID, &aid) || !aid || aid > 2007 || !rates) return -EINVAL;
    int err = wifi_sta_add(wif, mac, &s);
    if (err) return err;
    s->aid = aid;
    s->rates = wifi_rates_bits(rates, n, &basic);
    get_u16(r->attrs, r->alen, NL80211_ATTR_STA_LISTEN_INTERVAL, &s->listen);
    get_u16(r->attrs, r->alen, NL80211_ATTR_STA_CAPABILITY, &s->capab);
    s->qos = (fl->mask & fl->set & 1u << NL80211_STA_FLAG_WME) != 0;
    int to = fl->mask & fl->set & 1u << NL80211_STA_FLAG_AUTHORIZED ? WIFI_STA_AUTHORIZED : WIFI_STA_ASSOC;
    err = wifi_sta_move(wif, s, to);     /* hostapd adds it once it is associated */
    if (err) { wifi_sta_del(wif, s); return err; }
    nl80211_sta_event(wif, NL80211_CMD_NEW_STATION, s);
    return 0;
}

static int station_cmd(genl_req_t *r, wifi_if_t *wif)
{
    const uint8_t *mac = nl80211_fixed(r->attrs, r->alen, NL80211_ATTR_MAC, 6);
    int ap = wif->iftype == NL80211_IFTYPE_AP;
    if (r->cmd == NL80211_CMD_DEL_STATION) {
        if (!ap) return -EINVAL;
        if (!mac && nl80211_flag(r, NL80211_ATTR_MAC)) return -EINVAL;
        int seen = 0;
        for (wifi_sta_t *s = wif->stas, *next; s; s = next) {
            next = s->next;
            if (mac && !mac_eq(s->addr, mac)) continue;
            nl80211_sta_event(wif, NL80211_CMD_DEL_STATION, s);
            wifi_sta_del(wif, s);
            seen = 1;
        }
        return seen || !mac ? 0 : -ENOENT;
    }
    if (!mac) return -EINVAL;
    sta_flags_t fl = { 0, 0 };
    const uint8_t *p = nl80211_fixed(r->attrs, r->alen, NL80211_ATTR_STA_FLAGS2, sizeof fl);
    if (p) memcpy(&fl, p, sizeof fl);
    if (r->cmd == NL80211_CMD_NEW_STATION) return ap ? new_station(r, wif, mac, &fl) : -EOPNOTSUPP;
    wifi_sta_t *s = wifi_sta_find(wif, mac);
    if (!s || s->state < WIFI_STA_ASSOC) return -ENOENT;
    if (!(fl.mask & 1u << NL80211_STA_FLAG_AUTHORIZED)) return 0;
    int open = (fl.set & 1u << NL80211_STA_FLAG_AUTHORIZED) != 0;
    if (ap) return wifi_sta_move(wif, s, open ? WIFI_STA_AUTHORIZED : WIFI_STA_ASSOC);
    /* a station's port: not before the key, on a network that has one */
    if (open && wif->privacy && !s->key) return -ENOLINK;
    wifi_port_open(wif, open);
    return 0;
}

int nl80211_mlme_handle(genl_req_t *r, wifi_if_t *wif)
{
    switch (r->cmd) {
    case NL80211_CMD_AUTHENTICATE:
    case NL80211_CMD_ASSOCIATE:
    case NL80211_CMD_DEAUTHENTICATE:
    case NL80211_CMD_DISASSOCIATE:     return join_step(r, wif);
    case NL80211_CMD_NEW_KEY:
    case NL80211_CMD_DEL_KEY:
    case NL80211_CMD_SET_KEY:
    case NL80211_CMD_GET_KEY:          return key_cmd(r, wif);
    case NL80211_CMD_GET_STATION:      return get_station(r, wif);
    case NL80211_CMD_NEW_STATION:
    case NL80211_CMD_SET_STATION:
    case NL80211_CMD_DEL_STATION:      return station_cmd(r, wif);
    case NL80211_CMD_SET_BSS:          /* protection, slot, preamble: hints for a rate choice the core leaves to drivers */
        return wif->iftype == NL80211_IFTYPE_AP ? 0 : -EOPNOTSUPP;
    case NL80211_CMD_REGISTER_FRAME:
    case NL80211_CMD_REGISTER_BEACONS:
    case NL80211_CMD_UNEXPECTED_FRAME: return register_frame(r, wif);
    case NL80211_CMD_FRAME:            return send_frame(r, wif);
    case NL80211_CMD_PROBE_CLIENT:     return probe_client(r, wif);
    }
    return -EOPNOTSUPP;
}
