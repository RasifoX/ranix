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
 * ───────────────────────────────────────────────────────────────────────── */

#include <kernel/net/wifi.h>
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

/* the medium: every other started radio on the same channel hears it */
static int hwsim_tx(wiphy_t *w, const uint8_t *frame, uint32_t len)
{
    for (int i = 0; i < nradios; i++) {
        hwsim_t *o = radios[i];
        if (&o->w == w || !o->started || o->w.freq != w->freq) continue;
        wifi_rx(&o->w, frame, len, w->freq, HWSIM_SIGNAL);
    }
    return 0;
}

static int hwsim_set_channel(wiphy_t *w, uint16_t freq) { w->freq = freq; return 0; }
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
