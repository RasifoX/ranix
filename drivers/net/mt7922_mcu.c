/* SPDX-License-Identifier: EUPL-1.2 AND ISC */
/*
 * MT7922 DMA rings, MCU messages and firmware boot (see mt7922_mcu.h).
 *
 * What follows Linux mt76 (Linux 6.12, drivers/net/wireless/mediatek/mt76,
 * ISC licence):
 *  - rings: struct mt76_desc and the queue registers (dma.h, mt76.h
 *    mt76_queue_regs), queue reset and RX/TX descriptor filling (dma.c
 *    __mt76_dma_queue_reset, mt76_dma_add_rx_buf, mt76_dma_add_buf,
 *    mt76_dma_kick_queue, TX reclaim by dma_idx), the ring numbers and bases of
 *    mt7921/pci.c mt7921_dma_init, and WFDMA stop/start (mt792x_dma.c
 *    mt792x_dma_disable, mt792x_dma_prefetch, mt792x_dma_enable);
 *  - messages: the 64-byte command header of mt76_connac2_mcu_fill_message and
 *    struct mt76_connac2_mcu_txd, the event header struct mt76_connac2_mcu_rxd,
 *    and mt7921_mcu_parse_response (where the semaphore answer sits);
 *  - boot: mt7921e_mcu_init (driver own through MT_TOP_LPCR_HOST_BAND0, L0s off),
 *    mt792x_load_firmware, mt76_connac2_load_patch, mt76_connac2_load_ram,
 *    mt76_connac_mcu_{patch_sem_ctrl,init_download,start_patch,start_firmware},
 *    __mt76_mcu_send_firmware (4096-byte FW_SCATTER chunks on the FWDL ring),
 *    then mt7921_mcu_get_nic_capability for the MAC address.
 * The code itself is written for Ranix: polled, one command at a time, fixed
 * buffers per ring slot.
 *
 * Copyright (c) 2026 RasifoX and the Ranix contributors (EUPL-1.2).
 *
 * Parts follow Linux mt76, under this notice:
 *
 * Copyright (C) 2016 Felix Fietkau <nbd@nbd.name>
 * Copyright (C) 2019 Lorenzo Bianconi <lorenzo.bianconi83@gmail.com>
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
#include "mt7922_mcu.h"

/* WFDMA0 registers (mt792x_regs.h) */
#define WFDMA0_RST            MT_WFDMA0(0x100)
#define  RST_LOGIC            0x10u
#define  RST_DMASHDL_ALL      0x20u
#define WFDMA0_MCU2HOST_SW    MT_WFDMA0(0x1f4)
#define WFDMA0_RST_DTX_PTR    MT_WFDMA0(0x20c)
#define WFDMA0_RST_DRX_PTR    MT_WFDMA0(0x280)
#define WFDMA0_GLO_CFG_EXT0   MT_WFDMA0(0x2b0)
#define  EXT0_TX_DMASHDL_EN   0x40u
#define WFDMA0_PRI_DLY_INT0   MT_WFDMA0(0x2f0)
#define WFDMA0_TX_EXT(n)      MT_WFDMA0(0x600 + 4u * (n))
#define WFDMA0_RX_EXT(n)      MT_WFDMA0(0x680 + 4u * (n))
#define DMASHDL_SW_CONTROL    0x7c026004u
#define  DMASHDL_BYPASS       0x10000000u
#define WFDMA_DUMMY_CR        0x54000120u
#define  NEED_REINIT          0x2u
#define TOP_LPCR_HOST_BAND0   0x18060010u
#define  LPCR_FW_OWN          0x1u
#define  LPCR_DRV_OWN         0x2u
#define PCIE_MAC_PM           0x10194u
#define  PCIE_L0S_DIS         0x100u

#define GLO_TX_WB_DDONE       0x00000040u
#define GLO_DMA_SIZE_3        0x00000030u
#define GLO_FIFO_DIS_CHECK    0x00000800u
#define GLO_FIFO_LE           0x00001000u
#define GLO_RX_WB_DDONE       0x00002000u
#define GLO_BASE_PTR_CHAIN    0x00008000u
#define GLO_OMIT_RX_PFET2     0x00200000u
#define GLO_OMIT_RX_INFO      0x08000000u
#define GLO_OMIT_TX_INFO      0x10000000u
#define GLO_CLK_GAT_DIS       0x40000000u

