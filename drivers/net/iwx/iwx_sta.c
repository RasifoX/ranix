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

/* A network joined, and frames sent.
 *
 * The firmware keeps four things about a network: a channel (PHY context), what
 * the card is in it (MAC context), the two bound together, and the access point
 * as a station with its send queue. They are made in that order and undone in
 * the other. All of it is called with the radio held, iwx_tx alone is not. */
#include "iwx_var.h"

#define IWX_STATION 0                    /* its place in the firmware's table */
#define IWX_CTXT_ID htole32(IWX_FW_CMD_ID_AND_COLOR(0, 0))
#define IWX_RIDX_OFDM 4                  /* rates 0-3 of the core's twelve are CCK */

static struct iwx_tx_ring *
iwx_frame_ring(struct iwx_softc *sc)
{
	return &sc->txq[IWX_NRINGS - 1];
}

static int
iwx_flag(struct iwx_softc *sc, int set, int clear)
{
	uint64_t f = spin_lock_irq(&sc->lock);
	int old = sc->sc_flags;

	sc->sc_flags = (old & ~clear) | set;
	spin_unlock_irq(&sc->lock, f);
	return old;
}

/* What was to be undone was not: the firmware's tables are not what we think.
 * It is started afresh. */
static void
iwx_broken(struct iwx_softc *sc, const char *what, int err)
{
	uint64_t f = spin_lock_irq(&sc->lock);

	if (sc->up && !sc->dead)
		iwx_err("%s: error %d, the firmware starts again\n", what, err);
	iwx_gone(sc);
	spin_unlock_irq(&sc->lock, f);
}

/* ---- frames out ---- */

/* The frames before the place idx (as the hardware counts) are done; acked is
 * about the last of them. With sc->lock. idx is the card's word. */
void
iwx_txq_advance(struct iwx_softc *sc, struct iwx_tx_ring *ring, uint16_t idx, int acked)
{
	int n = (idx - ring->tail_hw) & (IWX_TFD_QUEUE_SIZE_MAX_GEN3 - 1);

	if (n > ring->queued)
		return;
	while (n-- > 0) {
		struct iwx_tx_data *d = &ring->data[ring->tail];

		if (d->status)
			wifi_tx_status(&sc->w, d->token, n == 0 && acked);
		d->status = 0;
		ring->tail = (ring->tail + 1) % IWX_TX_RING_COUNT;
		ring->tail_hw = (ring->tail_hw + 1) % IWX_TFD_QUEUE_SIZE_MAX_GEN3;
		ring->queued--;
	}
	if (sc->tx_full && ring->queued < IWX_TX_RING_LOMARK) {
		sc->tx_full = 0;
		wifi_tx_wake(&sc->w);
	}
}

/* The rate of a frame the firmware's rate control has no say in: the lowest
 * every station of the network must hear. */
static uint32_t
iwx_basic_rate(struct iwx_softc *sc)
{
	/* what the firmware called them before it numbered them */
	static const uint8_t plcp[] = {
		IWX_RATE_1M_PLCP, IWX_RATE_2M_PLCP, IWX_RATE_5M_PLCP, IWX_RATE_11M_PLCP,
		IWX_RATE_6M_PLCP, IWX_RATE_9M_PLCP, IWX_RATE_12M_PLCP, IWX_RATE_18M_PLCP,
		IWX_RATE_24M_PLCP, IWX_RATE_36M_PLCP, IWX_RATE_48M_PLCP, IWX_RATE_54M_PLCP,
	};
	int r = sc->bss.freq < 5000 ? 0 : IWX_RIDX_OFDM;

	for (int i = r; i < (int)nitems(plcp); i++) {
		if (sc->bss.basic_rates >> i & 1) {
			r = i;
			break;
		}
	}
	if (sc->sc_rate_n_flags_version < 2)
		return IWX_RATE_MCS_ANT_A_MSK | plcp[r] | (r < IWX_RIDX_OFDM ? IWX_RATE_MCS_CCK_MSK_V1 : 0);
	if (r < IWX_RIDX_OFDM)
		return IWX_RATE_MCS_ANT_A_MSK | IWX_RATE_MCS_CCK_MSK | (uint32_t)r;
	return IWX_RATE_MCS_ANT_A_MSK | IWX_RATE_MCS_LEGACY_OFDM_MSK | (uint32_t)(r - IWX_RIDX_OFDM);
}

