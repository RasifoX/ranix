/* SPDX-License-Identifier: EUPL-1.2 AND ISC */
/*
 * MT7922 register access and register-only bring-up (see mt7922_hw.h).
 *
 * What follows Linux mt76 (Linux 6.12, drivers/net/wireless/mediatek/mt76,
 * ISC licence): the host address map (fixed_map in mt7921/pci.c
 * __mt7921_reg_addr, the L1 remap window of mt7921_reg_map_l1), the register
 * addresses and bits (mt792x_regs.h, mt7921/regs.h), and the bring-up order
 * and timeouts of mt7921_pci_probe: firmware own then driver own
 * (mt792xe_mcu_fw_pmctrl, __mt792xe_mcu_drv_pmctrl: 10 tries, 50 x 1 ms each),
 * chip id and revision, Wi-Fi subsystem reset (mt792x_wfsys_reset: 50 ms low,
 * then up to 500 ms for INIT_DONE), interrupts off, WFDMA off
 * (mt792x_dma_disable). The code itself is written for Ranix.
 *
 * Copyright (c) 2026 RasifoX and the Ranix contributors (EUPL-1.2).
 *
 * Parts follow Linux mt76, under this notice:
 *
 * Copyright (C) 2016 Felix Fietkau <nbd@nbd.name>
 * Copyright (C) 2020 MediaTek Inc.
 *
 * Permission to use, copy, modify, and/or distribute this software for any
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
#include "mt7922_hw.h"

/* Chip address ranges with a fixed place in BAR0: { chip base, BAR offset, size }. */
static const struct { uint32_t phys, bar, size; } fixed_map[] = {
    { 0x820d0000, 0x30000, 0x10000 },   /* WF_LMAC_TOP (WF_WTBLON) */
    { 0x820ed000, 0x24800, 0x00800 },   /* WF_LMAC_TOP BN0 (WF_MIB) */
    { 0x820e4000, 0x21000, 0x00400 },   /* WF_LMAC_TOP BN0 (WF_TMAC) */
    { 0x820e7000, 0x21e00, 0x00200 },   /* WF_LMAC_TOP BN0 (WF_DMA) */
    { 0x820eb000, 0x24200, 0x00400 },   /* WF_LMAC_TOP BN0 (WF_LPON) */
    { 0x820e2000, 0x20800, 0x00400 },   /* WF_LMAC_TOP BN0 (WF_AGG) */
    { 0x820e3000, 0x20c00, 0x00400 },   /* WF_LMAC_TOP BN0 (WF_ARB) */
    { 0x820e5000, 0x21400, 0x00800 },   /* WF_LMAC_TOP BN0 (WF_RMAC) */
    { 0x00400000, 0x80000, 0x10000 },   /* WF_MCU_SYSRAM */
    { 0x00410000, 0x90000, 0x10000 },   /* WF_MCU_SYSRAM (configuration) */
    { 0x40000000, 0x70000, 0x10000 },   /* WF_UMAC_SYSRAM */
    { 0x54000000, 0x02000, 0x01000 },   /* WFDMA PCIE0 MCU DMA0 */
    { 0x55000000, 0x03000, 0x01000 },   /* WFDMA PCIE0 MCU DMA1 */
    { 0x58000000, 0x06000, 0x01000 },   /* WFDMA PCIE1 MCU DMA0 (MEM_DMA) */
    { 0x59000000, 0x07000, 0x01000 },   /* WFDMA PCIE1 MCU DMA1 */
    { 0x7c000000, 0xf0000, 0x10000 },   /* CONN_INFRA */
    { 0x7c020000, 0xd0000, 0x10000 },   /* CONN_INFRA, WFDMA */
    { 0x7c060000, 0xe0000, 0x10000 },   /* CONN_INFRA, conn_host_csr_top */
    { 0x80020000, 0xb0000, 0x10000 },   /* WF_TOP_MISC_OFF */
    { 0x81020000, 0xc0000, 0x10000 },   /* WF_TOP_MISC_ON */
    { 0x820c0000, 0x08000, 0x04000 },   /* WF_UMAC_TOP (PLE) */
    { 0x820c8000, 0x0c000, 0x02000 },   /* WF_UMAC_TOP (PSE) */
    { 0x820cc000, 0x0e000, 0x01000 },   /* WF_UMAC_TOP (PP) */
    { 0x820cd000, 0x0f000, 0x01000 },   /* WF_MDP_TOP */
    { 0x74030000, 0x10000, 0x10000 },   /* PCIE_MAC_IREG */
    { 0x820ce000, 0x21c00, 0x00200 },   /* WF_LMAC_TOP (WF_SEC) */
    { 0x820cf000, 0x22000, 0x01000 },   /* WF_LMAC_TOP (WF_PF) */
    { 0x820e0000, 0x20000, 0x00400 },   /* WF_LMAC_TOP BN0 (WF_CFG) */
    { 0x820e1000, 0x20400, 0x00200 },   /* WF_LMAC_TOP BN0 (WF_TRB) */
    { 0x820e9000, 0x23400, 0x00200 },   /* WF_LMAC_TOP BN0 (WF_WTBLOFF) */
    { 0x820ea000, 0x24000, 0x00200 },   /* WF_LMAC_TOP BN0 (WF_ETBF) */
    { 0x820ec000, 0x24600, 0x00200 },   /* WF_LMAC_TOP BN0 (WF_INT) */
    { 0x820f0000, 0xa0000, 0x00400 },   /* WF_LMAC_TOP BN1 (WF_CFG) */
    { 0x820f1000, 0xa0600, 0x00200 },   /* WF_LMAC_TOP BN1 (WF_TRB) */
    { 0x820f2000, 0xa0800, 0x00400 },   /* WF_LMAC_TOP BN1 (WF_AGG) */
    { 0x820f3000, 0xa0c00, 0x00400 },   /* WF_LMAC_TOP BN1 (WF_ARB) */
    { 0x820f4000, 0xa1000, 0x00400 },   /* WF_LMAC_TOP BN1 (WF_TMAC) */
    { 0x820f5000, 0xa1400, 0x00800 },   /* WF_LMAC_TOP BN1 (WF_RMAC) */
    { 0x820f7000, 0xa1e00, 0x00200 },   /* WF_LMAC_TOP BN1 (WF_DMA) */
    { 0x820f9000, 0xa3400, 0x00200 },   /* WF_LMAC_TOP BN1 (WF_WTBLOFF) */
    { 0x820fa000, 0xa4000, 0x00200 },   /* WF_LMAC_TOP BN1 (WF_ETBF) */
    { 0x820fb000, 0xa4200, 0x00400 },   /* WF_LMAC_TOP BN1 (WF_LPON) */
    { 0x820fc000, 0xa4600, 0x00200 },   /* WF_LMAC_TOP BN1 (WF_INT) */
    { 0x820fd000, 0xa4800, 0x00800 },   /* WF_LMAC_TOP BN1 (WF_MIB) */
};