/* Command header (mt76_connac2_mcu_txd) */
#define TXD_SIZE              64
#define TXD0_PKT_FMT_CMD      (2u << 23)          /* MT_TX_TYPE_CMD */
#define TXD0_Q_IDX_MCU_RX_Q0  (0x20u << 25)       /* MT_TX_MCU_PORT_RX_Q0 */
#define TXD1_LONG_FORMAT      0x80000000u
#define TXD1_HDR_FORMAT_CMD   (1u << 16)          /* MT_HDR_FORMAT_CMD */
#define MCU_PQ_ID_MCU_RX_Q0   ((1u << 15) | (0x20u << 10))
#define MCU_PKT_ID            0xa0
#define MCU_Q_SET             1
#define MCU_Q_NA              3

/* Event header (mt76_connac2_mcu_rxd): rxd[6], len, pkt_type_id, eid, seq, ... */
#define RXD_SEQ               29
#define RXD_SIZE              36
#define RXD_SEM_RESULT        32      /* parse_response: sizeof(rxd) - 4 */

/* Commands (mt76_connac_mcu.h) */
#define MCU_CMD_TARGET_ADDRESS_LEN_REQ 0x01
#define MCU_CMD_FW_START_REQ           0x02
#define MCU_CMD_PATCH_START_REQ        0x05
#define MCU_CMD_PATCH_FINISH_REQ       0x07
#define MCU_CMD_PATCH_SEM_CONTROL      0x10
#define MCU_CMD_FW_SCATTER             0xee
#define MCU_CE_CMD_GET_NIC_CAPAB       0x8a
#define PATCH_SEM_RELEASE              0
#define PATCH_SEM_GET                  1
#define PATCH_IS_DL                    1
#define PATCH_NOT_DL_SEM_SUCCESS       2
#define PATCH_REL_SEM_SUCCESS          3
#define MCU_PATCH_ADDRESS              0x200000u
#define MT7921_PATCH_ADDRESS           0x900000u
#define NIC_CAP_MAC_ADDR               7
#define FW_CHUNK                       4096

/* Waits for the card sleep when the caller can: the firmware load waited on
 * every chunk and event by spinning (udelay = port reads), up to seconds with
 * the CPU never given away when the card did not answer; on the Nitro the
 * mouse stuttered and the machine froze while the load never finished. */
static void mdelay(mt_bus_t *b, uint32_t ms)
{
    if (b->msleep) { b->msleep(ms); return; }
    while (ms--) b->udelay(1000);
}

static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t get32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

static void copy(void *d, const void *s, uint32_t n)
{
    uint8_t *dd = d; const uint8_t *ss = s;
    while (n--) *dd++ = *ss++;
}

const char *mt_fw_stage_word(int st)
{
    static const char *w[] = { "none", "nofile", "badfile", "nomem", "own", "dma", "sem", "patch",
                               "ram", "start", "nordy", "nocap", "up" };
    return st >= 0 && st <= MT_FW_ST_UP ? w[st] : "unknown";
}

/* ---- rings ---- */

static void q_wr(mt_mcu_t *m, mt_ring_t *q, uint32_t reg, uint32_t v) { m->b->wr(m->b, q->regs + reg, v); }
static uint32_t q_rd(mt_mcu_t *m, mt_ring_t *q, uint32_t reg) { return m->b->rd(m->b, q->regs + reg); }
#define Q_BASE 0x0
#define Q_SIZE 0x4
#define Q_CPU  0x8
#define Q_DMA  0xc

