/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* statx() for a libc that predates it (musl before 1.2.5, as the mips cross
 * toolchain's 1.2.2): the kernel's struct from <linux/stat.h> and the raw call.
 * Include after <sys/stat.h>; with a newer libc this adds nothing. */
#ifndef USERSPACE_STATX_COMPAT_H
#define USERSPACE_STATX_COMPAT_H
#include <sys/stat.h>
#ifndef STATX_BASIC_STATS
#include <linux/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
static inline int statx(int dirfd, const char *path, int flags, unsigned mask, struct statx *sx)
{
	return (int)syscall(SYS_statx, dirfd, path, flags, mask, sx);
}
#endif
#endif
