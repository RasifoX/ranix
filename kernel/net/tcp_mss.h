/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The payload of a full TCP segment from the peer's MSS option: the one place
 * that arithmetic lives, so tests/host_tcpmss.c checks what tcp.c uses.
 * The peer's MSS is the peer's word: 0 is no MSS at all (Linux ignores it,
 * and the default is RFC 9293's 536), and the timestamp option's overhead
 * comes off only what lies above the floor. Taken off blindly, a peer MSS
 * under 12 with timestamps wrapped to 65524 and segments overran the packet
 * buffer. Never more than one buffer (cap) holds. */
#ifndef KERNEL_NET_TCP_MSS_H
#define KERNEL_NET_TCP_MSS_H
#ifdef HOST_TEST
#include <stdint.h>
#else
#include <uapi/types.h>
#endif

#define TCP_MSS_FLOOR   64u
#define TCP_MSS_DEFAULT 536u
#define TCP_OPT_TS      12u    /* the timestamp option on every data segment */

static inline uint16_t tcp_mss_calc(uint32_t peer_mss, uint32_t ours, int ts, uint32_t cap)
{
    if (!peer_mss) peer_mss = TCP_MSS_DEFAULT;
    uint32_t mss = peer_mss < ours ? peer_mss : ours;
    if (ts) mss = mss > TCP_MSS_FLOOR + TCP_OPT_TS ? mss - TCP_OPT_TS : TCP_MSS_FLOOR;
    if (mss < TCP_MSS_FLOOR) mss = TCP_MSS_FLOOR;
    if (mss > cap) mss = cap;
    return (uint16_t)mss;
}
#endif
