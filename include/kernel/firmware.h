/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_FIRMWARE_H
#define KERNEL_FIRMWARE_H
#include <uapi/types.h>

/* The bytes of a device's firmware (kernel/firmware.c), packed on the disk or not: at most
 * most of them, for kfree. NULL: not there, too large or damaged. Task context, sleeps. */
uint8_t *firmware_read(const char *path, size_t most, size_t *len);

#endif
