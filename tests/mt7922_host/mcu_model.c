/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Host test of drivers/net/mt7922_mcu.c: the MCU DMA rings and the firmware
 * boot, against a model of the card's WFDMA engine and its microcontroller.
 *
 * The model reads descriptors and buffers through the same "physical"
 * addresses the driver programs, consumes TX rings 16 (firmware chunks) and
 * 17 (commands) when their CPU index moves, answers commands the way the ROM
 * and the RAM code do (patch semaphore, download requests, FW_START,
 * GET_NIC_CAPAB), and writes events into RX ring 0 before the RAM code runs and
 * ring 4 after. It checks that every downloaded byte lands at the address the
 * download request named, in order, and that no descriptor points outside the
 * memory the driver allocated. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "../../drivers/net/mt7922_mcu.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- DMA memory: "physical" addresses are offsets into one arena ---- */

#define ARENA (8u << 20)
#define PHYS0 0x10000000u
static uint8_t *arena;
static uint32_t arena_used;
static int alloc_fail;

static void *dalloc(mt_bus_t *b, uint32_t bytes, uint64_t *phys)
{
    (void)b;
    if (alloc_fail) return NULL;
    uint32_t sz = (bytes + 4095) & ~4095u;
    assert(arena_used + sz <= ARENA);
    *phys = PHYS0 + arena_used;
    void *v = arena + arena_used;
    memset(v, 0, sz);
    arena_used += sz;
    return v;
}

static uint8_t *P(uint32_t phys, uint32_t len)
{
    if (phys < PHYS0 || phys - PHYS0 + (uint64_t)len > arena_used) return NULL;
    return arena + (phys - PHYS0);
}

/* ---- the card ---- */

typedef struct { uint32_t base, size, cpu, dma; } ringreg_t;

static struct {
    ringreg_t tx[18], rx[8];
    uint32_t glo, ext0, rst, sw_int, dummy, pcie_pm, dmashdl, l1, misc, lpcr;
    uint64_t now_us, rdy_at;
    int fw_running, n9_never, mute, patch_present, stray_first, finish_err;
    uint8_t mac[6];
    /* download in progress */
    uint32_t dl_addr, dl_left, dl_mode;
    int dl_patch;
    /* what the chip received: per region address, bytes, and a checksum */
    struct { uint32_t addr, len, mode; uint64_t sum; } got[16];
    int ngot;
    uint32_t start_opt, start_addr;
    int sem_taken, sem_released, patch_finished, started;
    uint32_t max_chunk, bad_desc, cmds;
    uint8_t last_seq;
    int mastered, stray_dma;
} c;

static void card_reset(void)
{
    memset(&c, 0, sizeof c);
    c.lpcr = 0x1;                                   /* firmware owns the MCU side until asked */
    memcpy(c.mac, "\x00\x0a\xf5\x12\x34\x56", 6);
}

/* What another driver (Windows) may leave in WFDMA after a warm reboot: every
 * ring pointed at its own memory, buffers handed out, ring 2 (RX data) among them. */
static void card_leftovers(void)
{
    for (int i = 0; i < 18; i++) c.tx[i] = (ringreg_t){ 0x7f000000u + 0x10000u * i, 256, 7, 3 };
    for (int i = 0; i < 8; i++) c.rx[i] = (ringreg_t){ 0x7e000000u + 0x10000u * i, 512, 511, 0 };
}

static void put32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static uint32_t get32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* An event into RX ring q: rxd[6] (24 bytes), len, pkt_type_id, eid, seq, then payload at 32. */
static void event(int q, uint8_t seq, const uint8_t *pl, uint32_t plen, uint32_t at)
{
    ringreg_t *r = &c.rx[q];
    if (!(c.glo & 0x4) || !r->size || r->dma == r->cpu) return;    /* RX off, or no buffer given */
    uint8_t *d = P(r->base + 16 * r->dma, 16);
    if (!d) { c.bad_desc++; return; }
    uint32_t buf = get32(d), ctrl = get32(d + 4), room = (ctrl >> 16) & 0x3fff;
    uint8_t ev[2048] = {0};
    uint32_t len = at + plen;
    assert(len <= sizeof ev);
    if (len > room || !P(buf, len)) { c.bad_desc++; return; }
    put32(ev, len);
    ev[24] = (uint8_t)len; ev[25] = (uint8_t)(len >> 8);
    ev[28] = 0x01; ev[29] = seq;
    memcpy(ev + at, pl, plen);
    memcpy(P(buf, len), ev, len);
    put32(d + 4, 0x80000000u | 0x40000000u | len << 16);
    r->dma = (r->dma + 1) % r->size;
}