int
iwx_tx(wiphy_t *w, const uint8_t *frame, uint32_t len, const wifi_tx_t *t)
{
	struct iwx_softc *sc = w->priv;
	struct iwx_tx_ring *ring = iwx_frame_ring(sc);
	struct iwx_device_cmd *cmd;
	struct iwx_tx_cmd_gen3 *tx;
	struct iwx_tfh_tfd *desc;
	struct iwx_gen3_bc_tbl_entry *bc = (struct iwx_gen3_bc_tbl_entry *)ring->bc_tbl.vaddr;
	uint16_t flags = IWX_TX_FLAGS_ENCRYPT_DIS;      /* the core did, if it is */
	uint32_t hdrlen, pad, head, offload;
	uint64_t paddr, f;
	int i, tbs;

	if (len < sizeof(struct ieee80211_frame) || len > WIFI_FRAME_MAX)
		return -EINVAL;
	hdrlen = iwx_get_hdrlen(frame);
	if (hdrlen > len)
		return -EINVAL;
	pad = -hdrlen & 3;
	_Static_assert(WIFI_FRAME_MAX <= 4096 && sizeof(cmd->hdr) + sizeof(*tx) + 36 <= sizeof(*cmd),
	    "iwx: a frame has its place");

	f = spin_lock_irq(&sc->lock);
	if (!sc->up || sc->dead || !(sc->sc_flags & IWX_FLAG_TXQ_ACTIVE)) {
		spin_unlock_irq(&sc->lock, f);
		return -ENETDOWN;
	}
	if (ring->queued >= IWX_TX_BODIES) {
		spin_unlock_irq(&sc->lock, f);
		return -ENOBUFS;
	}
	i = ring->cur;
	cmd = &ring->cmd[i];
	memset(cmd, 0, sizeof(*cmd));
	cmd->hdr.code = IWX_TX_CMD;
	cmd->hdr.qid = (uint8_t)ring->qid;
	cmd->hdr.idx = (uint8_t)i;

	tx = (struct iwx_tx_cmd_gen3 *)cmd->data;
	offload = IWX_TX_CMD_OFFLD_MH_SIZE((hdrlen / 2) & IWX_TX_CMD_OFFLD_MH_MASK);
	if (pad)
		offload |= IWX_TX_CMD_OFFLD_PAD;
	if (t->flags & WIFI_TX_EAPOL)
		flags |= IWX_TX_FLAGS_HIGH_PRI;
	/* data to the access point goes at the rate the firmware finds best */
	if ((frame[0] & 0x0c) != 0x08 || (frame[4] & 1) || (t->flags & WIFI_TX_EAPOL) || !sc->bss.assoc) {
		flags |= IWX_TX_FLAGS_CMD_RATE;
		tx->rate_n_flags = htole32(iwx_basic_rate(sc));
	}
	tx->len = htole16(len);
	tx->flags = htole16(flags);
	tx->offload_assist = htole32(offload);
	memcpy(tx->hdr, frame, hdrlen);
	memcpy(ring->body[i % IWX_TX_BODIES].vaddr, frame + hdrlen, len - hdrlen);

	desc = &ring->desc[i];
	memset(desc, 0, sizeof(*desc));
	paddr = ring->cmd_dma.paddr + (uint64_t)i * sizeof(*cmd);
	head = (uint32_t)(sizeof(struct iwx_cmd_header) + sizeof(*tx)) + hdrlen + pad;
	desc->tbs[0].tb_len = htole16(IWX_FIRST_TB_SIZE);
	desc->tbs[0].addr = htole64(paddr);
	desc->tbs[1].tb_len = htole16(head - IWX_FIRST_TB_SIZE);
	desc->tbs[1].addr = htole64(paddr + IWX_FIRST_TB_SIZE);
	tbs = 2;
	if (len > hdrlen) {
		desc->tbs[2].tb_len = htole16(len - hdrlen);
		desc->tbs[2].addr = htole64(ring->body[i % IWX_TX_BODIES].paddr);
		tbs = 3;
	}
	desc->num_tbs = htole16(tbs);
	/* the length, and how many pieces of 64 bytes beyond the first the
	 * descriptor has: with three parts, none */
	_Static_assert(offsetof(struct iwx_tfh_tfd, tbs) + 3 * sizeof(struct iwx_tfh_tb) <= 64, "iwx: tfd");
	bc[i].tfd_offset = htole16(len);

	ring->data[i].status = (t->flags & WIFI_TX_STATUS) != 0;
	ring->data[i].token = t->token;
	ring->cur = (i + 1) % IWX_TX_RING_COUNT;
	ring->cur_hw = (ring->cur_hw + 1) % IWX_TFD_QUEUE_SIZE_MAX_GEN3;
	if (++ring->queued > IWX_TX_RING_HIMARK && !sc->tx_full) {
		sc->tx_full = 1;
		wifi_tx_stop(w);
	}
	smp_wmb();
	IWX_WRITE(sc, IWX_HBUS_TARG_WRPTR, (uint32_t)(ring->qid << 16 | ring->cur_hw));
	spin_unlock_irq(&sc->lock, f);
	return 0;
}

/* all that waited is not going out any more; with nothing of it left in the card */
static void
iwx_forget_frames(struct iwx_softc *sc)
{
	struct iwx_tx_ring *ring = iwx_frame_ring(sc);
	uint64_t f = spin_lock_irq(&sc->lock);

	iwx_txq_advance(sc, ring, (uint16_t)ring->cur_hw, 0);
	spin_unlock_irq(&sc->lock, f);
}

/* Goodbyes get a moment to leave; what is left then is thrown away. */
static int
iwx_flush_sta(struct iwx_softc *sc)
{
	struct iwx_add_sta_cmd drain;
	struct iwx_tx_path_flush_cmd flush = {
		.sta_id = htole32(IWX_STATION), .tid_mask = htole16(0xffff),
	};
	uint32_t status = IWX_ADD_STA_SUCCESS;
	int err;

	for (int i = 0; i < 20 && __atomic_load_n(&iwx_frame_ring(sc)->queued, __ATOMIC_RELAXED) &&
	    !sc->dead; i++)
		ksleep_ms(5);
	if (!iwx_frame_ring(sc)->queued)
		return 0;

	memset(&drain, 0, sizeof(drain));
	drain.mac_id_n_color = IWX_CTXT_ID;
	drain.sta_id = IWX_STATION;
	drain.add_modify = IWX_STA_MODE_MODIFY;
	drain.station_flags = drain.station_flags_msk = htole32(IWX_STA_FLG_DRAIN_FLOW);
	err = iwx_send_cmd_pdu_status(sc, IWX_ADD_STA, sizeof(drain), &drain, &status);
	if (!err)
		err = iwx_send_cmd_pdu(sc, IWX_TXPATH_FLUSH, sizeof(flush), &flush);
	if (!err) {
		drain.station_flags = 0;
		err = iwx_send_cmd_pdu_status(sc, IWX_ADD_STA, sizeof(drain), &drain, &status);
	}
	if (!err && (status & IWX_ADD_STA_STATUS_MASK) != IWX_ADD_STA_SUCCESS)
		err = -EIO;
	/* The firmware tells of every frame it throws away. */
	for (int i = 0; !err && i < 20 && iwx_frame_ring(sc)->queued && !sc->dead; i++)
		ksleep_ms(5);
	return err;
}

