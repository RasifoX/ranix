/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * MediaTek MT7922 Wi-Fi (PCI 14c3:0616, also sold as 14c3:7922; AMD RZ616):
 * the kernel half, steps 1 and 2 of 4.
 *
 * Step 1, at boot: find the card, wake it to D0, map BAR0, and run the
 * register-only bring-up in mt7922_hw.c (ownership handshake, chip id, Wi-Fi
 * subsystem reset, WFDMA stopped). Bus mastering stays off and no interrupt is
 * enabled: nothing at boot lets the card touch memory. One boot log line and one
 * /proc/hwdiag line say how far the card got:
 *
 *   wifi mt7922 bdf=02:00.0 device=1558 stage=regs-ok chip=31010 rev=0 ... fw=none
 *
 * Step 2, on request: "load" written to /dev/mt7922 (a boot service does it once
 * the root file system is there) reads the two firmware files from
 * /lib/firmware/mediatek, turns bus mastering on, starts the MCU DMA rings and
 * boots the firmware (mt7922_mcu.c). The result is a log line and fw=<stage> in
 * the hwdiag line; fw=up with a MAC address means the firmware runs and answers.
 * Reading /dev/mt7922 gives the same state as one text line. Polled, no
 * interrupts.
 *
 * Later steps: scan, then WPA2 join; the 802.11 and WPA2 side runs in user space
 * as it does for the RTL8723BE (rtw8723.c).
 *
 * Ranix's own code. The chip facts come from Linux mt76 (ISC) and are credited
 * in mt7922_hw.c, mt7922_mcu.c and mt7922_fw.c, the files that use them. PCI facts: PCI Local
 * Bus Specification 3.0 (6.2.2 Command, 6.2.5.1 BAR sizing with decode off),
 * PCI Bus Power Management Interface 1.2 (PMCSR, 10 ms after D3hot), PCI Express
 * Base 3.0 (7.8.7 Link Control, ASPM bits 1:0).
 */
#include <uapi/types.h>
#include <kernel/pci.h>
#include <kernel/kprintf.h>
#include <kernel/mm/vm.h>
#include <kernel/hwdiag.h>
#include <kernel/cmdline.h>
#include <kernel/init.h>
#include <kernel/vfs.h>
#include <kernel/errno.h>
#include <kernel/hal.h>
#include <kernel/fs/devfs.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>
#include <kernel/proc.h>
#include <kernel/time.h>
#include <asm/mmu.h>
#include <asm/io.h>
#include "mt7922_hw.h"
#include "mt7922_mcu.h"

#define FW_PATCH "/lib/firmware/mediatek/WIFI_MT7922_patch_mcu_1_1_hdr.bin"
#define FW_RAM   "/lib/firmware/mediatek/WIFI_RAM_CODE_MT7922_1.bin"
#define FW_MAX   (4u << 20)

#define VENDOR_MEDIATEK  0x14c3
#define PM_CSR           0x04

static const uint16_t mt_ids[] = { 0x0616, 0x7922 };

static struct {
    uint8_t  bus, dev, fn;
    uint16_t device, subven, subdev;
    int      pm_before;          /* D-state on arrival, -1 without a PM capability */
    uint64_t bar0, bar0_size;
    volatile uint8_t *regs;
    mt_bus_t b;
    mt_hwinfo_t hw;
    mt_mcu_t mcu;
    volatile int loading;
    uint32_t loads;
} g;

static void mt_udelay(uint32_t us) { while (us--) (void)inb(0x80); }   /* ~1 us per read, as rtw8723.c */

/* The firmware load's waits: asleep, so the CPU serves the rest of the machine
 * meanwhile. A pending signal ends a sleep at once: the rest of that wait spins. */
static void mt_msleep(uint32_t ms)
{
    uint64_t end = mono_ns() + (uint64_t)ms * 1000000ULL;
    while (mono_ns() < end) {
        if (task_has_actionable_signal()) {
            uint64_t left_us = (end - mono_ns()) / 1000ULL;
            mt_udelay((uint32_t)left_us);
            return;
        }
        task_sleep_until_ns(end);
    }
}

static uint32_t bus_rd(mt_bus_t *b, uint32_t off)
{
    (void)b;
    if (off > MT_BAR0_SIZE - 4) return 0xffffffffu;
    return mmio_read32((volatile uint32_t *)(g.regs + off));
}

static void bus_wr(mt_bus_t *b, uint32_t off, uint32_t v)
{
    (void)b;
    if (off > MT_BAR0_SIZE - 4) return;
    mmio_write32((volatile uint32_t *)(g.regs + off), v);
}

