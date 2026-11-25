/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_FCNTL_H
#define ASM_FCNTL_H

/* open(2) flags as MIPS's ABI numbers them (most differ from the generic ones) */
#define O_APPEND    0x0008
#define O_NONBLOCK  0x0080
#define O_ASYNC     0x1000   /* FASYNC */
#define O_CREAT     0x0100
#define O_TRUNC     0x0200
#define O_EXCL      0x0400
#define O_NOCTTY    0x0800
#define O_DIRECTORY 0x10000
#define O_NOFOLLOW  0x20000
#define O_CLOEXEC   0x80000

#endif
