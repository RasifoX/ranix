/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/fs/ext4_csum.h>
#include <kernel/lib/crc32c.h>

/* Every function follows the one of the same name in Linux's fs/ext4 (super.c,
 * bitmap.c, inode.c, namei.c, extents.c, xattr.c, balloc.c, ialloc.c). A
 * checksum field is never part of its own sum: Linux feeds zeros in its place. */

static const uint8_t zeros[4];

static inline uint32_t get16(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8; }
static inline uint32_t get32(const uint8_t *p) { return get16(p) | get16(p + 2) << 16; }
static inline void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void put32(uint8_t *p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }
static inline uint32_t crc(uint32_t c, const void *p, size_t n) { return crc32c_update(c, p, n); }

/* superblock byte offsets */
#define SB_INODES_COUNT  0x000
#define SB_BLOCKS_LO     0x004
#define SB_FIRST_DATA    0x014
#define SB_LOG_BSIZE     0x018
#define SB_BPG           0x020
#define SB_IPG           0x028
#define SB_REV           0x04C
#define SB_INODE_SIZE    0x058
#define SB_COMPAT        0x05C
#define SB_INCOMPAT      0x060
#define SB_RO_COMPAT     0x064
#define SB_UUID          0x068
#define SB_RESERVED_GDT  0x0CE
#define SB_DESC_SIZE     0x0FE
#define SB_BLOCKS_HI     0x150
#define SB_LOG_FLEX      0x174
#define SB_BACKUP_BGS    0x24C
#define SB_CSUM_SEED     0x270
#define SB_CHECKSUM      0x3FC

/* group descriptor byte offsets */
#define GD_BB_CSUM_LO    0x18
#define GD_IB_CSUM_LO    0x1A
#define GD_CHECKSUM      0x1E
#define GD_BB_CSUM_HI    0x38
#define GD_IB_CSUM_HI    0x3A

/* inode byte offsets */
#define I_GENERATION     0x64
#define I_CSUM_LO        0x7C    /* osd2.linux2.l_i_checksum_lo */
#define I_EXTRA_ISIZE    0x80
#define I_CSUM_HI        0x82
#define GOOD_OLD_ISIZE   128

/* ── superblock ─────────────────────────────────────────────── */

uint32_t ext4_csum_seed(const uint8_t *sb)
{
	if (get32(sb + SB_INCOMPAT) & EXT4_INCOMPAT_CSUM_SEED) return get32(sb + SB_CSUM_SEED);
	return crc(~0u, sb + SB_UUID, 16);
}

uint32_t ext4_sb_csum(const uint8_t *sb) { return crc(~0u, sb, SB_CHECKSUM); }
void ext4_sb_csum_set(uint8_t *sb) { put32(sb + SB_CHECKSUM, ext4_sb_csum(sb)); }
int ext4_sb_csum_ok(const uint8_t *sb) { return get32(sb + SB_CHECKSUM) == ext4_sb_csum(sb); }

/* ── group descriptors and bitmaps ──────────────────────────── */

uint16_t ext4_gd_csum(uint32_t seed, uint32_t group, const uint8_t *gd, uint32_t desc_size)
{
	uint8_t le[4];
	put32(le, group);
	uint32_t c = crc(seed, le, 4);
	c = crc(c, gd, GD_CHECKSUM);
	c = crc(c, zeros, 2);
	if (GD_CHECKSUM + 2 < desc_size) c = crc(c, gd + GD_CHECKSUM + 2, desc_size - GD_CHECKSUM - 2);
	return (uint16_t)c;
}

void ext4_gd_csum_set(uint32_t seed, uint32_t group, uint8_t *gd, uint32_t desc_size)
{
	put16(gd + GD_CHECKSUM, ext4_gd_csum(seed, group, gd, desc_size));
}

uint32_t ext4_bitmap_csum(uint32_t seed, const uint8_t *bmp, uint32_t bytes)
{
	return crc(seed, bmp, bytes);
}

