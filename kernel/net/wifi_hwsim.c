/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── virtual radios ─────────────────────────────────────────────────────
 * "mac80211_hwsim.radios=N" on the kernel command line (the name and the
 * parameter Linux's simulator answers to) makes N radios that share one
 * simulated medium in memory: a frame one sends reaches every other radio
 * that is tuned to the same channel. They are ordinary drivers of the Wi-Fi
 * core (kernel/net/wifi.c), so a machine with no Wi-Fi hardware, a VM or a
 * test, runs the whole stack: nl80211, scanning, joining, the data path.
 * Without the parameter there are none.
 *
 * A program can be the medium instead, through the generic netlink family
 * "MAC80211_HWSIM", as with Linux's simulator (its public interface,
 * mac80211_hwsim.h): after REGISTER every frame a radio sends goes to that socket
 * and nowhere else, and FRAME makes a radio hear any bytes at all. That is how
 * userspace/test_wifijoin.c is an access point of its own and sends broken frames.
 * ───────────────────────────────────────────────────────────────────────── */

#include "wifi_core.h"
#include <kernel/net/net.h>
#include <kernel/net/genetlink.h>
#include <kernel/net/socket.h>
#include <kernel/cmdline.h>
#include <kernel/kprintf.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>
#include <kernel/errno.h>
#include <uapi/nl80211.h>

#define HWSIM_MAX     4
#define HWSIM_SIGNAL  (-30)   /* dBm every frame arrives at: a radio in the same room */

/* 2.4 GHz channels 1-14 and the 5 GHz 20 MHz channels 36-165 (802.11-2020 annex E) */
static const wifi_chan_t hwsim_chans[] = {
    { 2412, 0, 20 }, { 2417, 0, 20 }, { 2422, 0, 20 }, { 2427, 0, 20 }, { 2432, 0, 20 },
    { 2437, 0, 20 }, { 2442, 0, 20 }, { 2447, 0, 20 }, { 2452, 0, 20 }, { 2457, 0, 20 },
    { 2462, 0, 20 }, { 2467, 0, 20 }, { 2472, 0, 20 }, { 2484, 0, 20 },
    { 5180, 0, 20 }, { 5200, 0, 20 }, { 5220, 0, 20 }, { 5240, 0, 20 }, { 5260, 0, 20 },
    { 5280, 0, 20 }, { 5300, 0, 20 }, { 5320, 0, 20 }, { 5500, 0, 20 }, { 5520, 0, 20 },
    { 5540, 0, 20 }, { 5560, 0, 20 }, { 5580, 0, 20 }, { 5600, 0, 20 }, { 5620, 0, 20 },
    { 5640, 0, 20 }, { 5660, 0, 20 }, { 5680, 0, 20 }, { 5700, 0, 20 }, { 5720, 0, 20 },
    { 5745, 0, 20 }, { 5765, 0, 20 }, { 5785, 0, 20 }, { 5805, 0, 20 }, { 5825, 0, 20 },
};

typedef struct { wiphy_t w; int started; } hwsim_t;
static hwsim_t *radios[HWSIM_MAX];
static int nradios;

/* the interface of Linux's simulator */
enum { HWSIM_CMD_REGISTER = 1, HWSIM_CMD_FRAME = 2 };
enum { HWSIM_ATTR_ADDR_RECEIVER = 1, HWSIM_ATTR_ADDR_TRANSMITTER = 2, HWSIM_ATTR_FRAME = 3, HWSIM_ATTR_FLAGS = 4,
       HWSIM_ATTR_SIGNAL = 6, HWSIM_ATTR_COOKIE = 8, HWSIM_ATTR_FREQ = 19 };
static uint32_t medium_port;                 /* the program that is the medium, 0: none */
static struct net_namespace *medium_ns;      /* compared and looked up, never held: init's */
static int hwsim_genl(genl_req_t *r);
static const genl_op_t hwsim_genl_ops[] = {
    { HWSIM_CMD_REGISTER, GENL_CMD_CAP_DO | GENL_ADMIN_PERM },
    { HWSIM_CMD_FRAME,    GENL_CMD_CAP_DO | GENL_ADMIN_PERM },
};
static void hwsim_gone(const net_namespace_t *ns, uint32_t port)
{
    if (ns == medium_ns && port == medium_port) medium_port = 0;
}

static genl_family_t hwsim_family = {
    .name = "MAC80211_HWSIM", .version = 1, .maxattr = 30,
    .ops = hwsim_genl_ops, .nops = 2, .handle = hwsim_genl, .gone = hwsim_gone,
};

