/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef ASM_STAT_H
#define ASM_STAT_H

#include <uapi/types.h>

/* struct stat64 as o32's stat64/fstat64/fstatat64 fill it */
typedef struct {
	uint32_t st_dev;
	uint32_t __pad0[3];
	uint64_t st_ino;
	uint32_t st_mode;
	uint32_t st_nlink;
	uint32_t st_uid;
	uint32_t st_gid;
	uint32_t st_rdev;
	uint32_t __pad1[3];
	int64_t  st_size;
	int32_t  st_atime_sec;
	uint32_t st_atime_nsec;
	int32_t  st_mtime_sec;
	uint32_t st_mtime_nsec;
	int32_t  st_ctime_sec;
	uint32_t st_ctime_nsec;
	uint32_t st_blksize;
	uint32_t __pad2;
	int64_t  st_blocks;
} linux_stat_t;

#endif
