/* SPDX-License-Identifier: ISC AND BSD-3-Clause */
/*
 * Adapted for Ranix from OpenBSD sys/dev/pci/if_iwx.c, revision 1.230
 * (2026/09/19), OpenBSD git mirror commit 65596250e064. The Intel parts are
 * used under the BSD licence of the two they are offered under. What was
 * changed: drivers/net/iwx/NOTICE. The notices of the original:
 */
/*
 * Copyright (c) 2014, 2016 genua gmbh <info@genua.de>
 *   Author: Stefan Sperling <stsp@openbsd.org>
 * Copyright (c) 2014 Fixup Software Ltd.
 * Copyright (c) 2017, 2019, 2020 Stefan Sperling <stsp@openbsd.org>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*-
 * Based on BSD-licensed source modules in the Linux iwlwifi driver,
 * which were used as the reference documentation for this implementation.
 *
 ******************************************************************************
 *
 * This file is provided under a dual BSD/GPLv2 license.  When using or
 * redistributing this file, you may do so under either license.
 *
 * GPL LICENSE SUMMARY
 *
 * Copyright(c) 2017 Intel Deutschland GmbH
 * Copyright(c) 2018 - 2019 Intel Corporation
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of version 2 of the GNU General Public License as
 * published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * General Public License for more details.
 *
 * BSD LICENSE
 *
 * Copyright(c) 2017 Intel Deutschland GmbH
 * Copyright(c) 2018 - 2019 Intel Corporation
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 *
 *  * Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 *  * Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in
 *    the documentation and/or other materials provided with the
 *    distribution.
 *  * Neither the name Intel Corporation nor the names of its
 *    contributors may be used to endorse or promote products derived
 *    from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 *****************************************************************************
 */

/*-
 * Copyright (c) 2007-2010 Damien Bergamini <damien.bergamini@free.fr>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/* What the Wi-Fi core asks for: the radio on and off, scans. Joining a network
 * is in iwx_sta.c. Every function here runs in a task that holds the radio's
 * mutex, unless it says otherwise. */
#include "iwx_var.h"
#include <kernel/mm/heap.h>
#include <uapi/nl80211.h>

/* ---- the first commands after a start ---- */

static uint32_t
iwx_fw_valid_ant(struct iwx_softc *sc, uint32_t mask, int pos, uint8_t nvm)
{
	uint32_t ant = (sc->sc_fw_phy_config & mask) >> pos;

	return nvm ? ant & nvm : ant;
}

uint32_t
iwx_fw_valid_tx_ant(struct iwx_softc *sc)
{
	return iwx_fw_valid_ant(sc, IWX_FW_PHY_CFG_TX_CHAIN, IWX_FW_PHY_CFG_TX_CHAIN_POS,
	    sc->sc_nvm.valid_tx_ant);
}

uint32_t
iwx_fw_valid_rx_ant(struct iwx_softc *sc)
{
	return iwx_fw_valid_ant(sc, IWX_FW_PHY_CFG_RX_CHAIN, IWX_FW_PHY_CFG_RX_CHAIN_POS,
	    sc->sc_nvm.valid_rx_ant);
}

static int
iwx_send_soc_conf(struct iwx_softc *sc)
{
	struct iwx_soc_configuration_cmd cmd = {0};
	uint8_t ver = iwx_lookup_cmd_ver(sc, IWX_LONG_GROUP, IWX_SCAN_REQ_UMAC);
	uint32_t flags = (uint32_t)sc->sc_ltr_delay & IWX_SOC_FLAGS_LTR_APPLY_DELAY_MASK;

	if (ver != IWX_FW_CMD_VER_UNKNOWN && ver >= 2 && sc->sc_low_latency_xtal)
		flags |= IWX_SOC_CONFIG_CMD_FLAGS_LOW_LATENCY;
	cmd.flags = htole32(flags);
	cmd.latency = htole32(sc->sc_xtal_latency);
	return iwx_send_cmd_pdu(sc, IWX_WIDE_ID(IWX_SYSTEM_GROUP, IWX_SOC_CONFIGURATION_CMD),
	    sizeof(cmd), &cmd);
}

