/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef _KERNEL_NET_WIFI_H
#define _KERNEL_NET_WIFI_H

/* The Wi-Fi core (kernel/net/wifi*.c): one model every 802.11 radio plugs
 * into, and the nl80211 ABI on top of it (kernel/net/nl80211*.c).
 *
 * A driver describes its radio as a wiphy (channels, interface types, its
 * operations) and registers it; the core makes the network interface (wlanN)
 * and owns everything above the air: the interface state, scanning, joining,
 * keys, the data path. A driver moves whole 802.11 frames and tunes the radio;
 * what its firmware does itself (scans, a station table, CCMP) it says by the
 * optional operations. Nothing in the core or in nl80211 knows which driver is
 * below. Design, and what a driver gives and gets: docs/WIFI.md. */

#include <uapi/types.h>
#include <kernel/sleep.h>
#include <kernel/sync.h>

struct netdev;
struct net_namespace;
struct skb;
struct wiphy;
struct wifi_if;

/* one channel the radio can use (802.11 channel facts, not regulatory rules) */
#define WIFI_CHAN_NO_IR    0x01   /* listen only: no probe requests, no beacons */
#define WIFI_CHAN_RADAR    0x02   /* DFS channel */
#define WIFI_CHAN_DISABLED 0x04
typedef struct {
    uint16_t freq;       /* MHz */
    uint8_t  flags;      /* WIFI_CHAN_* */
    uint8_t  max_dbm;    /* transmit power limit */
} wifi_chan_t;

#define WIFI_SSID_MAX   32
#define WIFI_FRAME_MAX  2352   /* the longest frame the core sends: header, CCMP, 2304 of body */
#define WIFI_RX_MAX     11500  /* the longest one it takes (a VHT MPDU is 11454) */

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

/* ── keys ─────────────────────────────────────────────────────────────── */

#define WIFI_NTID     17          /* replay counters: TIDs 0-15, and 16 for frames without QoS */
#define WIFI_TID_NONE 16
#define WIFI_TK_LEN   16          /* CCMP-128, the one cipher the core has */

/* key->hw, the driver's answer in set_key: who does what when it encrypts */
#define WIFI_KEY_HW_TX      0x01  /* the hardware encrypts what is sent with this key */
#define WIFI_KEY_HW_TX_HDR  0x02  /* ... and makes the CCMP header and the packet number itself:
                                   * the frame has none. Without it the core has put the 8 bytes
                                   * in, with the packet number it counts */
#define WIFI_KEY_HW_RX      0x04  /* the hardware decrypts (wifi_rx says so frame by frame) */

typedef struct wifi_key {
    volatile int32_t refs;
    uint8_t   idx;                /* 0-3: the key ID on the air */
    uint8_t   pairwise;
    uint8_t   hw;                 /* WIFI_KEY_HW_* */
    uint8_t   dead;               /* no frame may be sent with it any more */
    uint32_t  cipher;             /* WLAN_CIPHER_SUITE_CCMP */
    uint8_t   tk[WIFI_TK_LEN];
    uint64_t  tx_pn;              /* the last packet number sent. With HW_TX_HDR: where the
                                   * hardware starts (set_key on), and where it stopped
                                   * (the driver stores it in set_key off) */
    uint64_t  rx_pn[WIFI_NTID];   /* the last one taken, per TID */
    void     *drv;                /* the driver's */
    uint16_t  rk[88];             /* the core's: the expanded AES key (wifi_aes.c) */
} wifi_key_t;

/* ── stations ─────────────────────────────────────────────────────────── */

/* A peer: for a station its access point, for an access point each client.
 * It moves one state at a time, up and down. */
enum wifi_sta_state {
    WIFI_STA_NONE,         /* known, no frame exchanged */
    WIFI_STA_AUTH,         /* authentication under way or done: management frames pass */
    WIFI_STA_ASSOC,        /* associated: aid, rates and qos are known; EAPOL passes */
    WIFI_STA_AUTHORIZED,   /* the port is open: data passes */
};