/* ---- the send queue ---- */

static int
iwx_queue_ver(struct iwx_softc *sc)
{
	uint8_t v = iwx_lookup_cmd_ver(sc, IWX_DATA_PATH_GROUP, IWX_SCD_QUEUE_CONFIG_CMD);

	return v == IWX_FW_CMD_VER_UNKNOWN ? 0 : v;
}

static int
iwx_enable_txq(struct iwx_softc *sc)
{
	struct iwx_tx_ring *ring = iwx_frame_ring(sc);
	uint8_t buf[sizeof(struct iwx_rx_packet) + sizeof(struct iwx_tx_queue_cfg_rsp)]
	    __attribute__((aligned(8)));
	struct iwx_rx_packet *pkt = (struct iwx_rx_packet *)buf;
	const struct iwx_tx_queue_cfg_rsp *r = (const struct iwx_tx_queue_cfg_rsp *)pkt->data;
	struct iwx_tx_queue_cfg_cmd v0;
	struct iwx_scd_queue_cfg_cmd v3;
	struct iwx_host_cmd hcmd = { .resp = pkt, .resp_max = sizeof(buf) };
	int err, ver = iwx_queue_ver(sc);
	uint64_t f;

	f = spin_lock_irq(&sc->lock);
	iwx_reset_tx_ring(ring);
	spin_unlock_irq(&sc->lock, f);

	if (ver == 0) {
		memset(&v0, 0, sizeof(v0));
		v0.sta_id = IWX_STATION;
		v0.tid = IWX_MGMT_TID;
		v0.flags = htole16(IWX_TX_QUEUE_CFG_ENABLE_QUEUE);
		v0.cb_size = htole32(IWX_TFD_QUEUE_CB_SIZE(IWX_TX_RING_COUNT));
		v0.byte_cnt_addr = htole64(ring->bc_tbl.paddr);
		v0.tfdq_addr = htole64(ring->desc_dma.paddr);
		hcmd.id = IWX_SCD_QUEUE_CFG;
		hcmd.data[0] = &v0;
		hcmd.len[0] = sizeof(v0);
	} else if (ver == 3) {
		memset(&v3, 0, sizeof(v3));
		v3.operation = htole32(IWX_SCD_QUEUE_ADD);
		v3.u.add.tfdq_dram_addr = htole64(ring->desc_dma.paddr);
		v3.u.add.bc_dram_addr = htole64(ring->bc_tbl.paddr);
		v3.u.add.cb_size = htole32(IWX_TFD_QUEUE_CB_SIZE(IWX_TX_RING_COUNT));
		v3.u.add.sta_mask = htole32(1 << IWX_STATION);
		v3.u.add.tid = IWX_MGMT_TID;
		hcmd.id = IWX_WIDE_ID(IWX_DATA_PATH_GROUP, IWX_SCD_QUEUE_CONFIG_CMD);
		hcmd.data[0] = &v3;
		hcmd.len[0] = sizeof(v3);
	} else {
		iwx_err("send queue command of version %d\n", ver);
		return -EOPNOTSUPP;
	}
	err = iwx_send_cmd(sc, &hcmd);
	if (err)
		return err;
	/* The firmware chooses the number; the first free one is ours. */
	if (hcmd.resp_len != sizeof(*r) || le16toh(r->queue_number) != ring->qid ||
	    le16toh(r->write_pointer) != 0) {
		iwx_err("send queue %u at %u, not %d\n", hcmd.resp_len == sizeof(*r) ?
		    le16toh(r->queue_number) : 0, hcmd.resp_len == sizeof(*r) ?
		    le16toh(r->write_pointer) : 0, ring->qid);
		return -EIO;
	}
	iwx_flag(sc, IWX_FLAG_TXQ_ACTIVE, 0);
	return 0;
}

static int
iwx_disable_txq(struct iwx_softc *sc)
{
	struct iwx_scd_queue_cfg_cmd v3;

	if (iwx_queue_ver(sc) != 3)
		return 0;               /* it goes with the station */
	memset(&v3, 0, sizeof(v3));
	v3.operation = htole32(IWX_SCD_QUEUE_REMOVE);
	v3.u.remove.sta_mask = htole32(1 << IWX_STATION);
	v3.u.remove.tid = htole32(IWX_MGMT_TID);
	return iwx_send_cmd_pdu(sc, IWX_WIDE_ID(IWX_DATA_PATH_GROUP, IWX_SCD_QUEUE_CONFIG_CMD),
	    sizeof(v3), &v3);
}

/* ---- the contexts ---- */

static uint32_t
iwx_lmac(struct iwx_softc *sc)
{
	return sc->bss.freq < 5000 || !isset(sc->sc_enabled_capa, IWX_UCODE_TLV_CAPA_CDB_SUPPORT) ?
	    IWX_LMAC_24G_INDEX : IWX_LMAC_5G_INDEX;
}

/* One receive chain and 20 MHz: what the core joins with */
static uint32_t
iwx_rx_chains(struct iwx_softc *sc)
{
	return iwx_fw_valid_rx_ant(sc) << IWX_PHY_RX_CHAIN_VALID_POS |
	    1u << IWX_PHY_RX_CHAIN_CNT_POS | 1u << IWX_PHY_RX_CHAIN_MIMO_CNT_POS;
}