/* Which country: the firmware finds out by itself ("ZZ") and says which
 * channels it allows until then. */
static int
iwx_send_update_mcc_cmd(struct iwx_softc *sc)
{
	struct iwx_mcc_update_cmd mcc = {0};
	const struct iwx_mcc_update_resp_v4 *r;
	struct iwx_host_cmd hcmd = {
		.id = IWX_MCC_UPDATE_CMD, .data = { &mcc }, .len = { sizeof(mcc) },
		.resp_max = IWX_CMD_RESP_MAX,
	};
	uint8_t ver = iwx_lookup_notif_ver(sc, IWX_LONG_GROUP, IWX_MCC_UPDATE_CMD);
	uint32_t n;
	int err;

	if (ver != IWX_FW_CMD_VER_UNKNOWN && ver >= 8) {
		iwx_info("country data of version %u: not used\n", ver);
		return 0;
	}
	mcc.mcc = htole16('Z' << 8 | 'Z');
	mcc.source_id = isset(sc->sc_ucode_api, IWX_UCODE_TLV_API_WIFI_MCC_UPDATE) ||
	    isset(sc->sc_enabled_capa, IWX_UCODE_TLV_CAPA_LAR_MULTI_MCC) ?
	    IWX_MCC_SOURCE_GET_CURRENT : IWX_MCC_SOURCE_OLD_FW;
	hcmd.resp = kmalloc(hcmd.resp_max);
	if (!hcmd.resp)
		return -ENOMEM;
	err = iwx_send_cmd(sc, &hcmd);
	r = (const struct iwx_mcc_update_resp_v4 *)hcmd.resp->data;
	if (!err && hcmd.resp_len < sizeof(*r))
		err = -EIO;
	if (!err) {
		n = le32toh(r->n_channels);
		if (n > IWX_CMD_RESP_MAX / 4 || hcmd.resp_len != sizeof(*r) + n * 4)
			err = -EIO;
		else if (n)
			iwx_init_channel_map(sc, (const uint8_t *)r + sizeof(*r), 4, n);
	}
	kfree(hcmd.resp);
	return err;
}

static int
iwx_config_umac_scan_reduced(struct iwx_softc *sc)
{
	struct iwx_scan_config cfg;
	uint8_t ver = iwx_lookup_cmd_ver(sc, IWX_LONG_GROUP, IWX_SCAN_CFG_CMD);

	if (!isset(sc->sc_ucode_api, IWX_UCODE_TLV_API_REDUCED_SCAN_CONFIG)) {
		iwx_err("this firmware is too old: no reduced scan configuration\n");
		return -EOPNOTSUPP;
	}
	memset(&cfg, 0, sizeof(cfg));
	if (ver == IWX_FW_CMD_VER_UNKNOWN || ver < 5)
		cfg.bcast_sta_id = 0xff;
	cfg.tx_chains = htole32(iwx_fw_valid_tx_ant(sc));
	cfg.rx_chains = htole32(iwx_fw_valid_rx_ant(sc));
	return iwx_send_cmd_pdu(sc, IWX_WIDE_ID(IWX_LONG_GROUP, IWX_SCAN_CFG_CMD),
	    sizeof(cfg), &cfg);
}