/* /proc/hwdiag: one line, raw readings; numbers in decimal as hw_kv prints them. */
static void mt_diag(hw_out_t *o)
{
    static const char hx[] = "0123456789abcdef";
    char bdf[8] = { hx[g.bus >> 4], hx[g.bus & 15], ':', hx[g.dev >> 4], hx[g.dev & 15], '.',
                    (char)('0' + g.fn), 0 };
    hw_begin(o, "wifi", "mt7922");
    hw_ks(o, "bdf", bdf);
    hw_kv(o, "device", g.device);
    hw_ks(o, "stage", mt_stage_word(g.hw.stage));
    hw_kv(o, "pm_before", (uint64_t)(g.pm_before < 0 ? 9 : g.pm_before));
    hw_kv(o, "bar0_size", g.bar0_size);
    if (g.hw.stage >= MT_ST_DEAD) hw_kv(o, "lpctl", g.hw.lpctl_arrival);
    if (g.hw.stage >= MT_ST_FWOWN_FAIL) hw_kv(o, "fwown_tries", g.hw.fwown_tries);
    if (g.hw.stage >= MT_ST_DRVOWN_FAIL) hw_kv(o, "drvown_tries", g.hw.drvown_tries);
    if (g.hw.stage >= MT_ST_BADCHIP) {
        hw_kv(o, "chip", g.hw.chipid);
        hw_kv(o, "rev", g.hw.rev);
    }
    if (g.hw.stage >= MT_ST_DMA_BUSY) {
        hw_kv(o, "wfsys_ms", g.hw.wfsys_ms);
        hw_kv(o, "glo_arrival", g.hw.glo_arrival);
    }
    if (g.hw.stage == MT_ST_REGS_OK) {
        hw_kv(o, "misc", g.hw.misc);
        hw_kv(o, "conn_status", g.hw.conn_status);
    }
    hw_ks(o, "fw", mt_fw_stage_word(g.mcu.stage));
    if (g.mcu.stage != MT_FW_ST_NONE) {
        hw_kv(o, "fw_loads", g.loads);
        hw_kv(o, "fw_sem", (uint64_t)(g.mcu.sem < 0 ? 9 : g.mcu.sem));
        hw_kv(o, "mcu_timeouts", g.mcu.timeouts);
        hw_kv(o, "mcu_last_cmd", g.mcu.last_cmd);
        hw_kv(o, "mcu_events", g.mcu.events);
    }
    if (g.mcu.stage == MT_FW_ST_UP) {
        char mac[13];
        for (int i = 0; i < 6; i++) { mac[2 * i] = hx[g.mcu.mac[i] >> 4]; mac[2 * i + 1] = hx[g.mcu.mac[i] & 15]; }
        mac[12] = 0;
        hw_ks(o, "mac", mac);
        hw_kv(o, "n9_ms", g.mcu.n9_ms);
    }
    hw_end(o);
}

/* ── step 2: firmware boot on request ─────────────────────── */

static void mt_wmb(void) { __asm__ volatile("sfence" ::: "memory"); }

/* DMA memory below 4 GiB, never freed: the card may still hold any address it was
 * given. Blocks above 4 GiB are held aside until a low one comes (as rtw8723.c). */
static void bus_master(mt_bus_t *b)
{
    (void)b;
    uint16_t cmd = pci_read16(g.bus, g.dev, g.fn, PCI_COMMAND);
    pci_write16(g.bus, g.dev, g.fn, PCI_COMMAND, (uint16_t)(cmd | PCI_CMD_MASTER));
}

static void *mt_dma_alloc(mt_bus_t *b, uint32_t bytes, uint64_t *phys)
{
    (void)b;
    int order = 0;
    while ((4096UL << order) < bytes) order++;
    void *held[64];
    int nheld = 0;
    uint64_t got = 0;
    for (int t = 0; t < 64; t++) {
        void *p = buddy_alloc(order);
        if (!p) break;
        if ((uint64_t)p + (4096UL << order) <= 0x100000000UL) { got = (uint64_t)p; break; }
        held[nheld++] = p;
    }
    while (nheld) buddy_free((uint64_t)held[--nheld], order);
    if (!got) return 0;
    *phys = got;
    void *v = (void *)PHYS_TO_VIRT(got);
    memset(v, 0, 4096UL << order);
    return v;
}