static int
iwx_phy_ctxt_cmd(struct iwx_softc *sc, uint32_t action)
{
	uint8_t ver = iwx_lookup_cmd_ver(sc, IWX_LONG_GROUP, IWX_PHY_CONTEXT_CMD);
	int rlc = iwx_lookup_cmd_ver(sc, IWX_DATA_PATH_GROUP, IWX_RLC_CONFIG_CMD) == 2;
	uint8_t band = sc->bss.freq < 5000 ? IWX_PHY_BAND_24 : IWX_PHY_BAND_5;
	uint8_t ch = iwx_chan_num(sc->bss.freq);
	struct iwx_rlc_config_cmd rc;
	int err;

	if (ver != 3 && ver != 4) {
		iwx_err("channel command of version %u\n", ver);
		return -EOPNOTSUPP;
	}
	/* the channel's part of the command grew, its version did not */
	if (isset(sc->sc_enabled_capa, IWX_UCODE_TLV_CAPA_ULTRA_HB_CHANNELS)) {
		struct iwx_phy_context_cmd_uhb cmd;

		memset(&cmd, 0, sizeof(cmd));
		cmd.id_and_color = IWX_CTXT_ID;
		cmd.action = htole32(action);
		cmd.lmac_id = htole32(iwx_lmac(sc));
		cmd.ci.band = band;
		cmd.ci.channel = htole32(ch);
		cmd.ci.width = IWX_PHY_VHT_CHANNEL_MODE20;
		cmd.ci.ctrl_pos = IWX_PHY_VHT_CTRL_POS_1_BELOW;
		cmd.rxchain_info = rlc ? 0 : htole32(iwx_rx_chains(sc));
		err = iwx_send_cmd_pdu(sc, IWX_PHY_CONTEXT_CMD, sizeof(cmd), &cmd);
	} else {
		struct iwx_phy_context_cmd cmd;

		memset(&cmd, 0, sizeof(cmd));
		cmd.id_and_color = IWX_CTXT_ID;
		cmd.action = htole32(action);
		cmd.lmac_id = htole32(iwx_lmac(sc));
		cmd.ci.band = band;
		cmd.ci.channel = ch;
		cmd.ci.width = IWX_PHY_VHT_CHANNEL_MODE20;
		cmd.ci.ctrl_pos = IWX_PHY_VHT_CTRL_POS_1_BELOW;
		cmd.rxchain_info = rlc ? 0 : htole32(iwx_rx_chains(sc));
		err = iwx_send_cmd_pdu(sc, IWX_PHY_CONTEXT_CMD, sizeof(cmd), &cmd);
	}
	if (err || !rlc || action == IWX_FW_CTXT_ACTION_REMOVE)
		return err;
	memset(&rc, 0, sizeof(rc));
	rc.rlc.rx_chain_info = htole32(iwx_rx_chains(sc));
	return iwx_send_cmd_pdu(sc, IWX_WIDE_ID(IWX_DATA_PATH_GROUP, IWX_RLC_CONFIG_CMD) | 2u << 16,
	    sizeof(rc), &rc);
}

/* The rates acknowledgements are sent with: the basic ones, and below them the
 * mandatory ones (802.11, 9.6). Bits as the core has them. */
static uint32_t
iwx_ack_rates(uint32_t basic)
{
	uint32_t cck = basic & 0xf, ofdm = basic >> IWX_RIDX_OFDM & 0xff;
	int low = cck ? __builtin_ctz(cck) : 4;

	/* no CCK rate basic: 1 Mb/s alone; else all below the lowest */
	cck |= low < 4 ? (1u << low) - 1 : 0;
	cck |= 1;
	low = ofdm ? __builtin_ctz(ofdm) : 0;
	ofdm |= 1u << 0;                        /* 6 */
	if (low > 2)
		ofdm |= 1u << 2;                /* 12 */
	if (low > 4)
		ofdm |= 1u << 4;                /* 24 */
	return cck | ofdm << IWX_RIDX_OFDM;
}

