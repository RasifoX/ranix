/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef NL80211_CORE_H
#define NL80211_CORE_H

/* Between nl80211.c (the family, radios, interfaces, scans) and nl80211_mlme.c
 * (joining, keys, peers, frames) */

#include "wifi_core.h"
#include <kernel/net/net.h>
#include <kernel/net/socket.h>
#include <kernel/net/genetlink.h>
#include <uapi/nl80211.h>

enum { NL80211_GRP_CONFIG, NL80211_GRP_SCAN, NL80211_GRP_REG, NL80211_GRP_MLME };

extern genl_family_t nl80211_family;

/* the radio and interface a request names by IFINDEX, WDEV or WIPHY, in the
 * asker's namespace; -ENODEV if it names one that is not there, -EINVAL if none */
int nl80211_target(const genl_req_t *r, wiphy_t **pw, wifi_if_t **pwif);
/* the commands of nl80211_mlme.c, with the radio's mutex held */
int nl80211_mlme_handle(genl_req_t *r, wifi_if_t *wif);

static inline int nl80211_flag(const genl_req_t *r, uint16_t type)
{
    return genl_attr(r->attrs, r->alen, type, NULL) != NULL;
}
/* an attribute of exactly n bytes, or NULL */
static inline const uint8_t *nl80211_fixed(const uint8_t *a, uint32_t alen, uint16_t type, uint16_t n)
{
    uint16_t l = 0;
    const uint8_t *p = genl_attr(a, alen, type, &l);
    return p && l == n ? p : NULL;
}

#endif
