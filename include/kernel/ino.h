/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Inode numbers for filesystems that keep no inodes: procfs and sysfs make one
 * for every lookup, and only its number says that two of them are the same
 * directory (vfs.c, inode_same). So a number belongs to the thing, not to the
 * lookup:
 *
 *  - what comes and goes under a name others have had (a task, a disk, a network
 *    device) takes a serial when it is made, and ino_born makes its number of
 *    that: a pid or a name given again is another number.
 *  - everything else is where it is: ino_in makes its number of its directory's
 *    and its name, so what lies in a task's directory changes with the task.
 *
 * A directory made with INO_DIR_IOPS has the second done for it: whatever its
 * lookup and readdir leave at number 0 is numbered here, stat and listing alike.
 */
#pragma once
#include <kernel/vfs.h>

uint64_t ino_serial(void);
/* the last one given: what is born later has a higher one */
uint64_t ino_serial_last(void);
/* the number of what was born with that serial; part tells its directories apart, 0 or 1 */
uint64_t ino_born(uint64_t serial, int part);
/* the number of the first len bytes of name in the directory with number dir */
uint64_t ino_in(uint64_t dir, const char *name, size_t len);

vfs_inode_t *ino_lookup(vfs_inode_t *dir, const char *name, vfs_inode_t *in);
int ino_readdir(vfs_inode_t *dir, vfs_dirent_t *out, int r);

#define INO_DIR_IOPS(ops, lookup_fn, readdir_fn, ...) \
	static vfs_inode_t *ops##_lookup(vfs_inode_t *dir, const char *name) \
	{ return ino_lookup(dir, name, lookup_fn(dir, name)); } \
	static int ops##_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out) \
	{ return ino_readdir(dir, out, readdir_fn(dir, idx, out)); } \
	static vfs_iops_t ops = { .lookup = ops##_lookup, .readdir = ops##_readdir, __VA_ARGS__ }
