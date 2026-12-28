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

/* The firmware: its file, its start, the PNVM (data for this kind of radio that
 * the firmware asks for once it runs), what it says about the card. The files
 * are Intel's and do not come with the kernel. They are read as the word of a
 * stranger: every length is checked against what is left. */
#include "iwx_var.h"
#include <kernel/lib/kfmt.h>
#include <kernel/mm/heap.h>
#include <kernel/vfs.h>

#define IWX_FW_MAX (8u << 20)

uint8_t
iwx_lookup_cmd_ver(struct iwx_softc *sc, uint8_t grp, uint8_t cmd)
{
	for (int i = 0; i < sc->n_cmd_versions; i++)
		if (sc->cmd_versions[i].group == grp && sc->cmd_versions[i].cmd == cmd)
			return sc->cmd_versions[i].cmd_ver;
	return IWX_FW_CMD_VER_UNKNOWN;
}

uint8_t
iwx_lookup_notif_ver(struct iwx_softc *sc, uint8_t grp, uint8_t cmd)
{
	for (int i = 0; i < sc->n_cmd_versions; i++)
		if (sc->cmd_versions[i].group == grp && sc->cmd_versions[i].cmd == cmd)
			return sc->cmd_versions[i].notif_ver;
	return IWX_FW_CMD_VER_UNKNOWN;
}

/* ---- the file ---- */

static uint8_t *
iwx_read_file(const char *path, size_t *len)
{
	vfs_stat_t st = {0};
	uint8_t *buf;
	size_t got = 0;
	int fd;

	if (vfs_stat(path, &st) != 0 || st.size <= 0 || (uint64_t)st.size > IWX_FW_MAX)
		return NULL;
	buf = kmalloc((size_t)st.size);
	if (!buf)
		return NULL;
	fd = vfs_open(path, O_RDONLY, 0);
	while (fd >= 0 && got < (size_t)st.size) {
		ssize_t n = vfs_kread_fd(fd, buf + got, (size_t)st.size - got);
		if (n <= 0)
			break;
		got += (size_t)n;
	}
	if (fd >= 0)
		vfs_close(fd);
	if (got != (size_t)st.size) {
		kfree(buf);
		return NULL;
	}
	*len = got;
	return buf;
}

void
iwx_fw_info_free(struct iwx_fw_info *fw)
{
	kfree(fw->fw_rawdata);
	kfree(fw->pnvm_file);
	memset(fw, 0, sizeof(*fw));
}

static int
iwx_firmware_store_section(struct iwx_fw_sects *fws, const uint8_t *data, uint32_t dlen)
{
	struct iwx_fw_onesect *one = &fws->fw_sect[fws->fw_count];

	if (dlen < sizeof(uint32_t) || fws->fw_count >= IWX_UCODE_SECT_MAX)
		return -EINVAL;
	/* where it goes in the card, then the data */
	memcpy(&one->fws_devoff, data, sizeof(uint32_t));
	one->fws_data = data + sizeof(uint32_t);
	one->fws_len = dlen - (uint32_t)sizeof(uint32_t);
	fws->fw_count++;
	return 0;
}

/* a table of bits, 32 at a time by index: what the firmware can do */
static int
iwx_fw_bits(uint8_t *map, uint32_t nbits, const uint8_t *data, uint32_t len)
{
	uint32_t v[2];

	if (len != sizeof(v))
		return -EINVAL;
	memcpy(v, data, sizeof(v));
	if (v[0] >= nbits / 32)
		return -EINVAL;
	for (uint32_t i = 0; i < 32; i++)
		if (v[1] & (1u << i))
			setbit(map, i + 32 * v[0]);
	return 0;
}

#define IWX_FW_ADDR_CACHE_CONTROL 0xC0000000