/* From off to a radio that can scan. */
static int
iwx_init_hw(struct iwx_softc *sc, int readnvm)
{
	struct iwx_tx_ant_cfg_cmd ant;
	struct iwx_bt_coex_cmd bt = { .mode = htole32(IWX_BT_COEX_WIFI) };
	struct iwx_dqa_enable_cmd dqa = { .cmd_queue = htole32(IWX_DQA_CMD_QUEUE) };
	struct iwx_ltr_config_cmd ltr = { .flags = htole32(IWX_LTR_CFG_FLAG_FEATURE_ENABLE) };
	struct iwx_temp_report_ths_cmd ths;
	struct iwx_device_power_cmd power = {0};   /* never asleep between frames */
	struct iwx_beacon_filter_cmd bf;           /* every beacon to the host */
	int err;

	err = iwx_start_hw(sc);
	if (!err)
		err = iwx_run_init_mvm_ucode(sc, readnvm);
	if (err)
		return err;
	memset(&ths, 0, sizeof(ths));
	memset(&bf, 0, sizeof(bf));
	ant.valid = htole32(iwx_fw_valid_tx_ant(sc));
	err = iwx_send_cmd_pdu(sc, IWX_TX_ANT_CONFIGURATION_CMD, sizeof(ant), &ant);
	if (!err)
		err = iwx_send_cmd_pdu(sc, IWX_BT_CONFIG, sizeof(bt), &bt);
	if (!err)
		err = iwx_send_soc_conf(sc);
	if (!err && isset(sc->sc_enabled_capa, IWX_UCODE_TLV_CAPA_DQA_SUPPORT))
		err = iwx_send_cmd_pdu(sc, IWX_WIDE_ID(IWX_DATA_PATH_GROUP, IWX_DQA_ENABLE_CMD),
		    sizeof(dqa), &dqa);
	if (!err && sc->sc_ltr_enabled)
		err = iwx_send_cmd_pdu(sc, IWX_LTR_CONFIG, sizeof(ltr), &ltr);
	/* empty: the firmware itself looks after a card too hot */
	if (!err && isset(sc->sc_enabled_capa, IWX_UCODE_TLV_CAPA_CT_KILL_BY_FW))
		err = iwx_send_cmd_pdu(sc, IWX_WIDE_ID(IWX_PHY_OPS_GROUP,
		    IWX_TEMP_REPORTING_THRESHOLDS_CMD), sizeof(ths), &ths);
	if (!err)
		err = iwx_send_cmd_pdu(sc, IWX_POWER_TABLE_CMD, sizeof(power), &power);
	if (!err && sc->sc_nvm.lar_enabled)
		err = iwx_send_update_mcc_cmd(sc);
	if (!err)
		err = iwx_config_umac_scan_reduced(sc);
	if (!err)
		err = iwx_send_cmd_pdu(sc, IWX_REPLY_BEACON_FILTERING_CMD, sizeof(bf), &bf);
	return err;
}

/* ---- on, off, and back after a death ---- */

static void
iwx_down(struct iwx_softc *sc)
{
	uint64_t f;

	iwx_stop_device(sc);
	f = spin_lock_irq(&sc->lock);
	iwx_endscan(sc, 1);
	sc->have_bss = 0;
	memset(&sc->bss, 0, sizeof(sc->bss));
	if (sc->tx_full)
		wifi_tx_wake(&sc->w);
	sc->tx_full = 0;
	spin_unlock_irq(&sc->lock, f);
}

/* the firmware runs when this returns 0 */
int
iwx_ensure_up(struct iwx_softc *sc)
{
	int err;

	if (sc->up && !sc->dead)
		return 0;
	if (sc->up)
		iwx_down(sc);
	err = iwx_init_hw(sc, 0);
	if (err) {
		iwx_nic_error(sc);
		iwx_down(sc);
	}
	return err;
}

static int
iwx_start(wiphy_t *w)
{
	struct iwx_softc *sc = w->priv;
	int err = iwx_ensure_up(sc);

	if (!err && (sc->sc_flags & IWX_FLAG_RFKILL))
		err = -ERFKILL;
	sc->started = !err;
	return err;
}

static void
iwx_stop(wiphy_t *w)
{
	struct iwx_softc *sc = w->priv;

	sc->started = 0;
	iwx_down(sc);
}

