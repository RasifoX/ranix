/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ── the Wi-Fi core ─────────────────────────────────────────────────────
 * Radios (wiphys) and their interfaces. A driver registers a wiphy_t; the core
 * gives it a phy index and name (phy0, phy1, ...) and makes its network
 * interface, an Ethernet-framed netdev named wlanN that carries the wifi_if_t
 * the rest of the kernel recognises a Wi-Fi interface by (sysfs DEVTYPE=wlan
 * and phy80211, nl80211). The design follows the split FreeBSD's net80211
 * makes between a driver and the 802.11 layer (ieee80211_ifattach: the driver
 * hands over a description and a transmit routine, the layer owns the state);
 * the names userspace sees are Linux's, because that is the ABI.
 *
 * What the interface can do so far: be found and described, scan, and as an
 * access point beacon (steps 1 and 2 of docs/WIFI.md; wifi_scan.c). A station
 * has no carrier until it joins a network (step 3), so nothing runs DHCP on
 * it, and every frame the stack sends is dropped until then.
 * ───────────────────────────────────────────────────────────────────────── */

#include <kernel/net/wifi.h>
#include <kernel/net/net.h>
#include <kernel/kprintf.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>
#include <kernel/errno.h>
#include <uapi/nl80211.h>

#define WIPHY_MAX 8

static wiphy_t *phys[WIPHY_MAX];
static int nphys;
static spinlock_t phys_lock = SPINLOCK_INIT;

typedef struct { netdev_t nd; wifi_if_t wif; } wifi_netdev_t;

int wiphy_count(void) { return nphys; }

wiphy_t *wiphy_get(int idx)
{
    return idx >= 0 && idx < nphys ? phys[idx] : NULL;
}

wifi_if_t *wifi_if_of(const netdev_t *d)
{
    return d ? d->wif : NULL;
}

wifi_if_t *wifi_if_by_wdev(uint64_t wdev_id)
{
    for (int i = 0; i < nphys; i++)
        if (phys[i]->wif && phys[i]->wif->wdev_id == wdev_id) return phys[i]->wif;
    return NULL;
}

int wifi_freq_band(uint16_t freq)
{
    return freq >= 4900 ? NL80211_BAND_5GHZ : NL80211_BAND_2GHZ;
}

/* the stack's frames: no network joined yet, so none can leave */
static int wifi_dev_tx(netdev_t *d, skb_t *skb)
{
    (void)d;
    skb_free(skb);
    return -ENETDOWN;
}

static void wifi_dev_poll(netdev_t *d) { (void)d; }   /* frames come in through wifi_rx */

/* carrier: an access point that beacons; a station joined to a network
 * (not yet: step 3) */
static int wifi_dev_link(netdev_t *d)
{
    wifi_if_t *wif = d->wif;
    return wif && wif->ap_on;
}

/* root set the interface up or down: the radio with it */
static void wifi_dev_admin(netdev_t *d, int up)
{
    wifi_if_t *wif = d->wif;
    if (!wif) return;
    if (up && wif->phy->ops->start) wif->phy->ops->start(wif->phy);
    if (!up) {
        wifi_scan_abort(wif);
        wifi_ap_stop(wif);
        if (wif->phy->ops->stop) wif->phy->ops->stop(wif->phy);
    }
}

/* the first wlanN no device has */
static void wifi_pick_name(char *out)
{
    for (int n = 0; n < 100; n++) {
        char nm[8] = "wlan";
        int k = 4;
        if (n >= 10) nm[k++] = (char)('0' + n / 10);
        nm[k++] = (char)('0' + n % 10);
        nm[k] = '\0';
        int used = 0;
        for (int i = 0; net_dev(i); i++)
            if (strcmp(net_dev(i)->name, nm) == 0) { used = 1; break; }
        if (!used) { memcpy(out, nm, (size_t)k + 1); return; }
    }
    memcpy(out, "wlan", 5);
}

int wiphy_register(wiphy_t *w)
{
    if (!w || !w->ops || !w->ops->tx || !w->nchans) return -EINVAL;
    wifi_netdev_t *wn = kmalloc(sizeof(*wn));
    if (!wn) return -ENOMEM;
    memset(wn, 0, sizeof(*wn));

    if (!nphys) nl80211_init();   /* the family is there once a radio is, as on Linux */
    uint64_t f = spin_lock_irq(&phys_lock);
    if (nphys >= WIPHY_MAX) { spin_unlock_irq(&phys_lock, f); kfree(wn); return -ENOSPC; }
    w->idx = nphys;
    phys[nphys++] = w;
    spin_unlock_irq(&phys_lock, f);

    memcpy(w->name, "phy", 3);
    int k = 3, v = w->idx;
    if (v >= 10) w->name[k++] = (char)('0' + v / 10);
    w->name[k++] = (char)('0' + v % 10);
    w->name[k] = '\0';
    w->generation = 1;

    wifi_if_t *wif = &wn->wif;
    wif->phy = w;
    wif->dev = &wn->nd;
    wif->iftype = NL80211_IFTYPE_STATION;
    wif->wdev_id = ((uint64_t)(uint32_t)w->idx << 32) | 1;
    wif->ps = NL80211_PS_DISABLED;
    wif->lock = (spinlock_t)SPINLOCK_INIT;
    w->wif = wif;

    netdev_t *d = &wn->nd;
    wifi_pick_name(d->name);
    memcpy(d->mac, w->addr, 6);
    d->tx = wifi_dev_tx;
    d->poll = wifi_dev_poll;
    d->link_check = wifi_dev_link;
    d->admin = wifi_dev_admin;
    d->priv = wif;
    d->wif = wif;
    d->rx_lock = (spinlock_t)SPINLOCK_INIT;
    w->bss_lock = (spinlock_t)SPINLOCK_INIT;
    wifi_core_start();
    net_register(d);
    if (w->ops->start) w->ops->start(w);   /* an interface is born up here */
    kprintf(KERN_INFO "wifi: %s (%s) is %s, %u channels\n", w->name,
            w->driver ? w->driver : "?", d->name, (unsigned)w->nchans);
    return 0;
}