/* one record of the file; a kind that is not known is passed over */
static int
iwx_fw_tlv(struct iwx_softc *sc, uint32_t type, const uint8_t *data, uint32_t len)
{
	struct iwx_fw_info *fw = &sc->sc_fw;
	uint32_t v[4] = {0};

	memcpy(v, data, len < sizeof(v) ? len : sizeof(v));
	switch (type) {
	case IWX_UCODE_TLV_SEC_RT:
		return iwx_firmware_store_section(&fw->rt, data, len);
	case IWX_UCODE_TLV_IML:
		fw->iml = data;
		fw->iml_len = len;
		return 0;
	case IWX_UCODE_TLV_PNVM_DATA:
		if (!fw->pnvm) {
			fw->pnvm = data;
			fw->pnvm_len = len;
		}
		return 0;
	case IWX_UCODE_TLV_PROBE_MAX_LEN:
		if (len < 4 || v[0] > IWX_SCAN_OFFLOAD_PROBE_REQ_SIZE)
			return -EINVAL;
		sc->sc_capa_max_probe_len = (int)v[0];
		return 0;
	case IWX_UCODE_TLV_N_SCAN_CHANNELS:
		if (len != 4 || v[0] > 67)
			return -EINVAL;
		sc->sc_capa_n_scan_channels = (int)v[0];
		return 0;
	case IWX_UCODE_TLV_PHY_SKU:
		if (len != 4)
			return -EINVAL;
		sc->sc_fw_phy_config = v[0];
		return 0;
	case IWX_UCODE_TLV_DEF_CALIB:       /* of an image; 0 is the regular one */
		if (len != 4 + sizeof(sc->sc_default_calib))
			return -EINVAL;
		if (v[0] == 0)
			memcpy(&sc->sc_default_calib, data + 4, sizeof(sc->sc_default_calib));
		return 0;
	case IWX_UCODE_TLV_API_CHANGES_SET:
		return iwx_fw_bits(sc->sc_ucode_api, IWX_NUM_UCODE_TLV_API / 32 * 32, data, len);
	case IWX_UCODE_TLV_ENABLED_CAPABILITIES:
		return iwx_fw_bits(sc->sc_enabled_capa, IWX_NUM_UCODE_TLV_CAPA / 32 * 32, data, len);
	case IWX_UCODE_TLV_FW_VERSION:
		if (len != 12)
			return -EINVAL;
		ksnprintf(sc->sc_fwver, sizeof(sc->sc_fwver), "%u.%08x.%u", v[0], v[1], v[2]);
		return 0;
	case IWX_UCODE_TLV_UMAC_DEBUG_ADDRS:
		if (len != sizeof(struct iwx_umac_debug_addrs))
			return -EINVAL;
		sc->uc_umac_error_event_table = v[0] & ~IWX_FW_ADDR_CACHE_CONTROL;
		return 0;
	case IWX_UCODE_TLV_LMAC_DEBUG_ADDRS:
		if (len != sizeof(struct iwx_lmac_debug_addrs))
			return -EINVAL;
		sc->uc_lmac_error_event_table = v[0] & ~IWX_FW_ADDR_CACHE_CONTROL;
		return 0;
	case IWX_UCODE_TLV_CMD_VERSIONS:
		len -= len % sizeof(struct iwx_fw_cmd_version);
		if (sc->n_cmd_versions || len > sizeof(sc->cmd_versions))
			return -EINVAL;
		memcpy(sc->cmd_versions, data, len);
		sc->n_cmd_versions = (int)(len / sizeof(struct iwx_fw_cmd_version));
		return 0;
	}
	return 0;
}

/* Read the file into memory, where it stays for the next start. -ENOENT: it is
 * not there (or not yet: no root file system). */