static int ring_alloc(mt_mcu_t *m, mt_dma_alloc_fn alloc, mt_ring_t *q, uint32_t base, int idx,
                      uint16_t n, uint32_t bufsz, int rx)
{
    q->regs = base + 0x10u * (uint32_t)idx;
    q->n = n;
    q->bufsz = bufsz;
    q->rx = rx;
    q->desc = alloc(m->b, 16u * n, &q->desc_phys);
    q->buf = alloc(m->b, bufsz * n, &q->buf_phys);
    return q->desc && q->buf ? 0 : -1;
}

static void rx_arm(mt_ring_t *q, uint16_t i)
{
    volatile uint32_t *d = q->desc + 4u * i;
    d[0] = (uint32_t)(q->buf_phys + (uint64_t)i * q->bufsz);
    d[2] = 0;
    d[3] = 0;
    d[1] = (q->bufsz << MT_DMA_CTL_SD_LEN0_S) & MT_DMA_CTL_SD_LEN0_M;     /* DMA_DONE clear: the card's */
}

/* __mt76_dma_queue_reset, then RX rings filled with n - 1 buffers (mt76_dma_rx_fill). */
static void ring_reset(mt_mcu_t *m, mt_ring_t *q)
{
    for (uint16_t i = 0; i < q->n; i++) {
        volatile uint32_t *d = q->desc + 4u * i;
        d[0] = d[2] = d[3] = 0;
        d[1] = MT_DMA_CTL_DMA_DONE;
    }
    q_wr(m, q, Q_CPU, 0);
    q_wr(m, q, Q_DMA, 0);
    q_wr(m, q, Q_BASE, (uint32_t)q->desc_phys);
    q_wr(m, q, Q_SIZE, q->n);
    q->head = q->tail = (uint16_t)q_rd(m, q, Q_DMA);
    if (q->head >= q->n) q->head = q->tail = 0;
    if (q->rx) {
        for (uint16_t k = 0; k + 1 < q->n; k++) {
            rx_arm(q, q->head);
            q->head = (uint16_t)((q->head + 1) % q->n);
        }
        m->b->wmb();
        q_wr(m, q, Q_CPU, q->head);
    }
}

static void tx_reclaim(mt_mcu_t *m, mt_ring_t *q)
{
    uint32_t hw = q_rd(m, q, Q_DMA);
    if (hw < q->n) q->tail = (uint16_t)hw;
}

/* One buffer on a TX ring (mt76_dma_tx_queue_skb_raw). */
static int tx_raw(mt_mcu_t *m, mt_ring_t *q, const uint8_t *hdr, uint32_t hlen, const uint8_t *data, uint32_t len)
{
    if (hlen + len > q->bufsz || hlen + len == 0) return -1;
    for (int t = 0; ; t++) {
        tx_reclaim(m, q);
        if ((q->head + 1) % q->n != q->tail) break;
        if (t >= 500) return -1;                     /* ring stuck for 500 ms */
        mdelay(m->b, 1);
    }
    uint16_t i = q->head;
    uint8_t *buf = q->buf + (uint64_t)i * q->bufsz;
    if (hlen) copy(buf, hdr, hlen);
    if (len) copy(buf + hlen, data, len);
    volatile uint32_t *d = q->desc + 4u * i;
    d[0] = (uint32_t)(q->buf_phys + (uint64_t)i * q->bufsz);
    d[2] = 0;
    d[3] = 0;
    d[1] = (((hlen + len) << MT_DMA_CTL_SD_LEN0_S) & MT_DMA_CTL_SD_LEN0_M) | MT_DMA_CTL_LAST_SEC0;
    m->b->wmb();
    q->head = (uint16_t)((i + 1) % q->n);
    q_wr(m, q, Q_CPU, q->head);
    m->sent_bytes += hlen + len;
    return 0;
}

/* Wait until the card has taken everything queued on q. */
static int tx_drain(mt_mcu_t *m, mt_ring_t *q, uint32_t ms)
{
    for (uint32_t t = 0; t <= ms; t++) {
        tx_reclaim(m, q);
        if (q->tail == q->head) return 0;
        mdelay(m->b, 1);
    }
    return -1;
}

