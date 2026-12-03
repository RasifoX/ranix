/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_FCNTL_H
#define ASM_FCNTL_H

/* open(2) flags where x86_64's ABI differs from the generic one
 * (include/kernel/vfs.h has the rest) */
#define O_DIRECTORY 0x10000
#define O_DIRECT    0x4000
#define O_NOFOLLOW  0x20000

#endif