static int
iwx_mac_ctxt_cmd(struct iwx_softc *sc, uint32_t action, int assoc)
{
	static const uint8_t fifo[4] = {        /* best effort, background, video, voice */
		IWX_GEN2_EDCA_TX_FIFO_BE, IWX_GEN2_EDCA_TX_FIFO_BK,
		IWX_GEN2_EDCA_TX_FIFO_VI, IWX_GEN2_EDCA_TX_FIFO_VO,
	};
	const wifi_bss_conf_t *b = &sc->bss;
	struct iwx_mac_ctx_cmd cmd;
	uint32_t rates, filter = IWX_MAC_FILTER_ACCEPT_GRP, off;
	uint64_t f;

	memset(&cmd, 0, sizeof(cmd));
	cmd.id_and_color = IWX_CTXT_ID;
	cmd.action = htole32(action);
	if (action == IWX_FW_CTXT_ACTION_REMOVE)
		return iwx_send_cmd_pdu(sc, IWX_MAC_CONTEXT_CMD, sizeof(cmd), &cmd);
	cmd.mac_type = htole32(IWX_FW_MAC_TYPE_BSS_STA);
	cmd.tsf_id = htole32(IWX_TSF_ID_A);
	memcpy(cmd.node_addr, sc->w.addr, 6);
	memcpy(cmd.bssid_addr, b->bssid, 6);
	rates = iwx_ack_rates(b->basic_rates);
	cmd.cck_rates = htole32(b->freq < 5000 ? rates & 0xf : 0);
	cmd.ofdm_rates = htole32(rates >> IWX_RIDX_OFDM);
	if (b->capab & 0x0020)
		cmd.cck_short_preamble = htole32(IWX_MAC_FLG_SHORT_PREAMBLE);
	if (b->freq >= 5000 || (b->capab & 0x0400))
		cmd.short_slot = htole32(IWX_MAC_FLG_SHORT_SLOT);
	for (int i = 0; i < 4; i++) {
		struct iwx_ac_qos *ac = &cmd.ac[fifo[i]];

		ac->cw_min = htole16((1u << (b->edca[i].cwmin & 15)) - 1);
		ac->cw_max = htole16((1u << (b->edca[i].cwmax & 15)) - 1);
		ac->aifsn = b->edca[i].aifsn;
		ac->fifos_mask = (uint8_t)(1u << fifo[i]);
		ac->edca_txop = htole16(b->edca[i].txop * 32);
	}
	if (b->qos)
		cmd.qos_flags = htole32(IWX_MAC_QOS_FLG_UPDATE_EDCA);
	if (!assoc || !b->aid || !b->dtim)
		filter |= IWX_MAC_FILTER_IN_BEACON;     /* of any network, until we are in one */
	cmd.filter_flags = htole32(filter);

	if (assoc) {
		f = spin_lock_irq(&sc->lock);
		off = (uint32_t)sc->bcn_dtim_count * b->beacon_int * 1024;
		cmd.sta.dtim_time = htole32(sc->bcn_gp2 + off);
		cmd.sta.dtim_tsf = htole64(sc->bcn_tsf + off);
		cmd.sta.assoc_beacon_arrive_time = htole32(sc->bcn_gp2);
		spin_unlock_irq(&sc->lock, f);
	}
	cmd.sta.is_assoc = htole32(assoc);
	cmd.sta.bi = htole32(b->beacon_int);
	cmd.sta.dtim_interval = htole32((uint32_t)b->beacon_int * b->dtim);
	cmd.sta.listen_interval = htole32(10);
	cmd.sta.assoc_id = htole32(b->aid);
	return iwx_send_cmd_pdu(sc, IWX_MAC_CONTEXT_CMD, sizeof(cmd), &cmd);
}

static int
iwx_binding_cmd(struct iwx_softc *sc, uint32_t action)
{
	struct iwx_binding_cmd cmd;
	uint32_t status = 0;
	int err;

	memset(&cmd, 0, sizeof(cmd));
	cmd.id_and_color = IWX_CTXT_ID;
	cmd.action = htole32(action);
	cmd.phy = IWX_CTXT_ID;
	cmd.macs[0] = IWX_CTXT_ID;
	for (int i = 1; i < IWX_MAX_MACS_IN_BINDING; i++)
		cmd.macs[i] = htole32(IWX_FW_CTXT_INVALID);
	cmd.lmac_id = htole32(iwx_lmac(sc));
	err = iwx_send_cmd_pdu_status(sc, IWX_BINDING_CONTEXT_CMD, sizeof(cmd), &cmd, &status);
	return err ? err : status ? -EIO : 0;
}

/* Undo what there is of it. A radio whose firmware died has nothing left. */
static void
iwx_unbind(struct iwx_softc *sc)
{
	uint64_t f;
	int err = 0;

	if (sc->up && !sc->dead) {
		if (sc->sc_flags & IWX_FLAG_BINDING_ACTIVE)
			err = iwx_binding_cmd(sc, IWX_FW_CTXT_ACTION_REMOVE);
		if (!err && (sc->sc_flags & IWX_FLAG_MAC_ACTIVE))
			err = iwx_mac_ctxt_cmd(sc, IWX_FW_CTXT_ACTION_REMOVE, 0);
		if (!err && (sc->sc_flags & IWX_FLAG_PHY_ACTIVE))
			err = iwx_phy_ctxt_cmd(sc, IWX_FW_CTXT_ACTION_REMOVE);
		if (err)
			iwx_broken(sc, "leaving a network", err);
	}
	f = spin_lock_irq(&sc->lock);
	sc->sc_flags &= ~(IWX_FLAG_BINDING_ACTIVE | IWX_FLAG_MAC_ACTIVE | IWX_FLAG_PHY_ACTIVE);
	sc->have_bss = 0;
	memset(&sc->bss, 0, sizeof(sc->bss));
	spin_unlock_irq(&sc->lock, f);
}

/* ---- staying on the channel until the network has taken us ---- */

static void
iwx_unprotect_session(struct iwx_softc *sc)
{
	struct iwx_session_prot_cmd cmd = {
		.id_and_color = IWX_CTXT_ID, .action = htole32(IWX_FW_CTXT_ACTION_REMOVE),
		.conf_id = htole32(IWX_SESSION_PROTECT_CONF_ASSOC),
	};

	/* not if it has ended by itself */
	if (iwx_flag(sc, 0, IWX_FLAG_TE_ACTIVE) & IWX_FLAG_TE_ACTIVE)
		iwx_send_cmd_pdu(sc, IWX_WIDE_ID(IWX_MAC_CONF_GROUP, IWX_SESSION_PROTECTION_CMD),
		    sizeof(cmd), &cmd);
}

