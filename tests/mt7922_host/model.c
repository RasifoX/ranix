/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Host test of drivers/net/mt7922_hw.c and mt7922_fw.c.
 *
 * A register model of an MT7922 behind BAR0: the ownership handshake in
 * CONN_ON_LPCTL, the L1 remap window, chip id and revision, the Wi-Fi subsystem
 * reset, and the WFDMA engines. Each case breaks one part and checks the stage
 * the bring-up reports, the time it spends, and the registers it leaves.
 * Then the firmware parser: synthetic patch and RAM images (good and broken)
 * and, given a directory, the real linux-firmware files. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "../../drivers/net/mt7922_hw.h"
#include "../../drivers/net/mt7922_fw.h"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- the card ---- */

static struct {
    int dead;                 /* every read all ones */
    int fwown_never, drvown_never, wfsys_never, dma_stuck;
    uint32_t chipid, rev, bound;
    uint32_t sync_after;      /* LPCTL reads before OWN_SYNC follows a request */
    /* state */
    uint32_t own_sync, pending, pending_reads;
    uint32_t l1, l1_writes;
    uint32_t wfsys;           /* RST_B and INIT_DONE */
    uint64_t wfsys_up_at;     /* model time (us) RST_B went high */
    uint32_t glo, host_int;
    uint64_t now_us;
    uint32_t bad_access;      /* reads/writes of offsets the model does not know */
    uint32_t l1_reads[8]; int nl1r;
} m;

static void card_reset(void)
{
    memset(&m, 0, sizeof m);
    m.chipid = 0x7922; m.rev = 0x00; m.bound = 0x00000080;
    m.sync_after = 3;
    m.wfsys = WFSYS_SW_RST_B | WFSYS_SW_INIT_DONE;
    m.glo = 0x5030b87f;       /* as a running Windows driver might leave it: TX/RX on, busy */
    m.host_int = 0x2e0000ff;
    m.own_sync = 0;           /* driver-owned on arrival */
}

static uint32_t chip_rd(uint32_t addr)
{
    switch (addr) {
    case MT_HW_CHIPID: return 0x00000000 | m.chipid;
    case MT_HW_REV:    return 0x8a00 | m.rev;
    case MT_HW_BOUND:  return m.bound;
    case MT_WFSYS_SW_RST_B:
        if ((m.wfsys & WFSYS_SW_RST_B) && !m.wfsys_never && m.now_us - m.wfsys_up_at >= 20000)
            m.wfsys |= WFSYS_SW_INIT_DONE;
        return m.wfsys;
    case MT_CONN_STATUS: return 0;
    }
    m.bad_access++;
    return 0xdeadbeef;
}

static void chip_wr(uint32_t addr, uint32_t v)
{
    if (addr == MT_WFSYS_SW_RST_B) {
        if (!(v & WFSYS_SW_RST_B)) m.wfsys = 0;
        else if (!(m.wfsys & WFSYS_SW_RST_B)) { m.wfsys = WFSYS_SW_RST_B; m.wfsys_up_at = m.now_us; }
        return;
    }
    m.bad_access++;
}

static uint32_t rd(mt_bus_t *b, uint32_t off)
{
    (void)b;
    if (m.dead) return 0xffffffffu;
    if (off == 0xe0010) {                               /* CONN_ON_LPCTL */
        if (m.pending && ++m.pending_reads >= m.sync_after) {
            if (m.pending == LPCR_HOST_SET_OWN && !m.fwown_never) m.own_sync = LPCR_HOST_OWN_SYNC;
            if (m.pending == LPCR_HOST_CLR_OWN && !m.drvown_never) m.own_sync = 0;
            m.pending = 0;
        }
        return m.own_sync;
    }
    if (off == 0xe00f0) return 0x3;                     /* CONN_ON_MISC */
    if (off == MT_HIF_REMAP_L1) return 0xabcd0000u | m.l1;   /* upper half: other fields, kept */
    if (off >= MT_HIF_REMAP_BASE_L1 && off < MT_HIF_REMAP_BASE_L1 + 0x10000) {
        uint32_t a = m.l1 << 16 | (off - MT_HIF_REMAP_BASE_L1);
        if (m.nl1r < 8) m.l1_reads[m.nl1r++] = a;
        return chip_rd(a);
    }
    if (off == MT_WFDMA0_GLO_CFG) {
        if (!m.dma_stuck) {
            if (!(m.glo & GLO_TX_DMA_EN)) m.glo &= ~GLO_TX_DMA_BUSY;
            if (!(m.glo & GLO_RX_DMA_EN)) m.glo &= ~GLO_RX_DMA_BUSY;
        }
        return m.glo;
    }
    if (off == MT_WFDMA0_HOST_INT_ENA) return m.host_int;
    if (off == 0) return 0x00000000;
    m.bad_access++;
    return 0xdeadbeef;
}

