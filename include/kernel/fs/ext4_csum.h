/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#ifndef KERNEL_FS_EXT4_CSUM_H
#define KERNEL_FS_EXT4_CSUM_H

/* ext4 metadata_csum: the checksum of every metadata kind, computed as Linux's
 * fs/ext4 does, over on-disk (little-endian) bytes. Pure functions with no
 * kernel dependency, so the driver (kernel/fs/ext2.c) and the host tests
 * (tests/host_ext4csum.c) run the same code. "seed" is the filesystem's
 * checksum seed (ext4_csum_seed); "iseed" an inode's (ext4_inode_seed). */

#ifdef HOST_TEST
#include <stddef.h>
#include <stdint.h>
#else
#include <uapi/types.h>
#endif

#define EXT4_COMPAT_SPARSE_SUPER2   0x0200
#define EXT4_COMPAT_ORPHAN_FILE     0x1000
#define EXT4_RO_COMPAT_SPARSE_SUPER 0x0001
#define EXT4_RO_COMPAT_GDT_CSUM     0x0010
#define EXT4_RO_COMPAT_METADATA_CSUM 0x0400
#define EXT4_RO_COMPAT_ORPHAN_PRESENT 0x10000
#define EXT4_INCOMPAT_META_BG       0x0010
#define EXT4_INCOMPAT_CSUM_SEED     0x2000

#define EXT4_BG_INODE_UNINIT  0x0001
#define EXT4_BG_BLOCK_UNINIT  0x0002
#define EXT4_BG_INODE_ZEROED  0x0004

#define EXT4_INDEX_FL         0x00001000
#define EXT4_EXTENTS_FL       0x00080000
#define EXT4_DIRENT_TAIL_SIZE 12
#define EXT4_FT_DIR_CSUM      0xDE

/* superblock (1024 bytes at byte 1024 of the disk) */
uint32_t ext4_csum_seed(const uint8_t *sb);
uint32_t ext4_sb_csum(const uint8_t *sb);
void     ext4_sb_csum_set(uint8_t *sb);
int      ext4_sb_csum_ok(const uint8_t *sb);

/* group descriptor of desc_size bytes; bitmaps of `bytes` bytes */
uint16_t ext4_gd_csum(uint32_t seed, uint32_t group, const uint8_t *gd, uint32_t desc_size);
void     ext4_gd_csum_set(uint32_t seed, uint32_t group, uint8_t *gd, uint32_t desc_size);
uint32_t ext4_bitmap_csum(uint32_t seed, const uint8_t *bmp, uint32_t bytes);
void     ext4_gd_block_bitmap_csum_set(uint8_t *gd, uint32_t desc_size, uint32_t csum);
void     ext4_gd_inode_bitmap_csum_set(uint8_t *gd, uint32_t desc_size, uint32_t csum);
int      ext4_gd_block_bitmap_csum_ok(const uint8_t *gd, uint32_t desc_size, uint32_t csum);
int      ext4_gd_inode_bitmap_csum_ok(const uint8_t *gd, uint32_t desc_size, uint32_t csum);

/* inode of inode_size bytes as on disk */
uint32_t ext4_inode_seed(uint32_t seed, uint32_t ino, uint32_t generation);
uint32_t ext4_inode_csum(uint32_t iseed, const uint8_t *raw, uint32_t inode_size);
void     ext4_inode_csum_set(uint32_t seed, uint32_t ino, uint8_t *raw, uint32_t inode_size);
int      ext4_inode_csum_ok(uint32_t seed, uint32_t ino, const uint8_t *raw, uint32_t inode_size);

/* directory leaf block: the 12-byte tail entry at its end */
int      ext4_dirent_tail_ok(const uint8_t *blk, uint32_t bs);   /* the record chain ends on a tail */
void     ext4_dirent_tail_init(uint8_t *blk, uint32_t bs);
uint32_t ext4_dirblock_csum(uint32_t iseed, const uint8_t *blk, uint32_t bs);
int      ext4_dirblock_csum_set(uint32_t iseed, uint8_t *blk, uint32_t bs);   /* -1: no tail */
int      ext4_dirblock_csum_ok(uint32_t iseed, const uint8_t *blk, uint32_t bs);

/* htree (dx) root or node block: the dx_tail after the entry array */
int      ext4_dx_csum_set(uint32_t iseed, uint8_t *blk, uint32_t bs);         /* -1: not a dx block */
int      ext4_dx_csum_ok(uint32_t iseed, const uint8_t *blk, uint32_t bs);

/* extent tree block (not the root in i_block): ext4_extent_tail after eh_max entries */
int      ext4_extent_block_csum_set(uint32_t iseed, uint8_t *blk, uint32_t bs);   /* -1: bad header */
int      ext4_extent_block_csum_ok(uint32_t iseed, const uint8_t *blk, uint32_t bs);

/* extended attribute block, keyed by its own block number */
uint32_t ext4_xattr_block_csum(uint32_t seed, uint64_t blkno, const uint8_t *blk, uint32_t bs);
void     ext4_xattr_block_csum_set(uint32_t seed, uint64_t blkno, uint8_t *blk, uint32_t bs);
int      ext4_xattr_block_csum_ok(uint32_t seed, uint64_t blkno, const uint8_t *blk, uint32_t bs);

/* Geometry for building the bitmap of a BLOCK_UNINIT group. */
typedef struct {
	uint32_t block_size, blocks_per_group, inodes_per_group, inode_size, desc_size;
	uint32_t first_data_block, num_groups, reserved_gdt;
	uint64_t total_blocks;
	uint32_t compat, incompat, ro_compat;
	uint32_t backup_bgs[2];
	uint32_t log_groups_per_flex;   /* with flex_bg; 0 otherwise */
} ext4_geom_t;

void     ext4_geom_from_sb(ext4_geom_t *g, const uint8_t *sb);
/* Why the superblock's geometry cannot be mounted, as Linux's ext4_fill_super
 * refuses it (a 64bit descriptor size not a power of two in 64..1024, an
 * inode count other than groups times inodes per group), or NULL. Everything
 * that indexes the descriptor table and inode tables relies on it. */
const char *ext4_geom_refusal(const ext4_geom_t *g, const uint8_t *sb);
int      ext4_bg_has_super(const ext4_geom_t *g, uint32_t group);
uint32_t ext4_group_nblocks(const ext4_geom_t *g, uint32_t group);
/* where group's block bitmap, inode bitmap and inode table are: 0, or -1 if unreadable */
typedef int (*ext4_gd_loc_fn)(void *ctx, uint32_t group, uint64_t loc[3]);
/* A BLOCK_UNINIT group's bitmap (block_size bytes), as Linux's
 * ext4_init_block_bitmap and e2fsprogs build it: superblock backup, descriptor
 * and reserved descriptor blocks, the bitmaps and inode tables that lie in this
 * group (of any group of its flex group: mke2fs keeps BLOCK_UNINIT off a group
 * holding another flex group's), the bits past its end. Its free block count,
 * or -1. */
int64_t  ext4_block_bitmap_init(const ext4_geom_t *g, uint32_t group, uint8_t *bmp,
                                ext4_gd_loc_fn loc, void *ctx);
/* an INODE_UNINIT group's inode bitmap: all free, the bits past ipg set */
void     ext4_inode_bitmap_init(const ext4_geom_t *g, uint8_t *bmp);

#endif