typedef struct {
    uint32_t sn;                  /* sequence number << 4 (WIFI_FRAG_NONE: free) */
    uint8_t  tid, next;           /* the next fragment number */
    uint64_t pn;                  /* of the last fragment */
    struct wifi_key *key;         /* what the first was decrypted with (compared, not used) */
    uint64_t t0;
    struct skb *skb;
} wifi_frag_t;
#define WIFI_FRAGS 4

typedef struct wifi_sta {
    struct wifi_sta *next;
    volatile int32_t refs;
    uint8_t   addr[6];
    uint16_t  aid;
    uint8_t   state;              /* enum wifi_sta_state */
    uint8_t   qos;                /* data to it is QoS data */
    uint16_t  rates;              /* bit n: the n-th of 1 2 5.5 11 6 9 12 18 24 36 48 54 Mb/s, both sides have it */
    uint16_t  capab, listen;
    void     *drv;                /* the driver's */
    wifi_key_t *key;              /* the pairwise key */
    /* the core's own */
    uint16_t  tx_seq[WIFI_NTID];
    uint16_t  rx_last[WIFI_NTID]; /* sequence control of the last frame, for duplicates */
    uint8_t   rx_seen[WIFI_NTID];
    wifi_frag_t frag[WIFI_FRAGS];
    uint64_t  since_ns, rx_ns;    /* associated; last heard */
    uint64_t  rx_packets, rx_bytes, tx_packets, tx_bytes, tx_failed, rx_dropped;
    int       signal_dbm;
    uint16_t  tx_rate, rx_rate;   /* 100 kb/s; a driver may keep tx_rate up to date */
} wifi_sta_t;

/* ── what the core asks of a driver ───────────────────────────────────── */

/* The network a station joins, as the driver's firmware wants to know it */
typedef struct {
    uint8_t  bssid[6];
    uint16_t freq;
    uint16_t beacon_int;          /* TU */
    uint8_t  dtim;                /* beacons per DTIM, 0: not heard yet */
    uint8_t  assoc;               /* associated: aid is valid */
    uint16_t aid;
    uint16_t capab;               /* the capability field of its beacon */
    uint16_t rates, basic_rates;  /* bits as in wifi_sta_t.rates */
    uint8_t  qos;
    struct { uint8_t acm, aifsn, cwmin, cwmax; uint16_t txop; } edca[4];  /* BE BK VI VO; cw as exponents, txop in 32 us */
    uint64_t tsf;                 /* a beacon's timestamp ... */
    uint64_t tsf_ns;              /* ... and mono_ns() when it was heard */
    uint8_t  ssid[WIFI_SSID_MAX], ssid_len;
} wifi_bss_conf_t;

/* what goes with a frame to send */
#define WIFI_TX_MGMT    0x01      /* a management frame: lowest basic rate */
#define WIFI_TX_STATUS  0x02      /* call wifi_tx_status(w, token, acked) once the outcome is known */
#define WIFI_TX_EAPOL   0x04      /* part of a key handshake: a robust rate, never dropped for others */
#define WIFI_TX_NOACK   0x08      /* to a group: nobody acknowledges */
typedef struct {
    wifi_sta_t *sta;              /* who it goes to; NULL: a group, or nobody in the table */
    wifi_key_t *key;              /* not NULL: the hardware encrypts with this key (WIFI_KEY_HW_TX) */
    uint8_t  tid;                 /* 0-7, WIFI_TID_NONE without QoS */
    uint8_t  flags;               /* WIFI_TX_* */
    uint32_t token;               /* for wifi_tx_status */
} wifi_tx_t;

