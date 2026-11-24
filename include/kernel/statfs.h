/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* statfs/fstatfs (and statfs64/fstatfs64 where the arch has them) */
#ifndef KERNEL_STATFS_H
#define KERNEL_STATFS_H
#include <uapi/types.h>

/* the generic layout (asm-generic statfs64 on a 32-bit arch, statfs on a
 * 64-bit one: the counts are 64-bit, the rest longs); an arch whose struct
 * differs lays it out itself in arch_statfs_out (MIPS orders the counts its
 * own way) */
typedef struct {
	long     f_type;
	long     f_bsize;
	uint64_t f_blocks;
	uint64_t f_bfree;
	uint64_t f_bavail;
	uint64_t f_files;
	uint64_t f_ffree;
	int      f_fsid[2];  /* __kernel_fsid_t = 2 x int = 8 bytes */
	long     f_namelen;
	long     f_frsize;
	long     f_flags;
	long     f_spare[4];
} kernel_statfs_t;

/* copy st out in the caller's struct; want 0 for statfs/fstatfs, else the
 * size statfs64 was given. A weak default in kernel/sys/syscall_misc.c
 * copies the layout above, which is right for a 64-bit arch and for a
 * 32-bit one's statfs64; a 32-bit arch's plain statfs (32-bit counts) or a
 * different order is the arch's own. */
long arch_statfs_out(void *ubuf, unsigned long want, const kernel_statfs_t *st);

#endif
