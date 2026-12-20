/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* RTL8168/RTL810x chip family from the TxConfig revision bits, without the
 * platform: rtl8168.c uses it at probe, tests/host_rtl8168_fam.c checks it.
 * Revision values and per-family flags come from FreeBSD sys/dev/rl/if_rlreg.h
 * and sys/dev/re/if_re.c re_attach (BSD), cross-checked with OpenBSD re.c. */
#ifndef DRIVERS_NET_RTL8168_FAM_H
#define DRIVERS_NET_RTL8168_FAM_H

#ifdef HOST_TEST
#include <stdint.h>
#else
#include <uapi/types.h>
#endif

#define RTL_TXCFG_HWREV   0x7CC00000u  /* FreeBSD RL_TXCFG_HWREV */
#define RTL_DEVID_810X    0x8136       /* the 10/100 parts' PCI device id */

/* Properties FreeBSD and OpenBSD re(4) give each family (rl_flags):
 *   g_plus   the RTL8168G-and-later engine: RXDV gate, MCU FIFO bits, TE/RE
 *            after configuration, MSI (RL_FLAG_8168G_PLUS);
 *   fast     a 10/100 PHY with no 1000BASE-T registers (RL_FLAG_FASTETHER);
 *   macstat  C+ with MAC statistics off, the "magic" bit 0 instead of the C+
 *            RX/TX enables (RL_FLAG_MACSTAT);
 *   cmdstop  a pre-8168G engine stopped with STOPREQ (RL_FLAG_CMDSTOP), and
 *            cmdstop_txq: then wait for its TX queue (RL_FLAG_CMDSTOP_WAIT_TXQ);
 *   pmch     bits set in PMCH to power the PHY (RL_FLAG_PHYWAKE_PM: 0x80;
 *            8168G and later: 0xC0), 0 for none. */
typedef struct {
    uint32_t    hwrev;
    const char *name;
    uint8_t     g_plus, fast, macstat, cmdstop, cmdstop_txq, pmch;
} rtl_family_t;

/* The 11-bit chip id Realtek and Linux call XID: TxConfig bits 30..20
 * (0x541 on the Casper's 8168H, 0x43a on a tester's 8105E). */
static inline uint32_t rtl_xid(uint32_t txcfg)
{
    return (txcfg >> 20) & 0x7FFu;
}

/* Fill *out with the family of the chip whose TxConfig reads txcfg, found under
 * PCI device id devid. Returns 0, or -1 for a chip this driver does not run
 * (the PCI-only 8169 line, the 8168B/C, and anything not in the table). */
int rtl_family_lookup(uint32_t txcfg, uint16_t devid, rtl_family_t *out);

#endif
