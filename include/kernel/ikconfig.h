/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_IKCONFIG_H
#define KERNEL_IKCONFIG_H

#include <uapi/types.h>

/* /proc/config.gz: kernel/linux.config gzip'ed at build time (kernel/ikconfig.c) */
extern const uint8_t ikconfig_gz[], ikconfig_gz_end[];

#endif
