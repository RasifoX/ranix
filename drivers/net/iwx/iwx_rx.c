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

/* What the card sends: received frames, answers to commands, notifications.
 * All of it is called from the interrupt with sc->lock. The buffer is the
 * card's word: nothing in it is used as a length or an index unchecked. */
#include "iwx_var.h"

/* a notification of at least the size of what it should be */
#define IWX_NOTIF(p, pkt, len) \
	((len) < sizeof(*(p)) ? 0 : ((p) = (const void *)(pkt)->data, 1))

uint32_t
iwx_get_hdrlen(const uint8_t *fc)
{
	int type = (fc[0] >> 2) & 3, sub = fc[0] >> 4;
	uint32_t n = 24;

	if (type == 1)                  /* control: clear to send, acknowledgement, others */
		return sub == 12 || sub == 13 ? 10 : 16;
	if (type == 2) {
		if ((fc[1] & 3) == 3)
			n += 6;         /* a fourth address */
		if (sub & 8)
			n += 2;         /* QoS */
	}
	return n;
}

/* from the elements of a beacon: how many more to the next DTIM */
static uint8_t
iwx_dtim_count(const uint8_t *ie, uint32_t len)
{
	for (; len >= 2 && len - 2 >= ie[1]; len -= 2u + ie[1], ie += 2 + ie[1])
		if (ie[0] == 5 && ie[1] >= 4)
			return ie[2] < ie[3] ? ie[2] : 0;
	return 0;
}

/* 100 kb/s, of a rate from before HT; 0: another one */
static uint16_t
iwx_legacy_rate(uint32_t rate, int version)
{
	static const uint16_t cck[4] = { 10, 20, 55, 110 };
	static const uint16_t ofdm[8] = { 60, 90, 120, 180, 240, 360, 480, 540 };
	uint32_t mod = rate & IWX_RATE_MCS_MOD_TYPE_MSK;

	if (version < 2)
		return 0;
	if (mod == IWX_RATE_MCS_CCK_MSK)
		return cck[rate & 3];
	if (mod == IWX_RATE_MCS_LEGACY_OFDM_MSK)
		return ofdm[rate & 7];
	return 0;
}

static void
iwx_rx_mpdu(struct iwx_softc *sc, uint8_t *data, uint32_t room)
{
	const struct iwx_rx_mpdu_desc *d = (const struct iwx_rx_mpdu_desc *)data;
	uint32_t status, len, hdrlen;
	uint8_t *frame = data + sizeof(*d);
	int a, b, ch;
	wifi_rx_t rx = {0};

	if (!sc->registered || room < sizeof(*d))
		return;
	status = le32toh(d->status);
	if (!(status & IWX_RX_MPDU_RES_STATUS_CRC_OK) || !(status & IWX_RX_MPDU_RES_STATUS_OVERRUN_OK))
		return;
	len = le16toh(d->mpdu_len);
	if (len < sizeof(struct ieee80211_frame) || len > room - sizeof(*d))
		return;
	/* two bytes behind the header, and behind the CCMP header if there is one,
	 * so that what follows is aligned: out */
	if (d->mac_flags2 & IWX_RX_MPDU_MFLG2_PAD) {
		hdrlen = iwx_get_hdrlen(frame);
		if ((status & IWX_RX_MPDU_RES_STATUS_SEC_ENC_MSK) == IWX_RX_MPDU_RES_STATUS_SEC_CCM_ENC)
			hdrlen += 8;
		if (hdrlen + 2 > len)
			return;
		memmove(frame + 2, frame, hdrlen);
		frame += 2;
		len -= 2;
	}
	/* the card takes an aggregate of frames apart but leaves the bit set */
	if ((d->mac_flags2 & IWX_RX_MPDU_MFLG2_AMSDU) && (frame[0] & 0x8c) == 0x88) {
		hdrlen = iwx_get_hdrlen(frame);
		if (hdrlen <= len)
			frame[hdrlen - 2] &= (uint8_t)~0x80;
	}
	ch = d->v3.channel;
	if (ch >= 1 && ch <= 13)
		rx.freq = (uint16_t)(2407 + 5 * ch);
	else if (ch == 14)
		rx.freq = 2484;
	else if (ch >= 36 && ch <= 181)
		rx.freq = (uint16_t)(5000 + 5 * ch);
	else
		return;
	a = d->v3.energy_a ? -d->v3.energy_a : -256;
	b = d->v3.energy_b ? -d->v3.energy_b : -256;
	rx.signal_dbm = (int16_t)(a > b ? a : b);

	rx.rate = iwx_legacy_rate(le32toh(d->v3.rate_n_flags), sc->sc_rate_n_flags_version);

	/* decrypted by the card; its CCMP header is still there, its MIC only if
	 * the card says so */
	if ((frame[1] & 0x40) && (status & IWX_RX_MPDU_RES_STATUS_SEC_ENC_MSK) == IWX_RX_MPDU_RES_STATUS_SEC_CCM_ENC &&
	    (status & IWX_RX_MPDU_RES_STATUS_DEC_DONE))
		rx.flags |= status & IWX_RX_MPDU_RES_STATUS_MIC_OK ? WIFI_RX_DECRYPTED |
		    (d->mac_flags1 & IWX_RX_MPDU_MFLG1_MIC_CRC_LEN_MASK ? 0 : WIFI_RX_NO_MIC) : WIFI_RX_BAD_MIC;

	/* a beacon of our network: the pair of clocks the firmware wants to know */
	if (sc->have_bss && frame[0] == 0x80 && len >= 32 && !memcmp(frame + 16, sc->bss.bssid, 6)) {
		sc->bcn_gp2 = le32toh(d->v3.gp2_on_air_rise);
		memcpy(&sc->bcn_tsf, frame + 24, 8);
		sc->bcn_dtim_count = iwx_dtim_count(frame + 36, len > 36 ? len - 36 : 0);
		sc->bcn_heard = 1;
		wake_up(&sc->wait);
	}
	wifi_rx(&sc->w, frame, len, &rx);
}