/* what a driver says about a received frame */
#define WIFI_RX_DECRYPTED   0x01  /* the hardware decrypted it and its MIC was right */
#define WIFI_RX_NO_CCMP_HDR 0x02  /* ... and took the CCMP header out: pn and keyid below are it */
#define WIFI_RX_NO_MIC      0x04  /* ... and took the 8 bytes of MIC off the end */
#define WIFI_RX_BAD_MIC     0x08  /* the hardware tried, and the MIC was wrong: dropped */
typedef struct {
    uint16_t freq;                /* MHz it was heard on */
    int16_t  signal_dbm;
    uint16_t rate;                /* 100 kb/s, 0: unknown */
    uint8_t  flags;               /* WIFI_RX_* */
    uint8_t  keyid;
    uint64_t pn;
} wifi_rx_t;

/* Context: every operation but tx is called from a task that holds the radio's
 * mutex (w->mtx), one at a time, and may sleep and wait for the firmware. The
 * answer must then come from the driver's own interrupt or thread: the core's
 * thread may be the one that waits. tx may be called at the same time as any of
 * them and as itself, from a task with interrupts on; it must not sleep. */
typedef struct wiphy_ops {
    /* one whole 802.11 frame (header and body, no FCS) onto the air; the frame
     * is the core's again on return. 0, or -errno: it did not go */
    int  (*tx)(struct wiphy *w, const uint8_t *frame, uint32_t len, const wifi_tx_t *t);
    int  (*set_channel)(struct wiphy *w, uint16_t freq);
    int  (*start)(struct wiphy *w);   /* the interface went up: radio on */
    void (*stop)(struct wiphy *w);    /* the interface went down: radio off */

    /* ── all below may be NULL ── */

    /* The firmware scans: start (0 or -errno). What it hears comes through
     * wifi_rx, the end through wifi_scan_done, also after scan_abort. NULL: the
     * core scans, channel by channel, with set_channel and tx. */
    int  (*scan)(struct wiphy *w, const wifi_scan_req_t *req);
    void (*scan_abort)(struct wiphy *w);

    /* A station is about to join this network: tune to it, set up what the
     * firmware wants (its context, its channel), and stay on that channel for
     * about ms milliseconds although nothing is associated yet. Called before
     * the first frame, and again for each later try. NULL: set_channel. */
    int  (*join)(struct wiphy *w, const wifi_bss_conf_t *b, uint32_t ms);
    /* something of it changed (assoc, aid, qos, edca, dtim) */
    void (*bss_changed)(struct wiphy *w, const wifi_bss_conf_t *b);
    void (*leave)(struct wiphy *w);   /* the network is left: undo join */

    /* sta goes from state from to the next one up or down. Up it may refuse
     * (-errno); down it may not. NONE to AUTH: into the firmware's table; back
     * to NONE: out of it, with nothing of it left in the send queues. */
    int  (*sta_state)(struct wiphy *w, wifi_sta_t *sta, int from, int to);

    /* A key comes (on) or goes. sta: whose; NULL: the access point's own group
     * key. For a station's group key sta is its access point. Coming: set
     * key->hw to what the hardware will do and return 0, or -errno and the core
     * does all of it in software. Going: the hardware forgets it at once. */
    int  (*set_key)(struct wiphy *w, wifi_sta_t *sta, wifi_key_t *key, int on);
} wiphy_ops_t;

#define WIFI_HW_WATCHES_BSS 0x01  /* the firmware misses the beacons for us: wifi_conn_lost tells */

/* a frame whose outcome userspace asked for (FRAME, PROBE_CLIENT) */
typedef struct wifi_txst {
    struct wifi_txst *next;
    uint32_t token;               /* the cookie userspace knows it by */
    uint8_t  done, acked, probe;
    uint16_t len;
    uint64_t end_ns;              /* no word by then: not acknowledged */
    uint8_t  frame[];
} wifi_txst_t;