/* after iwx_gone: say what is known, then the card off */
void
iwx_dead_work(work_t *wk)
{
	struct iwx_softc *sc = (struct iwx_softc *)((char *)wk - offsetof(struct iwx_softc, dead_work));

	mutex_lock(&sc->w.mtx);
	if (sc->dead && sc->up) {
		iwx_nic_error(sc);
		iwx_down(sc);           /* ends a scan */
		wifi_conn_lost(&sc->w);
	}
	mutex_unlock(&sc->w.mtx);
}

/* ---- scanning ---- */

/* with sc->lock, any context */
void
iwx_endscan(struct iwx_softc *sc, int aborted)
{
	if (!(sc->sc_flags & IWX_FLAG_SCANNING))
		return;
	sc->sc_flags &= ~IWX_FLAG_SCANNING;
	sc->scan_over = 1;
	wake_up(&sc->wait);
	wifi_scan_done(&sc->w, aborted || sc->scan_aborting);
}

static int
iwx_scan_channel(const wifi_scan_req_t *req, const wifi_chan_t *c)
{
	if (c->flags & WIFI_CHAN_DISABLED)
		return 0;
	for (int i = 0; i < req->nfreqs && i < WIFI_SCAN_FREQS; i++)
		if (req->freqs[i] == c->freq)
			return 1;
	return req->nfreqs == 0;
}

uint8_t
iwx_chan_num(uint16_t freq)
{
	return (uint8_t)(freq == 2484 ? 14 : freq < 5000 ? (freq - 2407) / 5 : (freq - 5000) / 5);
}

/* The probe request the firmware sends, and where its parts are: the header with
 * an empty SSID element it fills, the rates of each band, the rest. */
static void
iwx_fill_probe_req(struct iwx_softc *sc, struct iwx_scan_probe_req *preq, const wifi_scan_req_t *req)
{
	static const uint8_t g[] = { 1, 8, 0x82, 0x84, 0x8b, 0x96, 12, 18, 24, 36, 50, 4, 48, 72, 96, 108 };
	static const uint8_t a[] = { 1, 8, 0x8c, 18, 0x98, 36, 0xb0, 72, 96, 108 };
	static const uint8_t ds[] = { 3, 1, 0 };
	struct ieee80211_frame *wh = (struct ieee80211_frame *)preq->buf;
	uint32_t at = sizeof(*wh) + 2, len, ie = req->ie_len;

	wh->i_fc[0] = 0x40;             /* a probe request */
	memset(wh->i_addr1, 0xff, 6);
	memcpy(wh->i_addr2, sc->w.addr, 6);
	memset(wh->i_addr3, 0xff, 6);
	preq->mac_header.len = htole16(at);

	memcpy(preq->buf + at, g, sizeof(g));
	len = sizeof(g);
	if (isset(sc->sc_enabled_capa, IWX_UCODE_TLV_CAPA_DS_PARAM_SET_IE_SUPPORT)) {
		memcpy(preq->buf + at + len, ds, sizeof(ds));
		len += sizeof(ds);
	}
	preq->band_data[0].offset = htole16(at);
	preq->band_data[0].len = htole16(len);
	at += len;
	memcpy(preq->buf + at, a, sizeof(a));
	preq->band_data[1].offset = htole16(at);
	preq->band_data[1].len = htole16(sizeof(a));
	at += sizeof(a);

	_Static_assert(sizeof(preq->buf) >= 26 + sizeof(g) + sizeof(ds) + sizeof(a) + WIFI_SCAN_IE_MAX,
	    "iwx: probe request");
	if (ie > WIFI_SCAN_IE_MAX)
		ie = 0;
	memcpy(preq->buf + at, req->ie, ie);
	preq->common_data.offset = htole16(at);
	preq->common_data.len = htole16(ie);
}

/* Versions 14 to 16 and 17 of the command differ in the channel's and the
 * general part; the parts are the same otherwise. */
