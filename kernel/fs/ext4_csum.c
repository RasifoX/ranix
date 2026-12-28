/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The checksums of ext4 metadata, and the bitmaps of block groups that mke2fs
 * left unwritten.
 *
 * Source: the description of the disk format, "ext4 Data Structures and
 * Algorithms" (https://docs.kernel.org/filesystems/ext4/, read 2026-12-23): its
 * pages checksums, super, group_descr, blockgroup, bitmaps, blocks, inodes,
 * ifork, directory and attributes. It served as information about the format;
 * no code was taken from it.
 *
 * Lengths and counts come from the disk and may be anything, so a field's place
 * is worked out and held against the size of its structure before it is read
 * or written. */
#include <kernel/fs/ext4_csum.h>
#include <kernel/lib/crc32c.h>

/* superblock fields */
#define SB_INODES_COUNT         0x000
#define SB_BLOCKS_COUNT_LO      0x004
#define SB_FIRST_DATA_BLOCK     0x014
#define SB_LOG_BLOCK_SIZE       0x018
#define SB_BLOCKS_PER_GROUP     0x020
#define SB_INODES_PER_GROUP     0x028
#define SB_REV_LEVEL            0x04C
#define SB_INODE_SIZE           0x058
#define SB_FEATURE_COMPAT       0x05C
#define SB_FEATURE_INCOMPAT     0x060
#define SB_FEATURE_RO_COMPAT    0x064
#define SB_UUID                 0x068
#define SB_RESERVED_GDT_BLOCKS  0x0CE
#define SB_DESC_SIZE            0x0FE
#define SB_BLOCKS_COUNT_HI      0x150
#define SB_LOG_GROUPS_PER_FLEX  0x174
#define SB_BACKUP_BGS           0x24C
#define SB_CHECKSUM_SEED        0x270
#define SB_CHECKSUM             0x3FC

#define INCOMPAT_64BIT          0x0080
#define INCOMPAT_FLEX_BG        0x0200

#define LOG_BLOCK_SIZE_MAX      6      /* 64 KiB */
#define LOG_FLEX_MAX            30     /* 2^30 groups are more than a disk has */
#define DESC_SIZE_OLD           32     /* without 64bit */
#define INODE_SIZE_OLD          128    /* revision 0, and the part every inode has */
#define INODE_GENERATION        0x64
#define INODE_EXTRA_ISIZE       0x80

#define DIRENT_HEADER           8      /* a record without a name */
#define DX_NODE_ARRAY           0x08   /* after the fake entry */
#define DX_ROOT_ARRAY           0x20   /* after ".", ".." and dx_root_info */
#define DX_ENTRY                8
#define DX_TAIL                 8
#define EXTENT_MAGIC            0xF30A
#define EXTENT_HEADER           12
#define EXTENT_ENTRY            12
#define EXTENT_TAIL             4

/* A field of an on-disk structure. */
typedef struct {
	uint32_t at, len;
} field_t;

static const field_t gd_checksum         = { 0x1E, 2 };
static const field_t gd_block_bitmap_lo  = { 0x18, 2 };
static const field_t gd_block_bitmap_hi  = { 0x38, 2 };
static const field_t gd_inode_bitmap_lo  = { 0x1A, 2 };
static const field_t gd_inode_bitmap_hi  = { 0x3A, 2 };
static const field_t inode_checksum_lo   = { 0x7C, 2 };
static const field_t inode_checksum_hi   = { 0x82, 2 };
static const field_t xattr_checksum      = { 0x10, 4 };

static int inside(field_t f, uint32_t size)
{
	return f.len <= size && f.at <= size - f.len;
}

static uint32_t le16(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8;
}

static uint32_t le32(const uint8_t *p)
{
	return le16(p) | le16(p + 2) << 16;
}

static void put16(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v;
	p[1] = (uint8_t)(v >> 8);
}

static void put32(uint8_t *p, uint32_t v)
{
	put16(p, v);
	put16(p + 2, v >> 16);
}

/* A number goes into a checksum as the disk would hold it: little-endian. */
static uint32_t crc_number(uint32_t crc, uint64_t v, uint32_t bytes)
{
	uint8_t le[8];

	put32(le, (uint32_t)v);
	put32(le + 4, (uint32_t)(v >> 32));
	return crc32c_update(crc, le, bytes);
}