typedef struct wiphy {
    /* the driver's description */
    uint8_t     addr[6];          /* the radio's permanent address */
    const wifi_chan_t *chans;
    uint8_t     nchans;
    uint16_t    iftypes;          /* 1 << NL80211_IFTYPE_* the radio can take */
    uint32_t    hw_flags;         /* WIFI_HW_* */
    const char *driver;           /* its driver's name, for sysfs and logs */
    const wiphy_ops_t *ops;
    void       *priv;             /* the driver's */
    struct pci_sleep_dev *pci;    /* its card, to go to D3 in a sleep; NULL: only its radio goes off */
    /* the core's */
    pm_ops_t    pm;
    volatile int asleep;          /* in a sleep: its mutex is taken from the start to the end */
    int         idx;              /* phyN, set at registration */
    char        name[16];
    uint16_t    freq;             /* the current channel, 0 until set */
    int         rfkill_soft;      /* blocked by software (/dev/rfkill) */
    int         rfkill_hard;      /* blocked by a switch the driver reports */
    struct wifi_if *wif;          /* its one interface (the core makes one per radio) */
    uint32_t    generation;       /* bumped when what GET_WIPHY says changes */
    mutex_t     mtx;              /* the state of the radio and its interface */
    struct wifi_bss *bss;         /* what scans heard, newest first (bss_lock) */
    int         nbss;
    uint32_t    bss_generation;   /* bumped when the table changes */
    spinlock_t  bss_lock;
    struct wifi_key_past *past;   /* keys used before, by a hash: their packet numbers (wifi_key.c) */
    spinlock_t  rxq_lock;         /* frames from the driver, for the core's thread */
    struct skb *rxq_head, *rxq_tail;
    int         rxq_len;
    wifi_txst_t *txst;            /* (rxq_lock) */
    uint32_t    tx_token;
    volatile int tx_stopped;      /* wifi_tx_stop */
    volatile int conn_lost, scan_ended;   /* from the driver, for the core's thread */
} wiphy_t;

/* A network heard by a scan: the last beacon or probe response from it */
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

/* an access point's beacon, as hostapd gives it (START_AP) */
#define WIFI_BEACON_MAX 1024
typedef struct {
    uint8_t  frame[WIFI_BEACON_MAX];   /* head (header, fixed fields, SSID..) then tail */
    uint16_t len;
    uint16_t head_len;                 /* where the TIM goes, 0: no TIM */
    uint16_t interval;                 /* TU */
    uint16_t freq;
    uint8_t  dtim;
    uint8_t  privacy;                  /* data only with keys */
    uint8_t  ssid[WIFI_SSID_MAX];
    uint8_t  ssid_len;
} wifi_ap_conf_t;

/* joining: what AUTHENTICATE and ASSOCIATE ask for */
#define WIFI_ASSOC_IE_MAX 512
typedef struct {
    uint8_t  bssid[6];
    uint16_t freq;                /* 0: where the scan found it */
    uint8_t  ssid[WIFI_SSID_MAX], ssid_len;
    uint8_t  privacy;             /* ASSOCIATE: the data must be encrypted */
    uint8_t  control_port;        /* ASSOCIATE: userspace opens the port (SET_STATION) */
    uint8_t  no_encrypt;          /* ... and EAPOL is never encrypted */
    uint8_t  prev_bssid[6], reassoc;
    uint8_t  ie[WIFI_ASSOC_IE_MAX];   /* the supplicant's own elements (RSN) */
    uint16_t ie_len;
} wifi_join_req_t;

enum wifi_mlme { WIFI_IDLE, WIFI_AUTHING, WIFI_AUTHED, WIFI_ASSOCING, WIFI_JOINED };