int
iwx_read_firmware(struct iwx_softc *sc)
{
	struct iwx_fw_info *fw = &sc->sc_fw;
	struct iwx_tlv_ucode_header h;
	const uint8_t *data;
	size_t len;
	int err = -EINVAL;

	if (fw->fw_rawdata)
		return 0;
	fw->fw_rawdata = iwx_read_file(sc->sc_fwname, &fw->fw_rawsize);
	if (!fw->fw_rawdata)
		return -ENOENT;

	sc->sc_capa_n_scan_channels = 40;
	sc->n_cmd_versions = 0;
	memset(sc->sc_enabled_capa, 0, sizeof(sc->sc_enabled_capa));
	memset(sc->sc_ucode_api, 0, sizeof(sc->sc_ucode_api));
	if (fw->fw_rawsize < sizeof(h))
		goto bad;
	memcpy(&h, fw->fw_rawdata, sizeof(h));
	if (h.zero != 0 || le32toh(h.magic) != IWX_TLV_UCODE_MAGIC)
		goto bad;
	data = fw->fw_rawdata + sizeof(h);
	len = fw->fw_rawsize - sizeof(h);
	while (len >= sizeof(struct iwx_ucode_tlv)) {
		uint32_t tl[2];

		memcpy(tl, data, sizeof(tl));
		data += sizeof(tl);
		len -= sizeof(tl);
		if (len < tl[1]) {
			err = -EINVAL;
			goto bad;
		}
		err = iwx_fw_tlv(sc, tl[0], data, tl[1]);
		if (err) {
			iwx_err("record %u of %u bytes in the firmware file is wrong\n", tl[0], tl[1]);
			goto bad;
		}
		if (roundup((size_t)tl[1], 4) > len)
			break;          /* the last one, not filled up */
		data += roundup((size_t)tl[1], 4);
		len -= roundup((size_t)tl[1], 4);
	}
	err = -EINVAL;
	if (!fw->rt.fw_count || !fw->iml_len || fw->iml_len > (1u << 20))
		goto bad;
	return 0;
bad:
	iwx_err("%s is not a firmware for this card\n", sc->sc_fwname);
	iwx_fw_info_free(fw);
	return err;
}

/* ---- starting it ---- */

void
iwx_ctxt_info_free_paging(struct iwx_softc *sc)
{
	struct iwx_self_init_dram *dram = &sc->init_dram;

	for (int i = 0; i < dram->paging_cnt; i++)
		iwx_dma_contig_free(sc, &dram->paging[i]);
	dram->paging_cnt = 0;
	iwx_dma_contig_free(sc, &sc->pnvm_dma);
	for (int i = 0; i < sc->pnvm_segs; i++)
		iwx_dma_contig_free(sc, &sc->pnvm_seg_dma[i]);
	sc->pnvm_segs = 0;
	sc->pnvm_size = 0;
}

/* what the card needs only until the firmware runs */
void
iwx_ctxt_info_free(struct iwx_softc *sc)
{
	struct iwx_self_init_dram *dram = &sc->init_dram;

	for (int i = 0; i < dram->fw_cnt; i++)
		iwx_dma_contig_free(sc, &dram->fw[i]);
	dram->fw_cnt = 0;
	iwx_dma_contig_free(sc, &sc->iml_dma);
}

/* The sections of one processor, from start up to a separator, each in memory
 * of its own; their addresses go to img. Returns how many, or -errno. */
static int
iwx_init_fw_sec(const struct iwx_fw_sects *fws, int start, struct iwx_dma_info *dma,
    int *ndma, int maxdma, uint64_t *img)
{
	int i, err;

	for (i = 0; start + i < fws->fw_count; i++) {
		const struct iwx_fw_onesect *one = &fws->fw_sect[start + i];

		if (one->fws_devoff == IWX_CPU1_CPU2_SEPARATOR_SECTION ||
		    one->fws_devoff == IWX_PAGING_SEPARATOR_SECTION)
			break;
		if (i >= IWX_MAX_DRAM_ENTRY || *ndma >= maxdma || !one->fws_len)
			return -EINVAL;
		err = iwx_dma_contig_alloc(&dma[*ndma], one->fws_len);
		if (err)
			return err;
		memcpy(dma[*ndma].vaddr, one->fws_data, one->fws_len);
		img[i] = htole64(dma[*ndma].paddr);
		(*ndma)++;
	}
	return i;
}