/* the high halves exist only in a descriptor long enough to hold them */
void ext4_gd_block_bitmap_csum_set(uint8_t *gd, uint32_t desc_size, uint32_t csum)
{
	put16(gd + GD_BB_CSUM_LO, csum);
	if (desc_size >= GD_BB_CSUM_HI + 2) put16(gd + GD_BB_CSUM_HI, csum >> 16);
}

void ext4_gd_inode_bitmap_csum_set(uint8_t *gd, uint32_t desc_size, uint32_t csum)
{
	put16(gd + GD_IB_CSUM_LO, csum);
	if (desc_size >= GD_IB_CSUM_HI + 2) put16(gd + GD_IB_CSUM_HI, csum >> 16);
}

int ext4_gd_block_bitmap_csum_ok(const uint8_t *gd, uint32_t desc_size, uint32_t csum)
{
	uint32_t have = get16(gd + GD_BB_CSUM_LO);
	if (desc_size >= GD_BB_CSUM_HI + 2) have |= get16(gd + GD_BB_CSUM_HI) << 16;
	else csum &= 0xFFFF;
	return have == csum;
}

int ext4_gd_inode_bitmap_csum_ok(const uint8_t *gd, uint32_t desc_size, uint32_t csum)
{
	uint32_t have = get16(gd + GD_IB_CSUM_LO);
	if (desc_size >= GD_IB_CSUM_HI + 2) have |= get16(gd + GD_IB_CSUM_HI) << 16;
	else csum &= 0xFFFF;
	return have == csum;
}

/* ── inodes ─────────────────────────────────────────────────── */

uint32_t ext4_inode_seed(uint32_t seed, uint32_t ino, uint32_t generation)
{
	uint8_t le[4];
	put32(le, ino);
	uint32_t c = crc(seed, le, 4);
	put32(le, generation);
	return crc(c, le, 4);
}

/* i_checksum_hi counts only when i_extra_isize reaches past it */
static int inode_has_hi(const uint8_t *raw, uint32_t inode_size)
{
	return inode_size > GOOD_OLD_ISIZE && GOOD_OLD_ISIZE + get16(raw + I_EXTRA_ISIZE) >= I_CSUM_HI + 2;
}

uint32_t ext4_inode_csum(uint32_t iseed, const uint8_t *raw, uint32_t inode_size)
{
	uint32_t c = crc(iseed, raw, I_CSUM_LO);
	c = crc(c, zeros, 2);
	c = crc(c, raw + I_CSUM_LO + 2, GOOD_OLD_ISIZE - I_CSUM_LO - 2);
	if (inode_size > GOOD_OLD_ISIZE) {
		uint32_t off = I_CSUM_HI;
		c = crc(c, raw + GOOD_OLD_ISIZE, I_CSUM_HI - GOOD_OLD_ISIZE);
		if (inode_has_hi(raw, inode_size)) {
			c = crc(c, zeros, 2);
			off += 2;
		}
		c = crc(c, raw + off, inode_size - off);
	}
	return c;
}

void ext4_inode_csum_set(uint32_t seed, uint32_t ino, uint8_t *raw, uint32_t inode_size)
{
	uint32_t c = ext4_inode_csum(ext4_inode_seed(seed, ino, get32(raw + I_GENERATION)), raw, inode_size);
	put16(raw + I_CSUM_LO, c);
	if (inode_has_hi(raw, inode_size)) put16(raw + I_CSUM_HI, c >> 16);
}

int ext4_inode_csum_ok(uint32_t seed, uint32_t ino, const uint8_t *raw, uint32_t inode_size)
{
	uint32_t c = ext4_inode_csum(ext4_inode_seed(seed, ino, get32(raw + I_GENERATION)), raw, inode_size);
	uint32_t have = get16(raw + I_CSUM_LO);
	if (inode_has_hi(raw, inode_size)) have |= get16(raw + I_CSUM_HI) << 16;
	else c &= 0xFFFF;
	return have == c;
}

