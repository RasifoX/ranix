// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
#ifndef _KERNEL_NET_NETCONSOLE_H
#define _KERNEL_NET_NETCONSOLE_H

#include <uapi/types.h>

struct netdev;

/* kernel/net/netconsole.c: the log's lines as UDP (ranix.netconsole=) */
void netconsole_attach(struct netdev *dev);   /* a device registered: ours, if configured */
void netconsole_putc(char c, int panic);      /* every logged byte, under the log's lock */
void netconsole_flush(int panic);             /* a partial line, before a panic resets */
void netconsole_stats(uint64_t *sent, uint64_t *dropped);
int  netconsole_configure(const char *opt);   /* runtime: the option's text, or "off" */
int  netconsole_show(char *out, int sz);       /* the state as one line; sz at least 128 */

#endif