/* to the program: 0, or -errno and there is none any more */
static int medium_send(wiphy_t *w, const uint8_t *frame, uint32_t len, uint32_t port)
{
    genl_msg_t m;
    if (genl_msg_init(&m, len + 128)) return 0;
    genl_event_begin(&m, &hwsim_family, HWSIM_CMD_FRAME);
    genl_put(&m, HWSIM_ATTR_ADDR_TRANSMITTER, w->addr, 6);
    genl_put(&m, HWSIM_ATTR_FRAME, frame, len);
    genl_put_u32(&m, HWSIM_ATTR_FLAGS, 0);
    genl_put_u32(&m, HWSIM_ATTR_FREQ, w->freq);
    int err = genl_unicast(medium_ns, port, &m);
    genl_msg_free(&m);
    return err;
}

/* the medium: every other started radio on the same channel hears it. It is
 * acknowledged if the one it is for does. */
static int hwsim_tx(wiphy_t *w, const uint8_t *frame, uint32_t len, const wifi_tx_t *t)
{
    static const wifi_rx_t heard = { .signal_dbm = HWSIM_SIGNAL, .rate = 540 };
    uint32_t port = medium_port;
    int acked = 0;
    if (port) {
        acked = 1;
        if (medium_send(w, frame, len, port) == -ECONNREFUSED) { medium_port = port = 0; acked = 0; }   /* it ended */
    }
    for (int i = 0; i < nradios && !port; i++) {
        hwsim_t *o = radios[i];
        if (&o->w == w || !o->started || o->w.freq != w->freq) continue;
        if (o->w.wif && mac_eq(frame + 4, o->w.wif->dev->mac)) acked = 1;
        wifi_rx_t rx = heard;
        rx.freq = w->freq;
        wifi_rx(&o->w, frame, len, &rx);
    }
    if (t->flags & WIFI_TX_STATUS) wifi_tx_status(w, t->token, acked);
    return 0;
}

static int hwsim_genl(genl_req_t *r)
{
    if (r->s->net_ns != &init_net_ns) return -EPERM;
    if (r->cmd == HWSIM_CMD_REGISTER) {
        if (medium_port && medium_port != r->s->nl_pid) return -EBUSY;
        medium_ns = r->s->net_ns;
        medium_port = r->s->nl_pid;
        return 0;
    }
    uint16_t al = 0, fl = 0;
    uint32_t dbm = (uint32_t)HWSIM_SIGNAL, freq;
    const uint8_t *a = genl_attr(r->attrs, r->alen, HWSIM_ATTR_ADDR_RECEIVER, &al);
    const uint8_t *f = genl_attr(r->attrs, r->alen, HWSIM_ATTR_FRAME, &fl);
    if (!a || al != 6 || !f || r->s->nl_pid != medium_port) return -EINVAL;
    genl_attr_u32(r->attrs, r->alen, HWSIM_ATTR_SIGNAL, &dbm);
    for (int i = 0; i < nradios; i++) {
        hwsim_t *o = radios[i];
        if (!mac_eq(o->w.addr, a)) continue;
        if (!o->started) return -ENETDOWN;
        freq = o->w.freq;
        genl_attr_u32(r->attrs, r->alen, HWSIM_ATTR_FREQ, &freq);
        wifi_rx_t rx = { .freq = (uint16_t)freq, .signal_dbm = (int16_t)dbm };
        wifi_rx(&o->w, f, fl, &rx);
        return 0;
    }
    return -ENODEV;
}

static int hwsim_set_channel(wiphy_t *w, uint16_t freq) { (void)w; (void)freq; return 0; }
static int hwsim_start(wiphy_t *w) { ((hwsim_t *)w->priv)->started = 1; return 0; }
static void hwsim_stop(wiphy_t *w) { ((hwsim_t *)w->priv)->started = 0; }

static const wiphy_ops_t hwsim_ops = {
    .tx = hwsim_tx, .set_channel = hwsim_set_channel, .start = hwsim_start, .stop = hwsim_stop,
};

void wifi_hwsim_init(void)
{
    char v[8];
    if (!cmdline_get("mac80211_hwsim.radios", v, sizeof v)) return;
    int n = 0;
    for (const char *c = v; *c >= '0' && *c <= '9'; c++) n = n * 10 + (*c - '0');
    if (n > HWSIM_MAX) n = HWSIM_MAX;
    if (n) genl_register(&hwsim_family);
    for (int i = 0; i < n; i++) {
        hwsim_t *h = kmalloc(sizeof(*h));
        if (!h) return;
        memset(h, 0, sizeof(*h));
        const uint8_t mac[6] = { 0x02, 0, 0, 0, (uint8_t)i, 0 };   /* locally administered */
        memcpy(h->w.addr, mac, 6);
        h->w.chans = hwsim_chans;
        h->w.nchans = (uint8_t)(sizeof hwsim_chans / sizeof hwsim_chans[0]);
        h->w.iftypes = 1u << NL80211_IFTYPE_STATION | 1u << NL80211_IFTYPE_AP;
        h->w.driver = "mac80211_hwsim";
        h->w.ops = &hwsim_ops;
        h->w.priv = h;
        h->w.freq = hwsim_chans[0].freq;
        radios[nradios++] = h;
        if (wiphy_register(&h->w)) { nradios--; kfree(h); return; }
    }
}