static void wr(mt_bus_t *b, uint32_t off, uint32_t v)
{
    (void)b;
    if (m.dead) return;
    if (off == 0xe0010) { m.pending = v & 3; m.pending_reads = 0; return; }
    if (off == MT_HIF_REMAP_L1) {
        CHECK((v & 0xffff0000u) == 0xabcd0000u, "L1 window write lost the upper half: %08x", v);
        m.l1 = v & 0xffff; m.l1_writes++; return;
    }
    if (off >= MT_HIF_REMAP_BASE_L1 && off < MT_HIF_REMAP_BASE_L1 + 0x10000) {
        chip_wr(m.l1 << 16 | (off - MT_HIF_REMAP_BASE_L1), v); return;
    }
    if (off == MT_WFDMA0_GLO_CFG) { m.glo = v; return; }
    if (off == MT_WFDMA0_HOST_INT_ENA) { m.host_int = v; return; }
    m.bad_access++;
}

static void udelay(uint32_t us) { m.now_us += us; }

static mt_bus_t bus = { rd, wr, udelay, 0, 0, 0, 0 };

/* ---- bring-up cases ---- */

static void t_map(void)
{
    uint32_t off = 0, l1 = 0;
    CHECK(mt_map(0xd4208, &off, &l1) == MT_MAP_DIRECT && off == 0xd4208, "BAR offset passes through");
    CHECK(mt_map(MT_CONN_ON_LPCTL, &off, &l1) == MT_MAP_DIRECT && off == 0xe0010, "LPCTL -> %x", off);
    CHECK(mt_map(MT_CONN_ON_MISC, &off, &l1) == MT_MAP_DIRECT && off == 0xe00f0, "MISC -> %x", off);
    CHECK(mt_map(0x820c0000, &off, &l1) == MT_MAP_DIRECT && off == 0x08000, "PLE -> %x", off);
    CHECK(mt_map(0x820fd7fc, &off, &l1) == MT_MAP_DIRECT && off == 0xa4ffc, "BN1 MIB end -> %x", off);
    CHECK(mt_map(0x54000120, &off, &l1) == MT_MAP_DIRECT && off == 0x02120, "MCU DMA0 -> %x", off);
    CHECK(mt_map(MT_WFSYS_SW_RST_B, &off, &l1) == MT_MAP_L1 && l1 == 0x1800 && off == 0x0140,
          "WFSYS reset through L1: %x/%x", l1, off);
    CHECK(mt_map(MT_HW_CHIPID, &off, &l1) == MT_MAP_L1 && l1 == 0x7001 && off == 0x0200, "chip id through L1");
    CHECK(mt_map(MT_CONN_STATUS, &off, &l1) == MT_MAP_L1 && l1 == 0x7c05 && off == 0x3c10, "CONN_STATUS through L1");
    CHECK(mt_map(0x12345678, &off, &l1) == MT_MAP_NONE, "unknown range refused");
    CHECK(mt_map(0x7c400000, &off, &l1) == MT_MAP_NONE, "past CONN_INFRA refused");
}