/* A structure that carries its own checksum is summed whole, those bytes
 * counted as zeros. `own` are n such fields, in order, all inside it. */
static uint32_t crc_struct(uint32_t crc, const uint8_t *s, uint32_t size,
                           const field_t *own, uint32_t n)
{
	uint32_t done = 0;

	for (uint32_t i = 0; i < n; i++) {
		crc = crc32c_update(crc, s + done, own[i].at - done);
		crc = crc_number(crc, 0, own[i].len);
		done = own[i].at + own[i].len;
	}
	return crc32c_update(crc, s + done, size - done);
}

/* Bitmap and inode checksums are kept as two 16-bit halves. The upper half came
 * later: a structure too short for it has the lower one alone. */
static void halves_set(uint8_t *s, uint32_t size, field_t lo, field_t hi, uint32_t csum)
{
	if (inside(lo, size))
		put16(s + lo.at, csum);
	if (inside(hi, size))
		put16(s + hi.at, csum >> 16);
}

static int halves_ok(const uint8_t *s, uint32_t size, field_t lo, field_t hi, uint32_t csum)
{
	if (!inside(lo, size) || le16(s + lo.at) != (csum & 0xFFFF))
		return 0;
	return !inside(hi, size) || le16(s + hi.at) == csum >> 16;
}

/* ---- superblock ---- */

uint32_t ext4_csum_seed(const uint8_t *sb)
{
	if (le32(sb + SB_FEATURE_INCOMPAT) & EXT4_INCOMPAT_CSUM_SEED)
		return le32(sb + SB_CHECKSUM_SEED);
	return crc32c_update(~0u, sb + SB_UUID, 16);
}

uint32_t ext4_sb_csum(const uint8_t *sb)
{
	return crc32c_update(~0u, sb, SB_CHECKSUM);
}

void ext4_sb_csum_set(uint8_t *sb)
{
	put32(sb + SB_CHECKSUM, ext4_sb_csum(sb));
}

int ext4_sb_csum_ok(const uint8_t *sb)
{
	return le32(sb + SB_CHECKSUM) == ext4_sb_csum(sb);
}

/* ---- group descriptor and bitmaps ---- */

uint16_t ext4_gd_csum(uint32_t seed, uint32_t group, const uint8_t *gd, uint32_t desc_size)
{
	return (uint16_t)crc_struct(crc_number(seed, group, 4), gd, desc_size,
	                            &gd_checksum, inside(gd_checksum, desc_size));
}

void ext4_gd_csum_set(uint32_t seed, uint32_t group, uint8_t *gd, uint32_t desc_size)
{
	if (inside(gd_checksum, desc_size))
		put16(gd + gd_checksum.at, ext4_gd_csum(seed, group, gd, desc_size));
}

/* The description's page on group descriptors counts the group number in as well;
 * the disks mke2fs makes do not. */
uint32_t ext4_bitmap_csum(uint32_t seed, const uint8_t *bmp, uint32_t bytes)
{
	return crc32c_update(seed, bmp, bytes);
}

void ext4_gd_block_bitmap_csum_set(uint8_t *gd, uint32_t desc_size, uint32_t csum)
{
	halves_set(gd, desc_size, gd_block_bitmap_lo, gd_block_bitmap_hi, csum);
}

void ext4_gd_inode_bitmap_csum_set(uint8_t *gd, uint32_t desc_size, uint32_t csum)
{
	halves_set(gd, desc_size, gd_inode_bitmap_lo, gd_inode_bitmap_hi, csum);
}

int ext4_gd_block_bitmap_csum_ok(const uint8_t *gd, uint32_t desc_size, uint32_t csum)
{
	return halves_ok(gd, desc_size, gd_block_bitmap_lo, gd_block_bitmap_hi, csum);
}

int ext4_gd_inode_bitmap_csum_ok(const uint8_t *gd, uint32_t desc_size, uint32_t csum)
{
	return halves_ok(gd, desc_size, gd_inode_bitmap_lo, gd_inode_bitmap_hi, csum);
}

/* ---- inode ---- */