/* A whole file into kmalloc'd memory, in the writer's process context. */
static uint8_t *mt_read_file(const char *path, size_t *len)
{
    vfs_stat_t st = {0};
    if (vfs_stat(path, &st) != 0 || st.size <= 0 || (uint64_t)st.size > FW_MAX) return 0;
    uint8_t *buf = kmalloc((size_t)st.size);
    if (!buf) return 0;
    int fd = vfs_open(path, O_RDONLY, 0);
    if (fd < 0) { kfree(buf); return 0; }
    size_t got = 0;
    while (got < (size_t)st.size) {
        ssize_t n = vfs_kread_fd(fd, buf + got, (size_t)st.size - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    vfs_close(fd);
    if (got != (size_t)st.size) { kfree(buf); return 0; }
    *len = got;
    return buf;
}

/* Once the firmware runs, nothing on the host takes what the card sends: there
 * is no data path yet and no interrupt handler (INTx is off, the step is
 * polled). Left as it was, with bus mastering on, the WFDMA engines running and
 * the firmware producing events, the card was free to write host memory; Nitro
 * froze a few seconds after "firmware stage up" every time and ran with
 * mt7922.off (12-02). Quiet it: host interrupts masked, both WFDMA
 * engines stopped and idle, bus mastering off, until a data path takes the
 * card. mt7922.keepdma on the command line leaves it running (for that work). */
static void mt_quiesce(void)
{
    if (cmdline_has("mt7922.keepdma")) {
        kprintf(KERN_INFO "mt7922: card left running after firmware up (mt7922.keepdma)\n");
        return;
    }
    uint32_t sta = mt_rr(&g.b, MT_WFDMA0_HOST_INT_STA);
    mt_wr(&g.b, MT_WFDMA0_HOST_INT_ENA, 0);
    uint32_t glo = mt_rr(&g.b, MT_WFDMA0_GLO_CFG);
    mt_wr(&g.b, MT_WFDMA0_GLO_CFG, glo & ~(GLO_TX_DMA_EN | GLO_RX_DMA_EN));
    int idle = 0, ms = 0;
    for (; ms < 100 && !idle; ms++) {
        idle = !(mt_rr(&g.b, MT_WFDMA0_GLO_CFG) & (GLO_TX_DMA_BUSY | GLO_RX_DMA_BUSY));
        if (!idle) mt_msleep(1);
    }
    uint16_t cmd = pci_read16(g.bus, g.dev, g.fn, PCI_COMMAND);
    pci_write16(g.bus, g.dev, g.fn, PCI_COMMAND, (uint16_t)(cmd & ~PCI_CMD_MASTER));
    kprintf(KERN_INFO "mt7922: quiet after firmware up: int_sta 0x%08x, glo 0x%08x, dma %s in %d ms, bus master off\n",
            sta, glo, idle ? "idle" : "STILL BUSY", ms);
}

/* MSI and MSI-X off at probe: the card runs polled, and an MSI it sent with an
 * enable some earlier owner left on would land as an unrouted vector. */
static void mt_msi_off(void)
{
    uint8_t c = pci_find_cap(g.bus, g.dev, g.fn, PCI_CAP_MSI);
    uint16_t was_msi = 0, was_msix = 0;
    if (c) {
        was_msi = pci_read16(g.bus, g.dev, g.fn, (uint8_t)(c + 2));
        pci_write16(g.bus, g.dev, g.fn, (uint8_t)(c + 2), (uint16_t)(was_msi & ~1u));
    }
    c = pci_find_cap(g.bus, g.dev, g.fn, PCI_CAP_MSIX);
    if (c) {
        was_msix = pci_read16(g.bus, g.dev, g.fn, (uint8_t)(c + 2));
        pci_write16(g.bus, g.dev, g.fn, (uint8_t)(c + 2), (uint16_t)(was_msix & ~0x8000u));
    }
    if ((was_msi & 1) || (was_msix & 0x8000))
        kprintf(KERN_WARN "mt7922: MSI%s was left enabled, turned off\n", (was_msix & 0x8000) ? "-X" : "");
}

static int mt_load(void)
{
    if (g.hw.stage != MT_ST_REGS_OK) return -ENODEV;
    if (g.mcu.stage == MT_FW_ST_UP) return 0;            /* once is enough until a reset path exists */
    g.loads++;
    size_t pl = 0, rl = 0;
    uint8_t *patch = mt_read_file(FW_PATCH, &pl);
    uint8_t *ram = patch ? mt_read_file(FW_RAM, &rl) : 0;
    if (!patch || !ram) {
        g.mcu.stage = MT_FW_ST_NOFILE;
        kprintf(KERN_ERR "mt7922: firmware: cannot read %s, stage nofile\n", patch ? FW_RAM : FW_PATCH);
        kfree(patch);
        return -ENOENT;
    }
    /* Registers only: bus mastering comes from mt_dma_start (bus_master),
     * once every ring is the driver's or parked. */
    uint16_t cmd = pci_read16(g.bus, g.dev, g.fn, PCI_COMMAND);
    pci_write16(g.bus, g.dev, g.fn, PCI_COMMAND, (uint16_t)(cmd | PCI_CMD_MEM));
    g.mcu.b = &g.b;
    kprintf(KERN_INFO "mt7922: firmware load starts (%zu + %zu bytes)\n", pl, rl);   /* a load that never ends shows */
    uint64_t t0 = mono_ns();
    g.b.msleep = mt_msleep;   /* a write: this task may sleep */
    int st = mt_dma_start(&g.mcu, mt_dma_alloc) ? g.mcu.stage : mt_fw_boot(&g.mcu, patch, pl, ram, rl);
    if (st == MT_FW_ST_UP) mt_quiesce();
    g.b.msleep = 0;
    kprintf(KERN_INFO "mt7922: firmware load took %llu ms\n", (unsigned long long)((mono_ns() - t0) / 1000000ULL));
    kfree(patch);
    kfree(ram);
    const uint8_t *m = g.mcu.mac;
    kprintf(KERN_INFO "mt7922: firmware stage %s: sem %d, %u bytes sent, events %u (stray %u), timeouts %u, "
            "last cmd 0x%02x seq %u, ready %u ms, mac %02x:%02x:%02x:%02x:%02x:%02x\n",
            mt_fw_stage_word(st), g.mcu.sem, g.mcu.sent_bytes, g.mcu.events, g.mcu.stray, g.mcu.timeouts,
            g.mcu.last_cmd, g.mcu.last_seq, g.mcu.n9_ms, m[0], m[1], m[2], m[3], m[4], m[5]);
    return st == MT_FW_ST_UP ? 0 : -EIO;
}

static ssize_t mt_dev_write(vfs_file_t *f, const void *buf, size_t len)
{
    (void)f;
    char c[8] = {0};
    if (fop_copy_from(c, buf, len < sizeof c - 1 ? len : sizeof c - 1)) return -EFAULT;
    if (memcmp(c, "load", 4) != 0) return -EINVAL;
    if (g.loading) return -EBUSY;
    g.loading = 1;
    int e = mt_load();
    g.loading = 0;
    return e ? e : (ssize_t)len;
}

static ssize_t mt_dev_read(vfs_file_t *f, void *buf, size_t len)
{
    (void)f;
    char t[512];
    hw_out_t o = { t, sizeof t };
    mt_diag(&o);
    size_t n = sizeof t - o.rem;
    if (n > len) n = len;
    return fop_copy_to(buf, t, n) ? -EFAULT : (ssize_t)n;
}

static vfs_fops_t mt_fops = {
    .read  = mt_dev_read,
    .write = mt_dev_write,
};

static int mt_find(void)
{
    for (unsigned i = 0; i < sizeof mt_ids / sizeof mt_ids[0]; i++)
        if (pci_find(VENDOR_MEDIATEK, mt_ids[i], &g.bus, &g.dev, &g.fn) == 0) {
            g.device = mt_ids[i];
            return 0;
        }
    return -1;
}

static void mt_to_d0(void)
{
    uint8_t pm = pci_find_cap(g.bus, g.dev, g.fn, PCI_CAP_PM);
    g.pm_before = -1;
    if (!pm) return;
    uint16_t csr = pci_read16(g.bus, g.dev, g.fn, (uint8_t)(pm + PM_CSR));
    g.pm_before = csr & 3;
    if (g.pm_before) {
        uint32_t b0 = pci_read32(g.bus, g.dev, g.fn, PCI_BAR0);
        uint32_t b1 = pci_read32(g.bus, g.dev, g.fn, PCI_BAR1);
        pci_write16(g.bus, g.dev, g.fn, (uint8_t)(pm + PM_CSR), (uint16_t)(csr & ~3u));
        mt_udelay(10000);
        if (pci_read32(g.bus, g.dev, g.fn, PCI_BAR0) != b0) {   /* D3hot -> D0 may reset config space */
            pci_write32(g.bus, g.dev, g.fn, PCI_BAR0, b0);
            pci_write32(g.bus, g.dev, g.fn, PCI_BAR1, b1);
        }
    }
}

/* BAR0 base and size, with memory decode off while the BAR holds all ones. */
static int mt_bar0(void)
{
    uint32_t lo = pci_read32(g.bus, g.dev, g.fn, PCI_BAR0);
    if (lo & 1) return -1;
    int wide = (lo & 6) == 4;
    uint32_t hi = wide ? pci_read32(g.bus, g.dev, g.fn, PCI_BAR1) : 0;
    uint16_t cmd = pci_read16(g.bus, g.dev, g.fn, PCI_COMMAND);
    pci_write16(g.bus, g.dev, g.fn, PCI_COMMAND, (uint16_t)(cmd & ~(PCI_CMD_MEM | PCI_CMD_IO)));
    pci_write32(g.bus, g.dev, g.fn, PCI_BAR0, 0xffffffffu);
    uint32_t m = pci_read32(g.bus, g.dev, g.fn, PCI_BAR0) & ~0xfu;
    pci_write32(g.bus, g.dev, g.fn, PCI_BAR0, lo);
    pci_write16(g.bus, g.dev, g.fn, PCI_COMMAND, cmd);
    g.bar0 = (uint64_t)hi << 32 | (lo & ~0xfu);
    g.bar0_size = m ? (uint64_t)(~m + 1) : 0;
    return g.bar0 && g.bar0_size >= MT_BAR0_SIZE ? 0 : -1;
}

void mt7922_init(void)
{
    if (mt_find() != 0) return;          /* no card: the normal case */
    hwdiag_register(mt_diag);
    g.hw.stage = MT_ST_FOUND;
    uint32_t sub = pci_read32(g.bus, g.dev, g.fn, 0x2c);
    g.subven = (uint16_t)sub;
    g.subdev = (uint16_t)(sub >> 16);
    kprintf(KERN_INFO "mt7922: [14c3:%04x] at %02x:%02x.%u, subsystem %04x:%04x\n",
            g.device, g.bus, g.dev, g.fn, g.subven, g.subdev);
    if (cmdline_has("mt7922.off")) {
        kprintf(KERN_INFO "mt7922: off (mt7922.off), card not touched\n");
        return;
    }

    pci_set_driver(g.bus, g.dev, g.fn, "mt7921e");   /* Linux's name for it */
    mt_to_d0();
    if (mt_bar0() != 0) {
        g.hw.stage = MT_ST_NOBAR;
        kprintf(KERN_ERR "mt7922: BAR0 unusable (base 0x%llx size 0x%llx), stage nobar\n",
                (unsigned long long)g.bar0, (unsigned long long)g.bar0_size);
        return;
    }

    /* Memory decode on; bus mastering off (the last OS's rings may point at
     * memory that is now ours) and legacy interrupts off: this step is polled. */
    uint16_t cmd = pci_read16(g.bus, g.dev, g.fn, PCI_COMMAND);
    pci_write16(g.bus, g.dev, g.fn, PCI_COMMAND,
                (uint16_t)((cmd | PCI_CMD_MEM | PCI_CMD_INTX_OFF) & ~PCI_CMD_MASTER));
    mt_msi_off();
    uint8_t pcie = pci_find_cap(g.bus, g.dev, g.fn, PCI_CAP_PCIE);
    if (pcie) {                          /* ASPM off: the ownership handshake is timed */
        uint16_t lc = pci_read16(g.bus, g.dev, g.fn, (uint8_t)(pcie + 0x10));
        pci_write16(g.bus, g.dev, g.fn, (uint8_t)(pcie + 0x10), (uint16_t)(lc & ~3u));
    }

    g.regs = ioremap(g.bar0, MT_BAR0_SIZE, VM_READ | VM_WRITE | VM_NOCACHE | VM_DEVICE);
    if (!g.regs) {
        g.hw.stage = MT_ST_NOBAR;
        kprintf(KERN_ERR "mt7922: ioremap of BAR0 failed, stage nobar\n");
        return;
    }
    g.b.rd = bus_rd;
    g.b.wr = bus_wr;
    g.b.udelay = mt_udelay;
    g.b.wmb = mt_wmb;
    g.b.master = bus_master;

    int st = mt_bringup_regs(&g.b, &g.hw);
    kprintf(KERN_INFO "mt7922: stage %s: D%d->D0, BAR0 0x%llx/0x%llx, lpctl 0x%08x, own %u/%u tries, "
            "chip 0x%04x rev 0x%02x bound 0x%08x, wfsys %u ms, glo 0x%08x, misc 0x%08x, conn 0x%08x\n",
            mt_stage_word(st), g.pm_before, (unsigned long long)g.bar0,
            (unsigned long long)g.bar0_size, g.hw.lpctl_arrival, g.hw.fwown_tries, g.hw.drvown_tries,
            g.hw.chipid, g.hw.rev, g.hw.bound, g.hw.wfsys_ms, g.hw.glo_arrival, g.hw.misc,
            g.hw.conn_status);
    if (st == MT_ST_REGS_OK)
        devfs_register_device("mt7922", S_IFCHR | 0600, 0x0F12, &mt_fops);
}
