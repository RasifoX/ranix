/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * MediaTek MT7922 Wi-Fi (PCI 14c3:0616, also sold as 14c3:7922; AMD RZ616):
 * the kernel half, step 1 of 4.
 *
 * Step 1 (this file today): find the card, wake it to D0, map BAR0, and run the
 * register-only bring-up in mt7922_hw.c (ownership handshake, chip id, Wi-Fi
 * subsystem reset, WFDMA stopped). Bus mastering stays off and no interrupt is
 * enabled: nothing here lets the card touch memory. The result is one boot log
 * line and one /proc/hwdiag line saying how far the card got:
 *
 *   wifi mt7922 bdf=02:00.0 device=1558 stage=regs-ok chip=31010 rev=0 ...
 *
 * Later steps: firmware download and MCU commands (DMA rings), then scan, then
 * WPA2 join; the 802.11 and WPA2 side runs in user space as it does for the
 * RTL8723BE (rtw8723.c).
 *
 * Ranix's own code. The chip facts come from Linux mt76 (ISC) and are credited
 * in mt7922_hw.c and mt7922_fw.c, the files that use them. PCI facts: PCI Local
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
#include <asm/io.h>
#include "mt7922_hw.h"

#define VENDOR_MEDIATEK  0x14c3
#define PCI_CMD_INTX_OFF 0x0400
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
} g;

static void mt_udelay(uint32_t us) { while (us--) (void)inb(0x80); }   /* ~1 us per read, as rtw8723.c */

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
    hw_kv(o, "fw", 0);          /* step 2 loads it */
    hw_end(o);
}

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

    int st = mt_bringup_regs(&g.b, &g.hw);
    kprintf(KERN_INFO "mt7922: stage %s: D%d->D0, BAR0 0x%llx/0x%llx, lpctl 0x%08x, own %u/%u tries, "
            "chip 0x%04x rev 0x%02x bound 0x%08x, wfsys %u ms, glo 0x%08x, misc 0x%08x, conn 0x%08x\n",
            mt_stage_word(st), g.pm_before, (unsigned long long)g.bar0,
            (unsigned long long)g.bar0_size, g.hw.lpctl_arrival, g.hw.fwown_tries, g.hw.drvown_tries,
            g.hw.chipid, g.hw.rev, g.hw.bound, g.hw.wfsys_ms, g.hw.glo_arrival, g.hw.misc,
            g.hw.conn_status);
}