#define IWX_FILL_GENERAL(gp, passive, home) do {                                         \
	(gp)->flags = htole16(IWX_UMAC_SCAN_GEN_FLAGS_V2_PASS_ALL |                   \
	    IWX_UMAC_SCAN_GEN_FLAGS_V2_NTFY_ITER_COMPLETE |                           \
	    IWX_UMAC_SCAN_GEN_FLAGS_V2_ADAPTIVE_DWELL |                               \
	    ((passive) ? IWX_UMAC_SCAN_GEN_FLAGS_V2_FORCE_PASSIVE : 0));              \
	(gp)->adwell_default_social_chn = 10;                                         \
	(gp)->adwell_default_2g = 2;                                                  \
	(gp)->adwell_default_5g = 8;                                                  \
	(gp)->adwell_max_budget = htole16(300);                                       \
	(gp)->scan_priority = htole32(IWX_SCAN_PRIORITY_EXT_6);                       \
	for (int l_ = 0; l_ < 2; l_++) {                                              \
		(gp)->active_dwell[l_] = 10;                                          \
		(gp)->passive_dwell[l_] = 110;                                        \
		/* in a network: so long away from it, so long back, in TU */         \
		(gp)->max_out_of_time[l_] = htole32((home) ? 120 : 0);                \
		(gp)->suspend_time[l_] = htole32((home) ? 120 : 0);                   \
	}                                                                             \
} while (0)

static void
iwx_fill_ssids(struct iwx_ssid_ie *to, const wifi_scan_req_t *req, int n)
{
	for (int i = 0; i < n; i++) {
		to[i].id = 0;
		to[i].len = req->ssid_len[i] <= WIFI_SSID_MAX ? req->ssid_len[i] : 0;
		memcpy(to[i].ssid, req->ssid[i], to[i].len);
	}
}

static uint32_t
iwx_umac_scan_v14(struct iwx_softc *sc, void *buf, const wifi_scan_req_t *req, int nssid)
{
	struct iwx_scan_req_umac_v14 *cmd = buf;
	struct iwx_scan_req_params_v14 *p = &cmd->scan_params;
	struct iwx_scan_channel_params_v6 *cp = &p->channel_params;
	int ext = isset(sc->sc_ucode_api, IWX_UCODE_TLV_API_SCAN_EXT_CHAN_VER);

	cmd->ooc_priority = htole32(IWX_SCAN_PRIORITY_EXT_6);
	IWX_FILL_GENERAL(&p->general_params, nssid == 0, sc->have_bss);
	p->periodic_params.schedule[0].iter_count = 1;
	iwx_fill_probe_req(sc, &p->probe_params.preq, req);
	iwx_fill_ssids(p->probe_params.direct_scan, req, nssid);
	cp->flags = IWX_SCAN_CHANNEL_FLAG_ENABLE_CHAN_ORDER;
	cp->n_aps_override[0] = 10;
	cp->n_aps_override[1] = 2;
	for (int i = 0; i < sc->nchans && cp->count < nitems(cp->channel_config) &&
	    cp->count < sc->sc_capa_n_scan_channels; i++) {
		struct iwx_scan_channel_cfg_umac *c = &cp->channel_config[cp->count];

		if (!iwx_scan_channel(req, &sc->chans[i]))
			continue;
		c->flags = htole32((1u << nssid) - 1);
		c->v1.channel_num = iwx_chan_num(sc->chans[i].freq);
		if (ext) {
			c->v2.band = sc->chans[i].freq < 5000 ? IWX_PHY_BAND_24 : IWX_PHY_BAND_5;
			c->v2.iter_count = 1;
		} else {
			c->v1.iter_count = 1;
		}
		cp->count++;
	}
	return cp->count ? (uint32_t)sizeof(*cmd) : 0;
}