static int evq(void) { return c.fw_running ? MT_RXQ_MCU_EV2 : MT_RXQ_MCU_EV; }

static void answer(uint8_t seq, const uint8_t *pl, uint32_t plen, uint32_t at)
{
    if (c.mute) return;
    if (c.stray_first) { uint8_t z[4] = {0}; event(evq(), (uint8_t)(seq ^ 0x5), z, 4, 32); }
    event(evq(), seq, pl, plen, at);
}

static void command(const uint8_t *m, uint32_t len)
{
    c.cmds++;
    CHECK(len >= 64, "command shorter than its header: %u", len);
    if (len < 64) return;
    uint32_t t0 = get32(m), t1 = get32(m + 4);
    CHECK((t0 & 0xffff) == len, "TXD0 length %u, buffer %u", t0 & 0xffff, len);
    CHECK((t0 >> 23 & 3) == 2 && (t0 >> 25) == 0x20, "TXD0 type/queue %08x", t0);
    CHECK(t1 == 0x80010000u, "TXD1 %08x", t1);
    CHECK((uint32_t)(m[32] | m[33] << 8) == len - 32 && (m[34] | m[35] << 8) == 0x8000 && m[37] == 0xa0,
          "MCU header len/pq/pkt %x %x %x", m[32] | m[33] << 8, m[34] | m[35] << 8, m[37]);
    uint8_t cid = m[36], sq = m[38], seq = m[39];
    const uint8_t *p = m + 64;
    CHECK(seq >= 1 && seq <= 15, "seq %u", seq);
    c.last_seq = seq;
    uint8_t r[64] = {0};
    switch (cid) {
    case 0x10:                                      /* PATCH_SEM_CONTROL */
        CHECK(sq == 3, "sem set_query %u", sq);
        if (get32(p) == 1) { c.sem_taken++; r[0] = c.patch_present ? 1 : 2; }
        else { c.sem_released++; r[0] = 3; }
        answer(seq, r, 4, 32);
        break;
    case 0x05: case 0x01: {                         /* PATCH_START_REQ, TARGET_ADDRESS_LEN_REQ */
        uint32_t addr = get32(p), l = get32(p + 4), mode = get32(p + 8);
        CHECK((cid == 0x05) == (addr == 0x900000), "download command %02x for %08x", cid, addr);
        CHECK(c.dl_left == 0, "new download while %u bytes still due", c.dl_left);
        c.dl_addr = addr; c.dl_left = l; c.dl_mode = mode; c.dl_patch = cid == 0x05;
        assert(c.ngot < 16);
        c.got[c.ngot].addr = addr; c.got[c.ngot].mode = mode; c.got[c.ngot].len = 0; c.got[c.ngot].sum = 0;
        c.ngot++;
        answer(seq, r, 4, 36);
        break;
    }
    case 0x07:                                      /* PATCH_FINISH_REQ */
        CHECK(c.dl_left == 0, "patch finished with %u bytes missing", c.dl_left);
        c.patch_finished++;
        r[0] = (uint8_t)c.finish_err;
        answer(seq, r, 4, 32);
        break;
    case 0x02:                                      /* FW_START_REQ */
        CHECK(c.dl_left == 0, "start with %u bytes missing", c.dl_left);
        c.start_opt = get32(p); c.start_addr = get32(p + 4);
        c.started++;
        answer(seq, r, 4, 36);
        c.fw_running = 1;
        c.rdy_at = c.now_us + 30000;
        break;
    case 0x8a: {                                    /* GET_NIC_CAPAB */
        CHECK(sq == 1, "CE command set_query %u", sq);
        uint8_t cap[64] = {0};
        cap[0] = 3;                                 /* three TLVs: 6G, MAC, chip cap */
        uint8_t *q = cap + 4;
        put32(q, 0x18); put32(q + 4, 4); q[8] = 1; q += 12;
        put32(q, 7); put32(q + 4, 8); memcpy(q + 8, c.mac, 6); q += 16;
        put32(q, 0x20); put32(q + 4, 8); q += 16;
        if (c.fw_running) answer(seq, cap, (uint32_t)(q - cap), 36);
        break;
    }
    default:
        CHECK(0, "unexpected command %02x", cid);
    }
}