static int
iwx_protect_session(struct iwx_softc *sc, uint32_t ms)
{
	uint32_t tu = ms * 1000 / 1024, bi = sc->bss.beacon_int ? sc->bss.beacon_int : 100;
	struct iwx_session_prot_cmd cmd = {
		.id_and_color = IWX_CTXT_ID, .action = htole32(IWX_FW_CTXT_ACTION_ADD),
		.conf_id = htole32(IWX_SESSION_PROTECT_CONF_ASSOC),
	};
	int err;

	if (tu < bi * 9)
		tu = bi * 9;            /* a beacon is needed too */
	cmd.duration_tu = htole32(tu > 5000 ? 5000 : tu);
	iwx_unprotect_session(sc);
	iwx_flag(sc, IWX_FLAG_TE_ACTIVE, 0);
	err = iwx_send_cmd_pdu(sc, IWX_WIDE_ID(IWX_MAC_CONF_GROUP, IWX_SESSION_PROTECTION_CMD),
	    sizeof(cmd), &cmd);
	if (err)
		iwx_flag(sc, 0, IWX_FLAG_TE_ACTIVE);
	return err;
}

/* ---- keys ---- */

static int
iwx_key_cmd(struct iwx_softc *sc, const wifi_key_t *key, int on)
{
	uint8_t ver = iwx_lookup_cmd_ver(sc, IWX_DATA_PATH_GROUP, IWX_SEC_KEY_CMD);
	uint32_t status = IWX_ADD_STA_SUCCESS;
	int err;

	if (ver != 0 && ver != IWX_FW_CMD_VER_UNKNOWN) {
		struct iwx_sec_key_cmd c;
		uint32_t flags = IWX_SEC_KEY_FLAG_CIPHER_CCMP;

		if (!key->pairwise)
			flags |= IWX_SEC_KEY_FLAG_MCAST_KEY;
		memset(&c, 0, sizeof(c));
		c.action = htole32(on ? IWX_FW_CTXT_ACTION_ADD : IWX_FW_CTXT_ACTION_REMOVE);
		if (on) {
			c.u.add.sta_mask = htole32(1 << IWX_STATION);
			c.u.add.key_id = htole32(key->idx);
			c.u.add.key_flags = htole32(flags);
			memcpy(c.u.add.key, key->tk, WIFI_TK_LEN);
		} else {
			c.u.remove.sta_mask = htole32(1 << IWX_STATION);
			c.u.remove.key_id = htole32(key->idx);
			c.u.remove.key_flags = htole32(flags);
		}
		err = iwx_send_cmd_pdu(sc, IWX_WIDE_ID(IWX_DATA_PATH_GROUP, IWX_SEC_KEY_CMD), sizeof(c), &c);
		memset(&c, 0, sizeof(c));
	} else {
		struct iwx_add_sta_key_cmd c;
		uint16_t flags = IWX_STA_KEY_FLG_WEP_KEY_MAP |
		    (uint16_t)((key->idx << IWX_STA_KEY_FLG_KEYID_POS) & IWX_STA_KEY_FLG_KEYID_MSK);

		flags |= on ? IWX_STA_KEY_FLG_CCM : IWX_STA_KEY_NOT_VALID | IWX_STA_KEY_FLG_NO_ENC;
		if (on && !key->pairwise)
			flags |= IWX_STA_KEY_MULTICAST;
		memset(&c, 0, sizeof(c));
		c.common.sta_id = IWX_STATION;
		c.common.key_offset = !key->pairwise;
		c.common.key_flags = htole16(flags);
		if (on)
			memcpy(c.common.key, key->tk, WIFI_TK_LEN);
		err = iwx_send_cmd_pdu_status(sc, IWX_ADD_STA_KEY, sizeof(c), &c, &status);
		if (!err && (status & IWX_ADD_STA_STATUS_MASK) != IWX_ADD_STA_SUCCESS)
			err = -EIO;
		memset(&c, 0, sizeof(c));
	}
	return err;
}

/* The card decrypts; the core encrypts, so that the packet numbers have one who
 * counts them. Without the key the firmware throws away what comes encrypted
 * to a group, so a key it does not take is no small matter: said. */
int
iwx_set_key(wiphy_t *w, wifi_sta_t *sta, wifi_key_t *key, int on)
{
	struct iwx_softc *sc = w->priv;
	int err;

	if (!sta || !sc->up || sc->dead || !(sc->sc_flags & IWX_FLAG_STA_ACTIVE))
		return -EOPNOTSUPP;
	err = iwx_key_cmd(sc, key, on);
	if (err)
		iwx_err("key %u %s: error %d\n", key->idx, on ? "not taken" : "not removed", err);
	if (on && !err)
		key->hw = WIFI_KEY_HW_RX;
	return err;
}

/* ---- what the core asks for ---- */

int
iwx_join(wiphy_t *w, const wifi_bss_conf_t *b, uint32_t ms)
{
	struct iwx_softc *sc = w->priv;
	uint64_t f;
	int err;

	if (!iwx_chan_num(b->freq))
		return -EINVAL;
	/* a firmware that died has no context: all of it again */
	err = iwx_ensure_up(sc);
	if (err)
		return err;
	if (sc->have_bss && sc->bss.freq == b->freq && !memcmp(sc->bss.bssid, b->bssid, 6))
		return iwx_protect_session(sc, ms);     /* the next try */
	if (sc->have_bss)
		iwx_unbind(sc);

	f = spin_lock_irq(&sc->lock);
	sc->bss = *b;
	sc->have_bss = 1;
	sc->bcn_heard = 0;
	spin_unlock_irq(&sc->lock, f);
	err = iwx_phy_ctxt_cmd(sc, IWX_FW_CTXT_ACTION_ADD);
	if (!err) {
		iwx_flag(sc, IWX_FLAG_PHY_ACTIVE, 0);
		err = iwx_mac_ctxt_cmd(sc, IWX_FW_CTXT_ACTION_ADD, 0);
	}
	if (!err) {
		iwx_flag(sc, IWX_FLAG_MAC_ACTIVE, 0);
		err = iwx_binding_cmd(sc, IWX_FW_CTXT_ACTION_ADD);
	}
	if (!err) {
		iwx_flag(sc, IWX_FLAG_BINDING_ACTIVE, 0);
		err = iwx_protect_session(sc, ms);
	}
	if (err) {
		iwx_err("cannot tune to a network (%d)\n", err);
		iwx_unbind(sc);
	}
	return err;
}

