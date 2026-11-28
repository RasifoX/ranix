/* SPDX-License-Identifier: EUPL-1.2 AND ISC */
/*
 * MediaTek MT7922 firmware containers: the ROM patch and the RAM code, as
 * shipped in linux-firmware (mediatek/WIFI_MT7922_patch_mcu_1_1_hdr.bin,
 * mediatek/WIFI_RAM_CODE_MT7922_1.bin).
 *
 * The parser turns a file into a download plan: which bytes go to which chip
 * address, with which download mode word, and how the firmware is started.
 * It reads nothing outside the buffer it is given and needs no kernel
 * services, so the same code runs in the kernel and in a host unit test.
 *
 * The container layouts, the mode bits and the start option follow Linux mt76
 * (drivers/net/wireless/mediatek/mt76, ISC licence, Linux 6.12):
 * mt76_connac_mcu.h (struct mt76_connac2_patch_hdr, mt76_connac2_patch_sec,
 * mt76_connac2_fw_trailer, mt76_connac2_fw_region, the FW_FEATURE_*, DL_MODE_*,
 * PATCH_SEC_* and FW_START_* bits, mt76_connac_mcu_gen_dl_mode) and
 * mt76_connac_mcu.c (mt76_connac2_load_patch, mt76_connac2_get_data_mode,
 * mt76_connac_mcu_send_ram_firmware). The code is written for Ranix; see the
 * ISC notice in mt7922_fw.c.
 */
#ifndef DRIVERS_NET_MT7922_FW_H
#define DRIVERS_NET_MT7922_FW_H

#include <uapi/types.h>

/* Download mode word sent with each region (mt76 DL_MODE_*). */
#define MT_DL_ENCRYPT        0x00000001u
#define MT_DL_KEY_IDX_S      1               /* bits 2:1 */
#define MT_DL_RESET_SEC_IV   0x00000008u
#define MT_DL_ENCRY_MODE_SEL 0x00000040u
#define MT_DL_NEED_RSP       0x80000000u

/* FW_START_REQ option (mt76 FW_START_*). */
#define MT_FW_START_OVERRIDE 0x00000001u

/* Parser results. */
#define MT_FW_OK        0
#define MT_FW_ESHORT   -1    /* file shorter than its header or trailer */
#define MT_FW_ECOUNT   -2    /* region count zero or above MT_FW_MAX_CHUNKS */
#define MT_FW_ETYPE    -3    /* a patch section that is not a download section */
#define MT_FW_EBOUNDS  -4    /* a region outside the file */
#define MT_FW_EENC     -5    /* an encryption type this driver does not know */

#define MT_FW_MAX_CHUNKS 16

typedef struct {
    uint32_t addr;       /* chip address the bytes go to */
    uint32_t len;        /* bytes */
    uint32_t off;        /* where they start in the file */
    uint32_t mode;       /* MT_DL_* word for the download request */
    uint8_t  skip;       /* 1: described but not downloaded (RAM region NON_DL) */
} mt_fw_chunk_t;

typedef struct {
    int      n;
    mt_fw_chunk_t c[MT_FW_MAX_CHUNKS];
    uint32_t bytes;          /* sum of the chunks that are downloaded */
    /* patch */
    uint32_t hw_sw_ver;
    uint32_t patch_ver;
    char     platform[5];
    /* RAM code */
    uint8_t  chip_id, eco, format_ver, format_flag;
    uint32_t start_addr;     /* FW_START_REQ address (the override region), else 0 */
    uint32_t start_option;   /* FW_START_REQ option */
    /* both: build date as printed by the vendor tools, NUL-terminated */
    char     ver[11];
    char     build[17];
} mt_fw_plan_t;

/* Sizes of the on-disk records, for tests and bounds checks. */
#define MT_PATCH_HDR_SZ    96
#define MT_PATCH_SEC_SZ    64
#define MT_RAM_TRAILER_SZ  36
#define MT_RAM_REGION_SZ   40

int mt_fw_parse_patch(const uint8_t *d, size_t n, mt_fw_plan_t *p);
int mt_fw_parse_ram(const uint8_t *d, size_t n, mt_fw_plan_t *p);
const char *mt_fw_strerror(int e);

#endif