/* One received buffer, if the card has filled the next slot. Returns its length or -1. */
static int rx_take(mt_mcu_t *m, mt_ring_t *q, uint8_t *out, uint32_t max)
{
    volatile uint32_t *d = q->desc + 4u * q->tail;
    uint32_t ctrl = d[1];
    if (!(ctrl & MT_DMA_CTL_DMA_DONE)) return -1;
    uint32_t len = (ctrl & MT_DMA_CTL_SD_LEN0_M) >> MT_DMA_CTL_SD_LEN0_S;
    if (len > q->bufsz) len = q->bufsz;
    if (len > max) len = max;
    copy(out, q->buf + (uint64_t)q->tail * q->bufsz, len);
    q->tail = (uint16_t)((q->tail + 1) % q->n);
    rx_arm(q, q->head);                              /* give one buffer back */
    q->head = (uint16_t)((q->head + 1) % q->n);
    m->b->wmb();
    q_wr(m, q, Q_CPU, q->head);
    return (int)len;
}

static void park(mt_mcu_t *m, uint32_t regs)
{
    m->b->wr(m->b, regs + Q_CPU, 0);
    m->b->wr(m->b, regs + Q_BASE, (uint32_t)m->park_phys);
    m->b->wr(m->b, regs + Q_SIZE, MT_PARK_N);
}

#define PREFETCH(base, depth) ((uint32_t)(base) << 16 | (depth))

