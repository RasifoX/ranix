/* SPDX-License-Identifier: ISC AND BSD-3-Clause */
/*
 * Adapted for Ranix from OpenBSD sys/dev/pci/if_iwxvar.h, revision 1.50
 * (2026/03/20), OpenBSD git mirror commit 65596250e064. The Intel parts are
 * used under the BSD licence of the two they are offered under. The notices of
 * the original:
 */
/*
 * Copyright (c) 2014 genua mbh <info@genua.de>
 * Copyright (c) 2014 Fixup Software Ltd.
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

#ifndef DRIVERS_NET_IWX_VAR_H
#define DRIVERS_NET_IWX_VAR_H

#include <uapi/types.h>
#include <kernel/errno.h>
#include <kernel/kprintf.h>
#include <kernel/pci.h>
#include <kernel/sync.h>
#include <kernel/work.h>
#include <kernel/net/wifi.h>
#include "iwx_compat.h"
#include "if_iwxreg.h"

#define IWX_NAME "iwx"
#define iwx_err(...)  kprintf(KERN_ERR IWX_NAME ": " __VA_ARGS__)
#define iwx_info(...) kprintf(KERN_INFO IWX_NAME ": " __VA_ARGS__)

#define isset(a, i)  (((a)[(i) / 8] >> ((i) % 8)) & 1)
#define setbit(a, i) ((a)[(i) / 8] |= (uint8_t)(1u << ((i) % 8)))

/* DMA memory: whole pages, contiguous, from the buddy allocator */
struct iwx_dma_info {
	uint8_t *vaddr;
	uint64_t paddr;
	uint32_t size;
	int      order;
};

#define IWX_UCODE_SECT_MAX 69

/* the silicon, as the registers name it */
#define IWX_CFG_MAC_TYPE_SO 0x37
#define IWX_CFG_RF_TYPE_GF  0x10d

struct iwx_fw_onesect {
	const uint8_t *fws_data;
	uint32_t fws_len;
	uint32_t fws_devoff;
};
struct iwx_fw_sects {
	struct iwx_fw_onesect fw_sect[IWX_UCODE_SECT_MAX];
	int fw_count;
};

/* The firmware file; everything below points into fw_rawdata. */
struct iwx_fw_info {
	uint8_t *fw_rawdata;
	size_t   fw_rawsize;
	struct iwx_fw_sects rt;          /* the regular image */
	const uint8_t *iml;              /* the image loader */
	uint32_t iml_len;
	const uint8_t *pnvm;             /* a PNVM inside the file, before the one beside it */
	uint32_t pnvm_len;
	uint8_t *pnvm_file;              /* the .pnvm file */
	size_t   pnvm_file_len;
};

struct iwx_nvm_data {
	uint8_t hw_addr[ETHER_ADDR_LEN];
	int sku_cap_band_24GHz_enable;
	int sku_cap_band_52GHz_enable;
	int sku_cap_mimo_disable;
	int lar_enabled;
	uint8_t valid_tx_ant, valid_rx_ant;
	uint16_t nvm_version;
};

#define IWX_MAX_CMD_TBS_PER_TFD 2
#define IWX_CMD_RESP_MAX 4096

/* One command. resp, if not NULL: a buffer of the caller for the whole answer
 * (header and body); an answer that does not fit is an error. resp_len: the
 * bytes of body it had. */
struct iwx_host_cmd {
	const void *data[IWX_MAX_CMD_TBS_PER_TFD];
	uint16_t len[IWX_MAX_CMD_TBS_PER_TFD];
	uint32_t id;
	struct iwx_rx_packet *resp;
	uint32_t resp_max;          /* size of the buffer */
	uint32_t resp_len;
};

#define IWX_TX_RING_COUNT  IWX_DEFAULT_QUEUE_SIZE
#define IWX_TX_BODIES      64       /* a page for the frame each: at most so many on the way */
#define IWX_TX_RING_LOMARK 40
#define IWX_TX_RING_HIMARK 56

struct iwx_tx_data {
	uint8_t  used;              /* a frame is in it, not yet done */
	uint8_t  status;            /* the core wants to know how it went */
	uint32_t token;
};

/* A send ring. The command queue uses cmd alone; the frame queue also has a
 * page an entry for the body of the frame. */
struct iwx_tx_ring {
	struct iwx_dma_info desc_dma, cmd_dma, bc_tbl;
	struct iwx_tfh_tfd *desc;
	struct iwx_device_cmd *cmd;
	struct iwx_dma_info body[IWX_TX_BODIES];
	struct iwx_tx_data data[IWX_TX_RING_COUNT];
	int qid, queued;
	int cur, cur_hw;            /* the next to fill: here, and as the hardware counts */
	int tail, tail_hw;          /* the oldest not done */
};
#define IWX_NRINGS 2                /* commands, frames */

