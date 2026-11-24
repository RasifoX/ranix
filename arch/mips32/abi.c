/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Structs o32 lays out its own way (Linux's arch/mips/include/uapi/asm). */
#include <kernel/statfs.h>
#include <kernel/hal.h>
#include <kernel/errno.h>
#include <kernel/lib/string.h>

/* statfs (4099/4100): all longs; statfs64 (4255/4256): 64-bit counts. Both
 * put f_frsize third and the counts in the order blocks, bfree, files,
 * ffree, bavail (asm/statfs.h). */
struct mips_statfs {
	int32_t  f_type, f_bsize, f_frsize, f_blocks, f_bfree, f_files, f_ffree, f_bavail;
	int32_t  f_fsid[2];
	int32_t  f_namelen, f_flags, f_spare[5];
};
_Static_assert(sizeof(struct mips_statfs) == 68, "o32 struct statfs");

struct mips_statfs64 {
	uint32_t f_type, f_bsize, f_frsize, pad;
	uint64_t f_blocks, f_bfree, f_files, f_ffree, f_bavail;
	int32_t  f_fsid[2];
	uint32_t f_namelen, f_flags, f_spare[5];
};
_Static_assert(sizeof(struct mips_statfs64) == 96, "o32 struct statfs64");

long arch_statfs_out(void *ubuf, unsigned long want, const kernel_statfs_t *st)
{
	if (want) {
		if (want != sizeof(struct mips_statfs64)) return -EINVAL;
		struct mips_statfs64 o;
		memset(&o, 0, sizeof o);
		o.f_type = (uint32_t)st->f_type; o.f_bsize = (uint32_t)st->f_bsize;
		o.f_frsize = (uint32_t)st->f_frsize;
		o.f_blocks = st->f_blocks; o.f_bfree = st->f_bfree; o.f_bavail = st->f_bavail;
		o.f_files = st->f_files; o.f_ffree = st->f_ffree;
		memcpy(o.f_fsid, st->f_fsid, sizeof o.f_fsid);
		o.f_namelen = (uint32_t)st->f_namelen; o.f_flags = (uint32_t)st->f_flags;
		return copy_to_user(ubuf, &o, sizeof o) ? -EFAULT : 0;
	}
	/* 32-bit counts: one that does not fit is EOVERFLOW, as Linux */
	if ((st->f_blocks | st->f_bfree | st->f_bavail | st->f_files | st->f_ffree) >> 31) return -EOVERFLOW;
	struct mips_statfs o;
	memset(&o, 0, sizeof o);
	o.f_type = (int32_t)st->f_type; o.f_bsize = (int32_t)st->f_bsize; o.f_frsize = (int32_t)st->f_frsize;
	o.f_blocks = (int32_t)st->f_blocks; o.f_bfree = (int32_t)st->f_bfree; o.f_bavail = (int32_t)st->f_bavail;
	o.f_files = (int32_t)st->f_files; o.f_ffree = (int32_t)st->f_ffree;
	memcpy(o.f_fsid, st->f_fsid, sizeof o.f_fsid);
	o.f_namelen = (int32_t)st->f_namelen; o.f_flags = (int32_t)st->f_flags;
	return copy_to_user(ubuf, &o, sizeof o) ? -EFAULT : 0;
}