static int
iwx_load_sections(struct iwx_softc *sc, struct iwx_context_info_dram *ctxt)
{
	struct iwx_self_init_dram *dram = &sc->init_dram;
	const struct iwx_fw_sects *fws = &sc->sc_fw.rt;
	uint64_t *img = kmalloc(3 * IWX_MAX_DRAM_ENTRY * sizeof(uint64_t));
	int lmac, umac = 0, paging = 0, err = 0;

	if (!img)
		return -ENOMEM;
	memset(img, 0, 3 * IWX_MAX_DRAM_ENTRY * sizeof(uint64_t));
	/* the lmac's, a separator, the umac's, a separator, the paging memory */
	lmac = iwx_init_fw_sec(fws, 0, dram->fw, &dram->fw_cnt, IWX_UCODE_SECT_MAX, img);
	if (lmac >= 0)
		umac = iwx_init_fw_sec(fws, lmac + 1, dram->fw, &dram->fw_cnt,
		    IWX_UCODE_SECT_MAX, img + IWX_MAX_DRAM_ENTRY);
	if (lmac >= 0 && umac >= 0)
		paging = iwx_init_fw_sec(fws, lmac + umac + 2, dram->paging, &dram->paging_cnt,
		    IWX_MAX_DRAM_ENTRY, img + 2 * IWX_MAX_DRAM_ENTRY);
	if (lmac <= 0 || umac <= 0 || paging < 0)
		err = lmac < 0 ? lmac : umac < 0 ? umac : paging < 0 ? paging : -EINVAL;
	memcpy(ctxt->lmac_img, img, sizeof(ctxt->lmac_img));
	memcpy(ctxt->umac_img, img + IWX_MAX_DRAM_ENTRY, sizeof(ctxt->umac_img));
	memcpy(ctxt->virtual_img, img + 2 * IWX_MAX_DRAM_ENTRY, sizeof(ctxt->virtual_img));
	kfree(img);
	return err;
}

/* Describe the host's memory to the card and let its boot ROM fetch the image
 * loader, which fetches the rest. */
static int
iwx_ctxt_info_gen3_init(struct iwx_softc *sc)
{
	struct iwx_context_info_gen3 *ci = (struct iwx_context_info_gen3 *)sc->ctxt_info_dma.vaddr;
	struct iwx_prph_scratch *ps = (struct iwx_prph_scratch *)sc->prph_scratch_dma.vaddr;
	struct iwx_prph_scratch_ctrl_cfg *ctrl = &ps->ctrl_cfg;
	uint32_t flags;
	int err;

	err = iwx_dma_contig_alloc(&sc->iml_dma, sc->sc_fw.iml_len);
	if (err)
		return err;
	memcpy(sc->iml_dma.vaddr, sc->sc_fw.iml, sc->sc_fw.iml_len);

	memset(ps, 0, sizeof(*ps));
	ctrl->version.version = 0;
	ctrl->version.mac_id = htole16(IWX_READ(sc, IWX_CSR_HW_REV));
	ctrl->version.size = htole16(sizeof(*ps) / 4);
	flags = IWX_PRPH_SCRATCH_RB_SIZE_4K | IWX_PRPH_SCRATCH_MTR_MODE |
	    (IWX_PRPH_MTR_FORMAT_256B & IWX_PRPH_SCRATCH_MTR_FORMAT);
	if (sc->sc_imr_enabled)
		flags |= IWX_PRPH_SCRATCH_IMR_DEBUG_EN;
	ctrl->control.control_flags = htole32(flags);
	ctrl->rbd_cfg.free_rbd_addr = htole64(sc->rxq.free_desc_dma.paddr);
	err = iwx_load_sections(sc, &ps->dram);
	if (err)
		return err;

	memset(ci, 0, sizeof(*ci));
	ci->prph_info_base_addr = htole64(sc->prph_info_dma.paddr);
	ci->prph_scratch_base_addr = htole64(sc->prph_scratch_dma.paddr);
	ci->prph_scratch_size = htole32(sizeof(*ps));
	ci->cr_head_idx_arr_base_addr = htole64(sc->rxq.stat_dma.paddr);
	ci->tr_tail_idx_arr_base_addr = htole64(sc->prph_info_dma.paddr + 2048);
	ci->cr_tail_idx_arr_base_addr = htole64(sc->prph_info_dma.paddr + 3072);
	ci->mtr_base_addr = htole64(sc->txq[IWX_DQA_CMD_QUEUE].desc_dma.paddr);
	ci->mcr_base_addr = htole64(sc->rxq.used_desc_dma.paddr);
	ci->mtr_size = htole16(IWX_TFD_QUEUE_CB_SIZE(IWX_TX_RING_COUNT));
	ci->mcr_size = htole16(IWX_RX_QUEUE_CB_SIZE(IWX_MQ_RX_TABLE_SIZE));
	smp_wmb();

	IWX_WRITE(sc, IWX_CSR_CTXT_INFO_ADDR, (uint32_t)sc->ctxt_info_dma.paddr);
	IWX_WRITE(sc, IWX_CSR_CTXT_INFO_ADDR + 4, (uint32_t)(sc->ctxt_info_dma.paddr >> 32));
	IWX_WRITE(sc, IWX_CSR_IML_DATA_ADDR, (uint32_t)sc->iml_dma.paddr);
	IWX_WRITE(sc, IWX_CSR_IML_DATA_ADDR + 4, (uint32_t)(sc->iml_dma.paddr >> 32));
	IWX_WRITE(sc, IWX_CSR_IML_SIZE_ADDR, sc->sc_fw.iml_len);
	IWX_SETBITS(sc, IWX_CSR_CTXT_INFO_BOOT_CTRL, IWX_CSR_AUTO_FUNC_BOOT_ENA);

	if (!iwx_nic_lock(sc))
		return -EBUSY;
	iwx_write_umac_prph(sc, IWX_UREG_CPU_INIT_RUN, 1);
	iwx_nic_unlock(sc);
	return 0;
}

