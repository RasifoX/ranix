/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef _KERNEL_NET_WIFI_H
#define _KERNEL_NET_WIFI_H

/* The Wi-Fi core (kernel/net/wifi.c): one model every 802.11 radio plugs
 * into, and the nl80211 ABI on top of it (kernel/net/nl80211.c).
 *
 * A driver describes its radio as a wiphy (channels, interface types, its
 * operations) and registers it; the core makes the network interface (wlanN)
 * and owns everything above the air: the interface state, scanning, joining,
 * the data path. A driver only moves whole 802.11 frames and tunes the radio.
 * Nothing in the core or in nl80211 knows which driver is below.
 * Design and plan: docs/WIFI.md. */

#include <uapi/types.h>
#include <kernel/sync.h>

struct netdev;
struct net_namespace;
struct wiphy;

/* one channel the radio can use (802.11 channel facts, not regulatory rules) */
#define WIFI_CHAN_NO_IR    0x01   /* listen only: no probe requests, no beacons */
#define WIFI_CHAN_RADAR    0x02   /* DFS channel */
#define WIFI_CHAN_DISABLED 0x04
typedef struct {
    uint16_t freq;       /* MHz */
    uint8_t  flags;      /* WIFI_CHAN_* */
    uint8_t  max_dbm;    /* transmit power limit */
} wifi_chan_t;

/* What the core asks of a driver. Every call may sleep unless noted. */
typedef struct wiphy_ops {
    /* one whole 802.11 frame (header and body, no FCS) onto the air on the
     * current channel; the frame is the caller's again on return */
    int  (*tx)(struct wiphy *w, const uint8_t *frame, uint32_t len);
    int  (*set_channel)(struct wiphy *w, uint16_t freq);
    int  (*start)(struct wiphy *w);   /* the interface went up: radio on */
    void (*stop)(struct wiphy *w);    /* the interface went down: radio off */
} wiphy_ops_t;

typedef struct wiphy {
    int         idx;              /* phyN, set at registration */
    char        name[16];
    uint8_t     addr[6];          /* the radio's permanent address */
    const wifi_chan_t *chans;
    uint8_t     nchans;
    uint16_t    iftypes;          /* 1 << NL80211_IFTYPE_* the radio can take */
    const char *driver;           /* its driver's name, for sysfs and logs */
    const wiphy_ops_t *ops;
    void       *priv;             /* the driver's */
    uint16_t    freq;             /* the current channel, 0 until set */
    int         rfkill_soft;      /* blocked by software (/dev/rfkill) */
    int         rfkill_hard;      /* blocked by a switch the driver reports */
    struct wifi_if *wif;          /* its one interface (the core makes one per radio) */
    uint32_t    generation;       /* bumped when what GET_WIPHY says changes */
    struct wifi_bss *bss;         /* what scans heard, newest first (bss_lock) */
    int         nbss;
    uint32_t    bss_generation;   /* bumped when the table changes */
    spinlock_t  bss_lock;
} wiphy_t;

/* A network heard by a scan: the last beacon or probe response from it */
#define WIFI_SSID_MAX 32
typedef struct wifi_bss {
    uint8_t   bssid[6];
    uint16_t  freq;
    uint64_t  tsf;              /* the sender's timestamp field */
    uint16_t  beacon_int;       /* TU */
    uint16_t  capab;
    int       signal_mbm;       /* dBm * 100 */
    uint64_t  seen_ns;          /* CLOCK_MONOTONIC (CLOCK_BOOTTIME here) */
    uint8_t  *ies;              /* the elements of the last frame */
    uint16_t  ies_len;
    uint8_t   from_beacon;      /* the last frame was a beacon, not a probe response */
    struct wifi_bss *next;
} wifi_bss_t;