static uint32_t
iwx_umac_scan_v17(struct iwx_softc *sc, void *buf, const wifi_scan_req_t *req, int nssid)
{
	struct iwx_scan_req_umac_v17 *cmd = buf;
	struct iwx_scan_req_params_v17 *p = &cmd->scan_params;
	struct iwx_scan_channel_params_v7 *cp = &p->channel_params;

	cmd->ooc_priority = htole32(IWX_SCAN_PRIORITY_EXT_6);
	IWX_FILL_GENERAL(&p->general_params, nssid == 0, sc->have_bss);
	p->periodic_params.schedule[0].iter_count = 1;
	iwx_fill_probe_req(sc, &p->probe_params.preq, req);
	iwx_fill_ssids(p->probe_params.direct_scan, req, nssid);
	cp->flags = IWX_SCAN_CHANNEL_FLAG_ENABLE_CHAN_ORDER;
	cp->n_aps_override[0] = 10;
	cp->n_aps_override[1] = 2;
	for (int i = 0; i < sc->nchans && cp->count < nitems(cp->channel_config) &&
	    cp->count < sc->sc_capa_n_scan_channels; i++) {
		struct iwx_scan_channel_cfg_umac_v5 *c = &cp->channel_config[cp->count];
		uint32_t band = sc->chans[i].freq < 5000 ? IWX_PHY_BAND_24 : IWX_PHY_BAND_5;

		if (!iwx_scan_channel(req, &sc->chans[i]))
			continue;
		c->flags = htole32(((1u << nssid) - 1) | band << IWX_CHAN_CFG_FLAGS_BAND_POS);
		c->channel_num = iwx_chan_num(sc->chans[i].freq);
		c->psd_20 = -128;
		c->iter_count = 1;
		cp->count++;
	}
	return cp->count ? (uint32_t)sizeof(*cmd) : 0;
}

static int
iwx_scan(wiphy_t *w, const wifi_scan_req_t *req)
{
	struct iwx_softc *sc = w->priv;
	int nssid = req->nssids <= WIFI_SCAN_SSIDS ? req->nssids : WIFI_SCAN_SSIDS;
	uint32_t len;
	uint64_t f;
	void *buf;
	int err;

	if (sc->sc_flags & IWX_FLAG_SCANNING)
		return -EBUSY;
	err = iwx_ensure_up(sc);
	if (err)
		return err;
	buf = kmalloc(4096);
	if (!buf)
		return -ENOMEM;
	_Static_assert(sizeof(struct iwx_scan_req_umac_v14) <= IWX_MAX_CMD_PAYLOAD_SIZE &&
	    sizeof(struct iwx_scan_req_umac_v17) <= IWX_MAX_CMD_PAYLOAD_SIZE, "iwx: scan command");
	memset(buf, 0, 4096);
	len = iwx_lookup_cmd_ver(sc, IWX_LONG_GROUP, IWX_SCAN_REQ_UMAC) == 17 ?
	    iwx_umac_scan_v17(sc, buf, req, nssid) : iwx_umac_scan_v14(sc, buf, req, nssid);
	if (!len) {
		kfree(buf);
		return -EINVAL;
	}
	/* before the command: its end may come before the answer is looked at */
	f = spin_lock_irq(&sc->lock);
	sc->scan_over = sc->scan_aborting = 0;
	sc->sc_flags |= IWX_FLAG_SCANNING;
	spin_unlock_irq(&sc->lock, f);
	err = iwx_send_cmd_pdu(sc, IWX_WIDE_ID(IWX_LONG_GROUP, IWX_SCAN_REQ_UMAC), (uint16_t)len, buf);
	kfree(buf);
	if (err) {
		f = spin_lock_irq(&sc->lock);
		sc->sc_flags &= ~IWX_FLAG_SCANNING;     /* the error says it */
		spin_unlock_irq(&sc->lock, f);
		return err;
	}
	work_queue_after(&sc->wq, &sc->scan_watch, 20000000000ull);
	return 0;
}