/* A frame went out, or not. The word after the status is the place in the ring
 * up to which all are done. */
static void
iwx_rx_tx_cmd(struct iwx_softc *sc, const struct iwx_rx_packet *pkt, uint32_t len)
{
	const struct iwx_tx_resp *r = (const struct iwx_tx_resp *)pkt->data;
	struct iwx_tx_ring *ring = &sc->txq[IWX_NRINGS - 1];
	uint32_t ssn;
	int status;

	if (pkt->hdr.qid != ring->qid || len < sizeof(*r) + sizeof(ssn) || r->frame_count > 1)
		return;
	status = le16toh(r->status.status) & IWX_TX_STATUS_MSK;
	memcpy(&ssn, pkt->data + sizeof(*r), sizeof(ssn));
	ssn = le32toh(ssn);
	if (ssn < IWX_TFD_QUEUE_SIZE_MAX_GEN3)
		iwx_txq_advance(sc, ring, (uint16_t)ssn,
		    status == IWX_TX_STATUS_SUCCESS || status == IWX_TX_STATUS_DIRECT_DONE);
}

static void
iwx_rx_alive(struct iwx_softc *sc, const struct iwx_rx_packet *pkt, uint32_t len)
{
	int ver = iwx_lookup_notif_ver(sc, IWX_LEGACY_GROUP, IWX_ALIVE);
	const struct iwx_alive_resp_v6 *r6 = (const void *)pkt->data;
	const struct iwx_alive_resp_v5 *r5 = (const void *)pkt->data;

	if ((ver == 6 || ver == 7) && len == sizeof(*r6)) {
		sc->uc_lmac_error_event_table = le32toh(r6->lmac_data[0].dbg_ptrs.error_event_table_ptr);
		sc->uc_umac_error_event_table = le32toh(r6->umac_data.dbg_ptrs.error_info_addr);
		memcpy(sc->sc_sku_id, r6->sku_id.data, sizeof(sc->sc_sku_id));
		sc->uc_ok = le16toh(r6->status) == IWX_ALIVE_STATUS_OK;
	} else if (ver == 5 && len == sizeof(*r5)) {
		sc->uc_lmac_error_event_table = le32toh(r5->lmac_data[0].dbg_ptrs.error_event_table_ptr);
		sc->uc_umac_error_event_table = le32toh(r5->umac_data.dbg_ptrs.error_info_addr);
		memcpy(sc->sc_sku_id, r5->sku_id.data, sizeof(sc->sc_sku_id));
		sc->uc_ok = le16toh(r5->status) == IWX_ALIVE_STATUS_OK;
	} else {
		iwx_err("the firmware is alive in a way not known: version %d, %u bytes\n", ver, len);
	}
	sc->uc_intr = 1;
	wake_up(&sc->wait);
}