void
iwx_leave(wiphy_t *w)
{
	struct iwx_softc *sc = w->priv;

	if (!sc->have_bss)
		return;
	if (sc->up && !sc->dead)
		iwx_unprotect_session(sc);
	iwx_unbind(sc);
}

/* The access point into the firmware's table, with its queue */
static int
iwx_add_sta(struct iwx_softc *sc, const uint8_t *addr)
{
	struct iwx_add_sta_cmd cmd;
	uint32_t status = IWX_ADD_STA_SUCCESS;
	int err;

	memset(&cmd, 0, sizeof(cmd));
	cmd.sta_id = IWX_STATION;
	cmd.station_type = IWX_STA_LINK;
	cmd.mac_id_n_color = IWX_CTXT_ID;
	memcpy(cmd.addr, addr, 6);
	cmd.station_flags_msk = htole32(IWX_STA_FLG_FAT_EN_MSK | IWX_STA_FLG_MIMO_EN_MSK);
	err = iwx_send_cmd_pdu_status(sc, IWX_ADD_STA, sizeof(cmd), &cmd, &status);
	if (!err && (status & IWX_ADD_STA_STATUS_MASK) != IWX_ADD_STA_SUCCESS)
		err = -EIO;
	if (err)
		return err;
	iwx_flag(sc, IWX_FLAG_STA_ACTIVE, 0);
	return iwx_enable_txq(sc);
}

static void
iwx_rm_sta(struct iwx_softc *sc)
{
	struct iwx_rm_sta_cmd cmd;
	int err = 0, had = sc->sc_flags;

	if (sc->up && !sc->dead && (had & IWX_FLAG_STA_ACTIVE)) {
		if (had & IWX_FLAG_TXQ_ACTIVE) {
			err = iwx_flush_sta(sc);
			iwx_flag(sc, 0, IWX_FLAG_TXQ_ACTIVE);
			if (!err)
				err = iwx_disable_txq(sc);
		}
		memset(&cmd, 0, sizeof(cmd));
		cmd.sta_id = IWX_STATION;
		if (!err)
			err = iwx_send_cmd_pdu(sc, IWX_REMOVE_STA, sizeof(cmd), &cmd);
		if (err)
			iwx_broken(sc, "removing the access point", err);
	}
	iwx_flag(sc, 0, IWX_FLAG_TXQ_ACTIVE | IWX_FLAG_STA_ACTIVE);
	iwx_forget_frames(sc);
}

/* How long the card keeps its receive buffer filling before it wakes the host */
static int
iwx_sf_config(struct iwx_softc *sc, int on)
{
	static const uint32_t full[IWX_SF_NUM_SCENARIO][IWX_SF_NUM_TIMEOUT_TYPES] = {
		{ IWX_SF_SINGLE_UNICAST_AGING_TIMER, IWX_SF_SINGLE_UNICAST_IDLE_TIMER },
		{ IWX_SF_AGG_UNICAST_AGING_TIMER, IWX_SF_AGG_UNICAST_IDLE_TIMER },
		{ IWX_SF_MCAST_AGING_TIMER, IWX_SF_MCAST_IDLE_TIMER },
		{ IWX_SF_BA_AGING_TIMER, IWX_SF_BA_IDLE_TIMER },
		{ IWX_SF_TX_RE_AGING_TIMER, IWX_SF_TX_RE_IDLE_TIMER },
	};
	struct iwx_sf_cfg_cmd cmd;

	if (isset(sc->sc_ucode_api, IWX_UCODE_TLV_API_SMART_FIFO_OFFLOAD))
		return 0;
	memset(&cmd, 0, sizeof(cmd));
	cmd.state = htole32(on ? IWX_SF_FULL_ON : IWX_SF_INIT_OFF);
	cmd.watermark[IWX_SF_LONG_DELAY_ON] = htole32(IWX_SF_W_MARK_SCAN);
	cmd.watermark[IWX_SF_FULL_ON] = htole32(on ? IWX_SF_W_MARK_LEGACY : IWX_SF_W_MARK_MIMO2);
	for (int i = 0; i < IWX_SF_NUM_SCENARIO; i++) {
		for (int j = 0; j < IWX_SF_NUM_TIMEOUT_TYPES; j++) {
			cmd.long_delay_timeouts[i][j] = htole32(IWX_SF_LONG_DELAY_AGING_TIMER);
			/* off: 400 and 160 microseconds for all */
			cmd.full_on_timeouts[i][j] = htole32(on ? full[i][j] :
			    j == 0 ? IWX_SF_MCAST_AGING_TIMER_DEF : IWX_SF_MCAST_IDLE_TIMER_DEF);
		}
	}
	return iwx_send_cmd_pdu(sc, IWX_REPLY_SF_CFG_CMD, sizeof(cmd), &cmd);
}

