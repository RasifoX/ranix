/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Classic BPF socket filters (SO_ATTACH_FILTER), as Linux runs them: the
 * program a packet socket's reader hands in (tcpdump's expression, a DHCP
 * client's "UDP to port 68") decides per frame whether it is kept and how
 * many bytes of it. kernel/net/bpf.c. */
#ifndef KERNEL_NET_BPF_H
#define KERNEL_NET_BPF_H

#include <uapi/types.h>

#define BPF_MAXINSNS 4096
#define BPF_MEMWORDS 16

typedef struct { uint16_t code; uint8_t jt, jf; uint32_t k; } bpf_insn_t;

/* struct sock_fprog as the caller's ABI lays it out: a u16 count, then a
 * pointer at its natural alignment (4 on mips o32, 8 on a 64-bit ABI). Read
 * with a u64 at 8, seccomp took the filter pointer from past the struct on the
 * modem and no filter could be installed. SO_ATTACH_FILTER and seccomp. */
struct sock_fprog_abi { unsigned short len; const bpf_insn_t *filter; };

typedef struct sk_filter {
	uint32_t   len;
	bpf_insn_t insns[];
} sk_filter_t;

/* What a frame's ancillary loads (SKF_AD_*) and link-level loads read */
typedef struct {
	const uint8_t *mac;      /* the link header (SKF_LL_OFF), maclen bytes before net */
	const uint8_t *net;      /* the network header (SKF_NET_OFF) */
	uint32_t maclen;
	uint16_t protocol;       /* network order, as Linux's skb->protocol */
	uint16_t hatype;
	uint32_t pkttype, ifindex;
} bpf_ctx_t;

/* Linux sk_chk_filter: 0 if prog can run (every jump forward and in bounds,
 * the last instruction a return, no constant division by 0, memory in range),
 * else -EINVAL. */
int bpf_check(const bpf_insn_t *prog, uint32_t len);

/* Run a checked program on pkt (what the socket would receive, len bytes):
 * the bytes to keep, 0 to drop. A load past the end drops, as on Linux. */
uint32_t bpf_run(const sk_filter_t *f, const uint8_t *pkt, uint32_t len, const bpf_ctx_t *ctx);

#endif