/* the answer to the command under way */
static void
iwx_cmd_done(struct iwx_softc *sc, const struct iwx_rx_packet *pkt, uint32_t len)
{
	if (pkt->hdr.qid != IWX_DQA_CMD_QUEUE || pkt->hdr.idx != sc->cmd_idx || sc->cmd_done)
		return;
	if (pkt->hdr.flags & IWX_CMD_FAILED_MSK)
		sc->cmd_failed = 1;
	sc->cmd_resp_len = len;
	if (sc->cmd_resp) {
		if (sizeof(*pkt) + len > sc->cmd_resp_max)
			sc->cmd_failed = 1;
		else
			memcpy(sc->cmd_resp, pkt, sizeof(*pkt) + len);
	}
	sc->txq[IWX_DQA_CMD_QUEUE].tail = sc->txq[IWX_DQA_CMD_QUEUE].cur;
	sc->cmd_done = 1;
	wake_up(&sc->wait);
}

static void
iwx_notif(struct iwx_softc *sc, uint32_t code, const struct iwx_rx_packet *pkt, uint32_t len)
{
	const struct iwx_error_resp *er;
	const struct iwx_ct_kill_notif *ct;
	const struct iwx_session_prot_notif *sp;
	const struct iwx_tlc_update_notif *tl;

	switch (code) {
	case IWX_ALIVE:
		iwx_rx_alive(sc, pkt, len);
		break;
	case IWX_INIT_COMPLETE_NOTIF:
		sc->sc_init_complete |= IWX_INIT_COMPLETE;
		wake_up(&sc->wait);
		break;
	case IWX_WIDE_ID(IWX_REGULATORY_AND_NVM_GROUP, IWX_PNVM_INIT_COMPLETE):
		sc->sc_init_complete |= IWX_PNVM_COMPLETE;
		wake_up(&sc->wait);
		break;
	case IWX_WIDE_ID(IWX_MAC_CONF_GROUP, IWX_SESSION_PROTECTION_NOTIF):
		if (IWX_NOTIF(sp, pkt, len) && !sp->start &&
		    le32toh(sp->conf_id) == IWX_SESSION_PROTECT_CONF_ASSOC)
			sc->sc_flags &= ~IWX_FLAG_TE_ACTIVE;
		break;
	case IWX_WIDE_ID(IWX_DATA_PATH_GROUP, IWX_TLC_MNG_UPDATE_NOTIF):
		if (IWX_NOTIF(tl, pkt, len) && (le32toh(tl->flags) & IWX_TLC_NOTIF_FLAG_RATE) && sc->sta) {
			sc->sta->tx_rate = iwx_legacy_rate(le32toh(tl->rate), sc->sc_rate_n_flags_version);
		}
		break;
	case IWX_SCAN_COMPLETE_UMAC:
		iwx_endscan(sc, 0);
		break;
	case IWX_REPLY_ERROR:
		if (IWX_NOTIF(er, pkt, len))
			iwx_err("firmware error 0x%x, command 0x%x\n", le32toh(er->error_type), er->cmd_id);
		break;
	case IWX_WIDE_ID(IWX_PHY_OPS_GROUP, IWX_CT_KILL_NOTIFICATION):
		if (IWX_NOTIF(ct, pkt, len))
			iwx_err("the card is too hot (%u degrees C): off\n", le16toh(ct->temperature));
		iwx_gone(sc);
		break;
	default:
		/* statistics, temperatures, the course of a scan and the like */
		sc->unknown++;
		break;
	}
}

/* One buffer. This family puts one packet into each. */
void
iwx_rx_pkt(struct iwx_softc *sc, uint8_t *buf)
{
	struct iwx_rx_packet *pkt = (struct iwx_rx_packet *)buf;
	uint32_t code = IWX_WIDE_ID((pkt->hdr.flags & ~(uint32_t)IWX_CMD_FAILED_MSK), pkt->hdr.code);
	uint32_t len;

	if (pkt->len_n_flags == htole32(IWX_FH_RSCSR_FRAME_INVALID))
		return;
	len = iwx_rx_packet_len(pkt);
	if (len < sizeof(pkt->hdr) || len > IWX_RBUF_SIZE - sizeof(pkt->len_n_flags))
		return;
	len -= sizeof(pkt->hdr);        /* of the body, from here on */
	if (iwx_cmd_groupid(code) == IWX_LONG_GROUP)
		code = iwx_cmd_opcode(code);

	/* the top bit: the firmware speaks by itself, not in answer */
	if (code == IWX_REPLY_RX_MPDU_CMD)
		iwx_rx_mpdu(sc, pkt->data, len);
	else if (code == IWX_TX_CMD)
		iwx_rx_tx_cmd(sc, pkt, len);
	else
		iwx_notif(sc, code, pkt, len);
	if (!(pkt->hdr.qid & 0x80))
		iwx_cmd_done(sc, pkt, len);
}