static void t_good(void)
{
    card_reset();
    mt_hwinfo_t h = {0};
    int st = mt_bringup_regs(&bus, &h);
    CHECK(st == MT_ST_REGS_OK && h.stage == st, "good card: stage %s", mt_stage_word(st));
    CHECK(h.chipid == 0x7922 && h.rev == 0 && h.bound == 0x80, "chip %x rev %x bound %x", h.chipid, h.rev, h.bound);
    CHECK(h.fwown_tries == 1 && h.drvown_tries == 1, "own tries %u/%u", h.fwown_tries, h.drvown_tries);
    CHECK(m.own_sync == 0, "left driver-owned");
    CHECK((m.wfsys & (WFSYS_SW_RST_B | WFSYS_SW_INIT_DONE)) == (WFSYS_SW_RST_B | WFSYS_SW_INIT_DONE), "subsystem out of reset");
    CHECK(h.wfsys_ms >= 19 && h.wfsys_ms <= 21, "INIT_DONE after %u ms", h.wfsys_ms);
    CHECK(h.glo_arrival == 0x5030b87f, "glo on arrival %08x", h.glo_arrival);
    CHECK(!(m.glo & (GLO_TX_DMA_EN | GLO_RX_DMA_EN | GLO_TX_DMA_BUSY | GLO_RX_DMA_BUSY)), "DMA left off: %08x", m.glo);
    CHECK(m.host_int == 0, "host interrupts off");
    CHECK(h.misc == 3 && h.conn_status == 0, "misc %x conn %x", h.misc, h.conn_status);
    CHECK(m.bad_access == 0, "%u accesses to registers the bring-up should not touch", m.bad_access);
    CHECK(m.now_us >= 50000 && m.now_us < 200000, "good bring-up took %llu us", (unsigned long long)m.now_us);
}

static void t_dead(void)
{
    card_reset(); m.dead = 1;
    mt_hwinfo_t h = {0};
    CHECK(mt_bringup_regs(&bus, &h) == MT_ST_DEAD, "all-ones card is dead: %s", mt_stage_word(h.stage));
    CHECK(m.now_us == 0, "dead card: no waiting (%llu us)", (unsigned long long)m.now_us);
}

static void t_fwown(void)
{
    card_reset(); m.fwown_never = 1;
    mt_hwinfo_t h = {0};
    CHECK(mt_bringup_regs(&bus, &h) == MT_ST_FWOWN_FAIL && h.fwown_tries == 10, "fw own: %s, %u tries",
          mt_stage_word(h.stage), h.fwown_tries);
    CHECK(m.now_us >= 490000 && m.now_us <= 510000, "fw own gave up after %llu us", (unsigned long long)m.now_us);
}

static void t_drvown(void)
{
    card_reset(); m.drvown_never = 1;
    mt_hwinfo_t h = {0};
    CHECK(mt_bringup_regs(&bus, &h) == MT_ST_DRVOWN_FAIL && h.drvown_tries == 10, "drv own: %s",
          mt_stage_word(h.stage));
    CHECK(m.l1_writes == 0, "no chip registers read without ownership");
}

static void t_slow_own(void)
{
    card_reset(); m.sync_after = 120;    /* more than one 50-poll round: a retry must rewrite the request */
    mt_hwinfo_t h = {0};
    int st = mt_bringup_regs(&bus, &h);
    CHECK(st == MT_ST_FWOWN_FAIL, "a sync slower than 50 ms per try never comes, as each try restarts it: %s",
          mt_stage_word(st));
    card_reset(); m.sync_after = 40;
    memset(&h, 0, sizeof h);
    st = mt_bringup_regs(&bus, &h);
    CHECK(st == MT_ST_REGS_OK && h.fwown_tries == 1, "40 ms sync: %s tries %u", mt_stage_word(st), h.fwown_tries);
}

static void t_badchip(void)
{
    card_reset(); m.chipid = 0x7961;
    mt_hwinfo_t h = {0};
    CHECK(mt_bringup_regs(&bus, &h) == MT_ST_BADCHIP && h.chipid == 0x7961, "MT7921 is not taken: %s",
          mt_stage_word(h.stage));
    CHECK(m.wfsys == (WFSYS_SW_RST_B | WFSYS_SW_INIT_DONE), "wrong chip: not reset");
    CHECK(m.glo == 0x5030b87f, "wrong chip: DMA not touched");
}