int mt_map(uint32_t addr, uint32_t *off, uint32_t *l1)
{
    if (addr < MT_BAR0_SIZE) { *off = addr; return MT_MAP_DIRECT; }
    for (unsigned i = 0; i < sizeof fixed_map / sizeof fixed_map[0]; i++) {
        if (addr < fixed_map[i].phys) continue;
        uint32_t o = addr - fixed_map[i].phys;
        if (o >= fixed_map[i].size) continue;
        *off = fixed_map[i].bar + o;
        return MT_MAP_DIRECT;
    }
    if ((addr >= 0x18000000u && addr < 0x18c00000u) ||
        (addr >= 0x70000000u && addr < 0x78000000u) ||
        (addr >= 0x7c000000u && addr < 0x7c400000u)) {
        *l1 = addr >> 16;
        *off = addr & 0xffffu;
        return MT_MAP_L1;
    }
    return MT_MAP_NONE;
}

/* The BAR0 offset for addr, moving the L1 window first if it needs it. The
 * read back pushes the window write out before the access (as mt76 does). */
static int bar_off(mt_bus_t *b, uint32_t addr, uint32_t *off)
{
    uint32_t l1 = 0;
    int k = mt_map(addr, off, &l1);
    if (k == MT_MAP_NONE) return -1;
    if (k == MT_MAP_L1) {
        uint32_t v = b->rd(b, MT_HIF_REMAP_L1);
        b->wr(b, MT_HIF_REMAP_L1, (v & ~0xffffu) | l1);
        (void)b->rd(b, MT_HIF_REMAP_L1);
        *off += MT_HIF_REMAP_BASE_L1;
    }
    return 0;
}

uint32_t mt_rr(mt_bus_t *b, uint32_t addr)
{
    uint32_t off;
    if (bar_off(b, addr, &off)) return 0xffffffffu;
    return b->rd(b, off);
}

void mt_wr(mt_bus_t *b, uint32_t addr, uint32_t v)
{
    uint32_t off;
    if (bar_off(b, addr, &off)) return;
    b->wr(b, off, v);
}

static void mt_rmw(mt_bus_t *b, uint32_t addr, uint32_t clr, uint32_t set)
{
    mt_wr(b, addr, (mt_rr(b, addr) & ~clr) | set);
}

static void mdelay(mt_bus_t *b, uint32_t ms) { while (ms--) b->udelay(1000); }

