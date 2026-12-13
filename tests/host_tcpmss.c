/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* tcp_mss_calc against every peer MSS 0..70000 with and without timestamps:
 * never above our MSS, the buffer or 65535-wrapped values, never below the
 * floor; 0 means the RFC default; ordinary values as RFC 9293/7323 count them.
 * A peer MSS under 12 with timestamps once wrapped to 65524. */
#include <stdio.h>
#include "kernel/net/tcp_mss.h"

int main(void)
{
    int bad = 0;
    const uint32_t ours = 1460, cap = 1536;
    for (uint32_t p = 0; p <= 70000; p++)
        for (int ts = 0; ts < 2; ts++) {
            uint16_t m = tcp_mss_calc(p, ours, ts, cap);
            if (m > ours || m > cap || m < TCP_MSS_FLOOR) {
                printf("FAIL peer %u ts %d: %u\n", p, ts, m); bad = 1; break;
            }
        }
    struct { uint32_t p; int ts; uint16_t want; } c[] = {
        { 0, 0, 536 }, { 0, 1, 524 }, { 1, 1, 64 }, { 11, 1, 64 }, { 12, 1, 64 },
        { 13, 1, 64 }, { 76, 1, 64 }, { 77, 1, 65 }, { 536, 1, 524 }, { 1460, 1, 1448 },
        { 1460, 0, 1460 }, { 9000, 1, 1448 }, { 65535, 0, 1460 }, { 40, 0, 64 },
    };
    for (unsigned i = 0; i < sizeof c / sizeof c[0]; i++) {
        uint16_t m = tcp_mss_calc(c[i].p, ours, c[i].ts, cap);
        if (m != c[i].want) { printf("FAIL peer %u ts %d: %u, want %u\n", c[i].p, c[i].ts, m, c[i].want); bad = 1; }
    }
    printf(bad ? "host_tcpmss: FAIL\n" : "host_tcpmss: OK\n");
    return bad;
}