uint32_t ext4_inode_seed(uint32_t seed, uint32_t ino, uint32_t generation)
{
	return crc_number(crc_number(seed, ino, 4), generation, 4);
}

/* How far an inode's own fields reach in its record: the first 128 bytes, and
 * after them as many as i_extra_isize says. In-inode attributes follow. */
static uint32_t inode_fields_end(const uint8_t *raw, uint32_t inode_size)
{
	uint32_t extra;

	if (inode_size < INODE_EXTRA_ISIZE + 2)
		return inode_size;
	extra = le16(raw + INODE_EXTRA_ISIZE);
	return extra < inode_size - INODE_SIZE_OLD ? INODE_SIZE_OLD + extra : inode_size;
}

uint32_t ext4_inode_csum(uint32_t iseed, const uint8_t *raw, uint32_t inode_size)
{
	const field_t own[2] = { inode_checksum_lo, inode_checksum_hi };
	uint32_t end = inode_fields_end(raw, inode_size), n = 0;

	while (n < 2 && inside(own[n], end))
		n++;
	return crc_struct(iseed, raw, inode_size, own, n);
}

static uint32_t inode_csum_of(uint32_t seed, uint32_t ino, const uint8_t *raw, uint32_t inode_size)
{
	return ext4_inode_csum(ext4_inode_seed(seed, ino, le32(raw + INODE_GENERATION)),
	                       raw, inode_size);
}

void ext4_inode_csum_set(uint32_t seed, uint32_t ino, uint8_t *raw, uint32_t inode_size)
{
	if (inode_size < INODE_SIZE_OLD)
		return;
	halves_set(raw, inode_fields_end(raw, inode_size), inode_checksum_lo, inode_checksum_hi,
	           inode_csum_of(seed, ino, raw, inode_size));
}

int ext4_inode_csum_ok(uint32_t seed, uint32_t ino, const uint8_t *raw, uint32_t inode_size)
{
	if (inode_size < INODE_SIZE_OLD)
		return 0;
	return halves_ok(raw, inode_fields_end(raw, inode_size),
	                 inode_checksum_lo, inode_checksum_hi,
	                 inode_csum_of(seed, ino, raw, inode_size));
}

/* ---- directory leaf block ---- */

/* The records, each at least a header long, lead exactly to the tail's place, and
 * what is there looks like the format's phony entry. What the records say is for
 * the reader of the directory to judge. */
int ext4_dirent_tail_ok(const uint8_t *blk, uint32_t bs)
{
	uint32_t tail, at, len;

	if (bs < DIRENT_HEADER + EXT4_DIRENT_TAIL_SIZE)
		return 0;
	tail = bs - EXT4_DIRENT_TAIL_SIZE;
	for (at = 0; at < tail; at += len) {
		len = le16(blk + at + 4);
		if (len < DIRENT_HEADER || len > tail - at)
			return 0;
	}
	return le32(blk + tail) == 0 && le16(blk + tail + 4) == EXT4_DIRENT_TAIL_SIZE &&
	       blk[tail + 6] == 0 && blk[tail + 7] == EXT4_FT_DIR_CSUM;
}

void ext4_dirent_tail_init(uint8_t *blk, uint32_t bs)
{
	uint8_t *tail;

	if (bs < EXT4_DIRENT_TAIL_SIZE)
		return;
	tail = blk + bs - EXT4_DIRENT_TAIL_SIZE;
	put32(tail, 0);
	put16(tail + 4, EXT4_DIRENT_TAIL_SIZE);
	tail[6] = 0;
	tail[7] = EXT4_FT_DIR_CSUM;
	put32(tail + 8, 0);
}

uint32_t ext4_dirblock_csum(uint32_t iseed, const uint8_t *blk, uint32_t bs)
{
	return bs < EXT4_DIRENT_TAIL_SIZE ? iseed
	                                  : crc32c_update(iseed, blk, bs - EXT4_DIRENT_TAIL_SIZE);
}

int ext4_dirblock_csum_set(uint32_t iseed, uint8_t *blk, uint32_t bs)
{
	if (!ext4_dirent_tail_ok(blk, bs))
		return -1;
	put32(blk + bs - 4, ext4_dirblock_csum(iseed, blk, bs));
	return 0;
}

