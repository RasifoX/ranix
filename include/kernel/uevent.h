/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Device events for userspace (udev), as Linux's kobject_uevent: a datagram
 * "ACTION@DEVPATH\0ACTION=..\0DEVPATH=..\0SUBSYSTEM=..\0<env>SEQNUM=..\0"
 * multicast to NETLINK_KOBJECT_UEVENT group 1. kernel/uevent.c. */
#ifndef KERNEL_UEVENT_H
#define KERNEL_UEVENT_H

#include <uapi/types.h>

/* env: the device's own keys as its sysfs uevent file shows them, one
 * "KEY=VALUE\n" per line (envlen bytes, may be 0). Linux's action names:
 * add, remove, change, move, online, offline, bind, unbind. */
void uevent_emit(const char *action, const char *devpath, const char *subsystem,
                 const char *env, size_t envlen);

/* A write to a sysfs uevent file (Linux's kobject_synth_uevent): "ACTION",
 * or "ACTION UUID [KEY=VALUE ...]" which adds SYNTH_UUID and SYNTH_ARG_KEY.
 * Sends the event; len, or -EINVAL for text it does not take. */
long uevent_synth(const char *buf, size_t len, const char *devpath, const char *subsystem,
                  const char *env, size_t envlen);

/* /sys/kernel/uevent_seqnum: the SEQNUM of the last event sent */
uint64_t uevent_seqnum(void);

#endif