static void t_wfsys(void)
{
    card_reset(); m.wfsys_never = 1;
    mt_hwinfo_t h = {0};
    CHECK(mt_bringup_regs(&bus, &h) == MT_ST_WFSYS_FAIL, "reset never done: %s", mt_stage_word(h.stage));
    CHECK(m.now_us >= 550000 && m.now_us < 700000, "wfsys gave up after %llu us", (unsigned long long)m.now_us);
}

static void t_dma(void)
{
    card_reset(); m.dma_stuck = 1;
    mt_hwinfo_t h = {0};
    CHECK(mt_bringup_regs(&bus, &h) == MT_ST_DMA_BUSY, "DMA stuck busy: %s", mt_stage_word(h.stage));
}

static void t_words(void)
{
    for (int s = MT_ST_NONE; s <= MT_ST_REGS_OK; s++) {
        const char *w = mt_stage_word(s);
        CHECK(strcmp(w, "unknown") && !strchr(w, ' '), "stage %d word '%s'", s, w);
    }
}

/* ---- firmware ---- */

static void put_be32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }
static void put_le32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

/* A patch with one section: data at 160, len bytes, for addr, sec_key_idx key. */
static size_t mk_patch(uint8_t *b, uint32_t nreg, uint32_t type, uint32_t off, uint32_t len, uint32_t key)
{
    size_t n = 160 + 4096;
    memset(b, 0, n);
    memcpy(b, "20261027203145a\n", 16);
    memcpy(b + 16, "ALPS", 4);
    put_be32(b + 20, 0x8a108a10);
    put_be32(b + 24, 0xffffffff);
    put_be32(b + 44, nreg);
    for (uint32_t i = 0; i < nreg && i < 1; i++) {
        uint8_t *s = b + 96;
        put_be32(s, type); put_be32(s + 4, off); put_be32(s + 8, len);
        put_be32(s + 12, 0x900000); put_be32(s + 16, len); put_be32(s + 20, key);
    }
    return n;
}

static void t_patch(void)
{
    static uint8_t b[8192];
    mt_fw_plan_t p;
    size_t n = mk_patch(b, 1, 0x40002, 160, 4096, 0x01000000);
    CHECK(mt_fw_parse_patch(b, n, &p) == MT_FW_OK, "good patch");
    CHECK(p.n == 1 && p.c[0].addr == 0x900000 && p.c[0].len == 4096 && p.c[0].off == 160, "patch chunk");
    CHECK(p.c[0].mode == (MT_DL_NEED_RSP | MT_DL_ENCRYPT | MT_DL_RESET_SEC_IV), "AES key 0 mode %08x", p.c[0].mode);
    CHECK(!strcmp(p.platform, "ALPS") && !strcmp(p.build, "20261027203145a") && p.hw_sw_ver == 0x8a108a10,
          "patch header: %s %s %08x", p.platform, p.build, p.hw_sw_ver);
    mk_patch(b, 1, 0x40002, 160, 4096, 0x01000002);
    CHECK(mt_fw_parse_patch(b, n, &p) == 0 && p.c[0].mode == (MT_DL_NEED_RSP | MT_DL_ENCRYPT | MT_DL_RESET_SEC_IV | 0x4),
          "AES key 2 mode %08x", p.c[0].mode);
    mk_patch(b, 1, 0x40002, 160, 4096, 0x02000000);
    CHECK(mt_fw_parse_patch(b, n, &p) == 0 && p.c[0].mode == (MT_DL_NEED_RSP | MT_DL_ENCRYPT | MT_DL_ENCRY_MODE_SEL | MT_DL_RESET_SEC_IV),
          "scramble mode %08x", p.c[0].mode);
    mk_patch(b, 1, 0x40002, 160, 4096, 0xffffffff);
    CHECK(mt_fw_parse_patch(b, n, &p) == 0 && p.c[0].mode == MT_DL_NEED_RSP, "no security info: plain");
    mk_patch(b, 1, 0x40002, 160, 4096, 0x03000000);
    CHECK(mt_fw_parse_patch(b, n, &p) == MT_FW_EENC, "unknown encryption refused");
    mk_patch(b, 1, 0x40003, 160, 4096, 0);
    CHECK(mt_fw_parse_patch(b, n, &p) == MT_FW_ETYPE, "wrong section type refused");
    mk_patch(b, 1, 0x40002, 160, 4097, 0);
    CHECK(mt_fw_parse_patch(b, n, &p) == MT_FW_EBOUNDS, "section past the end refused");
    mk_patch(b, 1, 0x40002, 0xfffffff0u, 0x100, 0);
    CHECK(mt_fw_parse_patch(b, n, &p) == MT_FW_EBOUNDS, "offset overflow refused");
    mk_patch(b, 0, 0x40002, 160, 4096, 0);
    CHECK(mt_fw_parse_patch(b, n, &p) == MT_FW_ECOUNT, "zero sections refused");
    mk_patch(b, 1000, 0x40002, 160, 4096, 0);
    CHECK(mt_fw_parse_patch(b, n, &p) == MT_FW_ECOUNT, "too many sections refused");
    mk_patch(b, 3, 0x40002, 160, 4096, 0);
    CHECK(mt_fw_parse_patch(b, 100, &p) == MT_FW_ESHORT, "section table past a short file refused");
    CHECK(mt_fw_parse_patch(b, 95, &p) == MT_FW_ESHORT, "short header refused");
}