static void chunk(const uint8_t *d, uint32_t len)
{
    if (len > c.max_chunk) c.max_chunk = len;
    CHECK(len <= c.dl_left, "chunk of %u with %u due", len, c.dl_left);
    if (len > c.dl_left || !c.ngot) return;
    for (uint32_t i = 0; i < len; i++) c.got[c.ngot - 1].sum = c.got[c.ngot - 1].sum * 31 + d[i];
    c.got[c.ngot - 1].len += len;
    c.dl_left -= len;
}

/* The card takes TX descriptors from dma to cpu. */
static void tx_run(int q)
{
    ringreg_t *r = &c.tx[q];
    if (!(c.glo & 0x1) || !r->size) return;
    while (r->dma != r->cpu) {
        uint8_t *d = P(r->base + 16 * r->dma, 16);
        if (!d) { c.bad_desc++; return; }
        uint32_t buf = get32(d), ctrl = get32(d + 4), len = (ctrl >> 16) & 0x3fff;
        CHECK(ctrl & 0x40000000u, "TX descriptor without LAST_SEC0: %08x", ctrl);
        uint8_t *b = P(buf, len);
        if (!b) { c.bad_desc++; return; }
        if (q == MT_TXQ_MCU_WM) command(b, len); else chunk(b, len);
        r->dma = (r->dma + 1) % r->size;
    }
}

static int ringreg(uint32_t off, ringreg_t **r, uint32_t *field)
{
    if (off >= 0xd4300 && off < 0xd4300 + 18 * 16) { *r = &c.tx[(off - 0xd4300) / 16]; *field = off & 0xc; return 1; }
    if (off >= 0xd4500 && off < 0xd4500 + 8 * 16) { *r = &c.rx[(off - 0xd4500) / 16]; *field = off & 0xc; return 1; }
    return 0;
}

/* With bus mastering on and an engine enabled, the card may walk any ring whose
 * CPU and DMA indexes differ: each such ring must sit in the driver's memory. */
static void dma_check(void)
{
    if (!c.mastered || !(c.glo & 5)) return;
    for (int i = 0; i < 18; i++)
        if ((c.glo & 1) && c.tx[i].size && c.tx[i].cpu != c.tx[i].dma && !P(c.tx[i].base, 16 * c.tx[i].size)) {
            c.stray_dma++; CHECK(0, "TX ring %d live at foreign %08x", i, c.tx[i].base);
        }
    for (int i = 0; i < 8; i++)
        if ((c.glo & 4) && c.rx[i].size && c.rx[i].cpu != c.rx[i].dma && !P(c.rx[i].base, 16 * c.rx[i].size)) {
            c.stray_dma++; CHECK(0, "RX ring %d live at foreign %08x", i, c.rx[i].base);
        }
}

static uint32_t rd(mt_bus_t *b, uint32_t off)
{
    (void)b;
    ringreg_t *r; uint32_t f;
    if (ringreg(off, &r, &f)) return f == 0 ? r->base : f == 4 ? r->size : f == 8 ? r->cpu : r->dma;
    switch (off) {
    case MT_WFDMA0_GLO_CFG: return c.glo;
    case 0xd42b0: return c.ext0;
    case 0xd4100: return c.rst;
    case 0xd41f4: return c.sw_int;
    case 0x10194: return c.pcie_pm;
    case 0xd6004: return c.dmashdl;
    case 0x02120: return c.dummy;
    case MT_HIF_REMAP_L1: return c.l1;
    case 0xe00f0:
        if (c.fw_running && !c.n9_never && c.now_us >= c.rdy_at) c.misc = 3;
        return c.misc;
    }
    if (off >= 0x40000 && off < 0x50000 && (c.l1 << 16 | (off - 0x40000)) == 0x18060010u) return c.lpcr;
    CHECK(0, "read of unmodelled offset %05x", off);
    return 0;
}

