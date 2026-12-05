/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* chattr's ioctls once, in the VFS (Linux fs/ioctl.c ioctl_getflags/ioctl_setflags
 * and fs/file_attr.c vfs_fileattr_set): FS_IOC_GETFLAGS/SETFLAGS and
 * FS_IOC_FSGETXATTR/FSSETXATTR. A filesystem gives iops->fileattr_get and
 * fileattr_set for the bits it keeps; who may change what is decided here. */
#include <kernel/vfs.h>
#include <kernel/proc.h>
#include <kernel/hal.h>
#include <kernel/capabilities.h>
#include <kernel/fscred.h>
#include <kernel/errno.h>
#include <kernel/lib/string.h>

/* the int argument is the same for the long-sized and int-sized numbers, as in Linux */
#define IOC_GETFLAGS   0x80086601u
#define IOC_GETFLAGS32 0x80046601u
#define IOC_SETFLAGS   0x40086602u
#define IOC_SETFLAGS32 0x40046602u
#define IOC_FSGETXATTR 0x801C581Fu
#define IOC_FSSETXATTR 0x401C5820u

#define FA_SYNC_FL        0x00000008u
#define FA_PROJINHERIT_FL 0x20000000u

/* struct fsxattr's xflags (FS_XFLAG_*) against the flags they stand for */
static const struct { uint32_t xf, fl; } xflag_map[] = {
	{ 0x08, FS_IMMUTABLE_FL }, { 0x10, FS_APPEND_FL }, { 0x20, FA_SYNC_FL },
	{ 0x40, FS_NOATIME_FL }, { 0x80, FS_NODUMP_FL }, { 0x200, FA_PROJINHERIT_FL },
};
#define NXFLAGS ((unsigned)(sizeof xflag_map / sizeof xflag_map[0]))

/* Linux vfs_fileattr_set + fileattr_set_prepare, after ioctl_setflags's
 * mnt_want_write_file: the owner or CAP_FOWNER; bits the filesystem does not
 * keep EOPNOTSUPP; IMMUTABLE and APPEND only with CAP_LINUX_IMMUTABLE */
static int fileattr_set(vfs_file_t *f, uint32_t flags)
{
	vfs_inode_t *in = f->inode;
	vfs_fileattr_t old = {0}, na = {0};
	if (f->mnt_flags & MS_RDONLY) return -EROFS;
	int r = in->iops->fileattr_get(in, &old);
	if (r) return r;
	if (!fs_owner_or_capable(in->uid, in->gid)) return -EPERM;
	if (flags & ~old.mask) return -EOPNOTSUPP;
	if (((old.flags ^ flags) & (FS_APPEND_FL | FS_IMMUTABLE_FL)) &&
	    !capable_task(task_current(), CAP_LINUX_IMMUTABLE)) return -EPERM;
	na.flags = flags;
	na.mask = old.mask;
	return in->iops->fileattr_set(in, &na);
}

static int fsxattr_ioctl(vfs_file_t *f, uint64_t arg, int set)
{
	vfs_inode_t *in = f->inode;
	uint32_t fsx[7] = {0};   /* xflags, extsize, nextents, projid, cowextsize, pad[8] bytes */
	vfs_fileattr_t fa = {0};
	int r = in->iops->fileattr_get(in, &fa);
	if (r) return r;
	if (!set) {
		for (unsigned i = 0; i < NXFLAGS; i++)
			if (fa.flags & xflag_map[i].fl) fsx[0] |= xflag_map[i].xf;
		return copy_to_user((void *)(uintptr_t)arg, fsx, sizeof fsx) ? -EFAULT : 0;
	}
	if (copy_from_user(fsx, (void *)(uintptr_t)arg, sizeof fsx)) return -EFAULT;
	uint32_t known = 0, nf = fa.flags;
	for (unsigned i = 0; i < NXFLAGS; i++) {
		known |= xflag_map[i].xf;
		nf = (fsx[0] & xflag_map[i].xf) ? nf | xflag_map[i].fl : nf & ~xflag_map[i].fl;
	}
	if ((fsx[0] & ~known) || fsx[1] || fsx[3] || fsx[4]) return -EOPNOTSUPP;
	return fileattr_set(f, nf);
}

int vfs_fileattr_ioctl(vfs_file_t *f, uint32_t cmd, uint64_t arg)
{
	vfs_inode_t *in = f ? f->inode : NULL;
	if (!in || !in->iops || !in->iops->fileattr_get || !in->iops->fileattr_set) return -ENOTTY;
	switch (cmd) {
	case IOC_GETFLAGS: case IOC_GETFLAGS32: {
		vfs_fileattr_t fa = {0};
		int r = in->iops->fileattr_get(in, &fa);
		int v = (int)fa.flags;
		if (r) return r;
		return copy_to_user((void *)(uintptr_t)arg, &v, sizeof v) ? -EFAULT : 0;
	}
	case IOC_SETFLAGS: case IOC_SETFLAGS32: {
		int v;
		if (copy_from_user(&v, (void *)(uintptr_t)arg, sizeof v)) return -EFAULT;
		return fileattr_set(f, (uint32_t)v);
	}
	case IOC_FSGETXATTR: return fsxattr_ioctl(f, arg, 0);
	case IOC_FSSETXATTR: return fsxattr_ioctl(f, arg, 1);
	default: return -ENOTTY;
	}
}