/* An 802.11 interface: the core's state behind one netdev. phy->mtx guards it;
 * lock what the send path reads too (sta, keys, port). */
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
    volatile uint32_t tx_hold;    /* WIFI_HOLD_*: data waits in the queue */
    /* access point: beaconing while ap_on */
    int             ap_on;
    int             moved;        /* net_move took it away: what the radio did there ends (wifi_settle) */
    uint8_t         radio_on;     /* the driver was told to start (wifi_radio) */
    wifi_ap_conf_t  ap;
    uint64_t        ap_next_beacon;   /* ns */
    uint64_t        ap_start_ns;      /* TSF zero */
    uint8_t         ap_dtim;          /* beacons to the next DTIM */
    uint16_t        seq;              /* 802.11 sequence number of the next frame sent */
    /* peers */
    wifi_sta_t     *stas;             /* a station: its access point alone */
    int             nstas;
    wifi_key_t     *gkey[4];          /* group keys by key ID */
    uint8_t         gtx;              /* the one an access point sends with */
    /* a station's network */
    enum wifi_mlme  mlme;
    wifi_bss_conf_t conf;
    wifi_join_req_t *join;            /* the request under way */
    int             tries;
    uint64_t        mlme_end;         /* when this try is over */
    uint64_t        beacon_ns;        /* the network was last heard */
    uint8_t         privacy;          /* no data without a key */
    uint8_t         no_encrypt;       /* EAPOL stays in clear */
    uint8_t        *req_ie;           /* the elements of the association request sent */
    uint16_t        req_ie_len;
    /* sending: 802.3 frames from the stack, taken in order by one sender */
    spinlock_t      txq_lock;
    struct skb     *txq_head, *txq_tail;
    int             txq_len;
    volatile int    tx_busy;
    uint8_t        *tx_buf;           /* the sender's: WIFI_FRAME_MAX bytes */
} wifi_if_t;

/* ── a driver calls ───────────────────────────────────────────────────── */

/* Register a radio and make its interface ("wlanN", the first free N).
 * 0 or -errno. */
int       wiphy_register(wiphy_t *w);
/* A received 802.11 frame, without FCS. Any context that may take a spinlock,
 * an interrupt too: the frame is copied and looked at by the core's thread. */
void wifi_rx(wiphy_t *w, const uint8_t *frame, uint32_t len, const wifi_rx_t *rx);
/* The outcome of a frame sent with WIFI_TX_STATUS. Any context. */
void wifi_tx_status(wiphy_t *w, uint32_t token, int acked);
/* The send ring is (nearly) full: no more data frames; and there is room again. Any context. */
void wifi_tx_stop(wiphy_t *w);
void wifi_tx_wake(wiphy_t *w);
/* The firmware's scan is over. Any context. */
void wifi_scan_done(wiphy_t *w, int aborted);
/* The access point is gone (its beacons, or the firmware's word). Any context. */
void wifi_conn_lost(wiphy_t *w);

/* ── the rest of the kernel ───────────────────────────────────────────── */

int       wiphy_count(void);
wiphy_t  *wiphy_get(int idx);                 /* by phy index; NULL if none */
wifi_if_t *wifi_if_of(const struct netdev *d); /* NULL: not a Wi-Fi interface */
wifi_if_t *wifi_if_by_wdev(uint64_t wdev_id);

/* scanning: 0 or -EBUSY (a scan runs), -ENETDOWN (interface down),
 * -EINVAL (a frequency the radio lacks) */
int  wifi_scan_start(wifi_if_t *wif, const wifi_scan_req_t *req);
int  wifi_scan_abort(wifi_if_t *wif);
/* a copy of the BSS table (ies point into the same allocation): free with
 * kfree(*out); the count, or -ENOMEM */
int  wifi_bss_snapshot(wiphy_t *w, wifi_bss_t **out);
/* access point: 0, -EOPNOTSUPP (not an AP interface), -EINVAL */
int  wifi_ap_start(wifi_if_t *wif, const wifi_ap_conf_t *conf);
int  wifi_ap_update(wifi_if_t *wif, const wifi_ap_conf_t *conf);   /* another beacon, same network */
int  wifi_ap_stop(wifi_if_t *wif);
int  wifi_set_iftype(wifi_if_t *wif, uint32_t type);
int  wifi_set_freq(wifi_if_t *wif, uint16_t freq);

/* the bands of a radio's channels, as nl80211 numbers them (2.4 GHz 0, 5 GHz 1) */
int wifi_freq_band(uint16_t freq);

/* the virtual radios (wifi_hwsim.c): "mac80211_hwsim.radios=N" on the command line */
void wifi_hwsim_init(void);
void wifi_moved(struct netdev *d);   /* net_move: its interface leaves its namespace. Any context. */

#endif