static void wr(mt_bus_t *b, uint32_t off, uint32_t v)
{
    (void)b;
    ringreg_t *r; uint32_t f;
    if (ringreg(off, &r, &f)) {
        if (f == 0) r->base = v;
        else if (f == 4) r->size = v;
        else if (f == 8) { r->cpu = v; if (off < 0xd4500) tx_run((int)((off - 0xd4300) / 16)); }
        else r->dma = v;
        return;
    }
    switch (off) {
    case MT_WFDMA0_GLO_CFG:
        c.glo = v;
        dma_check();
        if (v & 1) { tx_run(MT_TXQ_MCU_WM); tx_run(MT_TXQ_FWDL); }
        return;
    case 0xd42b0: c.ext0 = v; return;
    case 0xd4100: c.rst = v; return;
    case 0xd41f4: c.sw_int = v; return;
    case 0x10194: c.pcie_pm = v; return;
    case 0xd6004: c.dmashdl = v; return;
    case 0x02120: c.dummy = v; return;
    case 0xd420c: for (int i = 0; i < 18; i++) if (v & (1u << i)) c.tx[i].dma = 0; return;   /* RST_DTX_PTR */
    case 0xd4280: for (int i = 0; i < 8; i++) if (v & (1u << i)) c.rx[i].dma = 0; return;    /* RST_DRX_PTR */
    case 0xd42f0: return;                           /* PRI_DLY_INT_CFG0 */
    case MT_HIF_REMAP_L1: c.l1 = v & 0xffff; return;
    }
    if ((off >= 0xd4600 && off < 0xd4648) || (off >= 0xd4680 && off < 0xd46a0)) return;   /* prefetch */
    if (off >= 0x40000 && off < 0x50000 && (c.l1 << 16 | (off - 0x40000)) == 0x18060010u) {
        if (v & 2) c.lpcr = 0;                      /* DRV_OWN: FW_OWN drops */
        return;
    }
    CHECK(0, "write of unmodelled offset %05x = %08x", off, v);
}

static void udelay(uint32_t us) { c.now_us += us; }
static void wmb(void) {}
static void master(mt_bus_t *b) { (void)b; c.mastered = 1; dma_check(); }
static mt_bus_t bus = { rd, wr, udelay, 0, wmb, master, 0 };

/* ---- firmware images ---- */

