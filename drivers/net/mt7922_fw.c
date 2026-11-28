/* SPDX-License-Identifier: EUPL-1.2 AND ISC */
/*
 * MT7922 firmware container parser (see mt7922_fw.h).
 *
 * Copyright (c) 2026 RasifoX and the Ranix contributors (EUPL-1.2).
 *
 * The record layouts and the mode/option bits follow Linux mt76 (Linux 6.12,
 * drivers/net/wireless/mediatek/mt76/mt76_connac_mcu.{c,h}), under this notice:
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
#include "mt7922_fw.h"

/* Patch header (big-endian fields): build_date[16] platform[4] hw_sw_ver
 * patch_ver checksum(2) rsv(2), then a descriptor: patch_ver subsys feature
 * n_region crc rsv[11]. Sections follow, 64 bytes each: type offs size, then
 * addr len sec_key_idx align_len rsv[9]. */
#define PH_BUILD      0
#define PH_PLATFORM   16
#define PH_HW_SW_VER  20
#define PH_PATCH_VER  24
#define PH_N_REGION   44
#define PS_TYPE       0
#define PS_OFFS       4
#define PS_ADDR       12
#define PS_LEN        16
#define PS_KEY        20

#define PATCH_SEC_TYPE_MASK     0x0000ffffu
#define PATCH_SEC_TYPE_INFO     0x2
#define PATCH_SEC_NOT_SUPPORT   0xffffffffu
#define PATCH_SEC_ENC_S         24
#define PATCH_SEC_ENC_PLAIN     0x00
#define PATCH_SEC_ENC_AES       0x01
#define PATCH_SEC_ENC_SCRAMBLE  0x02
#define PATCH_SEC_AES_KEY_MASK  0xffu

/* RAM trailer (last 36 bytes): chip_id eco n_region format_ver format_flag
 * rsv[2] fw_ver[10] build_date[15] crc(le32). n_region region records of 40
 * bytes sit just before it: decomp_crc decomp_len decomp_blk_sz rsv[4] addr len
 * feature_set type rsv[14] (little-endian). The region data is the start of the
 * file, one region after another, in record order. */
#define RT_CHIP       0
#define RT_ECO        1
#define RT_N_REGION   2
#define RT_FMT_VER    3
#define RT_FMT_FLAG   4
#define RT_FW_VER     7
#define RT_BUILD      17
#define RR_ADDR       16
#define RR_LEN        20
#define RR_FEATURE    24

#define FW_FEATURE_SET_ENCRYPT    0x01
#define FW_FEATURE_SET_KEY_IDX_M  0x06      /* bits 2:1 */
#define FW_FEATURE_ENCRY_MODE     0x10
#define FW_FEATURE_OVERRIDE_ADDR  0x20
#define FW_FEATURE_NON_DL         0x40

static uint32_t be32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0];
}

/* Printable text up to max bytes or the first NUL or control character. */
static void text(char *out, const uint8_t *in, int max)
{
    int i = 0;
    for (; i < max && in[i] >= 0x20 && in[i] < 0x7f; i++) out[i] = (char)in[i];
    out[i] = 0;
}

static void plan_clear(mt_fw_plan_t *p)
{
    uint8_t *b = (uint8_t *)p;
    for (size_t i = 0; i < sizeof *p; i++) b[i] = 0;
}

/* off + len inside n, without overflow. */
static int inside(uint64_t off, uint64_t len, size_t n)
{
    return off <= n && len <= n - off;
}

/* mt76_connac2_get_data_mode, for the MT7921 family (MT7922 is one). */
static int patch_mode(uint32_t info, uint32_t *mode)
{
    *mode = MT_DL_NEED_RSP;
    if (info == PATCH_SEC_NOT_SUPPORT) return 0;
    switch (info >> PATCH_SEC_ENC_S) {
    case PATCH_SEC_ENC_PLAIN:
        return 0;
    case PATCH_SEC_ENC_AES:
        *mode |= MT_DL_ENCRYPT | MT_DL_RESET_SEC_IV |
                 (((info & PATCH_SEC_AES_KEY_MASK) << MT_DL_KEY_IDX_S) & 0x6u);
        return 0;
    case PATCH_SEC_ENC_SCRAMBLE:
        *mode |= MT_DL_ENCRYPT | MT_DL_ENCRY_MODE_SEL | MT_DL_RESET_SEC_IV;
        return 0;
    }
    return MT_FW_EENC;
}

