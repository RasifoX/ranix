/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* RTL8168/810x family from TxConfig (drivers/net/rtl8168_fam.c). 12-20: a
 * tester's Dell Inspiron N5110 (PCI 10ec:8136 rev 0x05) logged "TxConfig
 * 0x43a00000, leaving it alone": XID 0x43a is an RTL8105E (FreeBSD
 * RL_HWREV_8105E 0x40800000), which the old table did not have. The Casper's
 * 8168H (XID 0x541) must keep exactly the flags it ran with. */
#include <stdio.h>
#include <string.h>
#include "drivers/net/rtl8168_fam.h"

static int fails;
#define T(cond, what) do { if (!(cond)) { printf("FAIL: %s\n", what); fails++; } } while (0)

static int fam(uint32_t txcfg, uint16_t devid, rtl_family_t *f)
{
    memset(f, 0, sizeof *f);
    return rtl_family_lookup(txcfg, devid, f);
}

/* XID in TxConfig bits 30..20, with the low TxConfig bits a chip shows after
 * reset (DMA burst and IFG fields) so the mask is exercised too. */
static uint32_t tx(uint32_t xid) { return (xid << 20) | 0x00000700u; }

int main(void)
{
    rtl_family_t f;

    T(rtl_xid(0x43a00000u) == 0x43a, "xid of the N5110 value");
    T(rtl_xid(0x54100f00u) == 0x541, "xid of the Casper value");

    /* Casper: 8168H, the flags the driver ran on hardware before this change */
    T(fam(tx(0x541), 0x8168, &f) == 0, "8168H XID 0x541 known");
    T(!strcmp(f.name, "rtl8168h/8111h") && f.g_plus == 1 && f.fast == 0 && f.macstat == 1 &&
      f.cmdstop == 0 && f.cmdstop_txq == 0 && f.pmch == 0xC0, "8168H flags unchanged");
    T(fam(tx(0x540), 0x8168, &f) == 0 && f.g_plus, "8168H XID 0x540");

    /* the tester's N5110 */
    T(fam(0x43a00000u, 0x8136, &f) == 0, "N5110 TxConfig 0x43a00000 known");
    T(!strcmp(f.name, "rtl8105e") && f.fast == 1 && f.g_plus == 0 && f.macstat == 1 &&
      f.cmdstop == 1 && f.cmdstop_txq == 0 && f.pmch == 0x80, "8105E flags as FreeBSD re_attach");
    T(fam(tx(0x408), 0x8136, &f) == 0 && !strcmp(f.name, "rtl8105e"), "8105E XID 0x408");
    T(fam(tx(0x40c), 0x8136, &f) == 0 && !strcmp(f.name, "rtl8105e"), "8105E spin1 XID 0x40c");
    T(fam(tx(0x448), 0x8136, &f) == 0 && !strcmp(f.name, "rtl8106e") && f.fast, "8106E");
    T(fam(tx(0x440), 0x8136, &f) == 0 && !strcmp(f.name, "rtl8402") && f.cmdstop_txq, "8402 waits for its TX queue");

    /* the families the driver had, and the ones FreeBSD flags the same way */
    T(fam(tx(0x4c0), 0x8168, &f) == 0 && !strcmp(f.name, "rtl8168g/8111g") && f.g_plus, "8168G");
    T(fam(tx(0x509), 0x8168, &f) == 0 && !strcmp(f.name, "rtl8168gu/8111gu") && !f.fast, "8168GU");
    T(fam(tx(0x281), 0x8168, &f) == 0 && !strcmp(f.name, "rtl8168d/8111d") && f.pmch == 0x80 && f.cmdstop, "8168D");
    T(fam(tx(0x2c1), 0x8168, &f) == 0 && !strcmp(f.name, "rtl8168e/8111e"), "8168E");
    T(fam(tx(0x2c8), 0x8168, &f) == 0 && !strcmp(f.name, "rtl8168e-vl/8111e-vl") && f.cmdstop_txq && !f.pmch, "8168E-VL");
    T(fam(tx(0x480), 0x8168, &f) == 0 && !strcmp(f.name, "rtl8168f/8111f") && f.cmdstop_txq, "8168F");
    T(fam(tx(0x488), 0x8168, &f) == 0 && !strcmp(f.name, "rtl8411"), "8411");
    T(fam(tx(0x340), 0x8136, &f) == 0 && !strcmp(f.name, "rtl8101e") && f.fast && !f.macstat && !f.cmdstop, "8101E");
    T(fam(tx(0x348), 0x8136, &f) == 0 && !strcmp(f.name, "rtl8102e") && f.fast && !f.pmch, "8102E");
    T(fam(tx(0x24c), 0x8136, &f) == 0 && !strcmp(f.name, "rtl8102el"), "8102EL spin1");

    /* an 8168H engine behind the 810x id is a 10/100 part (FreeBSD) */
    T(fam(tx(0x541), 0x8136, &f) == 0 && f.fast && f.g_plus, "8107E: H engine, 10/100");
    T(fam(tx(0x4c0), 0x8136, &f) == 0 && !f.fast, "8168G under 0x8136 stays gigabit");

    /* refused: 8169 line, the families left out on purpose, unknown values.
     * The mask is FreeBSD's 0x7CC00000: bit 22 separates 8103E from 8102E. */
    T(fam(0x00000000u, 0x8168, &f) != 0, "8169");
    T(fam(0x98000000u, 0x8168, &f) != 0, "8169/8110SCE (bit 31)");
    T(fam(tx(0x34c), 0x8136, &f) != 0, "8103E left out, not taken for 8102E");
    T(fam(tx(0x3c0), 0x8168, &f) != 0, "8168C left out");
    T(fam(tx(0x380), 0x8168, &f) != 0, "8168B left out");
    T(fam(tx(0x288), 0x8168, &f) != 0, "8168DP left out");
    T(fam(tx(0x240), 0x8136, &f) != 0, "8401E left out");
    T(fam(tx(0x500), 0x8168, &f) != 0, "8168EP left out");
    T(fam(tx(0x608), 0x8168, &f) != 0, "8125-class XID unknown");
    T(fam(0x7FF00000u, 0x8168, &f) != 0, "all revision bits set");

    printf(fails ? "host_rtl8168_fam: %d FAIL\n" : "host_rtl8168_fam: OK\n", fails);
    return fails != 0;
}