static void be(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

static uint8_t *mk_patch(size_t *n, uint32_t dlen)
{
    size_t sz = 160 + dlen;
    uint8_t *b = calloc(1, sz);
    memcpy(b, "20261027203145a\n", 16); memcpy(b + 16, "ALPS", 4);
    be(b + 44, 1);
    be(b + 96, 0x40002); be(b + 100, 160); be(b + 104, dlen);
    be(b + 108, 0x900000); be(b + 112, dlen); be(b + 116, 0x01000000);
    for (uint32_t i = 0; i < dlen; i++) b[160 + i] = (uint8_t)(i * 7 + 1);
    *n = sz;
    return b;
}

static const uint32_t ram_len[3] = { 9000, 4096, 777 };
static const uint32_t ram_addr[3] = { 0x91b000, 0x2015c00, 0 };
static const uint8_t ram_fs[3] = { 0x21, 0x01, 0x40 };

static uint8_t *mk_ram(size_t *n)
{
    uint32_t data = ram_len[0] + ram_len[1] + ram_len[2];
    size_t sz = data + 3 * 40 + 36;
    uint8_t *b = calloc(1, sz);
    for (uint32_t i = 0; i < data; i++) b[i] = (uint8_t)(i * 13 + 5);
    uint8_t *t = b + data;
    for (int i = 0; i < 3; i++, t += 40) { put32(t + 16, ram_addr[i]); put32(t + 20, ram_len[i]); t[24] = ram_fs[i]; }
    t[0] = 0x10; t[2] = 3;
    *n = sz;
    return b;
}

static uint64_t sum(const uint8_t *d, uint32_t n) { uint64_t s = 0; for (uint32_t i = 0; i < n; i++) s = s * 31 + d[i]; return s; }

static void fresh(mt_mcu_t *m)
{
    memset(m, 0, sizeof *m);
    m->b = &bus;
    arena_used = 0;
}

/* ---- cases ---- */

static void t_boot(void)
{
    static mt_mcu_t m;
    size_t pl, rl;
    uint8_t *patch = mk_patch(&pl, 10000), *ram = mk_ram(&rl);
    card_reset(); fresh(&m);
    c.stray_first = 1;
    CHECK(mt_dma_start(&m, dalloc) == 0, "rings up");
    CHECK((c.glo & 5) == 5 && (c.glo & 0x8000) && (c.glo & 0x10000000) && !(c.glo & 0x08000000), "GLO_CFG %08x", c.glo);
    CHECK(c.tx[16].size == MT_TX_N && c.tx[17].size == MT_TX_N && c.rx[0].size == MT_RX_N && c.rx[4].size == MT_RX_N,
          "ring sizes");
    CHECK(c.rx[0].cpu == MT_RX_N - 1 && c.rx[4].cpu == MT_RX_N - 1, "RX rings given n-1 buffers: %u", c.rx[0].cpu);
    CHECK(c.dmashdl & 0x10000000u, "DMASHDL bypassed");
    CHECK(c.dummy & 2, "NEED_REINIT marked");
    int st = mt_fw_boot(&m, patch, pl, ram, rl);
    CHECK(st == MT_FW_ST_UP, "boot: %s (last cmd %02x, timeouts %u)", mt_fw_stage_word(st), m.last_cmd, m.timeouts);
    CHECK(!memcmp(m.mac, c.mac, 6), "MAC from NIC capability");
    CHECK(c.lpcr == 0 && (c.pcie_pm & 0x100), "driver own, L0s off");
    CHECK(c.sem_taken == 1 && c.sem_released == 1 && c.patch_finished == 1 && c.started == 1, "sequence %d %d %d %d",
          c.sem_taken, c.sem_released, c.patch_finished, c.started);
    CHECK(c.ngot == 3, "three downloads (patch + 2 RAM regions), got %d", c.ngot);
    if (c.ngot == 3) {
        CHECK(c.got[0].addr == 0x900000 && c.got[0].len == 10000 && c.got[0].sum == sum(patch + 160, 10000) &&
              c.got[0].mode == 0x80000009u, "patch bytes at 0x900000");
        CHECK(c.got[1].addr == 0x91b000 && c.got[1].len == 9000 && c.got[1].sum == sum(ram, 9000), "RAM region 0");
        CHECK(c.got[2].addr == 0x2015c00 && c.got[2].len == 4096 && c.got[2].sum == sum(ram + 9000, 4096), "RAM region 1");
    }
    CHECK(c.start_opt == 1 && c.start_addr == 0x91b000, "FW_START option %x addr %x", c.start_opt, c.start_addr);
    CHECK(c.max_chunk == 4096, "chunks of at most 4096 (max %u)", c.max_chunk);
    CHECK(c.bad_desc == 0, "%u descriptors outside driver memory", c.bad_desc);
    CHECK(m.stray >= 1, "stray events skipped: %u", m.stray);
    CHECK(m.n9_ms >= 29 && m.n9_ms <= 31, "ready after %u ms", m.n9_ms);
    free(patch); free(ram);
}

/* After Windows: rings the driver does not use (RX data ring 2 above all) still
 * point at Windows' buffers. The card must not get bus mastering while any of
 * them is live, and must have it before the engines are needed. */
static void t_leftovers(void)
{
    static mt_mcu_t m;
    size_t pl, rl;
    uint8_t *patch = mk_patch(&pl, 3000), *ram = mk_ram(&rl);
    card_reset(); card_leftovers(); fresh(&m);
    CHECK(mt_dma_start(&m, dalloc) == 0, "rings up over leftovers");
    CHECK(c.mastered, "bus mastering turned on by the DMA start");
    CHECK(c.stray_dma == 0, "no live ring outside the driver's memory (%d)", c.stray_dma);
    int st = mt_fw_boot(&m, patch, pl, ram, rl);
    CHECK(st == MT_FW_ST_UP, "boot over leftovers: %s", mt_fw_stage_word(st));
    free(patch); free(ram);
}

static void t_patch_present(void)
{
    static mt_mcu_t m;
    size_t pl, rl;
    uint8_t *patch = mk_patch(&pl, 3000), *ram = mk_ram(&rl);
    card_reset(); fresh(&m); c.patch_present = 1;
    mt_dma_start(&m, dalloc);
    int st = mt_fw_boot(&m, patch, pl, ram, rl);
    CHECK(st == MT_FW_ST_UP && m.sem == 1, "patch already in: %s sem %d", mt_fw_stage_word(st), m.sem);
    CHECK(c.ngot == 2 && c.sem_released == 0 && c.patch_finished == 0, "RAM only, semaphore not released");
    free(patch); free(ram);
}

static void t_failures(void)
{
    static mt_mcu_t m;
    size_t pl, rl;
    uint8_t *patch = mk_patch(&pl, 3000), *ram = mk_ram(&rl);

    card_reset(); fresh(&m); c.mute = 1;
    mt_dma_start(&m, dalloc);
    uint64_t t0 = c.now_us;
    CHECK(mt_fw_boot(&m, patch, pl, ram, rl) == MT_FW_ST_SEM && m.timeouts == 1, "silent MCU: %s", mt_fw_stage_word(m.stage));
    CHECK(c.now_us - t0 >= 3000000 && c.now_us - t0 < 3200000, "gave up after %llu us", (unsigned long long)(c.now_us - t0));

    card_reset(); fresh(&m); c.n9_never = 1;
    mt_dma_start(&m, dalloc);
    CHECK(mt_fw_boot(&m, patch, pl, ram, rl) == MT_FW_ST_NORDY, "never ready: %s", mt_fw_stage_word(m.stage));

    card_reset(); fresh(&m); c.finish_err = 1;
    mt_dma_start(&m, dalloc);
    CHECK(mt_fw_boot(&m, patch, pl, ram, rl) == MT_FW_ST_PATCH && c.sem_released == 1,
          "patch finish error: %s, semaphore still released", mt_fw_stage_word(m.stage));

    card_reset(); fresh(&m);
    alloc_fail = 1;
    CHECK(mt_dma_start(&m, dalloc) != 0 && m.stage == MT_FW_ST_NOMEM, "no DMA memory: %s", mt_fw_stage_word(m.stage));
    alloc_fail = 0;

    card_reset(); fresh(&m);
    mt_dma_start(&m, dalloc);
    patch[44 + 3] = 0;                              /* zero sections */
    CHECK(mt_fw_boot(&m, patch, pl, ram, rl) == MT_FW_ST_BADFILE && c.cmds == 0, "bad file: nothing sent");
    free(patch); free(ram);
}

static uint8_t *slurp(const char *dir, const char *name, size_t *n)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)sz);
    assert(b && fread(b, 1, (size_t)sz, f) == (size_t)sz);
    fclose(f);
    *n = (size_t)sz;
    return b;
}