/* what to scan: no frequencies = every usable channel, no SSIDs = passive */
#define WIFI_SCAN_SSIDS  4
#define WIFI_SCAN_IE_MAX 256
#define WIFI_SCAN_FREQS  64
typedef struct {
    uint16_t freqs[WIFI_SCAN_FREQS];
    uint8_t  nfreqs;
    uint8_t  ssid[WIFI_SCAN_SSIDS][WIFI_SSID_MAX];
    uint8_t  ssid_len[WIFI_SCAN_SSIDS];
    uint8_t  nssids;
    uint8_t  ie[WIFI_SCAN_IE_MAX];  /* added to every probe request */
    uint16_t ie_len;
    uint32_t flags;                 /* NL80211_SCAN_FLAG_* (FLUSH honoured) */
} wifi_scan_req_t;

/* an access point's beacon, as hostapd gives it (START_AP) */
#define WIFI_BEACON_MAX 1024
typedef struct {
    uint8_t  frame[WIFI_BEACON_MAX];   /* head (header, fixed fields, SSID..) then tail */
    uint16_t len;
    uint16_t interval;                 /* TU */
    uint16_t freq;
    uint8_t  ssid[WIFI_SSID_MAX];
    uint8_t  ssid_len;
} wifi_ap_conf_t;

/* An 802.11 interface: the core's state behind one netdev */
typedef struct wifi_if {
    wiphy_t        *phy;
    struct netdev  *dev;
    uint32_t        iftype;       /* NL80211_IFTYPE_* */
    uint64_t        wdev_id;      /* nl80211's wireless device id: phy << 32 | 1 */
    int             ps;           /* power save asked for (NL80211_PS_*) */
    spinlock_t      lock;
    /* scanning (one at a time) */
    wifi_scan_req_t *scan;        /* the scan running, NULL when none */
    int             scan_idx;     /* the next channel of scan->freqs */
    uint64_t        scan_dwell_end;
    uint16_t        scan_home;    /* the channel to return to */
    int             scan_abort;
    /* access point: beaconing while ap_on */
    int             ap_on;
    wifi_ap_conf_t  ap;
    uint64_t        ap_next_beacon;   /* ns */
    uint64_t        ap_start_ns;      /* TSF zero */
    uint16_t        seq;              /* 802.11 sequence number of the next frame sent */
} wifi_if_t;

/* Register a radio and make its interface ("wlanN", the first free N).
 * 0 or -errno. */
int       wiphy_register(wiphy_t *w);
int       wiphy_count(void);
wiphy_t  *wiphy_get(int idx);                 /* by phy index; NULL if none */
wifi_if_t *wifi_if_of(const struct netdev *d); /* NULL: not a Wi-Fi interface */
wifi_if_t *wifi_if_by_wdev(uint64_t wdev_id);

/* a received 802.11 frame from a driver, on freq, at signal dBm (any context
 * that may take a spinlock) */
void wifi_rx(wiphy_t *w, const uint8_t *frame, uint32_t len, uint16_t freq, int signal_dbm);

/* scanning: 0 or -EBUSY (a scan runs), -ENETDOWN (interface down),
 * -EINVAL (a frequency the radio lacks) */
int  wifi_scan_start(wifi_if_t *wif, const wifi_scan_req_t *req);
int  wifi_scan_abort(wifi_if_t *wif);
/* a copy of the BSS table (ies point into the same allocation): free with
 * kfree(*out); the count, or -ENOMEM */
int  wifi_bss_snapshot(wiphy_t *w, wifi_bss_t **out);
/* access point: 0, -EOPNOTSUPP (not an AP interface), -EINVAL */
int  wifi_ap_start(wifi_if_t *wif, const wifi_ap_conf_t *conf);
int  wifi_ap_stop(wifi_if_t *wif);
int  wifi_set_iftype(wifi_if_t *wif, uint32_t type);

/* the bands of a radio's channels, as nl80211 numbers them (2.4 GHz 0, 5 GHz 1) */
int wifi_freq_band(uint16_t freq);

/* wifi_scan.c: the core's thread (scans, beacons), started with the first radio */
void wifi_core_start(void);

/* nl80211.c */
void nl80211_init(void);
void nl80211_scan_event(wifi_if_t *wif, uint8_t cmd, const wifi_scan_req_t *req);

/* the virtual radios (wifi_hwsim.c): "mac80211_hwsim.radios=N" on the command line */
void wifi_hwsim_init(void);

#endif
