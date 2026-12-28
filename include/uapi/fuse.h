/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What the kernel and a FUSE program say to each other over /dev/fuse, protocol
 * 7.13: numbers and layouts are those of Linux's <linux/fuse.h>. Each message is one
 * read or one write, a header first. */
#ifndef UAPI_FUSE_H
#define UAPI_FUSE_H

#include <uapi/types.h>

#define FUSE_MIN_READ_BUFFER 8192
#define FUSE_DEV_IOC_CLONE   0x8004E500u   /* _IOR(229, 0, uint32_t) */

enum {
	FUSE_LOOKUP = 1, FUSE_FORGET = 2, FUSE_GETATTR = 3, FUSE_SETATTR = 4, FUSE_READLINK = 5, FUSE_SYMLINK = 6,
	FUSE_MKNOD = 8, FUSE_MKDIR = 9, FUSE_UNLINK = 10, FUSE_RMDIR = 11, FUSE_RENAME = 12, FUSE_LINK = 13,
	FUSE_OPEN = 14, FUSE_READ = 15, FUSE_WRITE = 16, FUSE_STATFS = 17, FUSE_RELEASE = 18, FUSE_FSYNC = 20,
	FUSE_SETXATTR = 21, FUSE_GETXATTR = 22, FUSE_LISTXATTR = 23, FUSE_REMOVEXATTR = 24, FUSE_FLUSH = 25,
	FUSE_INIT = 26, FUSE_OPENDIR = 27, FUSE_READDIR = 28, FUSE_RELEASEDIR = 29, FUSE_CREATE = 35,
	FUSE_INTERRUPT = 36, FUSE_DESTROY = 38, FUSE_RENAME2 = 45,
};

/* fuse_init_in/out.flags */
#define FUSE_ASYNC_READ  (1u << 0)
#define FUSE_ATOMIC_O_TRUNC (1u << 3)
#define FUSE_BIG_WRITES  (1u << 5)
#define FUSE_SPLICE_WRITE (1u << 7)
#define FUSE_SPLICE_MOVE (1u << 8)
#define FUSE_SPLICE_READ (1u << 9)

/* fuse_setattr_in.valid */
#define FATTR_MODE   (1u << 0)
#define FATTR_UID    (1u << 1)
#define FATTR_GID    (1u << 2)
#define FATTR_SIZE   (1u << 3)
#define FATTR_ATIME  (1u << 4)
#define FATTR_MTIME  (1u << 5)
#define FATTR_FH     (1u << 6)

typedef struct { uint32_t len, opcode; uint64_t unique, nodeid; uint32_t uid, gid, pid, padding; } fuse_in_header_t;
typedef struct { uint32_t len; int32_t error; uint64_t unique; } fuse_out_header_t;

typedef struct {
	uint64_t ino, size, blocks, atime, mtime, ctime;
	uint32_t atimensec, mtimensec, ctimensec, mode, nlink, uid, gid, rdev, blksize, padding;
} fuse_attr_t;
typedef struct {
	uint64_t nodeid, generation, entry_valid, attr_valid;
	uint32_t entry_valid_nsec, attr_valid_nsec;
	fuse_attr_t attr;
} fuse_entry_out_t;
typedef struct { uint64_t attr_valid; uint32_t attr_valid_nsec, dummy; fuse_attr_t attr; } fuse_attr_out_t;

typedef struct { uint32_t major, minor, max_readahead, flags; } fuse_init_in_t;
#define FUSE_INIT_OUT_MIN 24   /* up to max_write: all that 7.13 says */
typedef struct {
	uint32_t major, minor, max_readahead, flags;
	uint16_t max_background, congestion_threshold;
	uint32_t max_write, later[10];
} fuse_init_out_t;

typedef struct { uint32_t getattr_flags, dummy; uint64_t fh; } fuse_getattr_in_t;
typedef struct {
	uint32_t valid, padding;
	uint64_t fh, size, lock_owner, atime, mtime, ctime;
	uint32_t atimensec, mtimensec, ctimensec, mode, unused4, uid, gid, unused5;
} fuse_setattr_in_t;
typedef struct { uint32_t mode, rdev, umask, padding; } fuse_mknod_in_t;
typedef struct { uint32_t mode, umask; } fuse_mkdir_in_t;
typedef struct { uint64_t newdir; uint32_t flags, padding; } fuse_rename2_in_t;
typedef struct { uint32_t flags, unused; } fuse_open_in_t;
typedef struct { uint32_t flags, mode, umask, padding; } fuse_create_in_t;
typedef struct { uint64_t fh; uint32_t open_flags, padding; } fuse_open_out_t;
typedef struct { uint64_t fh; uint32_t flags, release_flags; uint64_t lock_owner; } fuse_release_in_t;
typedef struct { uint64_t fh; uint32_t unused, padding; uint64_t lock_owner; } fuse_flush_in_t;
typedef struct { uint64_t fh, offset; uint32_t size, read_flags; uint64_t lock_owner; uint32_t flags, padding; } fuse_read_in_t;
typedef struct { uint64_t fh, offset; uint32_t size, write_flags; uint64_t lock_owner; uint32_t flags, padding; } fuse_write_in_t;
typedef struct { uint32_t size, padding; } fuse_write_out_t;
typedef struct { uint64_t fh; uint32_t fsync_flags, padding; } fuse_fsync_in_t;
typedef struct { uint32_t size, flags; } fuse_setxattr_in_t;
typedef struct { uint32_t size, padding; } fuse_getxattr_in_t;
typedef fuse_getxattr_in_t fuse_getxattr_out_t;
typedef struct { uint64_t blocks, bfree, bavail, files, ffree; uint32_t bsize, namelen, frsize, padding, spare[6]; } fuse_statfs_out_t;

#define FUSE_DIRENT_HEAD 24    /* before the name; the next entry starts at a multiple of 8 */
typedef struct { uint64_t ino, off; uint32_t namelen, type; char name[]; } fuse_dirent_t;

#endif