int ext4_dirblock_csum_ok(uint32_t iseed, const uint8_t *blk, uint32_t bs)
{
	return ext4_dirent_tail_ok(blk, bs) &&
	       le32(blk + bs - 4) == ext4_dirblock_csum(iseed, blk, bs);
}

/* ---- htree block ---- */

/* Where a dx block's entry array starts, or 0. A node hides behind one unused
 * entry that spans the block; a root behind "." and a ".." that spans the rest. */
static uint32_t dx_array(const uint8_t *blk, uint32_t bs)
{
	uint32_t first;

	if (bs < DX_ROOT_ARRAY + DX_ENTRY + DX_TAIL)
		return 0;
	first = le16(blk + 4);
	if (first == bs)
		return DX_NODE_ARRAY;
	if (first == 12 && le16(blk + 12 + 4) == bs - 12 &&
	    le32(blk + 0x18) == 0 && blk[0x1D] == 8)
		return DX_ROOT_ARRAY;
	return 0;
}

/* The array has room for `limit` entries, `count` of them in use; the array's
 * own header takes the place of the first. The dx_tail (4 bytes reserved, the
 * checksum) comes after the room. What is summed: up to the last entry in use,
 * then the tail. Returns the tail's place, or 0 for no dx block. */
static uint32_t dx_csum(uint32_t iseed, const uint8_t *blk, uint32_t bs, uint32_t *csum)
{
	uint32_t array = dx_array(blk, bs), limit, count, tail;

	if (!array)
		return 0;
	limit = le16(blk + array);
	count = le16(blk + array + 2);
	if (count > limit || limit > (bs - DX_TAIL - array) / DX_ENTRY)
		return 0;
	tail = array + limit * DX_ENTRY;
	*csum = crc32c_update(iseed, blk, array + count * DX_ENTRY);
	*csum = crc32c_update(*csum, blk + tail, 4);
	*csum = crc_number(*csum, 0, 4);
	return tail;
}

int ext4_dx_csum_set(uint32_t iseed, uint8_t *blk, uint32_t bs)
{
	uint32_t csum, tail = dx_csum(iseed, blk, bs, &csum);

	if (!tail)
		return -1;
	put32(blk + tail + 4, csum);
	return 0;
}

int ext4_dx_csum_ok(uint32_t iseed, const uint8_t *blk, uint32_t bs)
{
	uint32_t csum, tail = dx_csum(iseed, blk, bs, &csum);

	return tail && le32(blk + tail + 4) == csum;
}

/* ---- extent tree block ---- */

/* The tail follows the room for eh_max entries: its place, or 0 when the header
 * is no extent header or promises more than the block holds. */
static uint32_t extent_tail(const uint8_t *blk, uint32_t bs)
{
	uint32_t entries, max;

	if (bs < EXTENT_HEADER + EXTENT_TAIL || le16(blk) != EXTENT_MAGIC)
		return 0;
	entries = le16(blk + 2);
	max = le16(blk + 4);
	if (entries > max || max > (bs - EXTENT_HEADER - EXTENT_TAIL) / EXTENT_ENTRY)
		return 0;
	return EXTENT_HEADER + max * EXTENT_ENTRY;
}

int ext4_extent_block_csum_set(uint32_t iseed, uint8_t *blk, uint32_t bs)
{
	uint32_t tail = extent_tail(blk, bs);

	if (!tail)
		return -1;
	put32(blk + tail, crc32c_update(iseed, blk, tail));
	return 0;
}

int ext4_extent_block_csum_ok(uint32_t iseed, const uint8_t *blk, uint32_t bs)
{
	uint32_t tail = extent_tail(blk, bs);

	return tail && le32(blk + tail) == crc32c_update(iseed, blk, tail);
}

/* ---- extended attribute block ---- */

uint32_t ext4_xattr_block_csum(uint32_t seed, uint64_t blkno, const uint8_t *blk, uint32_t bs)
{
	return crc_struct(crc_number(seed, blkno, 8), blk, bs, &xattr_checksum,
	                  inside(xattr_checksum, bs));
}