int mt_dma_start(mt_mcu_t *m, mt_dma_alloc_fn alloc)
{
    mt_bus_t *b = m->b;
    if (!m->rings_alloc) {
        int e = ring_alloc(m, alloc, &m->tx_wm, MT_TX_RING_BASE, MT_TXQ_MCU_WM, MT_TX_N, MT_TX_BUF, 0);
        e |= ring_alloc(m, alloc, &m->tx_fwdl, MT_TX_RING_BASE, MT_TXQ_FWDL, MT_TX_N, MT_TX_BUF, 0);
        e |= ring_alloc(m, alloc, &m->rx_ev, MT_RX_RING_BASE, MT_RXQ_MCU_EV, MT_RX_N, MT_RX_BUF, 1);
        e |= ring_alloc(m, alloc, &m->rx_ev2, MT_RX_RING_BASE, MT_RXQ_MCU_EV2, MT_RX_N, MT_RX_BUF, 1);
        m->park = alloc(b, 16u * MT_PARK_N, &m->park_phys);
        if (e || !m->park) return m->stage = MT_FW_ST_NOMEM, -1;
        m->rings_alloc = 1;
    }

    /* mt792x_dma_disable(force) */
    uint32_t g = b->rd(b, MT_WFDMA0_GLO_CFG);
    b->wr(b, MT_WFDMA0_GLO_CFG, g & ~(GLO_TX_DMA_EN | GLO_RX_DMA_EN | GLO_BASE_PTR_CHAIN |
                                      GLO_OMIT_TX_INFO | GLO_OMIT_RX_INFO | GLO_OMIT_RX_PFET2));
    int idle = 0;
    for (int t = 0; t < 100 && !idle; t++) {
        idle = !(b->rd(b, MT_WFDMA0_GLO_CFG) & (GLO_TX_DMA_BUSY | GLO_RX_DMA_BUSY));
        if (!idle) mdelay(b, 1);
    }
    if (!idle) return m->stage = MT_FW_ST_DMA, -1;
    b->wr(b, WFDMA0_GLO_CFG_EXT0, b->rd(b, WFDMA0_GLO_CFG_EXT0) & ~EXT0_TX_DMASHDL_EN);
    mt_wr(b, DMASHDL_SW_CONTROL, mt_rr(b, DMASHDL_SW_CONTROL) | DMASHDL_BYPASS);
    uint32_t r = b->rd(b, WFDMA0_RST);
    b->wr(b, WFDMA0_RST, r & ~(RST_DMASHDL_ALL | RST_LOGIC));
    b->wr(b, WFDMA0_RST, r | RST_DMASHDL_ALL | RST_LOGIC);

    /* Every ring this step does not use is parked before the card may reach
     * memory: the driver that ran before (Windows, after a warm reboot) left
     * them pointing at its own buffers, RX data ring 2 with buffers handed out,
     * and the RX engine would write frames there, into memory that is Ranix's
     * now. Parked: base on idle descriptors of ours, both indexes 0 (no
     * buffer to fill, nothing to send). Linux owns ring 2 and resets it, so it
     * never meets this. */
    for (uint16_t i = 0; i < MT_PARK_N; i++) { m->park[4u * i] = m->park[4u * i + 2] = m->park[4u * i + 3] = 0; m->park[4u * i + 1] = MT_DMA_CTL_DMA_DONE; }
    for (uint32_t i = 0; i < MT_TX_RINGS; i++)
        if (i != MT_TXQ_MCU_WM && i != MT_TXQ_FWDL) park(m, MT_TX_RING_BASE + 0x10u * i);
    for (uint32_t i = 0; i < MT_RX_RINGS; i++)
        if (i != MT_RXQ_MCU_EV && i != MT_RXQ_MCU_EV2) park(m, MT_RX_RING_BASE + 0x10u * i);
    b->wr(b, WFDMA0_RST_DTX_PTR, 0xffffffffu);
    b->wr(b, WFDMA0_RST_DRX_PTR, 0xffffffffu);

    ring_reset(m, &m->tx_wm);
    ring_reset(m, &m->tx_fwdl);
    ring_reset(m, &m->rx_ev);
    ring_reset(m, &m->rx_ev2);

    /* mt792x_dma_prefetch (MT7921 family) */
    b->wr(b, WFDMA0_RX_EXT(0), PREFETCH(0x0, 0x4));
    b->wr(b, WFDMA0_RX_EXT(2), PREFETCH(0x40, 0x4));
    b->wr(b, WFDMA0_RX_EXT(3), PREFETCH(0x80, 0x4));
    b->wr(b, WFDMA0_RX_EXT(4), PREFETCH(0xc0, 0x4));
    b->wr(b, WFDMA0_RX_EXT(5), PREFETCH(0x100, 0x4));
    for (uint32_t n = 0; n <= 6; n++)
        b->wr(b, WFDMA0_TX_EXT(n), PREFETCH(0x140 + 0x40 * n, 0x4));
    b->wr(b, WFDMA0_TX_EXT(16), PREFETCH(0x340, 0x4));
    b->wr(b, WFDMA0_TX_EXT(17), PREFETCH(0x380, 0x4));

    /* mt792x_dma_enable, interrupts left off: this driver polls */
    b->wr(b, WFDMA0_RST_DTX_PTR, 0xffffffffu);
    b->wr(b, WFDMA0_PRI_DLY_INT0, 0);
    g = b->rd(b, MT_WFDMA0_GLO_CFG) | GLO_TX_WB_DDONE | GLO_FIFO_LE | GLO_CLK_GAT_DIS | GLO_OMIT_TX_INFO |
        GLO_DMA_SIZE_3 | GLO_FIFO_DIS_CHECK | GLO_RX_WB_DDONE | GLO_BASE_PTR_CHAIN | GLO_OMIT_RX_PFET2;
    b->wr(b, MT_WFDMA0_GLO_CFG, g);
    if (b->master) b->master(b);        /* only now: every ring is ours or parked */
    b->wr(b, MT_WFDMA0_GLO_CFG, g | GLO_TX_DMA_EN | GLO_RX_DMA_EN);
    mt_wr(b, WFDMA_DUMMY_CR, mt_rr(b, WFDMA_DUMMY_CR) | NEED_REINIT);
    b->wr(b, WFDMA0_MCU2HOST_SW, b->rd(b, WFDMA0_MCU2HOST_SW) | 0x1u);   /* MT_MCU_CMD_WAKE_RX_PCIE */
    return 0;
}

/* ---- messages ---- */

static uint8_t next_seq(mt_mcu_t *m)
{
    uint8_t s = (uint8_t)(++m->msg_seq & 0xf);
    if (!s) s = (uint8_t)(++m->msg_seq & 0xf);
    return s;
}