/* The firmware chooses among the rates both sides have. */
static int
iwx_rs_init(struct iwx_softc *sc)
{
	uint32_t id = IWX_WIDE_ID(IWX_DATA_PATH_GROUP, IWX_TLC_MNG_CONFIG_CMD);
	uint16_t rates = sc->bss.rates ? sc->bss.rates : sc->bss.basic_rates;

	if (sc->bss.freq >= 5000)
		rates &= 0xff0;
	if (iwx_lookup_cmd_ver(sc, IWX_DATA_PATH_GROUP, IWX_TLC_MNG_CONFIG_CMD) == 4) {
		struct iwx_tlc_config_cmd_v4 c;

		memset(&c, 0, sizeof(c));
		c.sta_id = IWX_STATION;
		c.max_ch_width = IWX_TLC_MNG_CH_WIDTH_20MHZ;
		c.mode = IWX_TLC_MNG_MODE_NON_HT;
		c.chains = IWX_TLC_MNG_CHAIN_A_MSK;
		c.non_ht_rates = htole16(rates);
		c.max_mpdu_len = htole16(WIFI_FRAME_MAX);
		return iwx_send_cmd_pdu(sc, id, sizeof(c), &c);
	} else {
		struct iwx_tlc_config_cmd_v3 c;

		memset(&c, 0, sizeof(c));
		c.sta_id = IWX_STATION;
		c.max_ch_width = IWX_TLC_MNG_CH_WIDTH_20MHZ;
		c.mode = IWX_TLC_MNG_MODE_NON_HT;
		c.chains = IWX_TLC_MNG_CHAIN_A_MSK;
		c.non_ht_rates = htole16(rates);
		c.max_mpdu_len = htole16(WIFI_FRAME_MAX);
		return iwx_send_cmd_pdu(sc, id, sizeof(c), &c);
	}
}

/* The network took us. */
static int
iwx_run(struct iwx_softc *sc)
{
	struct iwx_mcast_filter_cmd mc;
	struct iwx_mac_power_cmd pw;
	uint32_t alive, ms;
	int err;

	/* The firmware wants to know when the network's beacons come. The interval is the
	 * access point's word: the radio is not held for longer than a second. */
	ms = 3u * (sc->bss.beacon_int ? sc->bss.beacon_int : 100);
	iwx_wait(sc, &sc->bcn_heard, 1, ms > 1000 ? 1000 : ms);
	err = iwx_mac_ctxt_cmd(sc, IWX_FW_CTXT_ACTION_MODIFY, 1);
	if (!err)
		err = iwx_sf_config(sc, 1);
	memset(&mc, 0, sizeof(mc));
	mc.filter_own = 1;
	mc.pass_all = 1;
	memcpy(mc.bssid, sc->bss.bssid, 6);
	if (!err)
		err = iwx_send_cmd_pdu(sc, IWX_MCAST_FILTER_CMD, sizeof(mc), &mc);
	/* awake all the time; a sign of life now and then */
	memset(&pw, 0, sizeof(pw));
	pw.id_and_color = IWX_CTXT_ID;
	alive = (3u * (sc->bss.dtim ? sc->bss.dtim : 1) * sc->bss.beacon_int + 999) / 1000;
	pw.keep_alive_seconds = htole16(alive > 25 ? alive : 25);
	if (!err)
		err = iwx_send_cmd_pdu(sc, IWX_MAC_PM_POWER_TABLE, sizeof(pw), &pw);
	if (!err)
		err = iwx_rs_init(sc);
	return err;
}

void
iwx_bss_changed(wiphy_t *w, const wifi_bss_conf_t *b)
{
	struct iwx_softc *sc = w->priv;
	uint64_t f;
	int was = sc->bss.assoc, err = 0;

	if (!sc->have_bss || !sc->up || sc->dead)
		return;
	if (!b->assoc)
		return;                 /* done when the access point went (iwx_sta_state) */
	f = spin_lock_irq(&sc->lock);
	sc->bss = *b;
	sc->bss.assoc = (uint8_t)was;   /* until the firmware's rate control is ready */
	spin_unlock_irq(&sc->lock, f);
	err = was ? iwx_mac_ctxt_cmd(sc, IWX_FW_CTXT_ACTION_MODIFY, 1) : iwx_run(sc);
	if (err) {
		iwx_broken(sc, "in a network", err);
		return;
	}
	f = spin_lock_irq(&sc->lock);
	sc->bss.assoc = 1;
	spin_unlock_irq(&sc->lock, f);
}

int
iwx_sta_state(wiphy_t *w, wifi_sta_t *sta, int from, int to)
{
	struct iwx_softc *sc = w->priv;
	uint64_t f;
	int err;

	if (from == WIFI_STA_NONE && to == WIFI_STA_AUTH) {
		if (!sc->have_bss || memcmp(sta->addr, sc->bss.bssid, 6))
			return -EINVAL;
		err = iwx_add_sta(sc, sta->addr);
		if (err) {
			iwx_err("the access point is not taken into the table (%d)\n", err);
			iwx_rm_sta(sc);
			return err;
		}
		f = spin_lock_irq(&sc->lock);
		sc->sta = sta;
		spin_unlock_irq(&sc->lock, f);
		return 0;
	}
	if (from == WIFI_STA_ASSOC && to == WIFI_STA_AUTH && sc->bss.assoc) {
		err = 0;
		if (sc->up && !sc->dead) {
			err = iwx_flush_sta(sc);
			if (!err)
				err = iwx_sf_config(sc, 0);
			if (!err)
				err = iwx_mac_ctxt_cmd(sc, IWX_FW_CTXT_ACTION_MODIFY, 0);
			if (err)
				iwx_broken(sc, "out of a network", err);
		}
		f = spin_lock_irq(&sc->lock);
		sc->bss.assoc = 0;
		spin_unlock_irq(&sc->lock, f);
	}
	if (from == WIFI_STA_AUTH && to == WIFI_STA_NONE) {
		f = spin_lock_irq(&sc->lock);
		sc->sta = NULL;
		spin_unlock_irq(&sc->lock, f);
		iwx_rm_sta(sc);
	}
	return 0;
}
