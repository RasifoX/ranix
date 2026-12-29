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
 * This file is the interface as the stack sees it: its registration, its carrier
 * (a station joined, an access point that beacons) and its port, which opens
 * for data when the supplicant says so. wifi_scan.c has the thread, scans and
 * beacons, wifi_mlme.c joining and the peers, wifi_key.c the keys, wifi_data.c
 * the frames of the stack.
 * ───────────────────────────────────────────────────────────────────────── */

#include "wifi_core.h"
#include <kernel/net/net.h>
#include <kernel/net/socket.h>
#include <kernel/kprintf.h>
#include <kernel/mm/heap.h>
#include <kernel/pci.h>
#include <kernel/lib/string.h>
#include <kernel/errno.h>
#include <kernel/vfs.h>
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

static void wifi_dev_poll(netdev_t *d) { (void)d; }   /* frames come in through wifi_rx */

static int wifi_dev_link(netdev_t *d)
{
    wifi_if_t *wif = d->wif;
    return wif && (wif->ap_on || wif->mlme == WIFI_JOINED);
}

/* The carrier follows the network at once, in any namespace: the stack's watcher
 * looks once a second and only at the first one. */
void wifi_carrier(wifi_if_t *wif, int up)
{
    netdev_t *d = wif->dev;
    if (!up) { d->port_closed = 1; d->oper_up = 0; }
    if (d->link_up == up) return;
    netdev_carrier(d, up);
}

/* The port opens: data may pass, and the routers on it are asked (IPv6) */
void wifi_port_open(wifi_if_t *wif, int open)
{
    netdev_t *d = wif->dev;
    if (wif->iftype == NL80211_IFTYPE_STATION && wif->mlme == WIFI_JOINED && wif->stas)
        wifi_sta_move(wif, wif->stas, open ? WIFI_STA_AUTHORIZED : WIFI_STA_ASSOC);
    if (open && d->port_closed) d->link_renew = 1;
    d->port_closed = !open;
}

/* root set the interface up or down: the radio with it */
static void wifi_dev_admin(netdev_t *d, int up)
{
    wifi_if_t *wif = d->wif;
    if (!wif) return;
    mutex_lock(&wif->phy->mtx);
    wifi_settle(wif);
    wifi_radio(wif, up);
    mutex_unlock(&wif->phy->mtx);
}

void wifi_moved(netdev_t *d)
{
    __atomic_store_n(&d->wif->moved, 1, __ATOMIC_RELEASE);
    wifi_kick();
}

/* A namespace that ends gives its radio back without the mutex, and root may set the
 * interface up again at once: whoever takes the mutex first ends what the radio did
 * there, its network, keys and port. */
void wifi_settle(wifi_if_t *wif)
{
    if (__atomic_exchange_n(&wif->moved, 0, __ATOMIC_ACQ_REL)) wifi_radio(wif, 0);
    if (!wif->dev->admin_down) wifi_radio(wif, 1);
}

void wifi_radio(wifi_if_t *wif, int on)
{
    wiphy_t *w = wif->phy;
    if (on == wif->radio_on) return;
    if (on) {
        if (w->ops->start) w->ops->start(w);
    } else {
        wifi_scan_stop_now(wif);
        wifi_ap_stop(wif);
        if (wif->mlme != WIFI_IDLE) {
            uint8_t a[6];
            memcpy(a, wif->conf.bssid, 6);
            wifi_deauth(wif, a, 3, 0, 0);
        }
        if (w->ops->stop) w->ops->stop(w);
    }
    wif->radio_on = (uint8_t)on;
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
        for_each_netdev(d, &init_net_ns) used |= !strcmp(d->name, nm);
        if (!used) { memcpy(out, nm, (size_t)k + 1); return; }
    }
    memcpy(out, "wlan", 5);
}

/* A sleep, for every driver the same: the network is left and the radio off; after it the
 * radio is on again and whoever manages the network joins. The mutex is held all the
 * while, and with it all who would use the radio. */
static int wifi_suspend(void *priv, int kind)
{
    wiphy_t *w = priv;
    (void)kind;
    mutex_lock(&w->mtx);
    w->asleep = 1;
    if (!w->pci || !w->pci->lost) wifi_radio(w->wif, 0);
    return 0;
}

static void wifi_resume(void *priv, int kind)
{
    wiphy_t *w = priv;
    (void)kind;
    int lost = w->pci && w->pci->lost;       /* it stays asleep, but nobody waits for it */
    if (!lost && !w->wif->dev->admin_down) wifi_radio(w->wif, 1);
    w->asleep = (uint8_t)lost;
    mutex_unlock(&w->mtx);
    wifi_kick();
}

int wiphy_register(wiphy_t *w)
{
    if (!w || !w->ops || !w->ops->tx || !w->ops->set_channel || !w->nchans) return -EINVAL;
    wifi_netdev_t *wn = kmalloc(sizeof(*wn));
    if (!wn) return -ENOMEM;
    memset(wn, 0, sizeof(*wn));
    wn->wif.tx_buf = kmalloc(WIFI_FRAME_MAX);
    if (!wn->wif.tx_buf) { kfree(wn); return -ENOMEM; }

    if (!nphys && aes128_ccm_selftest()) {
        kprintf(KERN_ERR "wifi: CCMP does not give the standard's test vector: no Wi-Fi\n");
        kfree(wn->wif.tx_buf);
        kfree(wn);
        return -EIO;
    }
    w->mtx = (mutex_t)MUTEX_INIT;
    w->bss_lock = w->rxq_lock = (spinlock_t)SPINLOCK_INIT;
    if (!nphys) nl80211_init();   /* the family is there once a radio is, as on Linux */
    uint64_t f = spin_lock_irq(&phys_lock);
    if (nphys >= WIPHY_MAX) { spin_unlock_irq(&phys_lock, f); kfree(wn->wif.tx_buf); kfree(wn); return -ENOSPC; }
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
    wif->lock = wif->txq_lock = (spinlock_t)SPINLOCK_INIT;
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
    d->port_closed = 1;
    d->rx_lock = (spinlock_t)SPINLOCK_INIT;
    wifi_core_start();
    net_register(d);
    netdev_set_flush(d, wifi_dev_flush);
    mutex_lock(&w->mtx);
    wifi_radio(wif, 1);   /* an interface is born up here */
    mutex_unlock(&w->mtx);
    w->pm = (pm_ops_t){ .name = w->driver ? w->driver : "wifi", .priv = w, .dev_suspend = wifi_suspend,
                        .dev_resume = wifi_resume, .pci = w->pci };
    pm_register(&w->pm);
    /* a driver whose firmware is on the disk comes when udev and NetworkManager run */
    sysfs_net_event(d, "add");
    netlink_link_notify(d);
    kprintf(KERN_INFO "wifi: %s (%s) is %s, %u channels\n", w->name,
            w->driver ? w->driver : "?", d->name, (unsigned)w->nchans);
    return 0;
}
