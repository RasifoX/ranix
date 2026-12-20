/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Chip family table for rtl8168.c; see rtl8168_fam.h. Hardware seen: 8168H
 * (Casper, XID 0x541). The others are on the BSDs' word until a tester's card
 * says so (THANKS.md); the driver's bring-up has bounded waits, so a wrong
 * guess costs the network, not the boot. Add a family only from a BSD source.
 *
 * Not here on purpose: 8169/8110 (PCI, another register set), 8168B/C/CP and
 * 8103E (MAC sleep and WOL handling this driver lacks), 8168DP (TX poll wait),
 * 8401E (an extra register write), 8168EP/FP/8411B (management firmware). */
#include "rtl8168_fam.h"

static const rtl_family_t rtl_families[] = {
    /* hwrev        name                    g+ fast mstat cstop txq pmch
     * (g+ rows: cmdstop is not used on that engine, see rtl_quiesce) */
    { 0x54000000u, "rtl8168h/8111h",         1, 0, 1, 0, 0, 0xC0 },
    { 0x50800000u, "rtl8168gu/8111gu",       1, 0, 1, 0, 0, 0xC0 },
    { 0x4C000000u, "rtl8168g/8111g",         1, 0, 1, 0, 0, 0xC0 },
    { 0x48800000u, "rtl8411",                0, 0, 1, 1, 1, 0 },
    { 0x48000000u, "rtl8168f/8111f",         0, 0, 1, 1, 1, 0 },
    { 0x2C800000u, "rtl8168e-vl/8111e-vl",   0, 0, 1, 1, 1, 0 },
    { 0x2C000000u, "rtl8168e/8111e",         0, 0, 1, 1, 0, 0x80 },
    { 0x28000000u, "rtl8168d/8111d",         0, 0, 1, 1, 0, 0x80 },
    { 0x44000000u, "rtl8402",                0, 1, 1, 1, 1, 0x80 },
    { 0x44800000u, "rtl8106e",               0, 1, 1, 1, 0, 0x80 },
    { 0x40C00000u, "rtl8105e",               0, 1, 1, 1, 0, 0x80 },
    { 0x40800000u, "rtl8105e",               0, 1, 1, 1, 0, 0x80 },
    { 0x34800000u, "rtl8102e",               0, 1, 1, 1, 0, 0 },
    { 0x24C00000u, "rtl8102el",              0, 1, 1, 1, 0, 0 },
    { 0x24800000u, "rtl8102el",              0, 1, 1, 1, 0, 0 },
    { 0x34000000u, "rtl8101e",               0, 1, 0, 0, 0, 0 },
};

int rtl_family_lookup(uint32_t txcfg, uint16_t devid, rtl_family_t *out)
{
    /* FreeBSD: 0x0xxxxxxx and 0x1xxxxxxx are the 8169 line, which also uses
     * bit 31; it shares no values with the table, but say so rather than rely
     * on it. */
    uint32_t top = txcfg & 0x70000000u;
    if (top == 0 || top == 0x10000000u) return -1;

    uint32_t hwrev = txcfg & RTL_TXCFG_HWREV;
    for (unsigned k = 0; k < sizeof rtl_families / sizeof rtl_families[0]; k++) {
        if (rtl_families[k].hwrev != hwrev) continue;
        *out = rtl_families[k];
        /* FreeBSD: an 8168GU or 8168H engine under the 810x device id is the
         * 10/100 RTL8106E(US) or RTL8107E. */
        if (out->g_plus && devid == RTL_DEVID_810X && hwrev != 0x4C000000u) {
            out->fast = 1;
            out->name = "rtl8106eus/8107e";
        }
        return 0;
    }
    return -1;
}
