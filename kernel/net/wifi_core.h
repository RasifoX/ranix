/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef WIFI_CORE_H
#define WIFI_CORE_H

/* Between the files of the Wi-Fi core and nl80211. Unless it says otherwise, a
 * function wants w->mtx held. */

#include <kernel/net/wifi.h>

#define WIFI_HDR_LEN  24
#define WIFI_CCMP_HDR 8
#define WIFI_CCMP_MIC 8

/* frame control, first byte (type and subtype) and second (flags) */
#define FC_ASSOC_REQ   0x00
#define FC_ASSOC_RESP  0x10
#define FC_REASSOC_REQ 0x20
#define FC_REASSOC_RESP 0x30
#define FC_PROBE_REQ   0x40
#define FC_PROBE_RESP  0x50
#define FC_BEACON      0x80
#define FC_DISASSOC    0xa0
#define FC_AUTH        0xb0
#define FC_DEAUTH      0xc0
#define FC_ACTION      0xd0
#define FC_DATA        0x08
#define FC_NULL        0x48
#define FC_QOS         0x80   /* with FC_DATA */
#define FC1_TODS       0x01
#define FC1_FROMDS     0x02
#define FC1_MOREFRAG   0x04
#define FC1_RETRY      0x08
#define FC1_PROTECTED  0x40
#define FC1_ORDER      0x80

/* tx_hold: why data waits */
#define WIFI_HOLD_CHAN 1u     /* the scan listens on another channel */
#define WIFI_HOLD_KEYS 2u     /* a key is being changed */
#define WIFI_HOLD_PEER 4u     /* a peer comes or goes */

static inline uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline uint64_t get64(const uint8_t *p)
{
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = v << 8 | p[i];
    return v;
}
static inline void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline int mac_eq(const uint8_t *a, const uint8_t *b)
{
    int d = 0;
    for (int i = 0; i < 6; i++) d |= a[i] ^ b[i];
    return !d;
}
static inline int mac_group(const uint8_t *a) { return a[0] & 1; }

/* wifi_aes.c: AES-128 and CCM with a 13-byte nonce and an 8-byte tag, in
 * constant time. No lock. */
void aes128_expand(uint16_t rk[88], const uint8_t key[16]);
void aes128_ccm_seal(const uint16_t rk[88], const uint8_t nonce[13], const uint8_t *aad, uint32_t alen,
                     uint8_t *data, uint32_t len, uint8_t mic[8]);
/* 0, or -1: the tag is wrong and data is nonsense */
int  aes128_ccm_open(const uint16_t rk[88], const uint8_t nonce[13], const uint8_t *aad, uint32_t alen,
                     uint8_t *data, uint32_t len, const uint8_t mic[8]);
int  aes128_ccm_selftest(void);   /* 0: right */
void wifi_wipe(void *p, uint32_t n);

/* wifi_key.c */
typedef struct {
    const uint8_t *addr;          /* the peer, NULL: a group key */
    int      idx;
    int      pairwise;
    uint32_t cipher;
    const uint8_t *tk;
    uint32_t tk_len;
    uint64_t seq;                 /* the last packet number the sender used */
} wifi_key_req_t;
int  wifi_key_add(wifi_if_t *wif, const wifi_key_req_t *q);
int  wifi_key_del(wifi_if_t *wif, const uint8_t *addr, int idx);
int  wifi_key_default(wifi_if_t *wif, int idx, int multicast);
wifi_key_t *wifi_key_find(wifi_if_t *wif, const uint8_t *addr, int idx);
void wifi_key_drop_sta(wifi_if_t *wif, wifi_sta_t *sta);
void wifi_key_drop_group(wifi_if_t *wif);
void wifi_key_put(wifi_key_t *k);                     /* any context */
/* put the CCMP header at f + hl (8 bytes of room), encrypt the n bytes after it,
 * put the MIC behind them (8 bytes of room). No lock. */
void wifi_ccmp_seal(const wifi_key_t *k, uint64_t pn, uint8_t *f, uint32_t hl, uint32_t n);
void wifi_ccmp_put_hdr(uint8_t *p, uint8_t keyid, uint64_t pn);
/* a protected frame: its body and its packet number, checked against k's replay
 * counter of tid (which moves on). 0 or -1: drop it. */
int  wifi_ccmp_open(wifi_key_t *k, int tid, uint8_t *f, uint32_t hl, uint32_t len, const wifi_rx_t *rx,
                    uint8_t **body, uint32_t *blen, uint64_t *pn);