/* RAM image: regions of the given lengths/features, then the table, then the trailer. */
static size_t mk_ram(uint8_t *b, int nreg, const uint32_t *len, const uint8_t *fs, size_t pad)
{
    size_t off = 0;
    for (int i = 0; i < nreg; i++) off += len[i];
    off += pad;
    memset(b, 0x5a, off);
    uint8_t *t = b + off;
    for (int i = 0; i < nreg; i++, t += MT_RAM_REGION_SZ) {
        memset(t, 0, MT_RAM_REGION_SZ);
        put_le32(t + 16, 0x100000u * (uint32_t)(i + 1));
        put_le32(t + 20, len[i]);
        t[24] = fs[i];
    }
    memset(t, 0, MT_RAM_TRAILER_SZ);
    t[0] = 0x10; t[1] = 0; t[2] = (uint8_t)nreg; t[3] = 2; t[4] = 1;
    memcpy(t + 7, "____000000", 10);
    memcpy(t + 17, "20261027203227", 15);
    return (size_t)(t + MT_RAM_TRAILER_SZ - b);
}

static void t_ram(void)
{
    static uint8_t b[65536];
    mt_fw_plan_t p;
    uint32_t len[3] = { 1000, 2000, 3000 };
    uint8_t fs[3] = { 0x21, 0x13, 0x40 };
    size_t n = mk_ram(b, 3, len, fs, 144);
    CHECK(mt_fw_parse_ram(b, n, &p) == MT_FW_OK, "good RAM image");
    CHECK(p.n == 3 && p.c[1].off == 1000 && p.c[2].off == 3000 && p.c[2].skip && !p.c[0].skip, "RAM offsets/skip");
    CHECK(p.bytes == 3000, "downloaded bytes %u", p.bytes);
    CHECK(p.start_addr == 0x100000 && p.start_option == MT_FW_START_OVERRIDE, "override start %x/%x",
          p.start_addr, p.start_option);
    CHECK(p.c[0].mode == (MT_DL_NEED_RSP | MT_DL_ENCRYPT | MT_DL_RESET_SEC_IV), "region 0 mode %08x", p.c[0].mode);
    CHECK(p.c[1].mode == (MT_DL_NEED_RSP | MT_DL_ENCRYPT | MT_DL_RESET_SEC_IV | MT_DL_ENCRY_MODE_SEL | 0x2),
          "region 1 mode %08x", p.c[1].mode);
    CHECK(p.chip_id == 0x10 && !strcmp(p.ver, "____000000") && !strcmp(p.build, "20261027203227"),
          "trailer %x %s %s", p.chip_id, p.ver, p.build);
    uint8_t fs2[3] = { 0x01, 0x01, 0x60 };    /* override on a NON_DL region does not count */
    n = mk_ram(b, 3, len, fs2, 0);
    CHECK(mt_fw_parse_ram(b, n, &p) == 0 && p.start_addr == 0 && p.start_option == 0, "no override from a skipped region");
    uint32_t big[3] = { 1000, 2000, 3000 };
    n = mk_ram(b, 3, big, fs, 0);
    put_le32(b + n - MT_RAM_TRAILER_SZ - MT_RAM_REGION_SZ + 20, 3001);
    CHECK(mt_fw_parse_ram(b, n, &p) == MT_FW_EBOUNDS, "region into the table refused");
    put_le32(b + n - MT_RAM_TRAILER_SZ - MT_RAM_REGION_SZ + 20, 0xffffffffu);
    CHECK(mt_fw_parse_ram(b, n, &p) == MT_FW_EBOUNDS, "huge region refused");
    n = mk_ram(b, 3, len, fs, 0);
    b[n - MT_RAM_TRAILER_SZ + 2] = 0;
    CHECK(mt_fw_parse_ram(b, n, &p) == MT_FW_ECOUNT, "zero regions refused");
    b[n - MT_RAM_TRAILER_SZ + 2] = 200;
    CHECK(mt_fw_parse_ram(b, n, &p) == MT_FW_ECOUNT, "200 regions refused");
    b[n - MT_RAM_TRAILER_SZ + 2] = 3;
    CHECK(mt_fw_parse_ram(b + n - 100, 100, &p) == MT_FW_ESHORT, "table bigger than the file refused");
    CHECK(mt_fw_parse_ram(b, 35, &p) == MT_FW_ESHORT, "short trailer refused");
}