#define IWX_RX_MQ_RING_COUNT 512
#define IWX_RBUF_SIZE        4096

struct iwx_rx_ring {
	struct iwx_dma_info free_desc_dma, stat_dma, used_desc_dma;
	struct iwx_dma_info buf[IWX_RX_MQ_RING_COUNT];
	uint32_t odd;               /* buffers that came back out of order */
	int cur;
};

#define IWX_FLAG_RFKILL         0x02  /* radio kill switch is set */
#define IWX_FLAG_SCANNING       0x04  /* a scan the core waits for */
#define IWX_FLAG_MAC_ACTIVE     0x08  /* MAC context added to firmware */
#define IWX_FLAG_BINDING_ACTIVE 0x10  /* MAC->PHY binding added to firmware */
#define IWX_FLAG_STA_ACTIVE     0x20  /* AP added to firmware station table */
#define IWX_FLAG_TXQ_ACTIVE     0x40  /* the frame queue is there */
#define IWX_FLAG_TE_ACTIVE      0x80  /* the firmware stays on the channel for a join */
#define IWX_FLAG_PHY_ACTIVE     0x800 /* PHY context added to firmware */

struct iwx_self_init_dram {
	struct iwx_dma_info fw[IWX_UCODE_SECT_MAX];      /* until it says it lives */
	int fw_cnt;
	struct iwx_dma_info paging[IWX_MAX_DRAM_ENTRY];  /* until it stops */
	int paging_cnt;
};

#define IWX_MAX_FW_CMD_VERSIONS 704
#define IWX_NCHANS 51               /* 2.4 and 5 GHz; the core has no 6 GHz */

#define IWX_INIT_COMPLETE 0x01
#define IWX_PNVM_COMPLETE 0x04

struct iwx_softc {
	wiphy_t  w;
	pci_fn_t pci;
	pci_sleep_t	sleep;
	uint8_t *sc_sh;             /* the registers */
	uint8_t  sc_cap_off;        /* PCIe capability */
	int      irq;
	int      registered;

	/* what kind it is */
	uint32_t sc_hw_rev, sc_hw_rf_id;
	uint16_t sc_sdev;
	const char *sc_fwname, *sc_pnvm_name;
	int sc_ltr_delay, sc_xtal_latency, sc_low_latency_xtal;
	int sc_integrated, sc_imr_enabled, sc_ltr_enabled, sc_uhb_supported;

	/* lock: the rings, the answers, the state the interrupt changes. The
	 * registers with an address and a data half are used by the task that
	 * holds the radio (w.mtx) alone. */
	spinlock_t   lock;
	wait_queue_t wait;
	int up;                     /* the firmware runs */
	int dead;                   /* it stopped by itself, or the card did */
	int leak;                   /* the card would not stop: its memory is lost */
	int sc_nic_locks;
	uint32_t sc_fh_init_mask, sc_hw_init_mask, sc_fh_mask, sc_hw_mask;

	workq_t      wq;
	work_t       dead_work;     /* after the firmware died */

	struct iwx_tx_ring txq[IWX_NRINGS];
	struct iwx_dma_info bigcmd; /* a command too long for its place in the ring */
	struct iwx_rx_ring rxq;

	struct iwx_dma_info ctxt_info_dma, prph_scratch_dma, prph_info_dma;
	struct iwx_dma_info iml_dma, pnvm_dma, pnvm_seg_dma[IWX_MAX_DRAM_ENTRY];
	struct iwx_self_init_dram init_dram;
	uint32_t pnvm_size;
	int      pnvm_segs;
	uint32_t sc_pnvm_ver;
	uint32_t sc_sku_id[3];

	/* set by the interrupt, waited for */
	int uc_ok, uc_intr;
	uint32_t uc_lmac_error_event_table, uc_umac_error_event_table;
	int sc_init_complete;
	int cmd_idx;                /* the command under way, -1: none */
	int cmd_done, cmd_failed;
	struct iwx_rx_packet *cmd_resp;   /* where its answer goes */
	uint32_t cmd_resp_max, cmd_resp_len;

	/* from the firmware file */
	struct iwx_fw_info sc_fw;
	char     sc_fwver[32];
	int      sc_capa_max_probe_len, sc_capa_n_scan_channels;
	uint8_t  sc_ucode_api[howmany(IWX_NUM_UCODE_TLV_API, 8)];
	uint8_t  sc_enabled_capa[howmany(IWX_NUM_UCODE_TLV_CAPA, 8)];
	struct iwx_fw_cmd_version cmd_versions[IWX_MAX_FW_CMD_VERSIONS];
	int      n_cmd_versions;
	int      sc_rate_n_flags_version;
	uint32_t sc_fw_phy_config;
	struct iwx_tlv_calib_ctrl sc_default_calib;   /* the regular image's */