/* Poll addr until (value & mask) == want; tries polls, ms apart. 0 when met. */
static int poll(mt_bus_t *b, uint32_t addr, uint32_t mask, uint32_t want, uint32_t tries, uint32_t ms,
                uint32_t *took)
{
    for (uint32_t i = 0; i < tries; i++) {
        if ((mt_rr(b, addr) & mask) == want) { if (took) *took = i * ms; return 0; }
        mdelay(b, ms);
    }
    return -1;
}

#define OWN_RETRY 10

int mt_fw_own(mt_bus_t *b, uint32_t *tries)
{
    for (uint32_t i = 0; i < OWN_RETRY; i++) {
        *tries = i + 1;
        mt_wr(b, MT_CONN_ON_LPCTL, LPCR_HOST_SET_OWN);
        if (!poll(b, MT_CONN_ON_LPCTL, LPCR_HOST_OWN_SYNC, LPCR_HOST_OWN_SYNC, 50, 1, 0)) return 0;
    }
    return -1;
}

int mt_drv_own(mt_bus_t *b, uint32_t *tries)
{
    for (uint32_t i = 0; i < OWN_RETRY; i++) {
        *tries = i + 1;
        mt_wr(b, MT_CONN_ON_LPCTL, LPCR_HOST_CLR_OWN);
        if (!poll(b, MT_CONN_ON_LPCTL, LPCR_HOST_OWN_SYNC, 0, 50, 1, 0)) return 0;
    }
    return -1;
}

const char *mt_stage_word(int st)
{
    switch (st) {
    case MT_ST_NONE:        return "none";
    case MT_ST_FOUND:       return "found";
    case MT_ST_NOBAR:       return "nobar";
    case MT_ST_DEAD:        return "dead";
    case MT_ST_FWOWN_FAIL:  return "fwown-fail";
    case MT_ST_DRVOWN_FAIL: return "drvown-fail";
    case MT_ST_BADCHIP:     return "badchip";
    case MT_ST_WFSYS_FAIL:  return "wfsys-fail";
    case MT_ST_DMA_BUSY:    return "dma-busy";
    case MT_ST_REGS_OK:     return "regs-ok";
    }
    return "unknown";
}

/* mt792x_dma_disable: these GLO_CFG bits off, then wait for both engines idle. */
#define GLO_OFF (GLO_TX_DMA_EN | GLO_RX_DMA_EN | 0x00008000u /* CSR_DISP_BASE_PTR_CHAIN_EN */ | \
                 0x10000000u /* OMIT_TX_INFO */ | 0x08000000u /* OMIT_RX_INFO */ | \
                 0x00200000u /* OMIT_RX_INFO_PFET2 */)

int mt_bringup_regs(mt_bus_t *b, mt_hwinfo_t *in)
{
    in->lpctl_arrival = mt_rr(b, MT_CONN_ON_LPCTL);
    if (in->lpctl_arrival == 0xffffffffu && b->rd(b, 0) == 0xffffffffu)
        return in->stage = MT_ST_DEAD;
    if (mt_fw_own(b, &in->fwown_tries)) return in->stage = MT_ST_FWOWN_FAIL;
    if (mt_drv_own(b, &in->drvown_tries)) return in->stage = MT_ST_DRVOWN_FAIL;

    in->chipid = mt_rr(b, MT_HW_CHIPID) & 0xffff;
    in->bound  = mt_rr(b, MT_HW_BOUND);
    in->rev    = mt_rr(b, MT_HW_REV) & 0xff;
    if (in->chipid != 0x7922) return in->stage = MT_ST_BADCHIP;

    mt_rmw(b, MT_WFSYS_SW_RST_B, WFSYS_SW_RST_B, 0);
    mdelay(b, 50);
    mt_rmw(b, MT_WFSYS_SW_RST_B, 0, WFSYS_SW_RST_B);
    if (poll(b, MT_WFSYS_SW_RST_B, WFSYS_SW_INIT_DONE, WFSYS_SW_INIT_DONE, 500, 1, &in->wfsys_ms))
        return in->stage = MT_ST_WFSYS_FAIL;

    mt_wr(b, MT_WFDMA0_HOST_INT_ENA, 0);
    in->glo_arrival = mt_rr(b, MT_WFDMA0_GLO_CFG);
    mt_rmw(b, MT_WFDMA0_GLO_CFG, GLO_OFF, 0);
    if (poll(b, MT_WFDMA0_GLO_CFG, GLO_TX_DMA_BUSY | GLO_RX_DMA_BUSY, 0, 100, 1, 0))
        return in->stage = MT_ST_DMA_BUSY;

    in->misc = mt_rr(b, MT_CONN_ON_MISC);
    in->conn_status = mt_rr(b, MT_CONN_STATUS);
    return in->stage = MT_ST_REGS_OK;
}