static int
iwx_start_fw(struct iwx_softc *sc)
{
	uint64_t f;
	int err;

	/* what a kill switch left */
	IWX_WRITE(sc, IWX_CSR_UCODE_DRV_GP1_CLR, IWX_CSR_UCODE_SW_BIT_RFKILL);
	IWX_WRITE(sc, IWX_CSR_UCODE_DRV_GP1_CLR, IWX_CSR_UCODE_DRV_GP1_BIT_CMD_BLOCKED);
	err = iwx_nic_init(sc);
	if (err)
		return err;

	f = spin_lock_irq(&sc->lock);
	sc->uc_intr = sc->uc_ok = 0;
	sc->sc_init_complete = 0;
	sc->dead = 0;
	sc->up = 1;
	spin_unlock_irq(&sc->lock, f);
	iwx_enable_fwload_interrupt(sc);

	err = iwx_ctxt_info_gen3_init(sc);
	if (!err)
		err = iwx_wait(sc, &sc->uc_intr, 1, 2000);
	if (!err && !sc->uc_ok)
		err = -EIO;
	if (err)
		return err;             /* the memory goes when the card has stopped */
	iwx_ctxt_info_free(sc);
	return 0;
}

/* ---- the PNVM ---- */

struct iwx_seg { const uint8_t *data; uint32_t len; };

/* the pieces found, for the card: by a table of them, or in one */
static int
iwx_pnvm_setup(struct iwx_softc *sc, const struct iwx_seg *seg, int nseg)
{
	struct iwx_prph_scratch *ps = (struct iwx_prph_scratch *)sc->prph_scratch_dma.vaddr;
	int err, table = isset(sc->sc_enabled_capa, IWX_UCODE_TLV_CAPA_FRAGMENTED_PNVM_IMG);
	uint32_t size = 0, off = 0;

	for (int i = 0; i < nseg; i++)
		size += seg[i].len;     /* parts of one file: no overflow */
	err = iwx_dma_contig_alloc(&sc->pnvm_dma,
	    table ? (uint32_t)sizeof(struct iwx_pnvm_info_dram) : size);
	for (int i = 0; !err && i < nseg; i++) {
		uint64_t addr;

		if (!table) {
			memcpy(sc->pnvm_dma.vaddr + off, seg[i].data, seg[i].len);
			off += seg[i].len;
			continue;
		}
		err = iwx_dma_contig_alloc(&sc->pnvm_seg_dma[i], seg[i].len);
		if (err)
			break;
		sc->pnvm_segs++;
		memcpy(sc->pnvm_seg_dma[i].vaddr, seg[i].data, seg[i].len);
		addr = htole64(sc->pnvm_seg_dma[i].paddr);
		memcpy(sc->pnvm_dma.vaddr + (size_t)i * 8, &addr, 8);
	}
	if (err)
		return err;             /* freed when the card stops */
	sc->pnvm_size = size;
	ps->ctrl_cfg.pnvm_cfg.pnvm_base_addr = htole64(sc->pnvm_dma.paddr);
	ps->ctrl_cfg.pnvm_cfg.pnvm_size = htole32(size);
	smp_wmb();
	return 0;
}