void ext4_xattr_block_csum_set(uint32_t seed, uint64_t blkno, uint8_t *blk, uint32_t bs)
{
	if (inside(xattr_checksum, bs))
		put32(blk + xattr_checksum.at, ext4_xattr_block_csum(seed, blkno, blk, bs));
}

int ext4_xattr_block_csum_ok(uint32_t seed, uint64_t blkno, const uint8_t *blk, uint32_t bs)
{
	return inside(xattr_checksum, bs) &&
	       le32(blk + xattr_checksum.at) == ext4_xattr_block_csum(seed, blkno, blk, bs);
}

/* ---- geometry ---- */

/* A block size above 64 KiB, or more groups than 32 bits count, comes out as 0:
 * ext4_geom_refusal then says no. */
void ext4_geom_from_sb(ext4_geom_t *g, const uint8_t *sb)
{
	uint32_t log = le32(sb + SB_LOG_BLOCK_SIZE);
	uint64_t groups = 0;
	uint32_t desc = 0;

	g->compat = le32(sb + SB_FEATURE_COMPAT);
	g->incompat = le32(sb + SB_FEATURE_INCOMPAT);
	g->ro_compat = le32(sb + SB_FEATURE_RO_COMPAT);

	g->block_size = log <= LOG_BLOCK_SIZE_MAX ? 1024u << log : 0;
	g->blocks_per_group = le32(sb + SB_BLOCKS_PER_GROUP);
	g->inodes_per_group = le32(sb + SB_INODES_PER_GROUP);
	g->inode_size = le32(sb + SB_REV_LEVEL) ? le16(sb + SB_INODE_SIZE) : INODE_SIZE_OLD;
	g->first_data_block = le32(sb + SB_FIRST_DATA_BLOCK);
	g->reserved_gdt = le16(sb + SB_RESERVED_GDT_BLOCKS);
	g->total_blocks = le32(sb + SB_BLOCKS_COUNT_LO);
	if (g->incompat & INCOMPAT_64BIT) {
		g->total_blocks |= (uint64_t)le32(sb + SB_BLOCKS_COUNT_HI) << 32;
		desc = le16(sb + SB_DESC_SIZE);
	}
	g->desc_size = desc ? desc : DESC_SIZE_OLD;
	g->backup_bgs[0] = le32(sb + SB_BACKUP_BGS);
	g->backup_bgs[1] = le32(sb + SB_BACKUP_BGS + 4);
	g->log_groups_per_flex = 0;
	if ((g->incompat & INCOMPAT_FLEX_BG) && sb[SB_LOG_GROUPS_PER_FLEX] <= LOG_FLEX_MAX)
		g->log_groups_per_flex = sb[SB_LOG_GROUPS_PER_FLEX];

	if (g->blocks_per_group && g->total_blocks > g->first_data_block)
		groups = (g->total_blocks - g->first_data_block - 1) / g->blocks_per_group + 1;
	g->num_groups = groups >> 32 ? 0 : (uint32_t)groups;
}

const char *ext4_geom_refusal(const ext4_geom_t *g, const uint8_t *sb)
{
	uint32_t desc = g->desc_size;

	if (!g->block_size)
		return "block size over 64 KiB";
	if ((g->incompat & INCOMPAT_64BIT) && (desc < 64 || desc > 1024 || (desc & (desc - 1))))
		return "group descriptor size not a power of two from 64 to 1024";
	if (!g->num_groups)
		return "no block groups, or more than 32 bits count";
	if (!g->inodes_per_group ||
	    (uint64_t)g->num_groups * g->inodes_per_group != le32(sb + SB_INODES_COUNT))
		return "inode count is not groups times inodes per group";
	return 0;
}

static int power_of(uint32_t n, uint32_t base)
{
	while (n && n % base == 0)
		n /= base;
	return n == 1;
}

int ext4_bg_has_super(const ext4_geom_t *g, uint32_t group)
{
	if (group == 0)
		return 1;
	if (g->compat & EXT4_COMPAT_SPARSE_SUPER2)
		return group == g->backup_bgs[0] || group == g->backup_bgs[1];
	if (!(g->ro_compat & EXT4_RO_COMPAT_SPARSE_SUPER))
		return 1;
	return power_of(group, 3) || power_of(group, 5) || power_of(group, 7);
}