/* The event for seq from either event ring, within ms. */
static int wait_event(mt_mcu_t *m, uint8_t seq, uint32_t ms)
{
    for (uint32_t t = 0; t <= ms; t++) {
        mt_ring_t *qs[2] = { &m->rx_ev, &m->rx_ev2 };
        for (int k = 0; k < 2; k++) {
            int n;
            while ((n = rx_take(m, qs[k], m->ev, sizeof m->ev)) >= 0) {
                m->events++;
                if (n > RXD_SEQ && m->ev[RXD_SEQ] == seq) { m->ev_len = (uint32_t)n; return 0; }
                m->stray++;                          /* unsolicited, or a late answer */
            }
        }
        mdelay(m->b, 1);
    }
    m->timeouts++;
    m->ev_len = 0;
    return -1;
}

int mt_mcu_send(mt_mcu_t *m, uint8_t cid, uint8_t ext, uint32_t flags,
                const void *payload, uint32_t len, int wait)
{
    uint8_t h[TXD_SIZE];
    uint32_t total = TXD_SIZE + len;
    uint8_t seq = next_seq(m);
    for (int i = 0; i < TXD_SIZE; i++) h[i] = 0;
    put32(h + 0, (total & 0xffff) | TXD0_PKT_FMT_CMD | TXD0_Q_IDX_MCU_RX_Q0);
    put32(h + 4, TXD1_LONG_FORMAT | TXD1_HDR_FORMAT_CMD);
    h[32] = (uint8_t)(total - 32); h[33] = (uint8_t)((total - 32) >> 8);
    h[34] = (uint8_t)MCU_PQ_ID_MCU_RX_Q0; h[35] = (uint8_t)(MCU_PQ_ID_MCU_RX_Q0 >> 8);
    h[36] = cid;
    h[37] = MCU_PKT_ID;
    h[38] = (ext || (flags & MT_MCU_CE)) ? MCU_Q_SET : MCU_Q_NA;
    h[39] = seq;
    h[41] = ext;
    h[42] = 0;                                       /* MCU_S2D_H2N */
    h[43] = ext ? 1 : 0;
    m->last_cmd = cid; m->last_seq = seq;
    if (tx_raw(m, &m->tx_wm, h, TXD_SIZE, payload, len)) return -1;
    return wait ? wait_event(m, seq, 3000) : 0;
}

static int sem_ctrl(mt_mcu_t *m, uint32_t op)
{
    uint8_t p[4];
    put32(p, op);
    if (mt_mcu_send(m, MCU_CMD_PATCH_SEM_CONTROL, 0, 0, p, 4, 1) || m->ev_len <= RXD_SEM_RESULT) return -1;
    return m->ev[RXD_SEM_RESULT];
}

static int init_download(mt_mcu_t *m, uint32_t addr, uint32_t len, uint32_t mode)
{
    uint8_t p[12];
    put32(p, addr); put32(p + 4, len); put32(p + 8, mode);
    uint8_t cid = (addr == MCU_PATCH_ADDRESS || addr == MT7921_PATCH_ADDRESS) ?
                  MCU_CMD_PATCH_START_REQ : MCU_CMD_TARGET_ADDRESS_LEN_REQ;
    return mt_mcu_send(m, cid, 0, 0, p, 12, 1);
}

/* __mt76_mcu_send_firmware: raw chunks (no header) on the FWDL ring. */
static int scatter(mt_mcu_t *m, const uint8_t *d, uint32_t len)
{
    while (len) {
        uint32_t n = len < FW_CHUNK ? len : FW_CHUNK;
        (void)next_seq(m);                           /* mt76 numbers these too */
        if (tx_raw(m, &m->tx_fwdl, 0, 0, d, n)) return -1;
        d += n; len -= n;
    }
    return tx_drain(m, &m->tx_fwdl, 1000);
}

static int load_chunks(mt_mcu_t *m, const mt_fw_plan_t *p, const uint8_t *file)
{
    for (int i = 0; i < p->n; i++) {
        const mt_fw_chunk_t *c = &p->c[i];
        if (c->skip) continue;
        if (init_download(m, c->addr, c->len, c->mode)) return -1;
        if (scatter(m, file + c->off, c->len)) return -1;
    }
    return 0;
}