/* wifi_data.c */
int  wifi_dev_tx(struct netdev *d, struct skb *skb);  /* any context */
int  wifi_dev_flush(struct netdev *d);                /* task, no lock */
void wifi_hold(wifi_if_t *wif, uint32_t why);         /* returns when the sender is out of the way */
void wifi_unhold(wifi_if_t *wif, uint32_t why);
void wifi_txq_purge(wifi_if_t *wif);
void wifi_rx_data(wifi_if_t *wif, uint8_t *f, uint32_t len, const wifi_rx_t *rx);
void wifi_frag_purge(wifi_sta_t *sta);
/* a data frame without data, for its acknowledgement */
int  wifi_send_null(wifi_if_t *wif, wifi_sta_t *sta, uint32_t token);

/* wifi_mlme.c */
wifi_sta_t *wifi_sta_find(wifi_if_t *wif, const uint8_t *addr);   /* mtx or wif->lock */
int  wifi_sta_add(wifi_if_t *wif, const uint8_t *addr, wifi_sta_t **out);
int  wifi_sta_move(wifi_if_t *wif, wifi_sta_t *sta, int to);
void wifi_sta_del(wifi_if_t *wif, wifi_sta_t *sta);
void wifi_sta_put(wifi_sta_t *sta);                   /* any context */
int  wifi_auth(wifi_if_t *wif, const wifi_join_req_t *q);
int  wifi_assoc(wifi_if_t *wif, const wifi_join_req_t *q);
int  wifi_deauth(wifi_if_t *wif, const uint8_t *bssid, uint16_t reason, int disassoc, int quiet);
void wifi_leave(wifi_if_t *wif);                      /* forget the network, no frame, no event */
void wifi_rx_mgmt(wifi_if_t *wif, uint8_t *f, uint32_t len, const wifi_rx_t *rx);
uint64_t wifi_mlme_step(wifi_if_t *wif, uint64_t now);
int  wifi_send_mgmt(wifi_if_t *wif, const uint8_t *frame, uint32_t len, uint32_t token);
/* userspace asks for a frame's outcome: a token, 0 when there is no memory */
uint32_t wifi_txst_new(wiphy_t *w, const uint8_t *frame, uint32_t len, int probe);
/* the elements in ies: 1 when every one lies within len */
int  wifi_ies_ok(const uint8_t *ies, uint32_t len);
/* the body of the first element id (its length in *n), NULL */
const uint8_t *wifi_ie(const uint8_t *ies, uint32_t len, uint8_t id, uint8_t *n);
uint16_t wifi_rates_of(const uint8_t *ies, uint32_t len, uint16_t *basic);
uint16_t wifi_rates_bits(const uint8_t *r, uint32_t n, uint16_t *basic);

/* wifi_scan.c */
void wifi_core_start(void);       /* the core's thread, started with the first radio */
void wifi_kick(void);             /* it has work. Any context. */
uint32_t wifi_put_hdr(wifi_if_t *wif, uint8_t *p, uint8_t fc, const uint8_t *da, const uint8_t *bssid);
uint32_t wifi_put_ie(uint8_t *p, uint8_t id, const void *data, uint8_t n);
int  wifi_tune(wiphy_t *w, uint16_t freq);
const wifi_chan_t *wifi_chan_find(const wiphy_t *w, uint16_t freq);
void wifi_radio(wifi_if_t *wif, int on);              /* with the interface, up or down; w->mtx held */
void wifi_settle(wifi_if_t *wif);                     /* first thing with w->mtx: after net_move */
void wifi_scan_stop_now(wifi_if_t *wif);              /* a running scan ends here, aborted */
int  wifi_bss_get(wiphy_t *w, const uint8_t *bssid, uint16_t freq, wifi_bss_t *out);   /* ies: a copy, kfree */

/* wifi.c */
void wifi_carrier(wifi_if_t *wif, int up);
void wifi_port_open(wifi_if_t *wif, int open);

/* nl80211.c, nl80211_mlme.c */
void nl80211_init(void);
void nl80211_scan_event(wifi_if_t *wif, uint8_t cmd, const wifi_scan_req_t *req);
void nl80211_mlme_event(wifi_if_t *wif, uint8_t cmd, const uint8_t *frame, uint32_t len);
void nl80211_mlme_timeout(wifi_if_t *wif, uint8_t cmd, const uint8_t *addr);
void nl80211_sta_event(wifi_if_t *wif, uint8_t cmd, const wifi_sta_t *sta);
int  nl80211_rx_frame(wifi_if_t *wif, const uint8_t *f, uint32_t len, const wifi_rx_t *rx);   /* 1: somebody has it */
void nl80211_unexpected(wifi_if_t *wif, const uint8_t *addr);
void nl80211_port_gone(const struct net_namespace *ns, uint32_t port);
void nl80211_tx_done(wifi_if_t *wif, const wifi_txst_t *t);

#endif
