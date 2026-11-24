/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* masquerade (kernel/net/nat.c) */
#ifndef _KERNEL_NET_NAT_H
#define _KERNEL_NET_NAT_H
#include <kernel/net/net.h>

int nat_ctl(netdev_t *dev, int on);               /* mark/unmark a masquerading link */
int nat_ctl_line(const char *line, size_t len);   /* "nat masquerade DEV" | "nat off DEV" */
int nat_out(netdev_t *out, skb_t *skb);           /* forwarded, leaving out: 0 sent on, -1 drop */
int nat_in(netdev_t *dev, skb_t *skb);            /* 1: an answer, turned back inside: forward it */
#endif