/* ── directory blocks ───────────────────────────────────────── */

/* Linux's get_dirent_tail: the records must chain exactly onto the tail. */
int ext4_dirent_tail_ok(const uint8_t *blk, uint32_t bs)
{
	uint32_t top = bs - EXT4_DIRENT_TAIL_SIZE, off = 0;
	while (off < top) {
		uint32_t rl = get16(blk + off + 4);
		if (rl < 8 || rl > bs - off) return 0;
		off += rl;
	}
	if (off != top) return 0;
	const uint8_t *t = blk + top;
	return get32(t) == 0 && get16(t + 4) == EXT4_DIRENT_TAIL_SIZE && t[6] == 0 && t[7] == EXT4_FT_DIR_CSUM;
}

void ext4_dirent_tail_init(uint8_t *blk, uint32_t bs)
{
	uint8_t *t = blk + bs - EXT4_DIRENT_TAIL_SIZE;
	for (int i = 0; i < EXT4_DIRENT_TAIL_SIZE; i++) t[i] = 0;
	put16(t + 4, EXT4_DIRENT_TAIL_SIZE);
	t[7] = EXT4_FT_DIR_CSUM;
}

uint32_t ext4_dirblock_csum(uint32_t iseed, const uint8_t *blk, uint32_t bs)
{
	return crc(iseed, blk, bs - EXT4_DIRENT_TAIL_SIZE);
}

int ext4_dirblock_csum_set(uint32_t iseed, uint8_t *blk, uint32_t bs)
{
	if (!ext4_dirent_tail_ok(blk, bs)) return -1;
	put32(blk + bs - 4, ext4_dirblock_csum(iseed, blk, bs));
	return 0;
}

int ext4_dirblock_csum_ok(uint32_t iseed, const uint8_t *blk, uint32_t bs)
{
	return ext4_dirent_tail_ok(blk, bs) && get32(blk + bs - 4) == ext4_dirblock_csum(iseed, blk, bs);
}

/* Linux's get_dx_countlimit: where limit/count sit, 8 in a node (one empty
 * record over the block), 32 in the root (".", ".." and dx_root_info); 0 if
 * the block is neither */
static uint32_t dx_count_offset(const uint8_t *blk, uint32_t bs)
{
	uint32_t rl = get16(blk + 4);
	if (rl == bs) return 8;
	if (rl != 12 || get16(blk + 12 + 4) != bs - 12) return 0;
	if (get32(blk + 24) != 0 || blk[24 + 5] != 8) return 0;   /* reserved_zero, info_length */
	return 32;
}

/* the sum and where it goes, or 0 if the block is no dx block */
static uint32_t dx_csum(uint32_t iseed, const uint8_t *blk, uint32_t bs, uint32_t *at)
{
	uint32_t co = dx_count_offset(blk, bs);
	if (!co) return 0;
	uint32_t limit = get16(blk + co), count = get16(blk + co + 2);
	if (count > limit || co + limit * 8 > bs - 8) return 0;
	uint32_t tail = co + limit * 8;   /* dx_tail: dt_reserved, dt_checksum */
	uint32_t c = crc(iseed, blk, co + count * 8);
	c = crc(c, blk + tail, 4);
	c = crc(c, zeros, 4);
	*at = tail + 4;
	return c;
}

int ext4_dx_csum_set(uint32_t iseed, uint8_t *blk, uint32_t bs)
{
	uint32_t at = 0, c = dx_csum(iseed, blk, bs, &at);
	if (!at) return -1;
	put32(blk + at, c);
	return 0;
}

int ext4_dx_csum_ok(uint32_t iseed, const uint8_t *blk, uint32_t bs)
{
	uint32_t at = 0, c = dx_csum(iseed, blk, bs, &at);
	return at && get32(blk + at) == c;
}

/* ── extent blocks ──────────────────────────────────────────── */