/* The part of one SKU: good if it names this MAC and radio. */
static int
iwx_pnvm_handle_section(struct iwx_softc *sc, const uint8_t *data, size_t len)
{
	struct iwx_seg seg[IWX_MAX_DRAM_ENTRY];
	uint32_t tl[2], v[2], ver = 0;
	int nseg = 0, match = 0;

	while (len >= sizeof(tl)) {
		memcpy(tl, data, sizeof(tl));
		data += sizeof(tl);
		len -= sizeof(tl);
		if (len < tl[1])
			return -EINVAL;
		v[0] = v[1] = 0;
		memcpy(v, data, tl[1] < sizeof(v) ? tl[1] : sizeof(v));
		if (tl[0] == IWX_UCODE_TLV_PNVM_SKU)
			break;          /* the next one's */
		if (tl[0] == IWX_UCODE_TLV_PNVM_VERSION && tl[1] >= 4) {
			ver = v[0];
		} else if (tl[0] == IWX_UCODE_TLV_HW_TYPE && tl[1] >= 4) {
			if ((v[0] & 0xffff) == IWX_CSR_HW_REV_TYPE(sc->sc_hw_rev) &&
			    v[0] >> 16 == IWX_CSR_HW_RFID_TYPE(sc->sc_hw_rf_id))
				match = 1;
		} else if (tl[0] == IWX_UCODE_TLV_SEC_RT && tl[1] > sizeof(struct iwx_pnvm_section) &&
		    v[0] != 0xddddeeee) {
			if (nseg >= IWX_MAX_DRAM_ENTRY)
				return -EINVAL;
			seg[nseg].data = data + sizeof(struct iwx_pnvm_section);
			seg[nseg++].len = tl[1] - (uint32_t)sizeof(struct iwx_pnvm_section);
		}
		if (roundup((size_t)tl[1], 4) > len)
			break;
		data += roundup((size_t)tl[1], 4);
		len -= roundup((size_t)tl[1], 4);
	}
	if (!match || !nseg)
		return -ENOENT;
	sc->sc_pnvm_ver = ver;
	return iwx_pnvm_setup(sc, seg, nseg);
}

static int
iwx_pnvm_parse(struct iwx_softc *sc, const uint8_t *data, size_t len)
{
	uint32_t tl[2], sku[3];

	while (len >= sizeof(tl)) {
		memcpy(tl, data, sizeof(tl));
		data += sizeof(tl);
		len -= sizeof(tl);
		if (len < tl[1] || roundup((size_t)tl[1], 4) > len)
			return -EINVAL;
		memset(sku, 0, sizeof(sku));
		memcpy(sku, data, tl[1] < sizeof(sku) ? tl[1] : sizeof(sku));
		data += roundup((size_t)tl[1], 4);
		len -= roundup((size_t)tl[1], 4);
		if (tl[0] == IWX_UCODE_TLV_PNVM_SKU && memcmp(sku, sc->sc_sku_id, sizeof(sku)) == 0) {
			int err = iwx_pnvm_handle_section(sc, data, len);
			if (err != -ENOENT)
				return err;
		}
	}
	return -ENOENT;
}

/* The firmware runs but waits for this. Without the right part it is told to go
 * on, and then keeps to what the radio may do anywhere. */
static int
iwx_load_pnvm(struct iwx_softc *sc)
{
	struct iwx_fw_info *fw = &sc->sc_fw;
	int err;

	if (!sc->sc_sku_id[0] && !sc->sc_sku_id[1] && !sc->sc_sku_id[2])
		return 0;
	if (!fw->pnvm && !fw->pnvm_file) {
		fw->pnvm_file = iwx_read_file(sc->sc_pnvm_name, &fw->pnvm_file_len);
		if (!fw->pnvm_file)
			iwx_err("cannot read %s\n", sc->sc_pnvm_name);
	}
	err = fw->pnvm ? iwx_pnvm_parse(sc, fw->pnvm, fw->pnvm_len) :
	    fw->pnvm_file ? iwx_pnvm_parse(sc, fw->pnvm_file, fw->pnvm_file_len) : -ENOENT;
	if (err == -ENOENT)
		iwx_info("no PNVM for this radio (SKU %x %x %x)\n",
		    sc->sc_sku_id[0], sc->sc_sku_id[1], sc->sc_sku_id[2]);
	else if (err)
		return err;

	if (!iwx_nic_lock(sc))
		return -EBUSY;
	iwx_write_umac_prph(sc, IWX_UREG_DOORBELL_TO_ISR6, IWX_UREG_DOORBELL_TO_ISR6_PNVM);
	err = iwx_wait(sc, &sc->sc_init_complete, IWX_PNVM_COMPLETE, 2000);
	iwx_nic_unlock(sc);
	if (err)
		iwx_err("the firmware does not take the PNVM (%d)\n", err);
	return err;
}

