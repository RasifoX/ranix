/* SPDX-License-Identifier: EUPL-1.2 AND ISC */
/*
 * MT7922 DMA rings and MCU messages, and the firmware boot built on them
 * (step 2). Platform-free like mt7922_hw.c: the bus supplies DMA memory and a
 * write barrier, so the host test runs it against a model of the card's WFDMA
 * engine and its microcontroller. Ring layout, message format and boot order
 * follow Linux mt76 (ISC, Linux 6.12); see mt7922_mcu.c.
 */
#ifndef DRIVERS_NET_MT7922_MCU_H
#define DRIVERS_NET_MT7922_MCU_H

#include "mt7922_hw.h"
#include "mt7922_fw.h"

/* Descriptor (struct mt76_desc): buf0, ctrl, buf1, info; 16 bytes. */
#define MT_DMA_CTL_SD_LEN0_S   16
#define MT_DMA_CTL_SD_LEN0_M   0x3fff0000u
#define MT_DMA_CTL_LAST_SEC0   0x40000000u
#define MT_DMA_CTL_DMA_DONE    0x80000000u

/* Rings this step uses (mt7921/pci.c mt7921_dma_init). */
#define MT_TX_RING_BASE        MT_WFDMA0(0x300)
#define MT_RX_RING_BASE        MT_WFDMA0(0x500)
#define MT_TXQ_FWDL            16
#define MT_TXQ_MCU_WM          17
#define MT_RXQ_MCU_EV          0          /* events before the RAM code runs */
#define MT_RXQ_MCU_EV2         4          /* events after (mt76 "MCU_WA" queue at 0x540) */

#define MT_TX_RINGS            18         /* WFDMA0 ring register sets: TX 0-17, RX 0-7 */
#define MT_RX_RINGS            8
#define MT_PARK_N              16
#define MT_TX_N                16
#define MT_TX_BUF              4352       /* a 64-byte header + a 4096-byte chunk, rounded */
#define MT_RX_N                16
#define MT_RX_BUF              2048       /* mt76 MT_RX_BUF_SIZE */

typedef struct {
    uint32_t regs;                 /* BAR offset: desc_base, ring_size, cpu_idx, dma_idx */
    uint16_t n, head, tail;
    volatile uint32_t *desc;       /* n x 4 words */
    uint64_t desc_phys;
    uint8_t *buf;                  /* n x bufsz */
    uint64_t buf_phys;
    uint32_t bufsz;
    int      rx;
} mt_ring_t;

/* How far the firmware boot got. */
enum {
    MT_FW_ST_NONE = 0,
    MT_FW_ST_NOFILE,      /* firmware files missing or unreadable */
    MT_FW_ST_BADFILE,     /* the parser refused a file */
    MT_FW_ST_NOMEM,       /* no DMA memory below 4 GiB */
    MT_FW_ST_OWN,         /* driver own (MCU side) failed */
    MT_FW_ST_DMA,         /* WFDMA would not stop or reset */
    MT_FW_ST_SEM,         /* patch semaphore refused or no answer */
    MT_FW_ST_PATCH,       /* a patch download request, chunk or finish failed */
    MT_FW_ST_RAM,         /* a RAM download request or chunk failed */
    MT_FW_ST_START,       /* FW_START_REQ failed */
    MT_FW_ST_NORDY,       /* the RAM code did not report ready (CONN_ON_MISC) */
    MT_FW_ST_NOCAP,       /* the first command to the running firmware got no answer */
    MT_FW_ST_UP,          /* firmware running, answers commands, MAC address read */
};
const char *mt_fw_stage_word(int st);

typedef struct {
    mt_bus_t *b;
    mt_ring_t tx_wm, tx_fwdl, rx_ev, rx_ev2;
    int      rings_alloc;
    uint32_t *park;          /* idle descriptors every ring this driver does not use points at */
    uint64_t park_phys;
    uint8_t  msg_seq;
    /* the last event that matched a command */
    uint8_t  ev[MT_RX_BUF];
    uint32_t ev_len;
    /* results and diagnostics */
    int      stage;
    int      sem;              /* patch semaphore answer */
    uint8_t  mac[6];
    uint32_t n9_ms;            /* time to CONN_ON_MISC ready */
    uint32_t last_cmd, last_seq, timeouts, events, stray;
    uint32_t sent_bytes;
} mt_mcu_t;

/* DMA memory, zeroed, below 4 GiB, kept for the life of the machine. NULL if none. */
typedef void *(*mt_dma_alloc_fn)(mt_bus_t *b, uint32_t bytes, uint64_t *phys);

/* Rings up and WFDMA running (mt792x_dma_disable(force) then mt792x_dma_enable). */
int mt_dma_start(mt_mcu_t *m, mt_dma_alloc_fn alloc);

/* One MCU command on the WM ring. wait: block for the event with its sequence
 * (3 s); the event is then in m->ev. Returns 0, or -1 on a full ring or timeout. */
#define MT_MCU_CE   0x100      /* flags: a "CE" command (set_query, no ext id) */
int mt_mcu_send(mt_mcu_t *m, uint8_t cid, uint8_t ext, uint32_t flags,
                const void *payload, uint32_t len, int wait);

/* Patch and RAM code download, start, and the first command to the running
 * firmware (GET_NIC_CAPAB: MAC address). Rings must be up. Sets m->stage. */
int mt_fw_boot(mt_mcu_t *m, const uint8_t *patch, size_t plen, const uint8_t *ram, size_t rlen);

#endif