static uint32_t extent_tail(const uint8_t *blk, uint32_t bs)
{
	if (get16(blk) != 0xF30A) return 0;
	uint32_t off = 12 + 12 * get16(blk + 4);   /* header, eh_max entries */
	return off + 4 <= bs ? off : 0;
}

int ext4_extent_block_csum_set(uint32_t iseed, uint8_t *blk, uint32_t bs)
{
	uint32_t off = extent_tail(blk, bs);
	if (!off) return -1;
	put32(blk + off, crc(iseed, blk, off));
	return 0;
}

int ext4_extent_block_csum_ok(uint32_t iseed, const uint8_t *blk, uint32_t bs)
{
	uint32_t off = extent_tail(blk, bs);
	return off && get32(blk + off) == crc(iseed, blk, off);
}

/* ── xattr blocks ───────────────────────────────────────────── */

#define XH_CHECKSUM 0x10

uint32_t ext4_xattr_block_csum(uint32_t seed, uint64_t blkno, const uint8_t *blk, uint32_t bs)
{
	uint8_t le[8];
	put32(le, (uint32_t)blkno);
	put32(le + 4, (uint32_t)(blkno >> 32));
	uint32_t c = crc(seed, le, 8);
	c = crc(c, blk, XH_CHECKSUM);
	c = crc(c, zeros, 4);
	return crc(c, blk + XH_CHECKSUM + 4, bs - XH_CHECKSUM - 4);
}

void ext4_xattr_block_csum_set(uint32_t seed, uint64_t blkno, uint8_t *blk, uint32_t bs)
{
	put32(blk + XH_CHECKSUM, ext4_xattr_block_csum(seed, blkno, blk, bs));
}

int ext4_xattr_block_csum_ok(uint32_t seed, uint64_t blkno, const uint8_t *blk, uint32_t bs)
{
	return get32(blk + XH_CHECKSUM) == ext4_xattr_block_csum(seed, blkno, blk, bs);
}

/* ── uninitialised groups ───────────────────────────────────── */

void ext4_geom_from_sb(ext4_geom_t *g, const uint8_t *sb)
{
	g->block_size       = 1024u << get32(sb + SB_LOG_BSIZE);
	g->blocks_per_group = get32(sb + SB_BPG);
	g->inodes_per_group = get32(sb + SB_IPG);
	g->inode_size       = get32(sb + SB_REV) ? get16(sb + SB_INODE_SIZE) : 128;
	g->first_data_block = get32(sb + SB_FIRST_DATA);
	g->compat           = get32(sb + SB_COMPAT);
	g->incompat         = get32(sb + SB_INCOMPAT);
	g->ro_compat        = get32(sb + SB_RO_COMPAT);
	g->total_blocks     = get32(sb + SB_BLOCKS_LO);
	g->desc_size        = 32;
	if (g->incompat & 0x80) {   /* 64bit */
		g->total_blocks |= (uint64_t)get32(sb + SB_BLOCKS_HI) << 32;
		if (get16(sb + SB_DESC_SIZE) > 32) g->desc_size = get16(sb + SB_DESC_SIZE);
	}
	g->log_groups_per_flex = (g->incompat & 0x200) && sb[SB_LOG_FLEX] < 31 ? sb[SB_LOG_FLEX] : 0;
	g->reserved_gdt  = get16(sb + SB_RESERVED_GDT);
	g->backup_bgs[0] = get32(sb + SB_BACKUP_BGS);
	g->backup_bgs[1] = get32(sb + SB_BACKUP_BGS + 4);
	g->num_groups = g->blocks_per_group
	              ? (uint32_t)((g->total_blocks - g->first_data_block + g->blocks_per_group - 1) / g->blocks_per_group)
	              : 0;
}