static uint64_t group_start(const ext4_geom_t *g, uint32_t group)
{
	return g->first_data_block + (uint64_t)group * g->blocks_per_group;
}

uint32_t ext4_group_nblocks(const ext4_geom_t *g, uint32_t group)
{
	uint64_t start = group_start(g, group);
	uint64_t left = g->total_blocks > start ? g->total_blocks - start : 0;

	return left < g->blocks_per_group ? (uint32_t)left : g->blocks_per_group;
}

/* ---- bitmaps of uninitialised groups ---- */

/* Mark bits [from, to) in use; how many of them were free. */
static uint32_t take(uint8_t *bmp, uint32_t from, uint32_t to)
{
	uint32_t was_free = 0;

	while (from < to) {
		uint8_t *byte = &bmp[from / 8];

		if (from % 8 == 0 && to - from >= 8 && *byte == 0) {
			*byte = 0xFF;
			was_free += 8;
			from += 8;
		} else {
			uint8_t bit = (uint8_t)(1u << from % 8);

			was_free += !(*byte & bit);
			*byte |= bit;
			from++;
		}
	}
	return was_free;
}

/* The same for `len` blocks of the disk from `blk` on, as far as they lie in the
 * group of n blocks that starts at `start`. */
static uint32_t take_blocks(uint8_t *bmp, uint64_t start, uint32_t n, uint64_t blk, uint64_t len)
{
	uint64_t from, to;

	if (blk < start) {
		if (len <= start - blk)
			return 0;
		len -= start - blk;
		blk = start;
	}
	from = blk - start;
	if (from >= n)
		return 0;
	to = len < n - from ? from + len : n;
	return take(bmp, (uint32_t)from, (uint32_t)to);
}

/* Blocks with a fixed place at the start of a group: where the superblock has a
 * copy, so have the descriptor table and the blocks kept for its growth. */
static uint64_t head_blocks(const ext4_geom_t *g, uint32_t group)
{
	uint32_t per_block = g->block_size / g->desc_size;

	if (!ext4_bg_has_super(g, group))
		return 0;
	return 1 + ((uint64_t)g->num_groups + per_block - 1) / per_block + g->reserved_gdt;
}

int64_t ext4_block_bitmap_init(const ext4_geom_t *g, uint32_t group, uint8_t *bmp,
                               ext4_gd_loc_fn loc, void *ctx)
{
	uint32_t bits = g->block_size * 8, n = ext4_group_nblocks(g, group);
	uint32_t log = g->log_groups_per_flex, first, count, used;
	uint64_t start = group_start(g, group), itable;

	if (group >= g->num_groups || !n || n > bits || log > LOG_FLEX_MAX ||
	    !g->desc_size || g->desc_size > g->block_size)
		return -1;
	/* meta_bg spreads the descriptor table over the groups from s_first_meta_bg
	 * on, and the geometry does not say which that is. */
	if (g->incompat & EXT4_INCOMPAT_META_BG)
		return -1;
	for (uint32_t i = 0; i < g->block_size; i++)
		bmp[i] = 0;
	used = take_blocks(bmp, start, n, start, head_blocks(g, group));

	/* the flex group, 2^log groups, or what the disk has of it */
	itable = ((uint64_t)g->inodes_per_group * g->inode_size + g->block_size - 1) /
	         g->block_size;
	first = group >> log << log;
	count = g->num_groups - first;
	if (count > 1u << log)
		count = 1u << log;
	for (uint32_t i = 0; i < count; i++) {
		uint64_t at[3];

		if (loc(ctx, first + i, at))
			return -1;
		used += take_blocks(bmp, start, n, at[0], 1);
		used += take_blocks(bmp, start, n, at[1], 1);
		used += take_blocks(bmp, start, n, at[2], itable);
	}
	take(bmp, n, bits);
	return (int64_t)(n - used);
}

void ext4_inode_bitmap_init(const ext4_geom_t *g, uint8_t *bmp)
{
	for (uint32_t i = 0; i < g->block_size; i++)
		bmp[i] = 0;
	take(bmp, g->inodes_per_group, g->block_size * 8);
}