int mt_fw_parse_patch(const uint8_t *d, size_t n, mt_fw_plan_t *p)
{
    plan_clear(p);
    if (n < MT_PATCH_HDR_SZ) return MT_FW_ESHORT;
    text(p->build, d + PH_BUILD, 16);
    text(p->platform, d + PH_PLATFORM, 4);
    p->hw_sw_ver = be32(d + PH_HW_SW_VER);
    p->patch_ver = be32(d + PH_PATCH_VER);
    uint32_t nreg = be32(d + PH_N_REGION);
    if (nreg == 0 || nreg > MT_FW_MAX_CHUNKS) return MT_FW_ECOUNT;
    if (!inside(MT_PATCH_HDR_SZ, (uint64_t)nreg * MT_PATCH_SEC_SZ, n)) return MT_FW_ESHORT;
    for (uint32_t i = 0; i < nreg; i++) {
        const uint8_t *s = d + MT_PATCH_HDR_SZ + i * MT_PATCH_SEC_SZ;
        if ((be32(s + PS_TYPE) & PATCH_SEC_TYPE_MASK) != PATCH_SEC_TYPE_INFO) return MT_FW_ETYPE;
        mt_fw_chunk_t *c = &p->c[i];
        c->addr = be32(s + PS_ADDR);
        c->len  = be32(s + PS_LEN);
        c->off  = be32(s + PS_OFFS);
        if (!c->len || !inside(c->off, c->len, n)) return MT_FW_EBOUNDS;
        int e = patch_mode(be32(s + PS_KEY), &c->mode);
        if (e) return e;
        p->bytes += c->len;
        p->n++;
    }
    return MT_FW_OK;
}

int mt_fw_parse_ram(const uint8_t *d, size_t n, mt_fw_plan_t *p)
{
    plan_clear(p);
    if (n < MT_RAM_TRAILER_SZ) return MT_FW_ESHORT;
    const uint8_t *t = d + n - MT_RAM_TRAILER_SZ;
    p->chip_id = t[RT_CHIP];
    p->eco = t[RT_ECO];
    p->format_ver = t[RT_FMT_VER];
    p->format_flag = t[RT_FMT_FLAG];
    text(p->ver, t + RT_FW_VER, 10);
    text(p->build, t + RT_BUILD, 15);
    uint32_t nreg = t[RT_N_REGION];
    if (nreg == 0 || nreg > MT_FW_MAX_CHUNKS) return MT_FW_ECOUNT;
    uint64_t table = (uint64_t)nreg * MT_RAM_REGION_SZ;
    if (table > n - MT_RAM_TRAILER_SZ) return MT_FW_ESHORT;
    size_t data_end = n - MT_RAM_TRAILER_SZ - (size_t)table;    /* region data ends before the table */
    uint64_t off = 0;
    for (uint32_t i = 0; i < nreg; i++) {
        const uint8_t *r = t - (nreg - i) * MT_RAM_REGION_SZ;
        mt_fw_chunk_t *c = &p->c[i];
        uint8_t fs = r[RR_FEATURE];
        c->addr = le32(r + RR_ADDR);
        c->len  = le32(r + RR_LEN);
        c->off  = (uint32_t)off;
        c->skip = !!(fs & FW_FEATURE_NON_DL);
        if (!inside(off, c->len, data_end)) return MT_FW_EBOUNDS;
        /* mt76_connac_mcu_gen_dl_mode, not the WA processor */
        c->mode = MT_DL_NEED_RSP |
                  ((uint32_t)((fs & FW_FEATURE_SET_KEY_IDX_M) >> 1) << MT_DL_KEY_IDX_S);
        if (fs & FW_FEATURE_SET_ENCRYPT) c->mode |= MT_DL_ENCRYPT | MT_DL_RESET_SEC_IV;
        if (fs & FW_FEATURE_ENCRY_MODE)  c->mode |= MT_DL_ENCRY_MODE_SEL;
        if (!c->skip) {
            if (fs & FW_FEATURE_OVERRIDE_ADDR) {
                p->start_addr = c->addr;
                p->start_option |= MT_FW_START_OVERRIDE;
            }
            p->bytes += c->len;
        }
        off += c->len;
        p->n++;
    }
    return MT_FW_OK;
}

const char *mt_fw_strerror(int e)
{
    switch (e) {
    case MT_FW_OK:      return "ok";
    case MT_FW_ESHORT:  return "short";
    case MT_FW_ECOUNT:  return "region-count";
    case MT_FW_ETYPE:   return "section-type";
    case MT_FW_EBOUNDS: return "region-outside-file";
    case MT_FW_EENC:    return "unknown-encryption";
    }
    return "unknown";
}