const char *ext4_geom_refusal(const ext4_geom_t *g, const uint8_t *sb)
{
	if (g->incompat & 0x80) {   /* 64bit: as Linux's ext4_fill_super */
		uint32_t d = get16(sb + SB_DESC_SIZE);
		if (d < 64 || d > 1024 || (d & (d - 1))) return "unsupported descriptor size";
	}
	if (!g->num_groups || (uint64_t)g->num_groups * g->inodes_per_group != get32(sb + SB_INODES_COUNT))
		return "inodes count not valid";
	return NULL;
}

static int power_of(uint32_t a, uint32_t b)
{
	uint32_t n = b;
	while (a > n) n *= b;
	return n == a;
}

int ext4_bg_has_super(const ext4_geom_t *g, uint32_t group)
{
	if (group == 0) return 1;
	if (g->compat & EXT4_COMPAT_SPARSE_SUPER2)
		return group == g->backup_bgs[0] || group == g->backup_bgs[1];
	if (group <= 1 || !(g->ro_compat & EXT4_RO_COMPAT_SPARSE_SUPER)) return 1;
	if (!(group & 1)) return 0;
	return power_of(group, 3) || power_of(group, 5) || power_of(group, 7);
}

uint32_t ext4_group_nblocks(const ext4_geom_t *g, uint32_t group)
{
	uint64_t left = g->total_blocks - g->first_data_block - (uint64_t)group * g->blocks_per_group;
	return left < g->blocks_per_group ? (uint32_t)left : g->blocks_per_group;
}

static inline void bit_set(uint8_t *b, uint32_t i) { b[i >> 3] |= (uint8_t)(1u << (i & 7)); }

/* bits [from, to) of the group starting at start, clipped to its n blocks */
static void mark_range(uint8_t *bmp, uint64_t start, uint32_t n, uint64_t from, uint64_t to)
{
	if (from < start) from = start;
	if (to > start + n) to = start + n;
	for (uint64_t b = from; b < to; b++) bit_set(bmp, (uint32_t)(b - start));
}

int64_t ext4_block_bitmap_init(const ext4_geom_t *g, uint32_t group, uint8_t *bmp,
                               ext4_gd_loc_fn loc, void *ctx)
{
	if ((g->incompat & EXT4_INCOMPAT_META_BG) || !g->desc_size || group >= g->num_groups) return -1;
	uint32_t bs = g->block_size, n = ext4_group_nblocks(g, group);
	uint64_t start = g->first_data_block + (uint64_t)group * g->blocks_per_group;
	for (uint32_t i = 0; i < bs; i++) bmp[i] = 0;
	if (ext4_bg_has_super(g, group)) {
		uint32_t per = bs / g->desc_size;
		uint32_t gdb = (g->num_groups + per - 1) / per;
		mark_range(bmp, start, n, start, start + 1 + gdb + g->reserved_gdt);
	}
	uint64_t itb = ((uint64_t)g->inodes_per_group * g->inode_size + bs - 1) / bs;
	uint32_t first = group >> g->log_groups_per_flex << g->log_groups_per_flex;
	uint64_t end = (uint64_t)first + (1u << g->log_groups_per_flex);
	if (end > g->num_groups) end = g->num_groups;
	for (uint32_t gi = first; gi < end; gi++) {
		uint64_t l[3];
		if (loc(ctx, gi, l)) return -1;
		mark_range(bmp, start, n, l[0], l[0] + 1);
		mark_range(bmp, start, n, l[1], l[1] + 1);
		mark_range(bmp, start, n, l[2], l[2] + itb);
	}
	int64_t used = 0;
	for (uint32_t i = 0; i < n; i++) used += (bmp[i >> 3] >> (i & 7)) & 1;
	for (uint32_t i = n; i < bs * 8; i++) bit_set(bmp, i);
	return (int64_t)n - used;
}

void ext4_inode_bitmap_init(const ext4_geom_t *g, uint8_t *bmp)
{
	for (uint32_t i = 0; i < g->block_size; i++) bmp[i] = 0;
	for (uint32_t i = g->inodes_per_group; i < g->block_size * 8; i++) bit_set(bmp, i);
}
