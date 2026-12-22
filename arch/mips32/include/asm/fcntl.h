/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_FCNTL_H
#define ASM_FCNTL_H

/* open(2) flags as MIPS's ABI numbers them (most differ from the generic ones) */
#define O_APPEND    0x0008
#define O_DSYNC     0x0010
#define O_SYNC      0x4010
#define O_NONBLOCK  0x0080
#define O_ASYNC     0x1000   /* FASYNC */
#define O_CREAT     0x0100
#define O_TRUNC     0x0200
#define O_EXCL      0x0400
#define O_NOCTTY    0x0800
#define O_DIRECTORY 0x10000
#define O_DIRECT    0x8000
#define O_NOFOLLOW  0x20000
#define O_CLOEXEC   0x80000
#define O_TMPFILE_FLAG 0x800000   /* Linux's __O_TMPFILE on mips */

/* fcntl numbers mips gives its own (kernel/sys/syscall_fs.c turns them into the
 * generic ones): the lock commands with 64-bit offsets are 33-35, as musl uses
 * them; 14, 6 and 7 take the old struct flock with a 32-bit off_t (ABI_FLOCK32) */
#define ABI_F_GETLK    14
#define ABI_F_SETOWN   24
#define ABI_F_GETOWN   23
#define ABI_F_GETLK64  33
#define ABI_F_SETLK64  34
#define ABI_F_SETLKW64 35
#define ABI_FLOCK32    1
#define ABI_FLOCK32_SYSID 1   /* o32's has l_sysid after l_len, and padding */

#endif
