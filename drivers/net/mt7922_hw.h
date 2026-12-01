/* SPDX-License-Identifier: EUPL-1.2 AND ISC */
/*
 * MediaTek MT7922 (PCI 14c3:0616) register access and bring-up, without the
 * platform: the caller supplies BAR0 accessors and a delay, so the same code
 * runs in the kernel (mt7922.c) and against a register model in
 * tests/mt7922_host. Register addresses, the address map and the bring-up
 * order follow Linux mt76 (ISC, Linux 6.12); see mt7922_hw.c.
 */
#ifndef DRIVERS_NET_MT7922_HW_H
#define DRIVERS_NET_MT7922_HW_H

#include <uapi/types.h>

#define MT_BAR0_SIZE      0x100000u    /* the whole map below is in the first 1 MiB */

typedef struct mt_bus {
    uint32_t (*rd)(struct mt_bus *b, uint32_t off);           /* BAR0 offset, 32-bit */
    void     (*wr)(struct mt_bus *b, uint32_t off, uint32_t v);
    void     (*udelay)(uint32_t us);
    void     *priv;
    void     (*wmb)(void);                                    /* order descriptor writes before a kick */
    void     (*master)(struct mt_bus *b);   /* PCI bus mastering on: the card may reach memory from here */
    /* A millisecond wait that gives the CPU away; NULL: udelay spins. Set only
     * where the caller may sleep (the firmware load, in a write) */
    void     (*msleep)(uint32_t ms);
} mt_bus_t;

/* Chip addresses (as in mt76's mt792x_regs.h and mt7921/regs.h). */
#define MT_HW_BOUND         0x70010020u
#define MT_HW_CHIPID        0x70010200u
#define MT_HW_REV           0x70010204u
#define MT_CONN_ON_LPCTL    0x7c060010u
#define  LPCR_HOST_SET_OWN  0x1u
#define  LPCR_HOST_CLR_OWN  0x2u
#define  LPCR_HOST_OWN_SYNC 0x4u
#define MT_CONN_ON_MISC     0x7c0600f0u
#define  MISC_FW_N9_RDY     0x3u
#define MT_CONN_STATUS      0x7c053c10u
#define  CONN_PATCH_DL      0x1u
#define MT_WFSYS_SW_RST_B   0x18000140u   /* MT7921 family, MT7922 included */
#define  WFSYS_SW_RST_B     0x01u
#define  WFSYS_SW_INIT_DONE 0x10u

/* BAR offsets used directly (mt76 MT_WFDMA0 = 0xd4000). */
#define MT_WFDMA0(o)              (0xd4000u + (o))
#define MT_WFDMA0_HOST_INT_STA    MT_WFDMA0(0x200)   /* mt792x regs.h */
#define MT_WFDMA0_HOST_INT_ENA    MT_WFDMA0(0x204)
#define MT_WFDMA0_GLO_CFG         MT_WFDMA0(0x208)
#define  GLO_TX_DMA_EN            0x00000001u
#define  GLO_TX_DMA_BUSY          0x00000002u
#define  GLO_RX_DMA_EN            0x00000004u
#define  GLO_RX_DMA_BUSY          0x00000008u
#define MT_HIF_REMAP_L1           0xfe24cu   /* MT_INFRA(0x24c) */
#define MT_HIF_REMAP_BASE_L1      0x40000u

/* Where a chip address lives in BAR0. */
#define MT_MAP_DIRECT  0     /* *off is the BAR0 offset */
#define MT_MAP_L1      1     /* *off is the offset in the L1 window; *l1 the window base */
#define MT_MAP_NONE   -1     /* not reachable from the host */
int mt_map(uint32_t addr, uint32_t *off, uint32_t *l1);

uint32_t mt_rr(mt_bus_t *b, uint32_t addr);
void     mt_wr(mt_bus_t *b, uint32_t addr, uint32_t v);

/* How far bring-up got. Words for logs and /proc/hwdiag in mt_stage_word. */
enum {
    MT_ST_NONE = 0,      /* no card */
    MT_ST_FOUND,         /* PCI function found, nothing else yet */
    MT_ST_NOBAR,         /* BAR0 missing, I/O, too small, or not mappable */
    MT_ST_DEAD,          /* BAR0 reads all ones: link down or the card is off */
    MT_ST_FWOWN_FAIL,    /* handing the chip to its firmware (SET_OWN) did not sync */
    MT_ST_DRVOWN_FAIL,   /* taking it back for the driver (CLR_OWN) did not sync */
    MT_ST_BADCHIP,       /* chip id is not 0x7922 */
    MT_ST_WFSYS_FAIL,    /* Wi-Fi subsystem reset did not report INIT_DONE */
    MT_ST_DMA_BUSY,      /* WFDMA left running by the last OS would not stop */
    MT_ST_REGS_OK,       /* registers answer, chip identified, subsystem out of reset */
};
const char *mt_stage_word(int st);

typedef struct {
    int      stage;
    uint32_t lpctl_arrival;      /* MT_CONN_ON_LPCTL before anything was written */
    uint32_t glo_arrival;        /* MT_WFDMA0_GLO_CFG after the reset, before it is stopped */
    uint32_t chipid, rev, bound;
    uint32_t misc, conn_status;  /* after the reset: firmware state, patch state */
    uint32_t fwown_tries, drvown_tries;
    uint32_t wfsys_ms;           /* time INIT_DONE took */
} mt_hwinfo_t;

/* Ownership handshake, chip id, Wi-Fi subsystem reset, DMA stop (mt76 order). Registers only:
 * no DMA, no interrupts. Returns the stage reached (also in info->stage). */
int mt_bringup_regs(mt_bus_t *b, mt_hwinfo_t *info);

int mt_drv_own(mt_bus_t *b, uint32_t *tries);
int mt_fw_own(mt_bus_t *b, uint32_t *tries);

#endif