/* ---- what the card is ---- */

static int
iwx_is_valid_mac_addr(const uint8_t *a)
{
	static const uint8_t reserved[6] = { 0x02, 0xcc, 0xaa, 0xff, 0xee, 0x00 };
	static const uint8_t none[6];

	return !(a[0] & 1) && memcmp(a, none, 6) && memcmp(a, reserved, 6);
}

static void
iwx_set_mac_addr_from_csr(struct iwx_softc *sc, uint8_t *a)
{
	/* what the maker of the machine set, else what is in the chip */
	static const uint16_t at[2] = { 0x388, 0x380 };

	memset(a, 0, 6);
	if (!iwx_nic_lock(sc))
		return;
	for (int i = 0; i < 2 && !iwx_is_valid_mac_addr(a); i++) {
		uint32_t lo = IWX_READ(sc, at[i]), hi = IWX_READ(sc, at[i] + 4);

		a[0] = (uint8_t)(lo >> 24);
		a[1] = (uint8_t)(lo >> 16);
		a[2] = (uint8_t)(lo >> 8);
		a[3] = (uint8_t)lo;
		a[4] = (uint8_t)(hi >> 8);
		a[5] = (uint8_t)hi;
	}
	iwx_nic_unlock(sc);
}

static const uint8_t iwx_nvm_channels[IWX_NCHANS] = {
	1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14,
	36, 40, 44, 48, 52, 56, 60, 64, 68, 72, 76, 80, 84, 88, 92,
	96, 100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
	149, 153, 157, 161, 165, 169, 173, 177, 181,
};

/* the channels that are allowed, by n words of so many bytes from the firmware */
void
iwx_init_channel_map(struct iwx_softc *sc, const uint8_t *profile, int width, uint32_t n_profile)
{
	sc->nchans = 0;
	for (int i = 0; i < IWX_NCHANS && (uint32_t)i < n_profile; i++) {
		int n = iwx_nvm_channels[i], ghz5 = i >= 14;
		wifi_chan_t *c = &sc->chans[sc->nchans];
		uint32_t fl = 0;

		memcpy(&fl, profile + (size_t)(i * width), (size_t)width);
		if (!(fl & IWX_NVM_CHANNEL_VALID) ||
		    !(ghz5 ? sc->sc_nvm.sku_cap_band_52GHz_enable : sc->sc_nvm.sku_cap_band_24GHz_enable))
			continue;
		c->freq = (uint16_t)(ghz5 ? 5000 + 5 * n : n == 14 ? 2484 : 2407 + 5 * n);
		c->flags = (uint8_t)((fl & IWX_NVM_CHANNEL_ACTIVE ? 0 : WIFI_CHAN_NO_IR) |
		    (fl & IWX_NVM_CHANNEL_RADAR ? WIFI_CHAN_RADAR : 0));
		c->max_dbm = 20;        /* the firmware keeps to the real limit */
		sc->nchans++;
	}
}