static uint8_t *slurp(const char *dir, const char *name, size_t *n)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/%s", dir, name);
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc((size_t)sz);
    assert(b && fread(b, 1, (size_t)sz, f) == (size_t)sz);
    fclose(f);
    *n = (size_t)sz;
    return b;
}

/* linux-firmware 20261027 (sha256 5356256c... and ae4dab06...): what mt76 would send. */
static int t_real(const char *dir)
{
    size_t n;
    mt_fw_plan_t p;
    uint8_t *b = slurp(dir, "WIFI_MT7922_patch_mcu_1_1_hdr.bin", &n);
    if (!b) { printf("note: no patch file in %s\n", dir); return 0; }
    int e = mt_fw_parse_patch(b, n, &p);
    CHECK(e == 0, "real patch: %s", mt_fw_strerror(e));
    printf("real patch: %s %s hw/sw %08x, %d section(s), %u bytes, first %08x+%u mode %08x\n",
           p.platform, p.build, p.hw_sw_ver, p.n, p.bytes, p.c[0].addr, p.c[0].len, p.c[0].mode);
    CHECK(p.n >= 1 && p.c[0].addr == 0x900000, "patch goes to 0x900000 (PATCH_START_REQ)");
    free(b);
    b = slurp(dir, "WIFI_RAM_CODE_MT7922_1.bin", &n);
    if (!b) { printf("note: no RAM file in %s\n", dir); return 1; }
    e = mt_fw_parse_ram(b, n, &p);
    CHECK(e == 0, "real RAM: %s", mt_fw_strerror(e));
    printf("real RAM: chip %02x ver %s build %s, %d regions, %u bytes to send, start %08x option %x\n",
           p.chip_id, p.ver, p.build, p.n, p.bytes, p.start_addr, p.start_option);
    for (int i = 0; i < p.n; i++)
        printf("  region %d: %08x+%u at %u mode %08x%s\n", i, p.c[i].addr, p.c[i].len, p.c[i].off,
               p.c[i].mode, p.c[i].skip ? " (not sent)" : "");
    CHECK(p.start_option & MT_FW_START_OVERRIDE, "RAM code names its start address");
    free(b);
    return 2;
}

int main(int argc, char **argv)
{
    t_map();
    t_good();
    t_dead();
    t_fwown();
    t_drvown();
    t_slow_own();
    t_badchip();
    t_wfsys();
    t_dma();
    t_words();
    t_patch();
    t_ram();
    int real = argc > 1 && argv[1][0] ? t_real(argv[1]) : 0;
    if (fails) { printf("mt7922 host: %d FAILED\n", fails); return 1; }
    printf("mt7922 host: OK (real firmware files parsed: %d)\n", real);
    return 0;
}