static int t_real(const char *dir)
{
    size_t pl, rl;
    uint8_t *patch = slurp(dir, "WIFI_MT7922_patch_mcu_1_1_hdr.bin", &pl);
    uint8_t *ram = slurp(dir, "WIFI_RAM_CODE_MT7922_1.bin", &rl);
    if (!patch || !ram) { free(patch); free(ram); return 0; }
    static mt_mcu_t m;
    card_reset(); fresh(&m);
    mt_dma_start(&m, dalloc);
    int st = mt_fw_boot(&m, patch, pl, ram, rl);
    CHECK(st == MT_FW_ST_UP, "real images boot the model: %s", mt_fw_stage_word(st));
    uint32_t total = 0;
    for (int i = 0; i < c.ngot; i++) total += c.got[i].len;
    CHECK(c.ngot == 6 && total == 137472 + 755408, "real: %d downloads, %u bytes", c.ngot, total);
    CHECK(c.start_addr == 0x91b000 && c.bad_desc == 0, "real: start %x", c.start_addr);
    printf("real boot (model): %d downloads, %u bytes, %u commands, %u ms model time\n",
           c.ngot, total, c.cmds, (unsigned)(c.now_us / 1000));
    free(patch); free(ram);
    return 1;
}

/* The kernel gives the firmware load a sleeping wait (msleep): every wait of the
 * load goes through it, so the CPU is given away, and the boot is the same.
 * The load spun in udelay for seconds when the card did not answer (Nitro). */
static unsigned sleeps;
static void msleep_model(uint32_t ms) { sleeps++; c.now_us += (uint64_t)ms * 1000; }

static void t_sleep(void)
{
    static mt_mcu_t m;
    size_t pl, rl;
    uint8_t *patch = mk_patch(&pl, 10000), *ram = mk_ram(&rl);
    card_reset(); fresh(&m);
    bus.msleep = msleep_model;
    sleeps = 0;
    int ok = mt_dma_start(&m, dalloc) == 0;
    int st = ok ? mt_fw_boot(&m, patch, pl, ram, rl) : -1;
    bus.msleep = 0;
    CHECK(ok && st == MT_FW_ST_UP, "boot with sleeping waits: stage %d", st);
    CHECK(sleeps > 0, "no wait went through msleep");
    free(patch); free(ram);
}

int main(int argc, char **argv)
{
    arena = malloc(ARENA);
    t_boot();
    t_sleep();
    t_leftovers();
    t_patch_present();
    t_failures();
    int real = argc > 1 && argv[1][0] ? t_real(argv[1]) : 0;
    free(arena);
    if (fails) { printf("mt7922 mcu host: %d FAILED\n", fails); return 1; }
    printf("mt7922 mcu host: OK (real firmware boot: %d)\n", real);
    return 0;
}