static int
iwx_nvm_get(struct iwx_softc *sc)
{
	struct iwx_nvm_get_info cmd = {0};
	struct iwx_nvm_data *nvm = &sc->sc_nvm;
	int v4 = isset(sc->sc_ucode_api, IWX_UCODE_TLV_API_REGULATORY_NVM_INFO);
	uint32_t len = v4 ? sizeof(struct iwx_nvm_get_info_rsp) : sizeof(struct iwx_nvm_get_info_rsp_v3);
	struct iwx_host_cmd hcmd = {
		.id = IWX_WIDE_ID(IWX_REGULATORY_AND_NVM_GROUP, IWX_NVM_GET_INFO),
		.data = { &cmd }, .len = { sizeof(cmd) },
		.resp_max = (uint32_t)sizeof(struct iwx_rx_packet) + len,
	};
	const struct iwx_nvm_get_info_rsp *rsp;
	uint32_t fl;
	int err;

	hcmd.resp = kmalloc(hcmd.resp_max);
	if (!hcmd.resp)
		return -ENOMEM;
	err = iwx_send_cmd(sc, &hcmd);
	if (!err && hcmd.resp_len != len)
		err = -EIO;
	if (err)
		goto out;
	memset(nvm, 0, sizeof(*nvm));
	iwx_set_mac_addr_from_csr(sc, nvm->hw_addr);
	if (!iwx_is_valid_mac_addr(nvm->hw_addr)) {
		iwx_err("the card has no address\n");
		err = -EINVAL;
		goto out;
	}
	rsp = (const struct iwx_nvm_get_info_rsp *)hcmd.resp->data;
	nvm->nvm_version = le16toh(rsp->general.nvm_version);
	fl = le32toh(rsp->mac_sku.mac_sku_flags);
	nvm->sku_cap_band_24GHz_enable = !!(fl & IWX_NVM_MAC_SKU_FLAGS_BAND_2_4_ENABLED);
	nvm->sku_cap_band_52GHz_enable = !!(fl & IWX_NVM_MAC_SKU_FLAGS_BAND_5_2_ENABLED);
	nvm->sku_cap_mimo_disable = !!(fl & IWX_NVM_MAC_SKU_FLAGS_MIMO_DISABLED);
	nvm->valid_tx_ant = (uint8_t)le32toh(rsp->phy_sku.tx_chains);
	nvm->valid_rx_ant = (uint8_t)le32toh(rsp->phy_sku.rx_chains);
	nvm->lar_enabled = rsp->regulatory.lar_enabled &&
	    isset(sc->sc_enabled_capa, IWX_UCODE_TLV_CAPA_LAR_SUPPORT);
	if (v4)
		iwx_init_channel_map(sc, (const uint8_t *)rsp +
		    offsetof(struct iwx_nvm_get_info_rsp, regulatory.channel_profile), 4, IWX_NUM_CHANNELS);
	else
		iwx_init_channel_map(sc, (const uint8_t *)rsp +
		    offsetof(struct iwx_nvm_get_info_rsp_v3, regulatory.channel_profile), 2, IWX_NUM_CHANNELS_V1);
	if (!sc->nchans)
		err = -EINVAL;
out:
	kfree(hcmd.resp);
	return err;
}

/* From a card that is awake (iwx_start_hw) to a firmware that takes commands. */
int
iwx_run_init_mvm_ucode(struct iwx_softc *sc, int readnvm)
{
	struct iwx_nvm_access_complete_cmd nvm_complete = {0};
	struct iwx_init_extended_cfg_cmd init_cfg = { .init_flags = htole32(IWX_INIT_NVM) };
	uint8_t ver;
	int err;

	err = iwx_read_firmware(sc);
	if (err)
		return err;
	err = iwx_start_fw(sc);
	if (err) {
		iwx_err("the firmware does not come alive (%d)\n", err);
		return err;
	}
	err = iwx_load_pnvm(sc);
	if (err)
		return err;
	iwx_enable_interrupts(sc);
	ver = iwx_lookup_notif_ver(sc, IWX_LONG_GROUP, IWX_TX_CMD);
	sc->sc_rate_n_flags_version = ver != IWX_FW_CMD_VER_UNKNOWN && ver > 6 ? 2 : 1;

	/* it calibrates the radio now, then says it is done */
	err = iwx_send_cmd_pdu(sc, IWX_WIDE_ID(IWX_SYSTEM_GROUP, IWX_INIT_EXTENDED_CFG_CMD),
	    sizeof(init_cfg), &init_cfg);
	if (!err)
		err = iwx_send_cmd_pdu(sc, IWX_WIDE_ID(IWX_REGULATORY_AND_NVM_GROUP,
		    IWX_NVM_ACCESS_COMPLETE), sizeof(nvm_complete), &nvm_complete);
	if (!err)
		err = iwx_wait(sc, &sc->sc_init_complete, IWX_INIT_COMPLETE, 2000);
	if (err) {
		iwx_err("the firmware does not finish its start (%d)\n", err);
		return err;
	}
	return readnvm ? iwx_nvm_get(sc) : 0;
}