/* The MAC address from the GET_NIC_CAPAB answer: a count, then (type, len) TLVs. */
static int nic_capab(mt_mcu_t *m)
{
    if (mt_mcu_send(m, MCU_CE_CMD_GET_NIC_CAPAB, 0, MT_MCU_CE, 0, 0, 1)) return -1;
    const uint8_t *p = m->ev + RXD_SIZE;
    if (m->ev_len < RXD_SIZE + 4) return -1;
    uint32_t left = m->ev_len - RXD_SIZE - 4;
    uint32_t n = p[0] | (uint32_t)p[1] << 8;
    p += 4;
    for (uint32_t i = 0; i < n && left >= 8; i++) {
        uint32_t type = get32(p), len = get32(p + 4);
        p += 8; left -= 8;
        if (len > left) break;
        if (type == NIC_CAP_MAC_ADDR && len >= 6) { copy(m->mac, p, 6); return 0; }
        p += len; left -= len;
    }
    return -1;
}

int mt_fw_boot(mt_mcu_t *m, const uint8_t *patch, size_t plen, const uint8_t *ram, size_t rlen)
{
    mt_bus_t *b = m->b;
    mt_fw_plan_t pp, rp;
    if (mt_fw_parse_patch(patch, plen, &pp) || mt_fw_parse_ram(ram, rlen, &rp))
        return m->stage = MT_FW_ST_BADFILE;

    /* mt7921e_mcu_init: driver own on the MCU side, L0s off */
    mt_wr(b, TOP_LPCR_HOST_BAND0, LPCR_DRV_OWN);
    int own = 0;
    for (int t = 0; t < 500 && !own; t++) {
        own = !(mt_rr(b, TOP_LPCR_HOST_BAND0) & LPCR_FW_OWN);
        if (!own) mdelay(b, 1);
    }
    if (!own) return m->stage = MT_FW_ST_OWN;
    b->wr(b, PCIE_MAC_PM, b->rd(b, PCIE_MAC_PM) | PCIE_L0S_DIS);

    /* ROM patch, unless an earlier boot left it in place */
    m->sem = sem_ctrl(m, PATCH_SEM_GET);
    if (m->sem == PATCH_NOT_DL_SEM_SUCCESS) {
        int bad = load_chunks(m, &pp, patch);
        uint8_t fin[4] = { 0, 0, 0, 0 };             /* check_crc = 0 */
        if (!bad && (mt_mcu_send(m, MCU_CMD_PATCH_FINISH_REQ, 0, 0, fin, 4, 1) ||
                     m->ev_len <= RXD_SEM_RESULT || m->ev[RXD_SEM_RESULT]))
            bad = 1;
        int rel = sem_ctrl(m, PATCH_SEM_RELEASE);
        if (bad) return m->stage = MT_FW_ST_PATCH;
        if (rel != PATCH_REL_SEM_SUCCESS) return m->stage = MT_FW_ST_SEM;
    } else if (m->sem != PATCH_IS_DL) {
        return m->stage = MT_FW_ST_SEM;
    }

    /* RAM code, then start it */
    if (load_chunks(m, &rp, ram)) return m->stage = MT_FW_ST_RAM;
    uint8_t st[8];
    put32(st, rp.start_option);
    put32(st + 4, rp.start_addr);
    if (mt_mcu_send(m, MCU_CMD_FW_START_REQ, 0, 0, st, 8, 1)) return m->stage = MT_FW_ST_START;

    int rdy = 0;
    for (uint32_t t = 0; t <= 1500 && !rdy; t++) {
        rdy = (mt_rr(b, MT_CONN_ON_MISC) & MISC_FW_N9_RDY) == MISC_FW_N9_RDY;
        if (rdy) m->n9_ms = t; else mdelay(b, 1);
    }
    if (!rdy) return m->stage = MT_FW_ST_NORDY;
    if (nic_capab(m)) return m->stage = MT_FW_ST_NOCAP;
    return m->stage = MT_FW_ST_UP;
}