	struct iwx_nvm_data sc_nvm;
	wifi_chan_t chans[IWX_NCHANS];
	int         nchans;

	int sc_flags;               /* IWX_FLAG_*, under lock */
	int started;                /* the interface is up */
	int scan_over, scan_aborting;
	work_t scan_watch;          /* a scan that never ends */
	uint32_t unknown;           /* notifications this driver does not know, counted */

	/* the network joined */
	wifi_bss_conf_t bss;
	wifi_sta_t *sta;            /* its access point, while in the firmware's table (lock) */
	int      have_bss;
	uint32_t bcn_gp2;           /* its last beacon: the card's clock, and the sender's */
	uint64_t bcn_tsf;
	uint8_t  bcn_dtim_count;    /* beacons from that one to the next DTIM */
	int      bcn_heard;         /* one was, since the join */
	int      tx_full;           /* the core was told to wait */
};

/* iwx.c: the card, its rings, commands, the interrupt */
int  iwx_dma_contig_alloc(struct iwx_dma_info *dma, uint32_t size);
void iwx_dma_contig_free(struct iwx_softc *sc, struct iwx_dma_info *dma);
int  iwx_wait(struct iwx_softc *sc, const int *what, int bits, uint32_t ms);
int  iwx_nic_lock(struct iwx_softc *sc);
void iwx_nic_unlock(struct iwx_softc *sc);
void iwx_write_umac_prph(struct iwx_softc *sc, uint32_t addr, uint32_t val);
void iwx_enable_interrupts(struct iwx_softc *sc);
void iwx_enable_fwload_interrupt(struct iwx_softc *sc);
int  iwx_start_hw(struct iwx_softc *sc);
int  iwx_nic_init(struct iwx_softc *sc);
void iwx_stop_device(struct iwx_softc *sc);
void iwx_nic_error(struct iwx_softc *sc);
void iwx_reset_tx_ring(struct iwx_tx_ring *ring);
int  iwx_send_cmd(struct iwx_softc *sc, struct iwx_host_cmd *hcmd);
int  iwx_send_cmd_pdu(struct iwx_softc *sc, uint32_t id, uint16_t len, const void *data);
int  iwx_send_cmd_pdu_status(struct iwx_softc *sc, uint32_t id, uint16_t len,
	const void *data, uint32_t *status);
void iwx_gone(struct iwx_softc *sc);   /* with sc->lock */

/* iwx_fw.c: the firmware files, and starting it */
int     iwx_read_firmware(struct iwx_softc *sc);
int     iwx_run_init_mvm_ucode(struct iwx_softc *sc, int readnvm);
void    iwx_init_channel_map(struct iwx_softc *sc, const uint8_t *profile, int width,
	uint32_t n_profile);
void    iwx_fw_info_free(struct iwx_fw_info *fw);
void    iwx_ctxt_info_free(struct iwx_softc *sc);
void    iwx_ctxt_info_free_paging(struct iwx_softc *sc);
uint8_t iwx_lookup_cmd_ver(struct iwx_softc *sc, uint8_t grp, uint8_t cmd);
uint8_t iwx_lookup_notif_ver(struct iwx_softc *sc, uint8_t grp, uint8_t cmd);

/* iwx_rx.c: what the card sends */
void iwx_rx_pkt(struct iwx_softc *sc, uint8_t *buf);
uint32_t iwx_get_hdrlen(const uint8_t *fc);

/* iwx_mac.c: the radio on and off, scans */
void     iwx_attach_thread(void *arg);
void     iwx_dead_work(work_t *wk);
void     iwx_scan_watch(work_t *wk);
void     iwx_endscan(struct iwx_softc *sc, int aborted);
int      iwx_ensure_up(struct iwx_softc *sc);
uint8_t  iwx_chan_num(uint16_t freq);
uint32_t iwx_fw_valid_tx_ant(struct iwx_softc *sc);
uint32_t iwx_fw_valid_rx_ant(struct iwx_softc *sc);

/* iwx_sta.c: a network joined, frames sent */
int  iwx_tx(wiphy_t *w, const uint8_t *frame, uint32_t len, const wifi_tx_t *t);
int  iwx_join(wiphy_t *w, const wifi_bss_conf_t *b, uint32_t ms);
void iwx_bss_changed(wiphy_t *w, const wifi_bss_conf_t *b);
void iwx_leave(wiphy_t *w);
int  iwx_sta_state(wiphy_t *w, wifi_sta_t *sta, int from, int to);
int  iwx_set_key(wiphy_t *w, wifi_sta_t *sta, wifi_key_t *key, int on);
void iwx_txq_advance(struct iwx_softc *sc, struct iwx_tx_ring *ring, uint16_t idx, int acked);

#endif
