/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Extended attributes as ext2, ext3 and ext4 keep them on disk. See
 * kernel/fs/ext4_xattr.c; the driver (ext2.c) finds the places, this reads and
 * writes what is in them. */
#ifndef KERNEL_FS_EXT4_XATTR_H
#define KERNEL_FS_EXT4_XATTR_H
#ifdef HOST_TEST
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#else
#include <uapi/types.h>
#endif

#define EXT4_EA_MAGIC        0xEA020000u
#define EXT4_EA_BLOCK_HEAD   32       /* a block's header; its entries follow */
#define EXT4_EA_NAME_MAX     255

/* e_name_index: which prefix a name has lost on disk */
#define EXT4_EA_USER         1
#define EXT4_EA_ACL_ACCESS   2        /* system.posix_acl_access, no name left */
#define EXT4_EA_ACL_DEFAULT  3
#define EXT4_EA_TRUSTED      4
#define EXT4_EA_SECURITY     6
#define EXT4_EA_SYSTEM       7

/* A place attributes are kept in: the end of an inode larger than 128 bytes, or
 * one block. Entries grow up from first, values down from end; a value's offset
 * counts from base. */
typedef struct {
	uint8_t *base;
	uint32_t first, end;
	int      block;      /* the block: sorted, with hashes */
} ext4_ea_area_t;

typedef struct {
	uint8_t        index, nlen;
	uint8_t        in_inode;     /* the driver's: which place it is in */
	const uint8_t *name;         /* past the prefix, no NUL */
	const uint8_t *val;
	uint32_t       len;
} ext4_ea_t;

/* The two places. extra: the inode's i_extra_isize. Both: 1 with *a set and
 * attributes in it, 0 with *a set and none, -1: no such place (an inode with no
 * room, a block that is none). */
int ext4_ea_in_inode(uint8_t *inode, uint32_t isize, uint32_t extra, ext4_ea_area_t *a);
int ext4_ea_in_block(uint8_t *blk, uint32_t bs, ext4_ea_area_t *a);

/* Is every entry and value of a inside it? Everything below trusts that. */
int ext4_ea_sane(const ext4_ea_area_t *a);
/* The entry at *pos (0 at first), *pos moved past it; 0 after the last */
int ext4_ea_next(const ext4_ea_area_t *a, uint32_t *pos, ext4_ea_t *ea);
int ext4_ea_is(const ext4_ea_t *ea, int index, const uint8_t *name, size_t nlen);

/* "user.x" is index 1 and "x"; a name no index stands for is -1 */
int ext4_ea_split(const char *name, const char **rest);
/* The prefix of index ("user."), NULL for an index not shown to programs */
const char *ext4_ea_prefix(int index);

/* Do the n attributes fit in a? */
int  ext4_ea_fits(const ext4_ea_area_t *a, const ext4_ea_t *ea, int n);
/* Make them a's contents (they fit and lie elsewhere), in the order Linux needs,
 * the header aside: a block's reference count and checksum are the caller's. */
void ext4_ea_store(const ext4_ea_area_t *a, ext4_ea_t *ea, int n);
void ext4_ea_block_init(uint8_t *blk, uint32_t bs);
uint32_t ext4_ea_refs(const uint8_t *blk);
void ext4_ea_set_refs(uint8_t *blk, uint32_t n);

/* POSIX ACLs: a program gives and takes version 2 with 8 bytes for each entry,
 * the disk holds version 1, whose entries have an ID only for a named user or
 * group. Return the length written (from_disk with out NULL: only counted), or -1:
 * not one, or longer than cap. */
int ext4_acl_to_disk(const uint8_t *x, size_t len, uint8_t *out, size_t cap);
int ext4_acl_from_disk(const uint8_t *d, size_t len, uint8_t *out, size_t cap);

#endif