static void
iwx_scan_abort(wiphy_t *w)
{
	struct iwx_softc *sc = w->priv;
	struct iwx_umac_scan_abort cmd;
	uint64_t f;

	if (!(sc->sc_flags & IWX_FLAG_SCANNING))
		return;
	memset(&cmd, 0, sizeof(cmd));
	sc->scan_aborting = 1;
	/* the firmware tells the end of this one too; wait, so that it is not
	 * taken for the end of the next */
	if (!iwx_send_cmd_pdu(sc, IWX_WIDE_ID(IWX_LONG_GROUP, IWX_SCAN_ABORT_UMAC), sizeof(cmd), &cmd))
		iwx_wait(sc, &sc->scan_over, 1, 1000);
	f = spin_lock_irq(&sc->lock);
	iwx_endscan(sc, 1);
	spin_unlock_irq(&sc->lock, f);
}

/* 20 seconds after the last scan began */
void
iwx_scan_watch(work_t *wk)
{
	struct iwx_softc *sc = (struct iwx_softc *)((char *)wk - offsetof(struct iwx_softc, scan_watch));
	uint64_t f = spin_lock_irq(&sc->lock);

	if (sc->sc_flags & IWX_FLAG_SCANNING) {
		iwx_err("a scan does not end\n");
		iwx_gone(sc);
	}
	spin_unlock_irq(&sc->lock, f);
}

/* The firmware tunes by the context of a network (join); this is for the core's
 * books. */
static int
iwx_set_channel(wiphy_t *w, uint16_t freq)
{
	w->freq = freq;
	return 0;
}

static const wiphy_ops_t iwx_ops = {
	.tx = iwx_tx, .set_channel = iwx_set_channel, .start = iwx_start, .stop = iwx_stop,
	.scan = iwx_scan, .scan_abort = iwx_scan_abort,
	.join = iwx_join, .bss_changed = iwx_bss_changed, .leave = iwx_leave,
	.sta_state = iwx_sta_state, .set_key = iwx_set_key,
};

/* The card was found: wait for the root file system, where its firmware is, find
 * out what it can do, and make it known. */
void
iwx_attach_thread(void *arg)
{
	struct iwx_softc *sc = arg;
	wiphy_t *w = &sc->w;
	const uint8_t *a = sc->sc_nvm.hw_addr;
	int err;

	for (int i = 0; (err = iwx_read_firmware(sc)) == -ENOENT && i < 120; i++) {
		if (i == 10)
			iwx_err("no firmware yet: %s is missing\n", sc->sc_fwname);
		ksleep_ms(1000);
	}
	if (err == -ENOENT)
		iwx_err("no firmware, no Wi-Fi: %s\n", sc->sc_fwname);
	if (err)
		return;
	for (int i = 0; i < 2; i++) {
		err = iwx_init_hw(sc, 1);
		if (!err)
			break;
		iwx_nic_error(sc);
		iwx_down(sc);
	}
	if (err) {
		iwx_err("the card does not start (%d)\n", err);
		return;
	}
	iwx_info("firmware %s, PNVM %x, address %02x:%02x:%02x:%02x:%02x:%02x, %d channels\n",
	    sc->sc_fwver, sc->sc_pnvm_ver, a[0], a[1], a[2], a[3], a[4], a[5], sc->nchans);

	memcpy(w->addr, a, 6);
	w->chans = sc->chans;
	w->nchans = (uint8_t)sc->nchans;
	w->iftypes = 1 << NL80211_IFTYPE_STATION;
	w->driver = "iwlwifi";
	w->ops = &iwx_ops;
	w->priv = sc;
	sc->sleep = (pci_sleep_t){ .bus = sc->pci.bus, .dev = sc->pci.dev, .fn = sc->pci.fn };
	w->pci = &sc->sleep;
	workq_start(&sc->wq, "iwx", 1);
	sc->registered = 1;
	err = wiphy_register(w);
	if (err) {
		iwx_err("not registered (%d)\n", err);
		sc->registered = 0;
		iwx_down(sc);
	}
}
