/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/mm/vm.h>
#include <kernel/vfs.h>
#include <kernel/vfs_acl.h>
#include <kernel/fscred.h>
#include <kernel/capabilities.h>
#include <kernel/hal.h>
#include <kernel/block.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/sync.h>
#include <kernel/proc.h>
#include <kernel/board.h>
#include <kernel/mm/pmm.h>
#include <kernel/cmdline.h>
#include <asm/mmu.h>
#include <kernel/time.h>
#include <kernel/fs/devfs.h>
#include <kernel/fs/ext2.h>
#include <kernel/fs/ext4_csum.h>
#include <kernel/fs/ext4_xattr.h>
#include <kernel/lib/crc32c.h>
#include <kernel/errno.h>
#include <kernel/csprng.h>
#include <kernel/cgroup.h>

/*
 * ext2 / ext4 VFS driver. ext2 reads and writes; on ext4 a file with extents is
 * read, written, truncated and fallocated, and a new file gets an extent tree
 * (see "extent trees: map, insert, remove"). A filesystem with an internal jbd2 journal
 * (ext3) commits metadata through it, in ordered mode, and is recovered at mount.
 *
 * ext4 additions handled:
 *   - Extent tree (EXT4_EXTENTS_FL) for inode block mapping: a regular file's
 *     tree grows to any depth, is cut by truncate and punch hole and holds
 *     unwritten extents (fallocate); a directory with extents grows at its
 *     end (new directories are still block-mapped)
 *   - 64-bit file sizes (i_size_high)
 *   - metadata_csum: superblock, group descriptors, bitmaps, inodes, directory
 *     leaf tails, extent and xattr blocks are written with Linux's checksums,
 *     and uninitialised groups (BLOCK_UNINIT, INODE_UNINIT, bg_itable_unused)
 *     are set up as Linux does on first use
 * Not supported: inline data, meta_bg, bigalloc, quota, htree writes. A name
 * added to an htree directory drops the index (Ranix looks names up through
 * its own hash): without metadata_csum as Linux's ext2 does, with it after
 * rewriting the root and the index nodes as linear blocks with leaf tails
 * (dir_drop_index), so Linux's ext4 and e2fsck still read a valid directory.
 */

/* ── on-disk structures ──────────────────────────────────────── */

#define EXT2_MAGIC       0xEF53
#define EXT2_ROOT_INO    2
#define EXT4_EXTENTS_FL  0x00080000

typedef struct __attribute__((packed)) {
	uint32_t s_inodes_count;
	uint32_t s_blocks_count_lo;
	uint32_t s_r_blocks_count_lo;
	uint32_t s_free_blocks_count_lo;
	uint32_t s_free_inodes_count;
	uint32_t s_first_data_block;    /* 1 if block_size=1024, else 0 */
	uint32_t s_log_block_size;      /* block_size = 1024 << s_log_block_size */
	uint32_t s_log_cluster_size;
	uint32_t s_blocks_per_group;
	uint32_t s_clusters_per_group;
	uint32_t s_inodes_per_group;
	uint32_t s_mtime;
	uint32_t s_wtime;
	uint16_t s_mnt_count;
	uint16_t s_max_mnt_count;
	uint16_t s_magic;               /* 0xEF53 */
	uint16_t s_state;
	uint16_t s_errors;
	uint16_t s_minor_rev_level;
	uint32_t s_lastcheck;
	uint32_t s_checkinterval;
	uint32_t s_creator_os;
	uint32_t s_rev_level;
	uint16_t s_def_resuid;
	uint16_t s_def_resgid;
	/* EXT2_DYNAMIC_REV fields */
	uint32_t s_first_ino;
	uint16_t s_inode_size;
	uint16_t s_block_group_nr;
	uint32_t s_feature_compat;
	uint32_t s_feature_incompat;
	uint32_t s_feature_ro_compat;
	uint8_t  s_uuid[16];
	char     s_volume_name[16];
	char     s_last_mounted[64];
	uint32_t s_algorithm_usage_bitmap;
	/* performance hints */
	uint8_t  s_prealloc_blocks;
	uint8_t  s_prealloc_dir_blocks;
	uint16_t s_reserved_gdt_blocks;
	/* journaling */
	uint8_t  s_journal_uuid[16];
	uint32_t s_journal_inum;
	uint32_t s_journal_dev;
	uint32_t s_last_orphan;
	uint32_t s_hash_seed[4];
	uint8_t  s_def_hash_version;
	uint8_t  s_jnl_backup_type;
	uint16_t s_desc_size;           /* size of block group descriptor (ext4: 64) */
	uint32_t s_default_mount_opts;
	uint32_t s_first_meta_bg;
	uint32_t s_mkfs_time;
	uint32_t s_jnl_blocks[17];
	/* 64-bit fields */
	uint32_t s_blocks_count_hi;
	uint32_t s_r_blocks_count_hi;
	uint32_t s_free_blocks_count_hi;
	uint16_t s_min_extra_isize;
	uint16_t s_want_extra_isize;
	uint32_t s_flags;
	uint16_t s_raid_stride;
	uint16_t s_mmp_update_interval;
	uint64_t s_mmp_block;
	uint32_t s_raid_stripe_width;
	uint8_t  s_log_groups_per_flex;
} ext2_super_t;

typedef struct __attribute__((packed)) {
	uint32_t bg_block_bitmap_lo;
	uint32_t bg_inode_bitmap_lo;
	uint32_t bg_inode_table_lo;
	uint16_t bg_free_blocks_count_lo;
	uint16_t bg_free_inodes_count_lo;
	uint16_t bg_used_dirs_count_lo;
	uint16_t bg_flags;
	uint32_t bg_exclude_bitmap_lo;
	uint16_t bg_block_bitmap_csum_lo;
	uint16_t bg_inode_bitmap_csum_lo;
	uint16_t bg_itable_unused_lo;
	uint16_t bg_checksum;
	/* 64-bit ext4 fields (only if s_desc_size >= 64) */
	uint32_t bg_block_bitmap_hi;
	uint32_t bg_inode_bitmap_hi;
	uint32_t bg_inode_table_hi;
	uint16_t bg_free_blocks_count_hi;
	uint16_t bg_free_inodes_count_hi;
	uint16_t bg_used_dirs_count_hi;
	uint16_t bg_itable_unused_hi;
	uint32_t bg_exclude_bitmap_hi;
	uint16_t bg_block_bitmap_csum_hi;
	uint16_t bg_inode_bitmap_csum_hi;
	uint32_t bg_reserved;
} ext2_bgd_t;

typedef struct __attribute__((packed)) {
	uint16_t i_mode;
	uint16_t i_uid_lo;
	uint32_t i_size_lo;
	uint32_t i_atime;
	uint32_t i_ctime;
	uint32_t i_mtime;
	uint32_t i_dtime;
	uint16_t i_gid_lo;
	uint16_t i_links_count;
	uint32_t i_blocks_lo;   /* in 512-byte units */
	uint32_t i_flags;
	uint32_t i_osd1;
	uint32_t i_block[15];   /* 12 direct + 1 ind + 1 dind + 1 tind */
	uint32_t i_generation;
	uint32_t i_file_acl_lo;
	uint32_t i_size_high;
	uint32_t i_obso_faddr;
	uint8_t  i_osd2[12];
	uint16_t i_extra_isize;
	uint16_t i_checksum_hi;
	uint32_t i_ctime_extra;
	uint32_t i_mtime_extra;
	uint32_t i_atime_extra;
	uint32_t i_crtime;
	uint32_t i_crtime_extra;
	uint32_t i_version_hi;
	uint32_t i_projid;
} ext2_inode_t;

/* uid and gid are 32-bit on disk: the low half in i_uid_lo/i_gid_lo, the high
 * half in the Linux osd2 area (l_i_uid_high at 4, l_i_gid_high at 6, little
 * endian), as Linux writes them unless mounted nouid32 */
static uint32_t ino_uid(const ext2_inode_t *r)
{
	return r->i_uid_lo | (uint32_t)(r->i_osd2[4] | r->i_osd2[5] << 8) << 16;
}
static uint32_t ino_gid(const ext2_inode_t *r)
{
	return r->i_gid_lo | (uint32_t)(r->i_osd2[6] | r->i_osd2[7] << 8) << 16;
}
static void ino_set_uid(ext2_inode_t *r, uint32_t uid)
{
	r->i_uid_lo = (uint16_t)uid;
	r->i_osd2[4] = (uint8_t)(uid >> 16); r->i_osd2[5] = (uint8_t)(uid >> 24);
}
static void ino_set_gid(ext2_inode_t *r, uint32_t gid)
{
	r->i_gid_lo = (uint16_t)gid;
	r->i_osd2[6] = (uint8_t)(gid >> 16); r->i_osd2[7] = (uint8_t)(gid >> 24);
}


typedef struct __attribute__((packed)) {
	uint32_t inode;
	uint16_t rec_len;
	uint8_t  name_len;
	uint8_t  file_type;
	char     name[256];
} ext2_dirent_t;

/* ext4 extent tree */
typedef struct __attribute__((packed)) {
	uint16_t eh_magic;    /* 0xF30A */
	uint16_t eh_entries;
	uint16_t eh_max;
	uint16_t eh_depth;
	uint32_t eh_generation;
} ext4_eh_t;

typedef struct __attribute__((packed)) {
	uint32_t ee_block;    /* first logical block */
	uint16_t ee_len;      /* number of blocks (uninitialized if bit 15 set) */
	uint16_t ee_start_hi;
	uint32_t ee_start_lo;
} ext4_extent_t;

typedef struct __attribute__((packed)) {
	uint32_t ei_block;
	uint32_t ei_leaf_lo;
	uint16_t ei_leaf_hi;
	uint16_t ei_unused;
} ext4_extent_idx_t;

/* ── filesystem metadata ─────────────────────────────────────── */

#define EXT2_RA_MAX      CONFIG_BLOCK_READAHEAD /* max transfer, in fs blocks */
#define BC_RUN_BITS      4                  /* neighbouring blocks that share a lock and a stretch of the hash */
#define BC_RUN           (1u << BC_RUN_BITS)
#define BC_LOCKS         64
#define BC_HASH_BITS_MIN 10
#define BC_HASH_BITS_MAX 20
#define EXT2_IHASH_SIZE  4096
#define EXT2_FLUSH_SECS  5
#define EXT2_LINK_MAX    32000
#define EXT4_COMPAT_EXT_ATTR 0x8

/* One disk block in the write-back cache. buf is a whole page from the buddy
 * allocator, so at a 4 KB block size a mapping can use it directly: the page
 * refcount then tells eviction it is in use. pins counts kernel holders, the
 * dirty list among them, and one for being in the cache: the last one frees it. */
typedef struct bc_ent {
	uint64_t        blkno;
	uint8_t        *buf;
	struct bc_ent  *hnext;
	struct bc_ent  *lprev, *lnext;
	struct bc_ent  *dnext;
	volatile uint32_t pins;
	volatile uint8_t valid;
	uint8_t         failed;
	uint8_t         dirty;
	uint8_t         ondirty;
	uint8_t         writing;  /* on its way to the disk: no second write may overtake it (cache_lock) */
	uint8_t         shared;   /* mapped MAP_SHARED writable: on fs->shared_head, see shared_scan */
	uint8_t         summed;   /* sum is that of the contents last sent to the disk */
	uint8_t         dead;     /* out of the cache, freed by the last unpin */
	uint8_t         used;     /* looked up since eviction last came by */
	uint8_t         data;     /* file contents: bypasses the journal, reaches disk first */
	uint32_t        sino;     /* shared: the file it belongs to */
	uint64_t        sum;
	struct bc_ent  *snext;
	void           *cg;       /* the cgroup its page is charged to (held), NULL: none */
	struct bc_cglru *cglru;   /* cg's own list, which this one is on through cprev, cnext */
	struct bc_ent  *cprev, *cnext;
	uint32_t        csum_of, csum_inos;   /* for the checksum it is due, see CSUM_* */
	uint8_t         csum_due;
} bc_ent_t;

/* The blocks charged to one cgroup, in the order of the filesystem's whole list.
 * A cgroup at its limit looks for blocks here: on the whole list it met other
 * cgroups' first, any number of them, and gave up. There while it has blocks. */
#define BC_CGLRU_SIZE 64
typedef struct bc_cglru {
	void            *cg;
	bc_ent_t        *head, *tail;
	struct bc_cglru *next;
} bc_cglru_t;

/* metadata_csum: the checksum a changed metadata block is due before it goes to
 * the disk (csum_due), and what csum_of holds for it. Each change used to compute
 * it at once, over the whole block: every block given to a file cost 4 KB of
 * crc32c for the one bit in the bitmap and 4 KB for the extent grown by one, most
 * of the time it took to fill a disk. */
enum {
	CSUM_NONE,
	CSUM_BBITMAP, CSUM_IBITMAP,   /* a bitmap's: kept in the descriptor of group csum_of */
	CSUM_INODES,                  /* an inode table block's: a bit in csum_inos each, counted from inode csum_of */
	CSUM_EXTENT,                  /* an extent tree block's: csum_of is the seed of its inode, here and below */
	CSUM_DIR, CSUM_DX,            /* a directory leaf's, an htree root's or node's */
	CSUM_XATTR,
};

typedef struct { spinlock_t l; } __attribute__((aligned(64))) bc_lock_t;   /* a cache line each */

struct ext2_fs;

/* Blocks that wait for the disk, by dnext, the newest first (cache_lock). */
typedef struct { bc_ent_t *head, *tail; uint32_t n; } bc_list_t;

/* A write-back of file contents while it runs. A file remembers the last one that
 * took blocks of it: who finds nothing left to write waits for that. */
typedef struct ext2_batch { uint32_t id; struct ext2_batch *next; } ext2_batch_t;

/* Blocks freed since the last commit, pages of them, the newest first. Reusing one
 * earlier would let new contents land on a block the on-disk metadata still gives
 * to the old file. */
typedef struct ext2_pend {
	struct ext2_pend *next;
	uint32_t          n;
	struct { uint64_t start; uint32_t len; } e[];
} ext2_pend_t;
#define EXT2_PEND_N ((PAGE_SIZE - sizeof(ext2_pend_t)) / sizeof(((ext2_pend_t *)0)->e[0]))

struct ext2_vnode;
struct ext2_dirhash;

/* The in-core inode. A file has one of these however many vfs_inodes reach it
 * (hard links, volatile dentries), so size and block pointers cannot diverge.
 * raw is the truth; every vfs_inode made from it is on vnodes, and ino_write
 * copies a change to all of them, so a chmod through one name holds for every
 * path walk, whichever copy it finds. */
typedef struct ext2_inode_priv {
	struct ext2_fs *fs;
	ext2_inode_t    raw;
	uint32_t        ino;
	uint32_t        opens;    /* open files; the last close frees an unlinked file */
	int             orphan;
	struct ext2_inode_priv *hnext;
	struct ext2_vnode *vnodes;   /* live vfs_inodes of this file, under fs->vn_lock */
	/* The inode is freed on disk but copies still point here (a walk, a dentry
	 * on its way out): 1 while any copy is left, 2 once the last is released.
	 * Not reused before 2, so a copy never reaches another file's inode, and
	 * every operation through it is ENOENT (its number and blocks may belong to
	 * a new file already). On fs->idead, under vn_lock. */
	int             dead;
	struct ext2_dirhash *dh;  /* a large directory's names by hash, or NULL (fs->lock) */
	/* Changed since the last commit: the block the inode is in, held, and where it
	 * goes in it. On fs->ichanged, see ino_write (fs->lock). */
	bc_ent_t       *home;
	uint32_t        home_off;
	struct ext2_inode_priv *cnext, **cprev;
	uint64_t        marked;   /* the tick of the last write's mark, see write_mark */
	/* The commit that took its last change along, or will: any change, and one of
	 * what is needed to read it back, its size and its map (fs->lock). fsync waits
	 * for the first, fdatasync for the second. */
	uint32_t        tid, map_tid;
	bc_list_t       dirty;    /* its contents that wait for the disk; on fs->dfiles while it has any */
	struct ext2_inode_priv *wnext, **wprev;
	uint32_t        batch;    /* the last write-back that took some of them (cache_lock) */
	uint8_t         fresh;    /* the next commit names some of them: they go first (cache_lock) */
	uint8_t         asked;    /* the flusher writes them soon, see ext2_flush_asked (cache_lock) */
	uint8_t         mapped;   /* a shared writable mapping may be storing into it, see shared_scan */
	uint8_t         hole_mapped; /* a mapping was given zeros for a hole: a block that fills one
	                              * is told to the mappings (vm_file_pages_changed; fs->lock) */
	vfs_acl_t      *acl;      /* its access ACL once acl_known, on every vfs_inode too */
	uint8_t         acl_known;
	uint8_t         ea_none;  /* seen to have no attributes: most files, nothing to open */
	vfs_turn_t      turn;     /* of what moves its end, on every vfs_inode too */
} ext2_inode_priv_t;

/* A vfs_inode of ours: the VFS frees it with kfree, so it comes first. */
typedef struct ext2_vnode {
	vfs_inode_t             vi;
	struct ext2_vnode      *next;
	struct ext2_inode_priv *p;   /* the file it is a copy of; NULL once the filesystem is gone */
} ext2_vnode_t;

/* vi->priv is that file too, but for a device node the driver's, and for a FIFO
 * or a socket NULL: what serves those as well asks here */
static inline ext2_inode_priv_t *vi_file(const vfs_inode_t *vi) { return ((const ext2_vnode_t *)vi)->p; }

typedef struct ext2_fs {
	block_device_t *bdev;
	uint32_t        block_size;
	uint32_t        sectors_per_block;
	uint32_t        blocks_per_group;
	uint32_t        inodes_per_group;
	uint16_t        inode_size;
	uint32_t        first_data_block;
	uint32_t        first_ino;
	uint32_t        total_inodes;
	uint64_t        total_blocks;
	uint32_t        num_groups;
	uint16_t        desc_size;
	uint64_t        free_blocks, free_inodes;  /* in core, written out by a flush */
	int             sb_error;    /* damage was met: EXT2_ERROR_FS goes out with the superblock and stays until e2fsck */
	uint32_t        reserved_blocks;
	int             sb_dirty;
	int             ext_attr; /* COMPAT_EXT_ATTR, set with the first attribute stored */
	uint64_t        goal;     /* wanted next block, keeps a file contiguous */
	/* ext4 metadata_csum: every metadata block written carries its checksum,
	 * computed as Linux does (kernel/fs/ext4_csum.c); csum_seed is the
	 * filesystem's seed. Uninitialised groups (BLOCK_UNINIT, INODE_UNINIT,
	 * bg_itable_unused) exist only with csum set. */
	int             csum;
	int             huge_file;   /* RO_COMPAT_HUGE_FILE: i_blocks has a high half */
	uint32_t        csum_seed;
	ext4_geom_t     geom;
	/* The system zone, as Linux's ext4_setup_system_zone: the blocks the
	 * filesystem keeps for itself (superblock and descriptor copies, reserved
	 * descriptor blocks, bitmaps, inode tables, the journal), sorted, merged,
	 * [s, e). No file's block pointer may reach into it (ext2_blocks_ok). */
	struct ext2_zone { uint64_t s, e; } *zones;
	uint32_t        nzones, zcap;
	/* block cache; its locks are never held across I/O */
	spinlock_t      cache_lock;
	bc_lock_t      *hlocks;      /* a page of them: BC_LOCKS */
	bc_ent_t      **hash;
	uint32_t        hash_bits;
	bc_ent_t       *lru_head, *lru_tail;
	bc_cglru_t     *cglru[BC_CGLRU_SIZE];   /* by cgroup, cache_lock */
	bc_ent_t       *dirty_head;  /* metadata */
	bc_list_t       data;        /* contents of whichever file: what a scan of every mapping found */
	ext2_inode_priv_t *dfiles;   /* the files with contents that wait for the disk */
	uint32_t        batches;     /* write-backs begun; those that run, and who waits for one */
	ext2_batch_t   *running;
	wait_queue_t    batch_wait;
	bc_ent_t       *shared_head;   /* pages a shared writable mapping may be storing into */
	uint64_t        bc_pages, bc_max, bc_dirty, bc_meta;
	/* What every change of a file needs, held so that nobody looks it up in the
	 * cache each time (fs->lock): the group descriptor blocks, each from its first
	 * use on, and the block bitmap used last, of group bm_group. */
	bc_ent_t      **gd;
	bc_ent_t       *bm;
	uint32_t        bm_group;
	ext2_inode_priv_t *ichanged;   /* the inodes the next commit takes along */
	ext2_pend_t    *pend;
	uint32_t        last_orphan;
	uint32_t        free_ops;   /* blocks freed: every so many, a chance to yield */
	int             err;         /* first write error, reported by the next sync */
	int             rdonly;
	int             unchecked;   /* not cleanly unmounted and without a log: only e2fsck makes it clean */
	int             frozen;      /* marked clean: nothing more may reach the disk (flush_lock and cache_lock) */
	uint64_t        rest_blocks, rest_inodes;   /* the free counts on the disk when that began */
	int             resting;     /* marked clean until the next write (ext2_rest); set and cleared as frozen, with fs->lock too */
	int             aborted;     /* the log failed: disk stays at the last commit */
	/* jbd2 log; jmap is NULL without one */
	uint64_t       *jmap;        /* log block -> disk block */
	bc_ent_t      **jm;          /* the commit in progress */
	uint8_t        *jsb, *jbuf;
	uint32_t        jlen, jfirst, jhead, jseq;
	uint32_t        jtag;        /* bytes in a descriptor tag */
	uint32_t        jcsum;       /* 0, or 2/3: the log's checksum version */
	uint32_t        jseed;       /* crc32c of the log's uuid, the seed of every block checksum */
	int             j64;         /* tags carry the high half of the block number */
	uint64_t        jctime;      /* last commit time written or replayed, never goes back */
	uint8_t         juuid[16];
	/* Commits are numbered: the one that takes along what changes now (lock), and
	 * the last one that is on the disk. They wrap: compare with tid_after. */
	uint32_t        tid, tid_done;
	/* namespace, allocation and inode metadata */
	mutex_t         lock;
	mutex_t         flush_lock;
	mutex_t         scan_lock;  /* one shared_scan at a time */
	mutex_t         io_lock;    /* owns ra_buf */
	spinlock_t      vn_lock;    /* the vnodes lists; taken under vfs_lock as well */
	ext2_inode_priv_t *ihash[EXT2_IHASH_SIZE];
	ext2_inode_priv_t *ifree;
	ext2_inode_priv_t *idead;   /* freed inodes copies still point at; under vn_lock */
	struct ext2_dirhash *dh_lru;  /* directory hashes, most recently used first (fs->lock) */
	uint8_t        *ra_buf;     /* one multi-block transfer, NULL if unavailable */
	int             ra_order;
	uint8_t        *jrun;       /* the log's own multi-block transfer (jcommit, under fs->lock) */
	/* Who keeps it: the mount table entries that show it and the files open on
	 * it. When both are gone it is sealed (dead), and freed once no path walk
	 * can still be holding a pointer into it. Under ref_lock. */
	spinlock_t      ref_lock;
	uint32_t        sdev;     /* st_dev of the first mount; a second mount of the disk shares it */
	uint32_t        mounts, opens;
	int             dead;
	vfs_deferred_t  gone;
	struct ext2_fs *next;
} ext2_fs_t;

static inline uint8_t *ext2_alloc_page(void)
{
	void *p = buddy_alloc(0);
	return p ? (uint8_t *)PHYS_TO_VIRT((uint64_t)p) : NULL;
}

/* A cache page for a block, keyed by the file page it holds (its logical block
 * number; mmap maps it there, pmm_alloc_colour), or BC_ANY for metadata. */
#define BC_ANY (~0ULL)
static inline uint8_t *ext2_alloc_page_key(uint64_t key)
{
	if (key == BC_ANY) return ext2_alloc_page();
	void *p = pmm_alloc_colour(key);
	return p ? (uint8_t *)PHYS_TO_VIRT((uint64_t)p) : NULL;
}

static inline void ext2_free_page(void *p)
{
	if (p) buddy_free(VIRT_TO_PHYS((uint64_t)p), 0);
}

/* ── block cache ───────────────────────────────────────────────
 * Every read, file fault and name look-up of every CPU finds its blocks here, so
 * finding one takes only a lock picked by the block's number, one of BC_LOCKS.
 * Neighbours share it: a run of blocks is found in one go.
 *
 * A pin is taken under the block's lock, or by who has one already. An entry
 * enters and leaves the cache with cache_lock and the block's lock held, in that
 * order; so either of them keeps a hash chain still, and eviction that sees the
 * cache's own pin alone under the block's lock has the entry to itself.
 * cache_lock keeps the rest: the eviction list, the dirty lists, the counts.
 *
 * A look-up does not move the entry in the eviction list, it only marks it used:
 * eviction gives a used entry a second turn. */

static inline uint32_t bc_group(const ext2_fs_t *fs, uint64_t blkno)
{
	return ((uint32_t)(blkno >> BC_RUN_BITS) * 0x9E3779B1u) >> (32 - (fs->hash_bits - BC_RUN_BITS));
}

static inline uint32_t bc_slot(const ext2_fs_t *fs, uint64_t blkno)
{
	return bc_group(fs, blkno) << BC_RUN_BITS | (uint32_t)(blkno & (BC_RUN - 1));
}

static inline spinlock_t *bc_lock(const ext2_fs_t *fs, uint64_t blkno)
{
	return &fs->hlocks[bc_group(fs, blkno) % BC_LOCKS].l;
}

/* The block's lock or cache_lock held. */
static bc_ent_t *bc_find(ext2_fs_t *fs, uint64_t blkno)
{
	for (bc_ent_t *e = fs->hash[bc_slot(fs, blkno)]; e; e = e->hnext)
		if (e->blkno == blkno) return e;
	return NULL;
}

/* One pin more. The mark is written only when it changes: the entries of a hot
 * directory are read by every CPU. */
static inline void bc_hold(bc_ent_t *e)
{
	atomic_fetch_add32(&e->pins, 1);
	if (!e->used) e->used = 1;
}

/* The entry for blkno, pinned, or NULL when it is not in the cache. */
static bc_ent_t *bc_pin(ext2_fs_t *fs, uint64_t blkno)
{
	spinlock_t *l = bc_lock(fs, blkno);
	uint64_t f = spin_lock_irq(l);
	bc_ent_t *e = bc_find(fs, blkno);
	if (e) bc_hold(e);
	spin_unlock_irq(l, f);
	return e;
}

/* The blocks from blkno on that are in the cache and filled, pinned, up to n
 * and to the first that is not: how many. */
static uint32_t bc_pin_run(ext2_fs_t *fs, uint64_t blkno, uint32_t n, bc_ent_t **run)
{
	uint32_t got = 0;
	for (int more = 1; more && got < n; ) {
		spinlock_t *l = bc_lock(fs, blkno + got);
		uint64_t f = spin_lock_irq(l);
		do {
			bc_ent_t *e = bc_find(fs, blkno + got);
			more = e && e->valid && !e->failed;
			if (more) { bc_hold(e); run[got++] = e; }
		} while (more && got < n && ((blkno + got) & (BC_RUN - 1)));
		spin_unlock_irq(l, f);
	}
	return got;
}

static void lru_unlink(ext2_fs_t *fs, bc_ent_t *e)
{
	if (e->lprev) e->lprev->lnext = e->lnext; else fs->lru_head = e->lnext;
	if (e->lnext) e->lnext->lprev = e->lprev; else fs->lru_tail = e->lprev;
	e->lprev = e->lnext = NULL;
	bc_cglru_t *c = e->cglru;
	if (!c) return;
	if (e->cprev) e->cprev->cnext = e->cnext; else c->head = e->cnext;
	if (e->cnext) e->cnext->cprev = e->cprev; else c->tail = e->cprev;
	e->cprev = e->cnext = NULL;
}

static void lru_front(ext2_fs_t *fs, bc_ent_t *e)
{
	e->lnext = fs->lru_head;
	if (fs->lru_head) fs->lru_head->lprev = e; else fs->lru_tail = e;
	fs->lru_head = e;
	bc_cglru_t *c = e->cglru;
	if (!c) return;
	e->cnext = c->head;
	if (c->head) c->head->cprev = e; else c->tail = e;
	c->head = e;
}

static bc_cglru_t **cglru_slot(ext2_fs_t *fs, const void *cg)
{
	uint64_t h = (uint64_t)cg;
	return &fs->cglru[(h >> 6 ^ h >> 12) % BC_CGLRU_SIZE];
}

static bc_cglru_t *cglru_find(ext2_fs_t *fs, const void *cg)
{
	bc_cglru_t *c = *cglru_slot(fs, cg);
	while (c && c->cg != cg) c = c->next;
	return c;
}

/* e leaves the lists for good, and with the last of its cgroup's blocks the
 * cgroup's list goes. cache_lock held, or the filesystem out of use. */
static void lru_drop(ext2_fs_t *fs, bc_ent_t *e)
{
	bc_cglru_t *c = e->cglru;
	lru_unlink(fs, e);
	e->cglru = NULL;
	if (!c || c->head) return;
	bc_cglru_t **pp = cglru_slot(fs, c->cg);
	while (*pp != c) pp = &(*pp)->next;
	*pp = c->next;
	kfree(c);
}

/* cache_lock and the block's lock held */
static void bc_unhash(ext2_fs_t *fs, bc_ent_t *e)
{
	bc_ent_t **pp = &fs->hash[bc_slot(fs, e->blkno)];
	while (*pp != e) pp = &(*pp)->hnext;
	*pp = e->hnext;
	lru_drop(fs, e);
	fs->bc_pages--;
}

static int bc_page_mapped(const bc_ent_t *e)
{
	page_t *pg = paddr_to_page(VIRT_TO_PHYS((uint64_t)e->buf));
	return pg && pg->refcount > 1;
}

/* An entry nobody but the cache holds and no process maps leaves the cache and
 * is the caller's to release: 1. cache_lock held. */
static int bc_take(ext2_fs_t *fs, bc_ent_t *e)
{
	spinlock_t *l = bc_lock(fs, e->blkno);
	uint64_t f = spin_lock_irq(l);
	int idle = e->pins == 1 && e->valid && !bc_page_mapped(e);
	if (idle) bc_unhash(fs, e);
	spin_unlock_irq(l, f);
	return idle;
}

/* Drops the cache's reference: a page still mapped lives on with its mappers. */
static void bc_release(bc_ent_t *e)
{
	cgroup_cache_uncharge(e->cg, PAGE_SIZE);
	pmm_free((void *)VIRT_TO_PHYS((uint64_t)e->buf));
	kfree(e);
}

/* From tail towards the front of the whole list, or of its cgroup's with own:
 * takes up to want blocks nobody uses, looking at limit at most. cache_lock held. */
static uint64_t bc_walk(ext2_fs_t *fs, bc_ent_t *tail, int own, uint64_t want, uint64_t limit, int spare, bc_ent_t **gone)
{
	uint64_t scan = 0, got = 0;
	for (bc_ent_t *e = tail, *prev; e && got < want && scan < limit; e = prev) {
		prev = own ? e->cprev : e->lprev;
		scan++;
		if (e->pins > 1 || !e->valid) continue;
		if ((spare && e->used) || bc_page_mapped(e)) {
			e->used = 0;
			lru_unlink(fs, e);
			lru_front(fs, e);
			continue;
		}
		if (!bc_take(fs, e)) continue;
		e->hnext = *gone;
		*gone = e;
		got++;
	}
	return got;
}

/* try: only if cache_lock is free (direct reclaim, whose caller may hold it).
 * cg: only blocks charged to that cgroup or below it (its memory.high or
 * memory.max); NULL: any. */
static uint64_t bc_evict_how(ext2_fs_t *fs, uint64_t want, int try, void *cg)
{
	bc_ent_t *gone = NULL;
	uint64_t got = 0;
	uint64_t f;
	if (try) { if (!spin_trylock_irq(&fs->cache_lock, &f)) return 0; }
	else f = spin_lock_irq(&fs->cache_lock);
	/* A mapped or used block goes to the front and the walk goes on, so it comes
	 * round again: the walk ends at want * 64 entries, and at most at one pass
	 * over the cache, or a want of everything (drop_caches) would go round the
	 * mapped blocks forever with interrupts off. When all it met were used, a
	 * second walk takes them: an allocation waits for this. */
	uint64_t limit = want > (uint64_t)-1 / 64 ? (uint64_t)-1 : want * 64;
	if (limit > fs->bc_pages + 1) limit = fs->bc_pages + 1;
	for (int spare = want < fs->bc_pages; spare >= 0 && !got; spare--) {
		if (!cg) { got = bc_walk(fs, fs->lru_tail, 0, want, limit, spare, &gone); continue; }
		for (int i = 0; i < BC_CGLRU_SIZE && got < want; i++)
			for (bc_cglru_t *c = fs->cglru[i], *next; c && got < want; c = next) {
				next = c->next;   /* c goes with its last block */
				if (cgroup_is_in_subtree(c->cg, cg)) got += bc_walk(fs, c->tail, 1, want - got, limit, spare, &gone);
			}
	}
	spin_unlock_irq(&fs->cache_lock, f);
	while (gone) {
		bc_ent_t *e = gone;
		gone = e->hnext;
		bc_release(e);
	}
	return got;
}

static uint64_t bc_evict(ext2_fs_t *fs, uint64_t want) { return bc_evict_how(fs, want, 0, NULL); }

/* The entry for blkno, pinned, or NULL with no memory. *fresh: the caller must
 * fill it and set valid. */
static bc_ent_t *bc_lookup(ext2_fs_t *fs, uint64_t blkno, int *fresh, uint64_t key)
{
	*fresh = 0;
	bc_ent_t *e = bc_pin(fs, blkno);
	if (e) return e;

	uint8_t *pg = ext2_alloc_page_key(key);
	if (!pg) {
		bc_evict(fs, 256);
		pg = ext2_alloc_page_key(key);
		if (!pg) return NULL;
	}
	bc_ent_t *n = kmalloc(sizeof(*n));
	if (!n) { ext2_free_page(pg); return NULL; }
	memset(n, 0, sizeof(*n));
	n->blkno = blkno;
	n->buf   = pg;
	n->pins  = 2;   /* the cache's and the caller's */
	n->cg    = cgroup_cache_charge(PAGE_SIZE);   /* whoever brings a block in pays for it */

	bc_cglru_t *list = NULL;
	uint64_t f = spin_lock_irq(&fs->cache_lock);
	if (n->cg && !cglru_find(fs, n->cg)) {   /* the first block of its cgroup */
		spin_unlock_irq(&fs->cache_lock, f);
		list = kmalloc(sizeof(*list));
		if (!list) { bc_release(n); return NULL; }
		memset(list, 0, sizeof(*list));
		list->cg = n->cg;
		f = spin_lock_irq(&fs->cache_lock);
	}
	spinlock_t *l = bc_lock(fs, blkno);
	uint64_t lf = spin_lock_irq(l);
	int over = 0;
	e = bc_find(fs, blkno);
	if (e) bc_hold(e);
	else {
		if (n->cg && !(n->cglru = cglru_find(fs, n->cg))) {
			bc_cglru_t **c = cglru_slot(fs, n->cg);
			list->next = *c;
			n->cglru = *c = list;
			list = NULL;
		}
		bc_ent_t **slot = &fs->hash[bc_slot(fs, blkno)];
		n->hnext = *slot;
		*slot = n;
		lru_front(fs, n);
		over = ++fs->bc_pages > fs->bc_max;
	}
	spin_unlock_irq(l, lf);
	spin_unlock_irq(&fs->cache_lock, f);
	if (list) kfree(list);
	if (e) { bc_release(n); return e; }   /* another CPU was faster */
	if (over) bc_evict(fs, 64);
	/* past its cgroup's memory.max, or well past memory.high: the cgroup's
	 * own clean blocks make the room, as Linux reclaims a memcg at a charge */
	long pages;
	void *cg = n->cg ? cgroup_cache_over(n->cg, &pages) : NULL;
	if (cg) ext2_shrink_cg(cg, (uint64_t)pages, 1);
	*fresh = 1;
	return n;
}

static void bput(ext2_fs_t *fs, bc_ent_t *e)
{
	(void)fs;
	if (!atomic_sub_fetch32(&e->pins, 1)) bc_release(e);
}

/* Take the entry out of the cache. Holders keep what they pinned; the cache's
 * own pin is the caller's to put once cache_lock is free. cache_lock held. */
static void bc_drop(ext2_fs_t *fs, bc_ent_t *e)
{
	spinlock_t *l = bc_lock(fs, e->blkno);
	uint64_t f = spin_lock_irq(l);
	bc_unhash(fs, e);
	spin_unlock_irq(l, f);
	if (e->dirty) task_io_cancelled(fs->block_size);
	e->dead  = 1;
	e->dirty = 0;
}

static void bc_forget(ext2_fs_t *fs, uint64_t blkno)
{
	uint64_t f = spin_lock_irq(&fs->cache_lock);
	bc_ent_t *e = bc_find(fs, blkno);
	if (e) bc_drop(fs, e);
	spin_unlock_irq(&fs->cache_lock, f);
	if (e) bput(fs, e);
}

static bc_ent_t *bc_ready(ext2_fs_t *fs, bc_ent_t *e)
{
	while (!e->valid) yield();
	if (e->failed) { bput(fs, e); return NULL; }
	return e;
}

static bc_ent_t *bc_finish(ext2_fs_t *fs, bc_ent_t *e, int err)
{
	if (err) {
		uint64_t f = spin_lock_irq(&fs->cache_lock);
		int in = !e->dead;   /* or it was forgotten while it was read */
		e->failed = 1;
		if (in) bc_drop(fs, e);
		spin_unlock_irq(&fs->cache_lock, f);
		if (in) bput(fs, e);
	}
	__atomic_store_n(&e->valid, 1, __ATOMIC_RELEASE);
	if (err) { bput(fs, e); return NULL; }
	return e;
}

static bc_ent_t *bget_key(ext2_fs_t *fs, uint64_t blkno, uint64_t key)
{
	int fresh;
	if (blkno >= fs->total_blocks) return NULL;
	bc_ent_t *e = bc_lookup(fs, blkno, &fresh, key);
	if (!e) return NULL;
	if (!fresh) return bc_ready(fs, e);
	return bc_finish(fs, e, block_read(fs->bdev, blkno * fs->sectors_per_block, e->buf,
	                                   fs->sectors_per_block));
}

static bc_ent_t *bget(ext2_fs_t *fs, uint64_t blkno) { return bget_key(fs, blkno, BC_ANY); }

/* For a caller about to replace the whole block: nothing is read. */
static bc_ent_t *bnew_key(ext2_fs_t *fs, uint64_t blkno, uint64_t key)
{
	int fresh;
	if (blkno >= fs->total_blocks) return NULL;
	bc_ent_t *e = bc_lookup(fs, blkno, &fresh, key);
	if (!e) return NULL;
	if (!fresh) return bc_ready(fs, e);
	memset(e->buf, 0, PAGE_SIZE);
	return bc_finish(fs, e, 0);
}

static bc_ent_t *bnew(ext2_fs_t *fs, uint64_t blkno) { return bnew_key(fs, blkno, BC_ANY); }

/* a comes after b, of commits or write-backs, whose numbers wrap */
static inline int tid_after(uint32_t a, uint32_t b) { return (int32_t)(a - b) > 0; }

static void bc_list_add(bc_list_t *l, bc_ent_t *e)
{
	e->dnext = l->head;
	if (!l->head) l->tail = e;
	l->head = e;
	l->n++;
}

/* what is in from goes to the front of to, and from is empty */
static void bc_list_join(bc_list_t *to, bc_list_t *from)
{
	if (!from->head) return;
	from->tail->dnext = to->head;
	if (!to->head) to->tail = from->tail;
	to->head = from->head;
	to->n += from->n;
	*from = (bc_list_t){ 0 };
}

/* e changed: file contents wait with their file p, when the caller knows it, and
 * metadata for the next commit. cache_lock held. */
static void bdirty_locked(ext2_fs_t *fs, ext2_inode_priv_t *p, bc_ent_t *e)
{
	if (e->dead) return;
	if (!e->dirty) task_io_dirtied(fs->block_size);
	e->dirty = 1;
	if (e->ondirty) return;
	e->ondirty = 1;
	atomic_fetch_add32(&e->pins, 1);
	if (e->data) {
		if (p && !p->dirty.head) {
			if ((p->wnext = fs->dfiles)) p->wnext->wprev = &p->wnext;
			p->wprev = &fs->dfiles;
			fs->dfiles = p;
		}
		bc_list_add(p ? &p->dirty : &fs->data, e);
		fs->bc_dirty++;
	} else {
		e->dnext = fs->dirty_head;
		fs->dirty_head = e;
		fs->bc_meta++;
	}
}

static void bdirty(ext2_fs_t *fs, bc_ent_t *e)
{
	uint64_t f = spin_lock_irq(&fs->cache_lock);
	bdirty_locked(fs, NULL, e);
	spin_unlock_irq(&fs->cache_lock, f);
}

/* e, held, has new contents of the file p. fresh: and the next commit is the first to
 * name the block, so it waits for them. */
static void bdirty_file(ext2_fs_t *fs, ext2_inode_priv_t *p, bc_ent_t *e, int fresh)
{
	uint64_t f = spin_lock_irq(&fs->cache_lock);
	e->data = 1;
	bdirty_locked(fs, p, e);
	if (fresh) p->fresh = 1;
	spin_unlock_irq(&fs->cache_lock, f);
}

/* The next commit names what was written past the old end of p. */
static void file_ordered(ext2_fs_t *fs, ext2_inode_priv_t *p)
{
	uint64_t f = spin_lock_irq(&fs->cache_lock);
	if (p->dirty.head) p->fresh = 1;   /* else it is on its way, and the commit waits for that */
	spin_unlock_irq(&fs->cache_lock, f);
}

/* Of n blocks held, the first `changed` are dirty now (contents of the file p, or
 * metadata), and all are let go. */
static void bput_run(ext2_fs_t *fs, ext2_inode_priv_t *p, bc_ent_t **e, uint32_t n, uint32_t changed)
{
	if (changed) {
		uint64_t f = spin_lock_irq(&fs->cache_lock);
		for (uint32_t i = 0; i < changed && i < n; i++) bdirty_locked(fs, p, e[i]);
		spin_unlock_irq(&fs->cache_lock, f);
	}
	for (uint32_t i = 0; i < n; i++) bput(fs, e[i]);
}

static void bput_dirty(ext2_fs_t *fs, bc_ent_t *e) { bput_run(fs, NULL, &e, 1, 1); }

/* Metadata changed. One that waits for the next commit already needs nothing more:
 * a commit copies it under fs->lock, which the caller holds. */
static void mdirty(ext2_fs_t *fs, bc_ent_t *e)
{
	if (!__atomic_load_n(&e->dirty, __ATOMIC_RELAXED) || !__atomic_load_n(&e->ondirty, __ATOMIC_RELAXED))
		bdirty(fs, e);
}

/* mdirty for a block with a checksum: it is due from now on (csum_fill). */
static void bdirty_csum(ext2_fs_t *fs, bc_ent_t *e, uint8_t due, uint32_t of)
{
	if (fs->csum) {
		e->csum_due = due;
		e->csum_of  = of;
	}
	mdirty(fs, e);
}

static int read_block(ext2_fs_t *fs, uint64_t blkno, void *buf)
{
	if (blkno == 0) { memset(buf, 0, fs->block_size); return 0; }
	bc_ent_t *e = bget(fs, blkno);
	if (!e) return -1;
	memcpy(buf, e->buf, fs->block_size);
	bput(fs, e);
	return 0;
}

static int write_block(ext2_fs_t *fs, uint64_t blkno, const void *buf)
{
	bc_ent_t *e = bnew(fs, blkno);
	if (!e) return -1;
	memcpy(e->buf, buf, fs->block_size);
	bput_dirty(fs, e);
	return 0;
}

static bc_ent_t *bc_sort(bc_ent_t *h)
{
	if (!h || !h->dnext) return h;
	bc_ent_t *slow = h, *fast = h->dnext;
	while (fast && fast->dnext) { slow = slow->dnext; fast = fast->dnext->dnext; }
	bc_ent_t *b = bc_sort(slow->dnext);
	slow->dnext = NULL;
	bc_ent_t *a = bc_sort(h), head, *t = &head;
	while (a && b) {
		if (a->blkno <= b->blkno) { t->dnext = a; a = a->dnext; }
		else                      { t->dnext = b; b = b->dnext; }
		t = t->dnext;
	}
	t->dnext = a ? a : b;
	return head.dnext;
}

static ext2_bgd_t *bgd_get(ext2_fs_t *fs, uint32_t group, bc_ent_t **ep);

/* The checksum block e is due, over what it holds now. Caller holds fs->lock,
 * under which metadata changes, until it has written the block or copied it. */
static void csum_fill(ext2_fs_t *fs, bc_ent_t *e)
{
	uint8_t *b = e->buf, *gd;
	uint32_t bs = fs->block_size, of = e->csum_of, seed = fs->csum_seed;
	bc_ent_t *ge;
	int bad = 0;
	switch (e->csum_due) {
	case CSUM_NONE:
		return;
	case CSUM_BBITMAP:
	case CSUM_IBITMAP:
		/* a block bitmap's covers clusters_per_group bits, an inode bitmap's
		 * inodes_per_group. The descriptor changed along with the bitmap, so it
		 * is in the same commit, and its own checksum comes last. */
		if (!(gd = (uint8_t *)bgd_get(fs, of, &ge))) return;
		if (e->csum_due == CSUM_BBITMAP)
			ext4_gd_block_bitmap_csum_set(gd, fs->desc_size, ext4_bitmap_csum(seed, b, fs->blocks_per_group / 8));
		else
			ext4_gd_inode_bitmap_csum_set(gd, fs->desc_size, ext4_bitmap_csum(seed, b, fs->inodes_per_group / 8));
		ext4_gd_csum_set(seed, of, gd, fs->desc_size);
		mdirty(fs, ge);
		break;
	case CSUM_INODES:   /* over the whole on-disk inode, the in-inode xattr space included */
		for (; e->csum_inos; e->csum_inos &= e->csum_inos - 1) {
			uint32_t i = (uint32_t)__builtin_ctz(e->csum_inos);
			ext4_inode_csum_set(seed, of + i, b + i * fs->inode_size, fs->inode_size);
		}
		break;
	case CSUM_EXTENT: ext4_extent_block_csum_set(of, b, bs); break;
	case CSUM_DIR:    bad = ext4_dirblock_csum_set(of, b, bs); break;
	case CSUM_DX:     bad = ext4_dx_csum_set(of, b, bs); break;
	case CSUM_XATTR:  ext4_xattr_block_csum_set(seed, e->blkno, b, bs); break;
	}
	if (bad) kprintf(KERN_WARN "ext2: directory block %lu has no checksum %s, run e2fsck\n",
	                 (unsigned long)e->blkno, e->csum_due == CSUM_DX ? "in its index" : "tail");
	e->csum_due = CSUM_NONE;
}

/* meta: metadata going to its place without a log and without fs->lock. What
 * changes meanwhile is due a checksum again, so the run is copied under the lock
 * with its checksums. */
static void flush_run(ext2_fs_t *fs, bc_ent_t **run, uint32_t n, int meta)
{
	uint64_t lba = run[0]->blkno * fs->sectors_per_block;
	int r;
	if (meta) {
		mutex_lock(&fs->lock);
		for (uint32_t i = 0; i < n; i++) csum_fill(fs, run[i]);
	}
	if (n == 1 && !(meta && fs->ra_buf)) {
		r = block_write(fs->bdev, lba, run[0]->buf, fs->sectors_per_block);
		if (meta) mutex_unlock(&fs->lock);
	} else {
		mutex_lock(&fs->io_lock);
		for (uint32_t i = 0; i < n; i++)
			memcpy(fs->ra_buf + (size_t)i * fs->block_size, run[i]->buf, fs->block_size);
		if (meta) mutex_unlock(&fs->lock);
		r = block_write(fs->bdev, lba, fs->ra_buf, (uint64_t)n * fs->sectors_per_block);
		mutex_unlock(&fs->io_lock);
	}
	if (r) {
		kprintf(KERN_ERR "ext2: write error at block %lu, %u blocks lost\n",
		        (unsigned long)run[0]->blkno, n);
		if (!fs->err) fs->err = -5;
	}
	uint64_t f = spin_lock_irq(&fs->cache_lock);
	for (uint32_t i = 0; i < n; i++) run[i]->writing = 0;
	spin_unlock_irq(&fs->cache_lock, f);
	bput_run(fs, NULL, run, n, 0);
}

/* s_state */
#define EXT2_VALID_FS         1
#define EXT2_ERROR_FS         2

static void sb_counts(const ext2_super_t *sb, uint64_t *blocks, uint64_t *inodes)
{
	*blocks = sb->s_free_blocks_count_lo;
	if (sb->s_feature_incompat & 0x80) *blocks |= (uint64_t)sb->s_free_blocks_count_hi << 32;
	*inodes = sb->s_free_inodes_count;
}

static void sb_counts_set(const ext2_fs_t *fs, ext2_super_t *sb)
{
	sb->s_free_blocks_count_lo = (uint32_t)fs->free_blocks;
	if (sb->s_feature_incompat & 0x80) sb->s_free_blocks_count_hi = (uint32_t)(fs->free_blocks >> 32);
	sb->s_free_inodes_count = (uint32_t)fs->free_inodes;
}

static void sb_store(ext2_fs_t *fs)
{
	if (!fs->sb_dirty) return;
	fs->sb_dirty = 0;
	uint32_t off = fs->block_size == 1024 ? 0 : 1024;
	bc_ent_t *e = bget(fs, fs->block_size == 1024 ? 1 : 0);
	if (!e) return;
	ext2_super_t *sb = (ext2_super_t *)(e->buf + off);
	sb_counts_set(fs, sb);
	sb->s_last_orphan = fs->last_orphan;
	if (fs->sb_error) sb->s_state |= EXT2_ERROR_FS;
	if (fs->ext_attr) sb->s_feature_compat |= EXT4_COMPAT_EXT_ATTR;
	if (fs->csum) ext4_sb_csum_set((uint8_t *)sb);
	bput_dirty(fs, e);
}

/* A dirty list without the blocks freed since they were put on it. */
static bc_ent_t *bc_live(ext2_fs_t *fs, bc_ent_t *l)
{
	bc_ent_t *live = NULL, **t = &live, *gone[32];
	uint32_t n = 0;
	while (l) {
		bc_ent_t *e = l;
		l = e->dnext;
		if (e->dead) {
			gone[n++] = e;
			if (n == 32) { bput_run(fs, NULL, gone, n, 0); n = 0; }
			continue;
		}
		*t = e;
		t = &e->dnext;
	}
	*t = NULL;
	if (n) bput_run(fs, NULL, gone, n, 0);
	return live;
}

/* Write a list in disk order and in as few commands as possible. A block
 * redirtied meanwhile goes round again, as that write may have missed it: maybe by
 * another list, which then waits until this one has written it. */
static void flush_list(ext2_fs_t *fs, bc_ent_t *l, int meta)
{
	bc_ent_t *run[EXT2_RA_MAX > 1 ? EXT2_RA_MAX : 1];
	uint32_t rmax = EXT2_RA_MAX > 1 && fs->ra_buf ? EXT2_RA_MAX : 1;
	l = bc_sort(bc_live(fs, l));
	while (l) {
		uint32_t n = 0, gone = 0;
		uint64_t f = spin_lock_irq(&fs->cache_lock);
		do {
			bc_ent_t *e = l;
			if (e->writing || (n && run[0]->blkno + n != e->blkno)) break;
			l = e->dnext;
			e->ondirty = 0;
			e->dirty = 0;
			if (e->dead) gone = 1;
			else e->writing = 1;
			run[n++] = e;
		} while (l && n < rmax && !gone);
		spin_unlock_irq(&fs->cache_lock, f);
		if (!n) yield();
		if (gone) bput(fs, run[--n]);   /* freed since it was put on the list */
		if (n) flush_run(fs, run, n, meta);
	}
}

/* ── pages mapped MAP_SHARED and writable ─────────────────────────
 * A store through a mapping tells nobody, so each write-back must find out which
 * of these pages changed. They used to count as dirty for as long as they were
 * mapped: a desktop's 108 MB of mapped databases and caches went to the disk
 * every 5 s and again at every fsync, 2.7 TB a day on an idle laptop. Linux
 * write-protects a page it has cleaned and takes a fault, and interrupts the
 * other CPUs, at the next store. Here the page's 64-bit sum is compared with that
 * of what was last written: no fault, no interrupt, a few hundred ns a page.
 * The sum is taken before the write, so a store that lands in between differs
 * from it and goes out with the next one. */

#define SUM_P1 0x9E3779B185EBCA87ULL
#define SUM_P2 0xC2B2AE3D27D4EB4FULL
static inline uint64_t sum_rotl(uint64_t v, int r) { return v << r | v >> (64 - r); }
static inline uint64_t sum_round(uint64_t a, uint64_t w) { return sum_rotl(a + w * SUM_P2, 31) * SUM_P1; }

static uint64_t page_sum(const void *page)   /* the xxHash64 rounds, four lanes */
{
	const uint64_t *w = page;
	uint64_t a = SUM_P1 + SUM_P2, b = SUM_P2, c = 0, d = -SUM_P1;
	for (unsigned i = 0; i < PAGE_SIZE / 8; i += 4) {
		a = sum_round(a, w[i]);     b = sum_round(b, w[i + 1]);
		c = sum_round(c, w[i + 2]); d = sum_round(d, w[i + 3]);
	}
	uint64_t h = sum_rotl(a, 1) + sum_rotl(b, 7) + sum_rotl(c, 12) + sum_rotl(d, 18);
	h = (h ^ sum_round(0, a)) * SUM_P1; h = (h ^ sum_round(0, b)) * SUM_P1;
	h = (h ^ sum_round(0, c)) * SUM_P1; h = (h ^ sum_round(0, d)) * SUM_P1;
	h ^= h >> 33; h *= SUM_P2; h ^= h >> 29;
	return h;
}

/* the page of e is handed to a shared writable mapping (which holds it already) */
static void shared_add(ext2_fs_t *fs, bc_ent_t *e, uint32_t ino)
{
	uint64_t f = spin_lock_irq(&fs->cache_lock);
	if (!e->shared && !e->dead) {
		e->shared = 1;
		e->summed = 0;
		e->sino   = ino;
		atomic_fetch_add32(&e->pins, 1);
		e->snext = fs->shared_head;
		fs->shared_head = e;
	}
	spin_unlock_irq(&fs->cache_lock, f);
}

/* Queue the mapped pages that changed, those of the file p or (NULL) of every file.
 * One whose last mapping is gone is looked at once more and leaves the list. */
static void shared_scan(ext2_fs_t *fs, ext2_inode_priv_t *p)
{
	uint32_t ino = p ? p->ino : 0;
	mutex_lock(&fs->scan_lock);
	uint64_t f = spin_lock_irq(&fs->cache_lock);
	bc_ent_t *l = fs->shared_head, *keep = NULL, **tail = &keep;
	fs->shared_head = NULL;
	spin_unlock_irq(&fs->cache_lock, f);
	while (l) {
		bc_ent_t *e = l;
		l = e->snext;
		if (ino && e->sino != ino && !e->dead) { *tail = e; tail = &e->snext; continue; }
		f = spin_lock_irq(&fs->cache_lock);   /* against shared_add: held first, then the flag */
		int mapped = !e->dead && bc_page_mapped(e);
		if (!mapped) e->shared = 0;
		spin_unlock_irq(&fs->cache_lock, f);
		if (!e->dead) {
			uint64_t sum = page_sum(e->buf);
			if (!e->summed || sum != e->sum) {
				e->sum = sum;
				e->summed = 1;
				if (p) bdirty_file(fs, p, e, 0);
				else bdirty(fs, e);
			}
		}
		if (mapped) { *tail = e; tail = &e->snext; }
		else bput(fs, e);
	}
	f = spin_lock_irq(&fs->cache_lock);
	*tail = fs->shared_head;
	fs->shared_head = keep;
	spin_unlock_irq(&fs->cache_lock, f);
	mutex_unlock(&fs->scan_lock);
}

/* ── write-back of file contents ── */

/* The contents of p that wait go to l, for the write-back id. cache_lock held. */
static void file_take(ext2_inode_priv_t *p, bc_list_t *l, uint32_t id)
{
	if (!p->dirty.head) return;
	bc_list_join(l, &p->dirty);
	if ((*p->wprev = p->wnext)) p->wnext->wprev = p->wprev;
	p->fresh = p->asked = 0;
	p->batch = id;
}

/* p goes: its blocks are nobody's any more, and what is left of its list goes by
 * with the next write-back. */
static void file_drop(ext2_fs_t *fs, ext2_inode_priv_t *p)
{
	uint64_t f = spin_lock_irq(&fs->cache_lock);
	file_take(p, &fs->data, 0);
	spin_unlock_irq(&fs->cache_lock, f);
}

/* Until every write-back up to id has ended. */
static void batches_wait(ext2_fs_t *fs, uint32_t id)
{
	for (;;) {
		uint64_t f = spin_lock_irq(&fs->cache_lock);
		ext2_batch_t *b = fs->running;
		while (b && tid_after(b->id, id)) b = b->next;
		if (!b) { spin_unlock_irq(&fs->cache_lock, f); return; }
		sleep_on_locked(&fs->batch_wait, &fs->cache_lock, f);
	}
}

/* Write contents that wait: those of the file p, or (NULL) of the files `which` says. */
enum { OUT_ALL, OUT_FRESH /* with blocks the next commit is the first to name */, OUT_ASKED };
static void ext2_rouse(ext2_fs_t *fs);
static void ext2_wake(ext2_fs_t *fs);
static void data_out(ext2_fs_t *fs, ext2_inode_priv_t *p, int which)
{
	ext2_batch_t b;
	bc_list_t l = { 0 };
	uint64_t f = spin_lock_irq(&fs->cache_lock);
	/* an fsync's or the flusher's, without a commit: the commit's locks first */
	while (fs->resting && !fs->frozen && !fs->aborted &&
	       (p ? p->dirty.head || (p->mapped && fs->data.head) : which == OUT_ASKED && fs->dfiles)) {
		spin_unlock_irq(&fs->cache_lock, f);
		ext2_wake(fs);
		f = spin_lock_irq(&fs->cache_lock);
	}
	b.id = fs->batches + 1;
	if (fs->frozen || fs->aborted) {   /* they stay in memory */
		spin_unlock_irq(&fs->cache_lock, f);
		return;
	}
	if (p) file_take(p, &l, b.id);
	else {
		for (ext2_inode_priv_t *q = fs->dfiles, *nx; q; q = nx) {
			nx = q->wnext;
			if (which == OUT_ALL || (which == OUT_FRESH ? q->fresh : q->asked)) file_take(q, &l, b.id);
		}
	}
	/* a scan of every mapping does not say whose the pages are: maybe p's */
	if (p ? p->mapped : which != OUT_ASKED) bc_list_join(&l, &fs->data);
	if (l.head) {
		fs->batches = b.id;
		fs->bc_dirty -= l.n;
		b.next = fs->running;
		fs->running = &b;
	}
	int resting = fs->resting;
	spin_unlock_irq(&fs->cache_lock, f);
	if (!l.head) return;
	if (resting) ext2_rouse(fs);   /* flush_all, with both locks */
	flush_list(fs, l.head, 0);
	f = spin_lock_irq(&fs->cache_lock);
	ext2_batch_t **pp = &fs->running;
	while (*pp != &b) pp = &(*pp)->next;
	*pp = b.next;
	spin_unlock_irq(&fs->cache_lock, f);
	wq_wake(&fs->batch_wait);
}

/* ── journal ─────────────────────────────────────────────────── */

static int blk_meta(ext2_fs_t *fs, const ext2_bgd_t *b, uint64_t blk);
static uint32_t bgd_free_blocks(ext2_fs_t *fs, const ext2_bgd_t *b);
static void bgd_set_free_blocks(ext2_fs_t *fs, ext2_bgd_t *b, uint32_t n);
static void ino_store(ext2_fs_t *fs, ext2_inode_priv_t *p);
static bc_ent_t *bbitmap_get(ext2_fs_t *fs, uint32_t g, ext2_bgd_t *bgd, bc_ent_t *be);
static void bbitmap_dirty(ext2_fs_t *fs, uint32_t g, bc_ent_t *be, bc_ent_t *me);

/* The jbd2 on-disk format, big-endian, so e2fsck and Linux can replay what we
 * commit. One commit at a time: its metadata is in place and durable before the
 * next begins, so nothing older than the last commit is ever replayed and it needs
 * no revoke records. A log Linux left has them, and they are honoured (jrev_t). */
#define JBD_MAGIC        0xC03B3998u
#define JBD_DESCRIPTOR   1
#define JBD_COMMIT       2
#define JBD_SB_V1        3
#define JBD_SB_V2        4
#define JBD_REVOKE       5
#define JBD_FLAG_ESCAPE  1
#define JBD_FLAG_SAME    2
#define JBD_FLAG_LAST    8
#define JBD_IN_REVOKE    1
#define JBD_IN_64BIT     2
#define JBD_IN_CSUM_V2   8
#define JBD_IN_CSUM_V3   0x10
#define JBD_CRC32C       4
#define JSB_CSUM_TYPE    0x50
#define JSB_CSUM         0xFC
#define JSB_CSUM_LEN     1024   /* sizeof(journal_superblock_t), not the block */
#define JC_CSUM          16     /* commit block: h_chksum[0] */
#define JC_SEC           48     /* h_commit_sec, then h_commit_nsec */
#define JSB_SEQUENCE     0x18
#define JSB_START        0x1C

#define EXT2_FEAT_HAS_JOURNAL 0x4
#define EXT2_IN_RECOVER       0x4

static inline uint32_t be32(const void *p)
{
	const uint8_t *b = p;
	return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
}

static inline void put_be32(void *p, uint32_t v)
{
	uint8_t *b = p;
	b[0] = (uint8_t)(v >> 24); b[1] = (uint8_t)(v >> 16); b[2] = (uint8_t)(v >> 8); b[3] = (uint8_t)v;
}

static int jwrite(ext2_fs_t *fs, uint32_t pos, const void *buf)
{
	return block_write(fs->bdev, fs->jmap[pos] * fs->sectors_per_block, buf, fs->sectors_per_block);
}

static int jread(ext2_fs_t *fs, uint32_t pos, void *buf)
{
	return block_read(fs->bdev, fs->jmap[pos] * fs->sectors_per_block, buf, fs->sectors_per_block);
}

/* jbd2 checksums are crc32c_le with no inversion, as Linux's jbd2_chksum. */
static uint32_t jsb_csum(const uint8_t *j)
{
	static const uint8_t zero[4];
	uint32_t c = crc32c_update(~0u, j, JSB_CSUM);
	c = crc32c_update(c, zero, 4);
	return crc32c_update(c, j + JSB_CSUM + 4, JSB_CSUM_LEN - JSB_CSUM - 4);
}

/* A block of the log checksummed over all of it with the 4 bytes at off read as
 * zero: the tail of a descriptor or revoke block, h_chksum[0] of a commit. */
static uint32_t jblk_csum(const ext2_fs_t *fs, const uint8_t *b, uint32_t off)
{
	static const uint8_t zero[4];
	uint32_t c = crc32c_update(fs->jseed, b, off);
	c = crc32c_update(c, zero, 4);
	return crc32c_update(c, b + off + 4, fs->block_size - off - 4);
}

static void jblk_csum_set(const ext2_fs_t *fs, uint8_t *b, uint32_t off)
{
	put_be32(b + off, jblk_csum(fs, b, off));
}

static int jblk_csum_ok(const ext2_fs_t *fs, const uint8_t *b, uint32_t off)
{
	return be32(b + off) == jblk_csum(fs, b, off);
}

/* A data block's tag checksum: the sequence, then the block as it lies in the
 * log (an escaped block has its magic zeroed there). */
static uint32_t jtag_csum(const ext2_fs_t *fs, uint32_t seq, const uint8_t *data, int escaped)
{
	static const uint8_t zero[4];
	uint8_t sq[4];
	put_be32(sq, seq);
	uint32_t c = crc32c_update(fs->jseed, sq, 4);
	if (!escaped) return crc32c_update(c, data, fs->block_size);
	c = crc32c_update(c, zero, 4);
	return crc32c_update(c, data + 4, fs->block_size - 4);
}

/* The log's superblock: the block and the transaction a replay starts from, start 0
 * for none. After a commit that filled the log to its last block the next one goes
 * to the first: a start past the end is a damaged log to everyone's recovery. */
static int jsb_store(ext2_fs_t *fs, uint32_t start, uint32_t seq)
{
	if (start == fs->jlen) start = fs->jfirst;
	put_be32(fs->jsb + JSB_START, start);
	put_be32(fs->jsb + JSB_SEQUENCE, seq);
	if (fs->jcsum) put_be32(fs->jsb + JSB_CSUM, jsb_csum(fs->jsb));
	return jwrite(fs, 0, fs->jsb);
}

/* Tags a descriptor block holds: its first tag is followed by the log's uuid,
 * and v2/v3 keep the last 4 bytes for the block's checksum. */
static uint32_t jper(const ext2_fs_t *fs)
{
	return (fs->block_size - 12 - 16 - (fs->jcsum ? 4 : 0)) / fs->jtag;
}

/* m[0..n) reach the log, durably, as one transaction. Returns 0, 1 if they cannot
 * fit in the log at all, or -5. Caller holds fs->lock, so they are one consistent
 * state of the metadata. */
/* The log written in runs: blocks at consecutive log positions that are also
 * consecutive on disk go out in one command, as many as fs->jrun holds. One
 * command per 4 KB block made a commit of a few hundred blocks take seconds on
 * a USB stick (Nitro 29a), with fs->lock held and every open() waiting. */
typedef struct { ext2_fs_t *fs; uint32_t first, n; } jrun_t;

static int jrun_flush(jrun_t *r)
{
	ext2_fs_t *fs = r->fs;
	if (!r->n) return 0;
	int e = block_write(fs->bdev, fs->jmap[r->first] * fs->sectors_per_block, fs->jrun,
	                    (uint64_t)r->n * fs->sectors_per_block);
	r->n = 0;
	return e ? -EIO : 0;
}

static int jrun_put(jrun_t *r, uint32_t pos, const void *buf)
{
	ext2_fs_t *fs = r->fs;
	if (!fs->jrun || EXT2_RA_MAX < 2) return jwrite(fs, pos, buf) ? -EIO : 0;
	if (r->n && (r->n == EXT2_RA_MAX || pos != r->first + r->n ||
	             fs->jmap[pos] != fs->jmap[r->first + r->n - 1] + 1))
		if (jrun_flush(r)) return -EIO;
	if (!r->n) r->first = pos;
	memcpy(fs->jrun + (size_t)r->n * fs->block_size, buf, fs->block_size);
	r->n++;
	return 0;
}

/* Whether a commit of n blocks fits the log at all (jcommit's 1 otherwise). */
static int jfits(ext2_fs_t *fs, uint32_t n)
{
	uint32_t per = jper(fs);
	return (n + per - 1) / per + n + 1 <= fs->jlen - fs->jfirst;
}

/* copy: the blocks' contents, n of them in a row, when taken beforehand under
 * fs->lock; NULL to read the cache entries themselves. */
static int jcommit(ext2_fs_t *fs, bc_ent_t **m, uint32_t n, const uint8_t *copy)
{
	uint32_t bs = fs->block_size;
	uint32_t per = jper(fs);
	uint32_t need = (n + per - 1) / per + n + 1;
	if (!jfits(fs, n)) return 1;
	if (fs->jhead + need > fs->jlen) {
		/* the log restarts over old transactions: nothing may still point at them */
		if (jsb_store(fs, fs->jfirst, fs->jseq) || block_flush(fs->bdev)) return -EIO;
		fs->jhead = fs->jfirst;
	}
	uint32_t pos = fs->jhead, i = 0;
	jrun_t jr = { fs, 0, 0 };
	uint8_t *d = fs->jbuf;
	while (i < n) {
		uint32_t c = n - i < per ? n - i : per, off = 12;
		memset(d, 0, bs);
		put_be32(d, JBD_MAGIC);
		put_be32(d + 4, JBD_DESCRIPTOR);
		put_be32(d + 8, fs->jseq);
		for (uint32_t k = 0; k < c; k++) {
			bc_ent_t *e = m[i + k];
			const uint8_t *eb = copy ? copy + (size_t)(i + k) * bs : e->buf;
			uint32_t fl = (k ? JBD_FLAG_SAME : 0) | (k == c - 1 ? JBD_FLAG_LAST : 0);
			int esc = be32(eb) == JBD_MAGIC;
			if (esc) fl |= JBD_FLAG_ESCAPE;
			put_be32(d + off, (uint32_t)e->blkno);
			d[off + 6] = (uint8_t)(fl >> 8);
			d[off + 7] = (uint8_t)fl;
			if (fs->j64) put_be32(d + off + 8, (uint32_t)(e->blkno >> 32));
			if (fs->jcsum == 3) {
				put_be32(d + off + 12, jtag_csum(fs, fs->jseq, eb, esc));
			} else if (fs->jcsum == 2) {   /* v2 keeps the low 16 bits */
				uint32_t c = jtag_csum(fs, fs->jseq, eb, esc);
				d[off + 4] = (uint8_t)(c >> 8);
				d[off + 5] = (uint8_t)c;
			}
			off += fs->jtag;
			if (!k) { memcpy(d + off, fs->juuid, 16); off += 16; }
		}
		if (fs->jcsum) jblk_csum_set(fs, d, bs - 4);
		if (jrun_put(&jr, pos++, d)) return -EIO;
		for (uint32_t k = 0; k < c; k++, i++) {
			const uint8_t *eb = copy ? copy + (size_t)i * bs : m[i]->buf;
			if (be32(eb) == JBD_MAGIC) {
				memcpy(d, eb, bs);
				memset(d, 0, 4);
				if (jrun_put(&jr, pos++, d)) return -EIO;
			} else if (jrun_put(&jr, pos++, eb)) {
				return -EIO;
			}
		}
	}
	/* the commit block alone decides whether the transaction exists */
	if (jrun_flush(&jr) || block_flush(fs->bdev)) return -EIO;
	memset(d, 0, bs);
	put_be32(d, JBD_MAGIC);
	put_be32(d + 4, JBD_COMMIT);
	put_be32(d + 8, fs->jseq);
	/* the commit time never goes back: recovery tells a stale block from a
	 * damaged one by it. Linux writes it with or without checksums. */
	int64_t sec, nsec;
	ranix_walltime(&sec, &nsec);
	if ((uint64_t)sec > fs->jctime) fs->jctime = (uint64_t)sec;
	put_be32(d + JC_SEC, (uint32_t)(fs->jctime >> 32));
	put_be32(d + JC_SEC + 4, (uint32_t)fs->jctime);
	put_be32(d + JC_SEC + 8, (uint32_t)nsec);
	if (fs->jcsum) jblk_csum_set(fs, d, JC_CSUM);   /* h_chksum_type and size stay 0 */
	if (jwrite(fs, pos++, d) || block_flush(fs->bdev)) return -EIO;
	fs->jhead = pos;
	fs->jseq++;
	return 0;
}

/* Return a freed block to its group. Caller holds fs->lock. */
static void block_clear(ext2_fs_t *fs, uint64_t blkno)
{
	uint64_t rel = blkno - fs->first_data_block;
	uint32_t g   = (uint32_t)(rel / fs->blocks_per_group);
	uint32_t bit = (uint32_t)(rel % fs->blocks_per_group);
	bc_ent_t *be;
	ext2_bgd_t *bgd = bgd_get(fs, g, &be);
	if (!bgd) return;
	bc_ent_t *me = bbitmap_get(fs, g, bgd, be);
	if (me) {
		if (!(me->buf[bit / 8] & (1u << (bit & 7))) || blk_meta(fs, bgd, blkno)) {
			kprintf(KERN_ERR "ext2: bad free of block %lu, run e2fsck\n", (unsigned long)blkno);
			fs->free_blocks--;
		} else {
			me->buf[bit / 8] &= ~(1u << (bit & 7));
			bgd_set_free_blocks(fs, bgd, bgd_free_blocks(fs, bgd) + 1);
			bbitmap_dirty(fs, g, be, me);
		}
	}
}

static int pend_any(const ext2_fs_t *fs) { return fs->pend->n || fs->pend->next; }

static void pend_apply(ext2_fs_t *fs)
{
	for (ext2_pend_t *p = fs->pend; p; p = fs->pend) {
		for (uint32_t i = 0; i < p->n; i++)
			for (uint32_t k = 0; k < p->e[i].len; k++)
				block_clear(fs, p->e[i].start + k);
		p->n = 0;
		if (!p->next) return;
		fs->pend = p->next;
		ext2_free_page(p);
	}
}

/* ranix.fscrash=S, a test aid: reset S seconds after mount, inside a commit, which
 * a random reset almost never hits and which is the only case recovery is for. */
static uint64_t fscrash_tick;

/* The blocks of a commit to their homes, from the copy the commit was written
 * from: taken under fs->lock, so exactly this commit (a change made since
 * dirties the block for the next one), and written without it. A block freed
 * since goes too: until the next commit this one is what the disk holds, and it
 * names that block, which nobody can have written to meanwhile. The next commit
 * waits on fs->flush_lock, which the caller holds. With fs->lock kept across
 * the log and these writes, every open() on a USB stick waited for them all
 * (Nitro 29a). Consecutive blocks go in one command. */
#define COMMIT_COPY_MAX (4u << 20)
static void home_write(ext2_fs_t *fs, uint32_t n, const uint8_t *c)
{
	uint32_t bs = fs->block_size;
	int crash = fscrash_tick && kernel_ticks >= fscrash_tick;
	for (uint32_t i = 0; i < n;) {
		uint32_t k = 1;
		while (i + k < n && fs->jm[i + k]->blkno == fs->jm[i]->blkno + k) k++;
		if (crash && i <= n / 2 && n / 2 < i + k) board_reset();   /* committed, half home */
		if (block_write(fs->bdev, fs->jm[i]->blkno * fs->sectors_per_block, c + (size_t)i * bs,
		                (uint64_t)k * fs->sectors_per_block)) {
			kprintf(KERN_ERR "ext2: write error at block %lu, %u blocks lost\n",
			        (unsigned long)fs->jm[i]->blkno, k);
			if (!fs->err) fs->err = -5;
		}
		i += k;
	}
	for (uint32_t i = 0; i < n; i++) bput(fs, fs->jm[i]);
}

/* Metadata reaches the disk in place, journalled if there is a log: 1 when the log
 * has it, and the disk everything written before. */
static int flush_meta(ext2_fs_t *fs, bc_ent_t *l)
{
	uint32_t n = 0;
	l = bc_live(fs, l);
	if (!l) { mutex_unlock(&fs->lock); return 0; }
	if (fs->resting) ext2_rouse(fs);
	for (bc_ent_t *e = l; e; e = e->dnext) csum_fill(fs, e);
	if (fs->jmap) {
		l = bc_sort(l);
		uint32_t cnt = 0;
		for (bc_ent_t *e = l; e; e = e->dnext) cnt++;
		if (cnt <= fs->jlen) {
			/* off the list before fs->lock goes: a later change must queue again
			 * for the next commit, not slip into this one's in-place write */
			uint64_t f = spin_lock_irq(&fs->cache_lock);
			for (bc_ent_t *e = l; e; e = e->dnext) {
				fs->jm[n++] = e;
				e->ondirty = 0;
				e->dirty = 0;
			}
			spin_unlock_irq(&fs->cache_lock, f);
			uint8_t *c = NULL;
			int corder = 0;
			if (jfits(fs, n) && (uint64_t)n * fs->block_size <= COMMIT_COPY_MAX) {
				while ((4096ULL << corder) < (uint64_t)n * fs->block_size) corder++;
				void *cp = buddy_alloc(corder);
				c = cp ? (uint8_t *)PHYS_TO_VIRT((uint64_t)cp) : NULL;
			}
			if (c) {                          /* the log and the homes without fs->lock */
				for (uint32_t i = 0; i < n; i++)
					memcpy(c + (size_t)i * fs->block_size, fs->jm[i]->buf, fs->block_size);
				mutex_unlock(&fs->lock);
				int r = jcommit(fs, fs->jm, n, c);
				if (r == 0) home_write(fs, n, c);
				buddy_free(VIRT_TO_PHYS((uint64_t)c), corder);
				if (r != 0) {
					kprintf(KERN_ERR "ext2: journal write failed, no further writes\n");
					fs->aborted = 1;
					for (uint32_t i = 0; i < n; i++) bput(fs, fs->jm[i]);
					return 0;
				}
				if (block_flush(fs->bdev) && !fs->err) fs->err = -5;
				if (jsb_store(fs, fs->jhead, fs->jseq) && !fs->err) fs->err = -5;
				return 1;
			}
			int r = jcommit(fs, fs->jm, n, NULL);
			if (r < 0) {
				/* in-core state is now ahead of a log we cannot write */
				kprintf(KERN_ERR "ext2: journal write failed, no further writes\n");
				fs->aborted = 1;
				mutex_unlock(&fs->lock);
				for (uint32_t i = 0; i < n; i++) bput(fs, fs->jm[i]);
				return 0;
			}
			if (r == 0) {
				/* fs->lock stays until these are issued: once the log moves on, disk
				 * must hold exactly this commit, not the next one's half-done changes */
				bc_ent_t *run[EXT2_RA_MAX > 1 ? EXT2_RA_MAX : 1];
				uint32_t rmax = EXT2_RA_MAX > 1 && fs->ra_buf ? EXT2_RA_MAX : 1, c = 0;
				int crash = fscrash_tick && kernel_ticks >= fscrash_tick;
				for (uint32_t i = 0; i < n; i++) {
					bc_ent_t *e = fs->jm[i];
					if (crash && i == n / 2) board_reset();   /* committed, half home */
					if (c && (c == rmax || run[c - 1]->blkno + 1 != e->blkno)) {
						flush_run(fs, run, c, 0);
						c = 0;
					}
					run[c++] = e;
				}
				if (c) flush_run(fs, run, c, 0);
				mutex_unlock(&fs->lock);
				if (block_flush(fs->bdev) && !fs->err) fs->err = -5;
				/* the log is spent; the next flush makes this durable too */
				if (jsb_store(fs, fs->jhead, fs->jseq) && !fs->err) fs->err = -5;
				return 1;
			}
			/* too big for the log: not atomic, say so and keep the data */
			for (uint32_t i = 0; i < n; i++) fs->jm[i]->ondirty = 1;
		}
		kprintf(KERN_WARN "ext2: %u metadata blocks exceed the log, written unjournalled\n", cnt);
	}
	mutex_unlock(&fs->lock);
	flush_list(fs, l, 1);
	return 0;
}

/* Ordered mode: file data first, without blocking the namespace for what may be
 * hundreds of megabytes, then under fs->lock what slipped in, and the metadata
 * that points at it. jcommit's device flush covers the data too. Without a log,
 * everything is durable once a following block_flush returns.
 * A file that was only written over is not named by the commit: its contents wait
 * for its own fsync or the next round of ext2_flushd (all). Caller holds flush_lock.
 * 1: all of it is in the log, durably, with the contents written before. */
#define FLUSH_TRIES 4
static int flush_all(ext2_fs_t *fs, int all)
{
	for (int i = 1;; i++) {
		if (!fs->resting) data_out(fs, NULL, all ? OUT_ALL : OUT_FRESH);   /* else below, with fs->lock */
		batches_wait(fs, __atomic_load_n(&fs->batches, __ATOMIC_ACQUIRE));
		mutex_lock(&fs->lock);
		if (i == FLUSH_TRIES || !__atomic_load_n(&fs->running, __ATOMIC_ACQUIRE)) break;
		mutex_unlock(&fs->lock);   /* an fsync has begun to write: not with the namespace waiting */
	}
	pend_apply(fs);
	sb_store(fs);
	while (fs->ichanged) ino_store(fs, fs->ichanged);
	uint64_t f = spin_lock_irq(&fs->cache_lock);
	bc_ent_t *l = fs->dirty_head;
	fs->dirty_head = NULL;
	fs->bc_meta = 0;
	spin_unlock_irq(&fs->cache_lock, f);
	uint32_t tid = fs->tid++;
	data_out(fs, NULL, all ? OUT_ALL : OUT_FRESH);
	batches_wait(fs, __atomic_load_n(&fs->batches, __ATOMIC_ACQUIRE));   /* what an fsync took: the commit may name it */
	int durable = flush_meta(fs, l);
	if (!fs->aborted) __atomic_store_n(&fs->tid_done, tid, __ATOMIC_RELEASE);
	return durable;
}

/* Everything that changed until now. scan: in the shared mappings too. */
static void ext2_flush(ext2_fs_t *fs, int scan)
{
	mutex_lock(&fs->flush_lock);
	if (!fs->frozen && !fs->aborted) {
		if (scan) shared_scan(fs, NULL);
		flush_all(fs, 1);
	}
	mutex_unlock(&fs->flush_lock);
}

/* A file's data block, with the contiguous blocks after it read in one command.
 * left: how many of the file's blocks come after this one. */
static uint64_t inode_map_block(ext2_fs_t *fs, ext2_inode_t *in, uint32_t logical);

static bc_ent_t *bget_file(ext2_fs_t *fs, ext2_inode_t *in, uint32_t lbn, uint64_t phys, uint64_t left)
{
	bc_ent_t *run[EXT2_RA_MAX > 1 ? EXT2_RA_MAX : 1];
	uint32_t n = 0, want = 1 + (left < EXT2_RA_MAX ? (uint32_t)left : EXT2_RA_MAX);
	int fresh;

	if (!fs->ra_buf || want < 2 || EXT2_RA_MAX < 2) return bget_key(fs, phys, lbn);
	if (phys >= fs->total_blocks) return NULL;
	if (want > EXT2_RA_MAX) want = EXT2_RA_MAX;
	if (want > fs->total_blocks - phys) want = (uint32_t)(fs->total_blocks - phys);
	bc_ent_t *first = bc_lookup(fs, phys, &fresh, lbn);
	if (!first) return NULL;
	if (!fresh) return bc_ready(fs, first);
	run[n++] = first;
	while (n < want) {
		if (inode_map_block(fs, in, lbn + n) != phys + n) break;
		bc_ent_t *e = bc_lookup(fs, phys + n, &fresh, lbn + n);
		if (!e) break;
		if (!fresh) { bput(fs, e); break; }
		run[n++] = e;
	}
	if (n == 1)
		return bc_finish(fs, first, block_read(fs->bdev, phys * fs->sectors_per_block,
		                                       first->buf, fs->sectors_per_block));
	mutex_lock(&fs->io_lock);
	int r = block_read(fs->bdev, phys * fs->sectors_per_block, fs->ra_buf,
	                   (uint64_t)n * fs->sectors_per_block);
	if (r == 0)
		for (uint32_t i = 0; i < n; i++)
			memcpy(run[i]->buf, fs->ra_buf + (size_t)i * fs->block_size, fs->block_size);
	mutex_unlock(&fs->io_lock);
	for (uint32_t i = 1; i < n; i++)
		if (bc_finish(fs, run[i], r)) bput(fs, run[i]);
	return bc_finish(fs, first, r);
}

/* ── inode lookup ────────────────────────────────────────────── */

/* Group's descriptor and the block it is in, which fs holds on to (Linux keeps
 * them all in s_group_desc). Caller holds fs->lock. */
static ext2_bgd_t *bgd_get(ext2_fs_t *fs, uint32_t group, bc_ent_t **ep)
{
	/* BGD table starts at block first_data_block+1; a group number comes
	 * from the disk (an inode or block number) and the table has num_groups */
	if (group >= fs->num_groups) return NULL;
	uint64_t off = (uint64_t)group * fs->desc_size;
	bc_ent_t **e = &fs->gd[off / fs->block_size];
	if (!*e && !(*e = bget(fs, fs->first_data_block + 1 + off / fs->block_size))) return NULL;
	*ep = *e;
	return (ext2_bgd_t *)((*e)->buf + off % fs->block_size);
}

static bc_ent_t *inode_block(ext2_fs_t *fs, uint32_t ino, uint32_t *offp)
{
	if (ino == 0 || ino > fs->total_inodes) return NULL;
	uint32_t group = (ino - 1) / fs->inodes_per_group;
	uint32_t idx   = (ino - 1) % fs->inodes_per_group;
	bc_ent_t *be;
	ext2_bgd_t *bgd = bgd_get(fs, group, &be);
	if (!bgd) return NULL;
	uint64_t inode_tbl = bgd->bg_inode_table_lo;
	if (fs->desc_size >= 64)
		inode_tbl |= (uint64_t)bgd->bg_inode_table_hi << 32;   /* ext4 64BIT */

	/* inode table block + offset within it */
	uint32_t inodes_per_blk = fs->block_size / fs->inode_size;
	*offp = (idx % inodes_per_blk) * fs->inode_size;
	return bget(fs, inode_tbl + idx / inodes_per_blk);
}

static int read_inode(ext2_fs_t *fs, uint32_t ino, ext2_inode_t *out)
{
	uint32_t off;
	bc_ent_t *e = inode_block(fs, ino, &off);
	if (!e) return -1;
	memset(out, 0, sizeof(*out));
	memcpy(out, e->buf + off,
	       (fs->inode_size < sizeof(ext2_inode_t)) ? fs->inode_size : sizeof(ext2_inode_t));
	bput(fs, e);
	return 0;
}

/* A changed inode into its block, on the way to the disk. */
static void ino_store(ext2_fs_t *fs, ext2_inode_priv_t *p)
{
	bc_ent_t *e = p->home;
	memcpy(e->buf + p->home_off, &p->raw,
	       (fs->inode_size < sizeof(ext2_inode_t)) ? fs->inode_size : sizeof(ext2_inode_t));
	uint32_t slot = p->home_off / fs->inode_size;   /* of 32 at most, 128-byte inodes in a 4 KB block */
	e->csum_inos |= 1u << slot;
	bdirty_csum(fs, e, CSUM_INODES, p->ino - slot);
	bput(fs, e);
	p->home = NULL;
	if ((*p->cprev = p->cnext)) p->cnext->cprev = p->cprev;
}

/* A new inode's slot: all of it zero, as Linux writes a new inode, since the
 * part past ext2_inode_t is in-inode xattr space and an uninitialised table
 * (lazy itable init) holds whatever was on the disk. */
static void inode_slot_clear(ext2_fs_t *fs, uint32_t ino)
{
	uint32_t off;
	bc_ent_t *e = inode_block(fs, ino, &off);
	if (!e) return;
	memset(e->buf + off, 0, fs->inode_size);
	bput_dirty(fs, e);
}

/* An inode's own checksum seed, which its directory and extent blocks use. */
static uint32_t ino_seed(ext2_fs_t *fs, uint32_t ino, const ext2_inode_t *in)
{
	return ext4_inode_seed(fs->csum_seed, ino, in->i_generation);
}

/* ── system zone ──────────────────────────────────────────────── */

/* May a file own blocks [b, b + n)? Inside the filesystem, past the first data
 * block, and clear of every metadata block (Linux ext4_inode_block_valid). A
 * forged extent or indirect pointer at the superblock or an inode table read
 * the metadata as file data, and a write or a truncate through it would have
 * written or freed it. */
static int ext2_blocks_ok(const ext2_fs_t *fs, uint64_t b, uint64_t n)
{
	if (!n || b < fs->first_data_block || b + n < b || b + n > fs->total_blocks) return 0;
	uint32_t lo = 0, hi = fs->nzones;   /* the first zone ending past b */
	while (lo < hi) {
		uint32_t mid = lo + (hi - lo) / 2;
		if (fs->zones[mid].e <= b) lo = mid + 1; else hi = mid;
	}
	return lo == fs->nzones || fs->zones[lo].s >= b + n;
}

/* the same, said once per mount in the log, as Linux's EXT4_ERROR_INODE */
static int ext2_blocks_check(ext2_fs_t *fs, uint64_t b, uint64_t n)
{
	if (ext2_blocks_ok(fs, b, n)) return 1;
	static int told;
	if (told++ < 4)
		kprintf(KERN_ERR "ext2: %s: a file maps blocks %llu+%llu, outside its data area: the map is ignored, run e2fsck\n",
		        fs->bdev && fs->bdev->name ? fs->bdev->name : "?", (unsigned long long)b, (unsigned long long)n);
	return 0;
}

static void zone_add(ext2_fs_t *fs, uint64_t s, uint64_t n)
{
	if (!n) return;
	if (fs->nzones == fs->zcap) {
		uint32_t cap = fs->zcap ? fs->zcap * 2 : 64;
		struct ext2_zone *z = kmalloc(cap * sizeof *z);
		if (!z) return;   /* without memory the bound check still holds */
		if (fs->nzones) memcpy(z, fs->zones, fs->nzones * sizeof *z);
		kfree(fs->zones);
		fs->zones = z; fs->zcap = cap;
	}
	fs->zones[fs->nzones].s = s;
	fs->zones[fs->nzones++].e = s + n;
}

/* sort by start (Shell's gaps: mostly in order already), then merge */
static void zone_finish(ext2_fs_t *fs)
{
	struct ext2_zone *z = fs->zones;
	uint32_t n = fs->nzones;
	for (uint32_t gap = n / 2; gap; gap /= 2)
		for (uint32_t i = gap; i < n; i++) {
			struct ext2_zone t = z[i];
			uint32_t j = i;
			for (; j >= gap && z[j - gap].s > t.s; j -= gap) z[j] = z[j - gap];
			z[j] = t;
		}
	uint32_t m = 0;
	for (uint32_t i = 0; i < n; i++) {
		if (m && z[i].s <= z[m - 1].e) { if (z[i].e > z[m - 1].e) z[m - 1].e = z[i].e; continue; }
		z[m++] = z[i];
	}
	fs->nzones = m;
}

static int bgd_loc(void *ctx, uint32_t g, uint64_t loc[3]);
static uint64_t inode_map_run(ext2_fs_t *fs, ext2_inode_t *in, uint32_t logical, uint32_t *run);
static int read_inode(ext2_fs_t *fs, uint32_t ino, ext2_inode_t *out);
static inline uint64_t ino_size(const ext2_inode_t *in);

/* Built at mount, after the journal is replayed, from the descriptors. */
static void ext2_zone_build(ext2_fs_t *fs, uint32_t jinum)
{
	const ext4_geom_t *g = &fs->geom;
	uint64_t gdt = ((uint64_t)fs->num_groups * fs->desc_size + fs->block_size - 1) / fs->block_size;
	uint64_t itb = ((uint64_t)fs->inodes_per_group * fs->inode_size + fs->block_size - 1) / fs->block_size;
	fs->nzones = 0;
	/* the journal first: its map is looked up while the zone is still empty
	 * (only the bounds hold), and its runs come in order */
	ext2_inode_t jin;
	if (jinum && read_inode(fs, jinum, &jin) == 0) {
		uint64_t nb = (ino_size(&jin) + fs->block_size - 1) / fs->block_size;
		for (uint64_t l = 0; l < nb && l < 0xFFFFFFFFu; ) {
			uint32_t run = 0;
			uint64_t pb = inode_map_run(fs, &jin, (uint32_t)l, &run);
			if (!pb || !run) { l++; continue; }
			zone_add(fs, pb, run);
			l += run;
		}
	}
	zone_add(fs, 0, fs->first_data_block);   /* the boot block of a 1 KB filesystem */
	for (uint32_t grp = 0; grp < fs->num_groups; grp++) {
		uint64_t base = fs->first_data_block + (uint64_t)grp * fs->blocks_per_group;
		if (ext4_bg_has_super(g, grp)) zone_add(fs, base, 1 + gdt + g->reserved_gdt);
		uint64_t loc[3];
		if (bgd_loc(fs, grp, loc) != 0) continue;
		zone_add(fs, loc[0], 1);
		zone_add(fs, loc[1], 1);
		zone_add(fs, loc[2], itb);
	}
	zone_finish(fs);
}

/* ── extent tree block mapping ───────────────────────────────── */

/* The last of the n 12-byte entries at ents whose first logical block (the
 * leading u32 of each) is at or below lbn, -1 if none. ext4 keeps them sorted;
 * on a disk where they are not the answer is some entry, the bounds still hold. */
static int ext_last_at_or_below(const uint8_t *ents, int n, uint32_t lbn)
{
	int lo = 0, hi = n - 1, best = -1;
	while (lo <= hi) {
		int mid = lo + (hi - lo) / 2;
		uint32_t first;
		memcpy(&first, ents + (size_t)mid * 12, sizeof first);
		if (first <= lbn) { best = mid; lo = mid + 1; }
		else hi = mid - 1;
	}
	return best;
}

/* The block behind logical_blk in the extent tree rooted in the inode's i_block.
 * any: an unwritten (preallocated) block maps too; else it reads as a hole.
 * An index block that cannot be read (or is not one) is an error in *err,
 * not a hole: a hole reads as zeros, and zeros in place of a program's page
 * were run (systemd jumped to 0 after a disk timeout).
 * Walks the tree in place: the root from a copy of i_block, each lower node in
 * its block cache page, pinned while read. It once took two fresh pages and two
 * 4 KB copies per level for every block looked up, and a fault maps up to 16
 * blocks: four CPUs starting clang (110 MB of libLLVM) waited on the page
 * allocator's lock more than they ran (Casper, 12-20). run (may be NULL): how
 * many blocks from logical_blk on follow on disk in the same extent, 0 for a hole. */
static uint64_t ext4_extent_lookup(ext2_fs_t *fs, const ext2_inode_t *in, uint32_t logical_blk, int any,
                                   int *err, uint32_t *run)
{
	if (run) *run = 0;
	uint32_t root[15];   /* 60 bytes: header and four entries */
	memcpy(root, in->i_block, sizeof root);
	const uint8_t *buf = (const uint8_t *)root;
	uint32_t cap = sizeof root;   /* bytes of the node in buf */
	bc_ent_t *held = NULL;
	uint64_t r = 0;

	for (int level = 0; level < 6; level++) {   /* a forged index can point at itself */
		const ext4_eh_t *eh = (const ext4_eh_t *)buf;
		if (eh->eh_magic != 0xF30A) {
			if (level && err) *err = -EIO;   /* read from the disk, and no extent block */
			break;
		}

		/* eh_entries/eh_max are read from disk; clamp the walk to what the node
		 * holds so a forged header can't run off its end (extent and index
		 * entries are both 12 bytes, so one bound covers both) */
		int n = eh->eh_entries;
		if (eh->eh_max && n > eh->eh_max) n = eh->eh_max;
		int maxn = (int)((cap - sizeof(ext4_eh_t)) / sizeof(ext4_extent_t));
		if (n > maxn) n = maxn;
		const uint8_t *ents = buf + sizeof(ext4_eh_t);
		int i = ext_last_at_or_below(ents, n, logical_blk);
		if (i < 0) break;

		if (eh->eh_depth == 0) {
			ext4_extent_t x;
			memcpy(&x, ents + (size_t)i * sizeof x, sizeof x);
			/* ee_len above 32768 marks an unwritten extent of ee_len - 32768
			 * blocks; 32768 itself is a written one of that length */
			int uw = x.ee_len > 32768;
			uint32_t len = uw ? x.ee_len - 32768u : x.ee_len;
			/* unwritten reads as a hole: zeros, nothing on disk to read */
			if (logical_blk - x.ee_block < len && (!uw || any)) {
				uint64_t start = ((uint64_t)x.ee_start_hi << 32) | x.ee_start_lo;
				if (!ext2_blocks_check(fs, start, len)) {   /* the whole extent, as Linux ext4_valid_extent */
					if (err) *err = -EUCLEAN;
					break;
				}
				r = start + (logical_blk - x.ee_block);
				if (run) *run = len - (logical_blk - x.ee_block);
			}
			break;
		}

		ext4_extent_idx_t ix;
		memcpy(&ix, ents + (size_t)i * sizeof ix, sizeof ix);
		uint64_t leaf_blk = ((uint64_t)ix.ei_leaf_hi << 32) | ix.ei_leaf_lo;
		if (!ext2_blocks_check(fs, leaf_blk, 1)) {   /* block 0 too */
			if (err) *err = -EUCLEAN;
			break;
		}
		bc_ent_t *e = bget(fs, leaf_blk);
		if (!e) {
			if (err) *err = -EIO;
			break;
		}
		if (held) bput(fs, held);
		held = e;
		buf = e->buf;
		cap = fs->block_size;
	}
	if (held) bput(fs, held);
	return r;
}

/* A pointer of an indirect map, 0 for a hole; one outside the data area is
 * not followed (EUCLEAN), as Linux's ext4_check_blockref */
static uint32_t ind_ok(ext2_fs_t *fs, uint32_t blk, int *err)
{
	if (!blk || ext2_blocks_check(fs, blk, 1)) return blk;
	if (err) *err = -EUCLEAN;
	return 0;
}

static uint32_t ind_entry(ext2_fs_t *fs, uint32_t blk, uint32_t idx, int *err)
{
	if (!ind_ok(fs, blk, err)) return 0;
	bc_ent_t *e = bget(fs, blk);
	if (!e) { if (err) *err = -EIO; return 0; }
	uint32_t v = ((uint32_t *)e->buf)[idx];
	bput(fs, e);
	return ind_ok(fs, v, err);
}

/* Map logical block number → physical block number. 64-bit return so an ext4
   64BIT (>16 TB) filesystem's extent-mapped blocks are addressable; the legacy
   indirect-block path stays 32-bit on disk, which is inherent to its format. */
static uint64_t inode_map_any(ext2_fs_t *fs, ext2_inode_t *in, uint32_t logical, int any, int *err);
static uint64_t inode_map_run(ext2_fs_t *fs, ext2_inode_t *in, uint32_t logical, uint32_t *run);

static uint64_t inode_map_block(ext2_fs_t *fs, ext2_inode_t *in, uint32_t logical)
{
	return inode_map_any(fs, in, logical, 0, NULL);
}

/* The same for reading a file's data: *err (0 on entry) says the map itself
 * could not be read, so a 0 is not a hole */
static uint64_t inode_map_read(ext2_fs_t *fs, ext2_inode_t *in, uint32_t logical, int *err)
{
	return inode_map_any(fs, in, logical, 0, err);
}

/* The block behind logical, an unwritten one too: what is allocated to the
 * file, as swap needs it (Linux iomap_swapfile takes unwritten extents) */
static uint64_t inode_map_alloc(ext2_fs_t *fs, ext2_inode_t *in, uint32_t logical)
{
	return inode_map_any(fs, in, logical, 1, NULL);
}

static uint64_t inode_map_any(ext2_fs_t *fs, ext2_inode_t *in, uint32_t logical, int any, int *err)
{
	if (in->i_flags & EXT4_EXTENTS_FL)
		return ext4_extent_lookup(fs, in, logical, any, err, NULL);

	uint32_t ptrs_per_blk = fs->block_size / 4;
	uint64_t ppp = ptrs_per_blk;
	if (12 + ppp + ppp * ppp + ppp * ppp * ppp <= logical) return 0;

	/* 12 direct blocks */
	if (logical < 12)
		return ind_ok(fs, in->i_block[logical], err);

	logical -= 12;

	/* single indirect */
	if (logical < ptrs_per_blk)
		return ind_entry(fs, in->i_block[12], logical, err);
	logical -= ptrs_per_blk;

	/* double indirect */
	if (logical < ptrs_per_blk * ptrs_per_blk) {
		uint32_t l1 = ind_entry(fs, in->i_block[13], logical / ptrs_per_blk, err);
		return ind_entry(fs, l1, logical % ptrs_per_blk, err);
	}
	logical -= ptrs_per_blk * ptrs_per_blk;

	/* triple indirect */
	uint32_t l1 = ind_entry(fs, in->i_block[14], logical / (ptrs_per_blk * ptrs_per_blk), err);
	uint32_t l2 = ind_entry(fs, l1, (logical / ptrs_per_blk) % ptrs_per_blk, err);
	return ind_entry(fs, l2, logical % ptrs_per_blk, err);
}

/* The written block behind logical and in *run how many blocks from it on lie
 * next to each other on disk (at least 1; an extent tells its length, an
 * indirect map is asked a block at a time). 0 and *run 0: a hole, or, with *err
 * set, a map that could not be read. */
static uint64_t inode_map_run_err(ext2_fs_t *fs, ext2_inode_t *in, uint32_t logical, uint32_t *run, int *err)
{
	if (in->i_flags & EXT4_EXTENTS_FL)
		return ext4_extent_lookup(fs, in, logical, 0, err, run);
	uint64_t b = inode_map_any(fs, in, logical, 0, err);
	*run = b ? 1 : 0;
	return b;
}

/* The same for a caller that takes an unreadable map for a hole and then asks
 * block by block, which says. */
static uint64_t inode_map_run(ext2_fs_t *fs, ext2_inode_t *in, uint32_t logical, uint32_t *run)
{
	return inode_map_run_err(fs, in, logical, run, NULL);
}

/* ── VFS inode type ──────────────────────────────────────────── */

static uint64_t   ext2_ino_counter = 0;
static spinlock_t ext2_ino_lock    = SPINLOCK_INIT;
static vfs_iops_t ext2_iops, ext2_node_iops;
static vfs_fops_t ext2_fops, ext2_fops_paged, ext2_dir_fops;
static int  ext2_hold(ext2_fs_t *fs);
static void ext2_drop(ext2_fs_t *fs, uint32_t *count);

/* Past the triple indirect tree an index would run off its page. */
static inline uint64_t ino_max_blocks(const ext2_fs_t *fs)
{
	uint64_t ppp = fs->block_size / 4;
	return 12 + ppp + ppp * ppp + ppp * ppp * ppp;
}

static inline uint64_t ino_size(const ext2_inode_t *in)
{
	return (uint64_t)in->i_size_lo | ((uint64_t)in->i_size_high << 32);
}

static inline int has_nsec(ext2_fs_t *fs, const ext2_inode_t *in)
{
	return fs->inode_size >= sizeof(ext2_inode_t) && in->i_extra_isize >= 16;
}

/* Caller holds fs->lock. */
/* Dead inodes whose last copy is gone can be reused. Caller holds fs->lock. */
static void ext2_reap_dead(ext2_fs_t *fs)
{
	uint64_t f = spin_lock_irq(&fs->vn_lock);
	for (ext2_inode_priv_t **pp = &fs->idead; *pp; ) {
		ext2_inode_priv_t *p = *pp;
		if (p->dead != 2) { pp = &p->hnext; continue; }
		*pp = p->hnext;
		p->hnext = fs->ifree;
		fs->ifree = p;
	}
	spin_unlock_irq(&fs->vn_lock, f);
}

static ext2_inode_priv_t *iget(ext2_fs_t *fs, uint32_t ino)
{
	ext2_inode_priv_t **slot = &fs->ihash[ino % EXT2_IHASH_SIZE];
	for (ext2_inode_priv_t *p = *slot; p; p = p->hnext)
		if (p->ino == ino) return p;
	ext2_reap_dead(fs);
	ext2_inode_priv_t *p = fs->ifree;
	if (p) fs->ifree = p->hnext;
	else if (!(p = kmalloc(sizeof(*p)))) return NULL;
	memset(p, 0, sizeof(*p));
	p->fs  = fs;
	p->ino = ino;
	if (read_inode(fs, ino, &p->raw) != 0) {
		p->hnext = fs->ifree;
		fs->ifree = p;
		return NULL;
	}
	p->hnext = *slot;
	*slot = p;
	return p;
}

static void dh_drop(ext2_fs_t *fs, ext2_inode_priv_t *p);
static void dh_free_mem(struct ext2_dirhash *dh);

static void iforget(ext2_fs_t *fs, ext2_inode_priv_t *p)
{
	if (p->home) ino_store(fs, p);   /* the next one with its number comes after it */
	file_drop(fs, p);
	dh_drop(fs, p);   /* its names, if it was a large directory */
	vfs_acl_put(p->acl);
	p->acl = NULL;
	ext2_inode_priv_t **pp = &fs->ihash[p->ino % EXT2_IHASH_SIZE];
	while (*pp != p) pp = &(*pp)->hnext;
	*pp = p->hnext;
	/* a walk may still hold a vfs_inode pointing here: then p waits, dead, for
	 * its last copy (ext2_release), and is not reused before */
	uint64_t f = spin_lock_irq(&fs->vn_lock);
	if (p->vnodes) {
		p->dead = 1;
		p->raw.i_links_count = 0;
		for (ext2_vnode_t *v = p->vnodes; v; v = v->next) v->vi.nlink = 0;
		p->hnext = fs->idead;
		fs->idead = p;
	} else {
		p->hnext = fs->ifree;
		fs->ifree = p;
	}
	spin_unlock_irq(&fs->vn_lock, f);
}

/* The attributes a vfs_inode copies from the disk inode. */
static void vn_fill(ext2_fs_t *fs, const ext2_inode_t *raw, vfs_inode_t *vi)
{
	vi->mode  = raw->i_mode;
	vi->uid   = ino_uid(raw);
	vi->gid   = ino_gid(raw);
	vi->size  = ino_size(raw);
	vi->nlink = raw->i_links_count;
	vi->i_flags = vfs_iflags_from_fl(raw->i_flags);   /* Linux ext4_set_inode_flags */
	vi->atime = raw->i_atime;
	vi->mtime = raw->i_mtime;
	vi->ctime = raw->i_ctime;
	if (has_nsec(fs, raw)) {
		vi->atime_nsec = raw->i_atime_extra >> 2;
		vi->mtime_nsec = raw->i_mtime_extra >> 2;
		vi->ctime_nsec = raw->i_ctime_extra >> 2;
	}
}

/* p's inode changed: every vfs_inode of it is brought up to date, and the next
 * commit takes it along. It goes into its block only then (flush_all), however
 * often it changes before: a file growing 4 KB at a time changed it every time.
 * Every change to raw ends here, or in ino_write below when it is more than times,
 * mode, owner or attributes. Caller holds fs->lock. */
static int ino_touch(ext2_fs_t *fs, ext2_inode_priv_t *p)
{
	__atomic_store_n(&p->tid, fs->tid, __ATOMIC_RELEASE);
	uint64_t f = spin_lock_irq(&fs->vn_lock);
	for (ext2_vnode_t *v = p->vnodes; v; v = v->next) {
		vn_fill(fs, &p->raw, &v->vi);
		if (v->vi.acl != p->acl) vfs_inode_set_acl(&v->vi, p->acl);
	}
	spin_unlock_irq(&fs->vn_lock, f);
	if (p->home) return 0;
	if (!(p->home = inode_block(fs, p->ino, &p->home_off))) return -1;
	mdirty(fs, p->home);   /* counted from now on in what waits for the log */
	if ((p->cnext = fs->ichanged)) p->cnext->cprev = &p->cnext;
	p->cprev = &fs->ichanged;
	fs->ichanged = p;
	return 0;
}

static int ino_write(ext2_fs_t *fs, ext2_inode_priv_t *p)
{
	__atomic_store_n(&p->map_tid, fs->tid, __ATOMIC_RELEASE);
	return ino_touch(fs, p);
}

/* iops->release: the VFS is freeing this copy. */
static void ext2_release(vfs_inode_t *vi)
{
	ext2_inode_priv_t *p = vi_file(vi);
	uint64_t f = spin_lock_irq(&p->fs->vn_lock);
	for (ext2_vnode_t **pp = &p->vnodes; *pp; pp = &(*pp)->next)
		if (&(*pp)->vi == vi) { *pp = (*pp)->next; break; }
	if (p->dead && !p->vnodes) p->dead = 2;   /* the next iget may reuse it */
	spin_unlock_irq(&p->fs->vn_lock, f);
}

static int acl_load(ext2_fs_t *fs, ext2_inode_priv_t *p);

static vfs_inode_t *ext2_vfs_inode(ext2_fs_t *fs, ext2_inode_priv_t *priv)
{
	ext2_inode_t *raw = &priv->raw;
	ext2_vnode_t *vn = acl_load(fs, priv) ? NULL : kmalloc(sizeof(*vn));
	if (!vn) return NULL;
	memset(vn, 0, sizeof(*vn));
	vfs_inode_t *vi = &vn->vi;
	vi->posixacl = 1;
	if (priv->acl) vfs_inode_set_acl(vi, priv->acl);

	vi->ino      = priv->ino;
	vn_fill(fs, raw, vi);
	vi->refcount = 1;
	vi->priv     = priv;
	vi->priv_static = 1;
	vi->iops     = &ext2_iops;
	if (S_ISCHR(vi->mode) || S_ISBLK(vi->mode))
		vi->rdev = raw->i_block[0] ? raw->i_block[0] : raw->i_block[1];
	if (S_ISREG(vi->mode)) {
		vi->fops = fs->block_size == PAGE_SIZE ? &ext2_fops_paged : &ext2_fops;
		vi->turn = &priv->turn;
	}
	if (S_ISDIR(vi->mode)) vi->fops = &ext2_dir_fops;
	vi->i_sb = fs;
	/* A FIFO's pipe is its open files'. A device node opens its driver, found by
	 * number as devfs and tmpfs do; priv is then the driver's (never freed here). */
	if (!S_ISREG(vi->mode) && !S_ISDIR(vi->mode) && !S_ISLNK(vi->mode)) {
		vi->priv = NULL;
		vi->iops = &ext2_node_iops;
		if (S_ISFIFO(vi->mode)) fifo_init_inode(vi);
		else if (!S_ISSOCK(vi->mode)) vi->fops = devfs_fops_for_rdev(vi->rdev, &vi->priv);
	}
	/* The disk keeps the file: the dcache may drop any copy, and a removed or
	 * dropped name's copy is freed with it (dentry_copy_to_grave). A FIFO's or
	 * device node's copy was not marked, so nothing ever freed it: a FIFO opened
	 * and removed kept its inode and its 64 KB pipe buffer for good. */
	vi->lookup_copy = 1;
	vn->p = priv;
	uint64_t f = spin_lock_irq(&fs->vn_lock);
	vn->next = priv->vnodes;
	priv->vnodes = vn;
	spin_unlock_irq(&fs->vn_lock, f);

	f = spin_lock_irq(&ext2_ino_lock);
	ext2_ino_counter++;
	spin_unlock_irq(&ext2_ino_lock, f);
	return vi;
}

/* Stamp ctime, and mtime when asked. */
static void ino_stamp(ext2_fs_t *fs, ext2_inode_t *in, vfs_inode_t *vi, int mtime)
{
	int64_t s, ns;
	ranix_walltime(&s, &ns);
	in->i_ctime = (uint32_t)s;
	if (mtime) in->i_mtime = (uint32_t)s;
	if (has_nsec(fs, in)) {
		in->i_ctime_extra = (uint32_t)ns << 2;
		if (mtime) in->i_mtime_extra = (uint32_t)ns << 2;
	}
	if (vi) {
		vi->ctime = s; vi->ctime_nsec = (uint32_t)ns;
		if (mtime) { vi->mtime = s; vi->mtime_nsec = (uint32_t)ns; }
	}
}

/* ── inode flags (chattr) ──
 * The flags live in i_flags on disk. The VFS enforces IMMUTABLE and APPEND from
 * vfs_inode.i_flags (set in vn_fill, as Linux ext4_set_inode_flags) and answers
 * the ioctls (kernel/fileattr.c); this is only their storage, as Linux's
 * ext4_fileattr_get and ext4_fileattr_set. */
#define EXT4_DIRSYNC_FL     0x00010000
#define EXT4_FL_USER_VISIBLE     0x705BDFFFu   /* Linux 6.1 fs/ext4/ext4.h */
#define EXT4_FL_USER_MODIFIABLE  0x604BC0FFu

/* Linux ext4_mask_flags */
static uint32_t ext4_mask_flags(mode_t mode, uint32_t flags)
{
	if (S_ISDIR(mode)) return flags;
	if (S_ISREG(mode)) return flags & ~(uint32_t)EXT4_DIRSYNC_FL;
	return flags & (FS_NODUMP_FL | FS_NOATIME_FL);
}

static int ext2_fileattr_get(vfs_inode_t *vi, vfs_fileattr_t *fa)
{
	ext2_inode_priv_t *p = vi->priv;
	fa->flags = p->raw.i_flags & EXT4_FL_USER_VISIBLE;
	fa->mask = EXT4_FL_USER_VISIBLE;
	return 0;
}

/* Linux may_delete's victim flags, read from the disk inode under fs->lock. No
 * vfs_inode is made and nothing is added to the inode cache: a lookup per unlink
 * did both, and the suite's c-dentrydup-ext2 left a gigabyte held. */
static uint32_t dir_find(ext2_fs_t *fs, ext2_inode_t *dir, const char *name, uint8_t *ftype);

static int ext2_may_delete(vfs_inode_t *dir, const char *name)
{
	ext2_inode_priv_t *dpriv = dir->priv;
	ext2_fs_t *fs = dpriv->fs;
	int r = 0;
	mutex_lock(&fs->lock);
	uint32_t ino = dpriv->dead ? 0 : dir_find(fs, &dpriv->raw, name, NULL);
	if (ino) {
		/* the cached copy if there is one; else the disk inode, read without
		 * caching it (iget keeps every inode it loads until it is deleted) */
		uint32_t fl = 0;
		ext2_inode_priv_t *p = fs->ihash[ino % EXT2_IHASH_SIZE];
		while (p && p->ino != ino) p = p->hnext;
		if (p) fl = p->raw.i_flags;
		else {
			ext2_inode_t *raw = kmalloc(sizeof(*raw));
			if (raw && read_inode(fs, ino, raw) == 0) fl = raw->i_flags;
			kfree(raw);
		}
		if (vfs_iflags_from_fl(fl) & (S_IMMUTABLE | S_APPEND)) r = -EPERM;
	}
	mutex_unlock(&fs->lock);
	return r;
}

static int ext2_fileattr_set(vfs_inode_t *vi, const vfs_fileattr_t *fa)
{
	ext2_inode_priv_t *p = vi->priv;
	ext2_fs_t *fs = p->fs;
	if (fs->rdonly) return -EROFS;
	uint32_t flags = ext4_mask_flags(vi->mode, fa->flags);
	mutex_lock(&fs->lock);
	int r = 0;
	uint32_t old = p->raw.i_flags;
	uint32_t keep = old & ~EXT4_FL_USER_MODIFIABLE;
	keep |= old & EXT4_EXTENTS_FL;   /* the block map's format is not the user's to flip */
	if (p->dead) r = -ENOENT;
	else {
		p->raw.i_flags = keep | (flags & EXT4_FL_USER_MODIFIABLE & ~(uint32_t)EXT4_EXTENTS_FL);
		ino_stamp(fs, &p->raw, vi, 0);
		r = ino_write(fs, p) ? -EIO : 0;   /* also refreshes every copy's i_flags */
	}
	mutex_unlock(&fs->lock);
	return r;
}

/* ── ext2 fops: read ─────────────────────────────────────────── */

/* Pin the file's blocks from lbn on, up to n of them, as far as they lie side by
 * side on disk and are cached. The first is read in when it is not, with up to
 * left more after it. How many: 0 is a hole, or an error with *err set. */
static uint32_t bget_file_run(ext2_fs_t *fs, ext2_inode_t *in, uint32_t lbn, uint64_t n, uint64_t left,
                              bc_ent_t **run, int *err)
{
	uint32_t len = 0;
	uint64_t phys = inode_map_run_err(fs, in, lbn, &len, err);
	if (!phys || *err) return 0;
	if (n > len) n = len;
	uint32_t got = bc_pin_run(fs, phys, n < BC_RUN ? (uint32_t)n : BC_RUN, run);
	if (got) return got;
	run[0] = bget_file(fs, in, lbn, phys, left);
	if (!run[0]) *err = -EIO;
	return run[0] != NULL;
}

static ssize_t ext2_read(vfs_file_t *f, void *buf, size_t len)
{
	ext2_inode_priv_t *priv = f->inode->priv;
	ext2_fs_t         *fs   = priv->fs;
	ext2_inode_t      *in   = &priv->raw;
	uint64_t           size = ino_size(in);

	if (size > ino_max_blocks(fs) * fs->block_size) size = ino_max_blocks(fs) * fs->block_size;
	if (f->pos >= (off_t)size) return 0;
	if ((uint64_t)f->pos + len > size) len = (size_t)(size - (uint64_t)f->pos);

	ssize_t done = 0;
	size_t  rem  = len;
	uint64_t pos = (uint64_t)f->pos;
	uint8_t *zero = NULL;
	bc_ent_t *run[BC_RUN];
	int err = -5;

	while (rem > 0) {
		uint32_t log_blk  = (uint32_t)(pos / fs->block_size);
		uint32_t blk_off  = (uint32_t)(pos % fs->block_size);
		uint64_t want     = (blk_off + (uint64_t)rem + fs->block_size - 1) / fs->block_size;
		int merr = 0;
		uint32_t n = bget_file_run(fs, in, log_blk, want, (size - pos - 1) / fs->block_size, run, &merr);
		if (merr) { err = merr; break; }   /* the map could not be read (EIO) or is bad (EUCLEAN): not a hole's zeros */
		if (!n && !zero) {
			if (!(zero = ext2_alloc_page())) break;
			memset(zero, 0, fs->block_size);
		}
		int bad = 0;
		for (uint32_t i = 0; i < (n ? n : 1); i++, blk_off = 0) {
			size_t copy = fs->block_size - blk_off;
			if (copy > rem) copy = rem;
			const uint8_t *src = n ? run[i]->buf + blk_off : zero;
			if (!bad && !(bad = fop_copy_to((uint8_t *)buf + done, src, copy) != 0)) {
				done += (ssize_t)copy;
				rem  -= copy;
				pos  += copy;
			}
			if (n) bput(fs, run[i]);
		}
		if (bad) { err = -14; break; }
	}

	ext2_free_page(zero);
	f->pos = (off_t)pos;
	return done || !len ? done : err;
}

static off_t ext2_seek(vfs_file_t *f, off_t off, int whence)
{
	ext2_inode_priv_t *priv = f->inode->priv;
	uint64_t size = ino_size(&priv->raw);
	off_t    new;
	if (whence == 0)      new = off;
	else if (whence == 1) new = f->pos + off;
	else if (whence == 2) new = (off_t)size + off;
	else return -EINVAL;
	if (new < 0) return -EINVAL;
	f->pos = new;
	return new;
}

/* ── write support ───────────────────────────────────────────── */

/* Block/inode bitmap addresses, combining the ext4 64BIT high halves. */
static uint64_t bgd_block_bitmap(ext2_fs_t *fs, const ext2_bgd_t *b)
{
	uint64_t a = b->bg_block_bitmap_lo;
	if (fs->desc_size >= 64) a |= (uint64_t)b->bg_block_bitmap_hi << 32;
	return a;
}
static uint64_t bgd_inode_bitmap(ext2_fs_t *fs, const ext2_bgd_t *b)
{
	uint64_t a = b->bg_inode_bitmap_lo;
	if (fs->desc_size >= 64) a |= (uint64_t)b->bg_inode_bitmap_hi << 32;
	return a;
}

static uint64_t bgd_inode_table(ext2_fs_t *fs, const ext2_bgd_t *b)
{
	uint64_t a = b->bg_inode_table_lo;
	if (fs->desc_size >= 64) a |= (uint64_t)b->bg_inode_table_hi << 32;
	return a;
}

static uint32_t bgd_free_blocks(ext2_fs_t *fs, const ext2_bgd_t *b)
{
	return b->bg_free_blocks_count_lo | (fs->desc_size >= 64 ? (uint32_t)b->bg_free_blocks_count_hi << 16 : 0);
}

static void bgd_set_free_blocks(ext2_fs_t *fs, ext2_bgd_t *b, uint32_t n)
{
	b->bg_free_blocks_count_lo = (uint16_t)n;
	if (fs->desc_size >= 64) b->bg_free_blocks_count_hi = (uint16_t)(n >> 16);
}

static uint32_t bgd_itable_unused(ext2_fs_t *fs, const ext2_bgd_t *b)
{
	return b->bg_itable_unused_lo | (fs->desc_size >= 64 ? (uint32_t)b->bg_itable_unused_hi << 16 : 0);
}

static void bgd_set_itable_unused(ext2_fs_t *fs, ext2_bgd_t *b, uint32_t n)
{
	b->bg_itable_unused_lo = (uint16_t)n;
	if (fs->desc_size >= 64) b->bg_itable_unused_hi = (uint16_t)(n >> 16);
}

/* A bitmap of group g changed, and with it the group's descriptor (in block be),
 * which counts what is free and holds the bitmap's checksum. */
static void bbitmap_dirty(ext2_fs_t *fs, uint32_t g, bc_ent_t *be, bc_ent_t *me)
{
	bdirty_csum(fs, me, CSUM_BBITMAP, g);
	mdirty(fs, be);
}

static void ibitmap_dirty(ext2_fs_t *fs, uint32_t g, bc_ent_t *be, bc_ent_t *me)
{
	bdirty_csum(fs, me, CSUM_IBITMAP, g);
	mdirty(fs, be);
}

static int bgd_loc(void *ctx, uint32_t g, uint64_t loc[3])
{
	ext2_fs_t *fs = ctx;
	bc_ent_t *be;
	ext2_bgd_t *b = bgd_get(fs, g, &be);
	if (!b) return -1;
	loc[0] = bgd_block_bitmap(fs, b);
	loc[1] = bgd_inode_bitmap(fs, b);
	loc[2] = bgd_inode_table(fs, b);
	return 0;
}

/* Group g's block bitmap. A BLOCK_UNINIT group's was never written: it is built
 * from the layout, as Linux's ext4_init_block_bitmap and e2fsprogs do, and
 * written from then on (flag cleared, free count from the bitmap, as Linux's
 * ext4_mb_mark_diskspace_used). fs holds it until another is asked for. Caller
 * holds fs->lock. */
static bc_ent_t *bbitmap_get(ext2_fs_t *fs, uint32_t g, ext2_bgd_t *bgd, bc_ent_t *be)
{
	if (fs->bm && fs->bm_group == g) return fs->bm;
	if (fs->bm) bput(fs, fs->bm);
	fs->bm = NULL;
	fs->bm_group = g;
	uint64_t at = bgd_block_bitmap(fs, bgd);
	if (!fs->csum || !(bgd->bg_flags & EXT4_BG_BLOCK_UNINIT)) return fs->bm = bget(fs, at);
	uint8_t *tmp = ext2_alloc_page();
	if (!tmp) return NULL;
	int64_t nfree = ext4_block_bitmap_init(&fs->geom, g, tmp, bgd_loc, fs);
	bc_ent_t *me = fs->bm = nfree < 0 ? NULL : bnew(fs, at);
	if (me) {
		memcpy(me->buf, tmp, fs->block_size);
		uint32_t was = bgd_free_blocks(fs, bgd);
		if (was != (uint64_t)nfree) {
			kprintf(KERN_WARN "ext2: group %u: %u free blocks by its descriptor, %lu by its layout\n",
			        g, was, (unsigned long)nfree);
			fs->free_blocks = fs->free_blocks - was + (uint64_t)nfree;
			fs->sb_dirty = 1;
		}
		bgd_set_free_blocks(fs, bgd, (uint32_t)nfree);
		bgd->bg_flags &= (uint16_t)~EXT4_BG_BLOCK_UNINIT;
		bbitmap_dirty(fs, g, be, me);
	}
	ext2_free_page(tmp);
	return me;
}

/* Group g's inode bitmap. An INODE_UNINIT group's is all free (Linux's
 * ext4_read_inode_bitmap); alloc_inode clears the flag when it takes one. */
static bc_ent_t *ibitmap_get(ext2_fs_t *fs, ext2_bgd_t *bgd)
{
	uint64_t at = bgd_inode_bitmap(fs, bgd);
	if (!fs->csum || !(bgd->bg_flags & EXT4_BG_INODE_UNINIT)) return bget(fs, at);
	bc_ent_t *me = bnew(fs, at);
	if (me) ext4_inode_bitmap_init(&fs->geom, me->buf);
	return me;
}

static uint32_t first_clear(const uint8_t *bmp, uint32_t from, uint32_t lim)
{
	for (uint32_t i = from; i < lim; ) {
		if (!(i & 7) && bmp[i / 8] == 0xFF) { i += 8; continue; }
		if (!(bmp[i / 8] & (1u << (i & 7)))) return i;
		i++;
	}
	return lim;
}

static int blk_meta(ext2_fs_t *fs, const ext2_bgd_t *b, uint64_t blk)
{
	uint64_t itab = b->bg_inode_table_lo;
	if (fs->desc_size >= 64) itab |= (uint64_t)b->bg_inode_table_hi << 32;
	uint64_t itab_n = ((uint64_t)fs->inodes_per_group * fs->inode_size + fs->block_size - 1) / fs->block_size;
	uint64_t gdt_n = ((uint64_t)fs->num_groups * fs->desc_size + fs->block_size - 1) / fs->block_size;
	return blk == bgd_block_bitmap(fs, b) || blk == bgd_inode_bitmap(fs, b) ||
	       (blk >= itab && blk < itab + itab_n) || blk <= fs->first_data_block + gdt_n;
}

/* Take a free block in group g, at bit goal if free, else the next free one. */
static uint32_t block_take(ext2_fs_t *fs, uint32_t g, uint32_t goal)
{
	bc_ent_t *be;
	ext2_bgd_t *bgd = bgd_get(fs, g, &be);
	if (!bgd) return 0;
	if (bgd_free_blocks(fs, bgd) == 0) return 0;
	bc_ent_t *me = bbitmap_get(fs, g, bgd, be);
	if (!me) return 0;

	uint32_t lim = fs->blocks_per_group;
	uint64_t past = fs->total_blocks - fs->first_data_block - (uint64_t)g * lim;
	if (past < lim) lim = (uint32_t)past;
	uint32_t i;
	for (;;) {
		i = first_clear(me->buf, goal, lim);
		if (i >= lim) i = first_clear(me->buf, 0, goal < lim ? goal : lim);
		if (i >= lim) break;
		if (!blk_meta(fs, bgd, (uint64_t)g * fs->blocks_per_group + fs->first_data_block + i)) break;
		/* a damaged bitmap must not hand out the inode table */
		kprintf(KERN_ERR "ext2: bitmap of group %u frees metadata, run e2fsck\n", g);
		me->buf[i / 8] |= (1u << (i & 7));
		bbitmap_dirty(fs, g, be, me);
	}
	uint32_t got = 0;
	if (i < lim && !(me->buf[i / 8] & (1u << (i & 7)))) {
		me->buf[i / 8] |= (1u << (i & 7));
		bgd_set_free_blocks(fs, bgd, bgd_free_blocks(fs, bgd) - 1);
		bbitmap_dirty(fs, g, be, me);
		fs->free_blocks--;
		fs->sb_dirty = 1;
		got = g * fs->blocks_per_group + fs->first_data_block + i;
	}
	return got;
}

/* meta: metadata reaches its place only after the commit, so when nothing else is
 * left it may have a block freed since the last one. File contents (and what
 * fallocate sets aside for them) are written before it, onto what the disk still
 * gives to the old file: for them those blocks are not free yet, frees_commit first. */
static uint32_t alloc_block(ext2_fs_t *fs, uint32_t pref_group, int meta)
{
	if (fs->goal > fs->first_data_block && fs->goal < fs->total_blocks) {
		uint64_t rel = fs->goal - fs->first_data_block;
		uint32_t b = block_take(fs, (uint32_t)(rel / fs->blocks_per_group),
		                        (uint32_t)(rel % fs->blocks_per_group));
		if (b) { fs->goal = (uint64_t)b + 1; return b; }
	}
	for (uint32_t gi = 0; gi < fs->num_groups; gi++) {
		uint32_t b = block_take(fs, (pref_group + gi) % fs->num_groups, 0);
		if (b) { fs->goal = (uint64_t)b + 1; return b; }
	}
	if (!meta || !pend_any(fs)) return 0;
	ext2_pend_t *p = fs->pend;
	if (!p->n) {
		fs->pend = p->next;
		ext2_free_page(p);
		p = fs->pend;
	}
	/* the bitmap still has it as in use, which it now is again */
	uint32_t b = (uint32_t)(p->e[p->n - 1].start + --p->e[p->n - 1].len);
	if (!p->e[p->n - 1].len) p->n--;
	fs->free_blocks--;
	fs->sb_dirty = 1;
	return b;
}

/* The disk is full but for blocks freed since the last commit: make one, after which
 * they are anyone's. 1 if another try makes sense. Caller holds no lock. */
#define FULL_TRIES 3   /* others may be quicker to take them */
static int frees_commit(ext2_fs_t *fs)
{
	ext2_flush(fs, 0);
	return !fs->aborted && !fs->frozen;
}

static void free_block(ext2_fs_t *fs, uint64_t blkno)
{
	/* a block the filesystem keeps for itself is never freed, whatever map
	 * named it (the system zone, ext2_blocks_ok, says where the bounds are) */
	if (!blkno || !ext2_blocks_check(fs, blkno, 1)) return;
	/* before the block can be handed out again: its old contents are garbage now,
	 * and a mapping that still has the page must not see the next file's data */
	bc_forget(fs, blkno);
	if (!(++fs->free_ops & 1023)) {
		cond_resched();             /* a big file frees millions: let others run */
	}
	fs->free_blocks++;
	fs->sb_dirty = 1;
	ext2_pend_t *p = fs->pend;
	if (p->n && p->e[p->n - 1].start + p->e[p->n - 1].len == blkno) { p->e[p->n - 1].len++; return; }
	if (p->n == EXT2_PEND_N) {
		ext2_pend_t *more = (ext2_pend_t *)ext2_alloc_page();
		if (more) {
			more->n = 0;
			more->next = p;
			fs->pend = more;
		} else {
			pend_apply(fs);   /* no memory at all: reused too early rather than never */
		}
		p = fs->pend;
	}
	p->e[p->n].start = blkno;
	p->e[p->n++].len = 1;
}

static uint32_t alloc_inode(ext2_fs_t *fs, uint32_t pref_group, int isdir)
{
	for (uint32_t gi = 0; gi < fs->num_groups; gi++) {
		uint32_t g = (pref_group + gi) % fs->num_groups;
		bc_ent_t *be;
		ext2_bgd_t *bgd = bgd_get(fs, g, &be);
		if (!bgd) continue;
		if (bgd->bg_free_inodes_count_lo == 0) continue;
		bc_ent_t *me = ibitmap_get(fs, bgd);
		if (!me) continue;
		uint32_t i = first_clear(me->buf, 0, fs->inodes_per_group);
		while (i < fs->inodes_per_group && g == 0 && i + 1 < fs->first_ino) {
			/* never a reserved inode, such as the journal's */
			kprintf(KERN_ERR "ext2: inode bitmap frees reserved inode %u, run e2fsck\n", i + 1);
			me->buf[i / 8] |= (1u << (i & 7));
			ibitmap_dirty(fs, g, be, me);
			i = first_clear(me->buf, i + 1, fs->inodes_per_group);
		}
		uint32_t ino = 0;
		if (i < fs->inodes_per_group) {
			me->buf[i / 8] |= (1u << (i & 7));
			if (fs->csum) {
				/* as Linux's __ext4_new_inode: the group is initialised now, and the
				 * table counts as used up to this inode, which fsck then reads */
				uint32_t used = fs->inodes_per_group - bgd_itable_unused(fs, bgd);
				if (bgd->bg_flags & EXT4_BG_INODE_UNINIT) {
					bgd->bg_flags &= (uint16_t)~EXT4_BG_INODE_UNINIT;
					used = 0;
				}
				if (i + 1 > used) bgd_set_itable_unused(fs, bgd, fs->inodes_per_group - (i + 1));
				if (bgd->bg_flags & EXT4_BG_BLOCK_UNINIT) bbitmap_get(fs, g, bgd, be);   /* Linux initialises it here too */
			}
			bgd->bg_free_inodes_count_lo--;
			if (isdir) bgd->bg_used_dirs_count_lo++;
			ibitmap_dirty(fs, g, be, me);
			fs->free_inodes--;
			fs->sb_dirty = 1;
			ino = g * fs->inodes_per_group + i + 1;
		}
		bput(fs, me);
		if (ino) return ino;
	}
	return 0;
}

static void free_inode(ext2_fs_t *fs, uint32_t ino, int isdir)
{
	if (ino < 2 || ino > fs->total_inodes) return;
	uint32_t g   = (ino - 1) / fs->inodes_per_group;
	uint32_t bit = (ino - 1) % fs->inodes_per_group;
	bc_ent_t *be;
	ext2_bgd_t *bgd = bgd_get(fs, g, &be);
	if (!bgd) return;
	if (fs->csum && (bgd->bg_flags & EXT4_BG_INODE_UNINIT)) {   /* nothing there was ever in use */
		kprintf(KERN_ERR "ext2: bad free of inode %u, run e2fsck\n", ino);
		return;
	}
	bc_ent_t *me = ibitmap_get(fs, bgd);
	if (me) {
		me->buf[bit / 8] &= ~(1u << (bit & 7));
		bgd->bg_free_inodes_count_lo++;
		if (isdir && bgd->bg_used_dirs_count_lo) bgd->bg_used_dirs_count_lo--;
		ibitmap_dirty(fs, g, be, me);
		bput(fs, me);
		fs->free_inodes++;
		fs->sb_dirty = 1;
	}
}

/* Whether the inode bitmap says ino is in use. */
static int inode_used(ext2_fs_t *fs, uint32_t ino)
{
	uint32_t bit = (ino - 1) % fs->inodes_per_group;
	bc_ent_t *be;
	ext2_bgd_t *bgd = bgd_get(fs, (ino - 1) / fs->inodes_per_group, &be);
	if (!bgd || (fs->csum && (bgd->bg_flags & EXT4_BG_INODE_UNINIT))) return 0;
	bc_ent_t *me = ibitmap_get(fs, bgd);
	int used = me && (me->buf[bit / 8] >> (bit & 7) & 1);
	if (me) bput(fs, me);
	return used;
}

/* Allocate and link a physical block at logical position lbn in inode.
 * Modifies *in in memory; caller must write_inode afterwards. */
static bc_ent_t *ino_zero_block(ext2_fs_t *fs, ext2_inode_priv_t *p, uint64_t phys, uint32_t lbn);

/* A file's data block: allocated and, for the contents of a file, its cache page
 * zeroed and dirty BEFORE any pointer to it is stored. Readers walk the block
 * map without fs->lock: with the pointer first, one reading the hole meanwhile
 * missed the cache and read the block's old contents from the disk, another
 * file's deleted data (shown on Casper: a reader of a sparse file being filled
 * saw a removed file's bytes). Directory and other metadata blocks (file NULL)
 * are set up by their callers through the journal and are not touched here. */
static uint32_t leaf_alloc(ext2_fs_t *fs, uint32_t pg, uint32_t key, ext2_inode_priv_t *file)
{
	uint32_t b = alloc_block(fs, pg, !file);
	if (b && file) {
		bc_ent_t *z = ino_zero_block(fs, file, b, key);
		if (z) bput(fs, z);
	}
	return b;
}

/* Single indirect: i_block[12] points to one block of ppp pointers. */
static uint32_t inode_alloc_ind1(ext2_fs_t *fs, ext2_inode_t *in, uint32_t pg, uint32_t ppp, uint32_t lbn,
                                 uint32_t key, ext2_inode_priv_t *file)
{
	uint8_t *tmp = ext2_alloc_page();
	if (!tmp) return 0;
	if (!in->i_block[12]) {
		uint32_t ib = alloc_block(fs, pg, 1);
		if (!ib) { ext2_free_page(tmp); return 0; }
		memset(tmp, 0, fs->block_size);
		in->i_block[12] = ib;
		in->i_blocks_lo += (uint32_t)fs->sectors_per_block;
		write_block(fs, ib, tmp);   /* the next alloc may fail and leave it linked */
	} else if (read_block(fs, in->i_block[12], tmp) != 0) {
		ext2_free_page(tmp); return 0;
	}
	uint32_t *ptrs = (uint32_t *)tmp;
	if (!ptrs[lbn]) {
		uint32_t b = leaf_alloc(fs, pg, key, file);
		if (!b) { ext2_free_page(tmp); return 0; }
		ptrs[lbn] = b;
		in->i_blocks_lo += (uint32_t)fs->sectors_per_block;
		write_block(fs, in->i_block[12], tmp);
	}
	uint32_t r = ptrs[lbn];
	ext2_free_page(tmp);
	return r;
}

/* Double indirect: i_block[13] -> block of pointers -> block of pointers. */
static uint32_t inode_alloc_ind2(ext2_fs_t *fs, ext2_inode_t *in, uint32_t pg, uint32_t ppp, uint32_t lbn,
                                 uint32_t key, ext2_inode_priv_t *file)
{
	uint8_t *t1 = ext2_alloc_page(), *t2 = ext2_alloc_page();
	if (!t1 || !t2) { ext2_free_page(t1); ext2_free_page(t2); return 0; }
	if (!in->i_block[13]) {
		uint32_t ib = alloc_block(fs, pg, 1);
		if (!ib) { ext2_free_page(t1); ext2_free_page(t2); return 0; }
		memset(t1, 0, fs->block_size);
		in->i_block[13] = ib;
		in->i_blocks_lo += (uint32_t)fs->sectors_per_block;
		write_block(fs, ib, t1);
	} else if (read_block(fs, in->i_block[13], t1) != 0) {
		ext2_free_page(t1); ext2_free_page(t2); return 0;
	}
	uint32_t *l1 = (uint32_t *)t1;
	uint32_t l1i = lbn / ppp, l2i = lbn % ppp;
	if (!l1[l1i]) {
		uint32_t ib = alloc_block(fs, pg, 1);
		if (!ib) { ext2_free_page(t1); ext2_free_page(t2); return 0; }
		memset(t2, 0, fs->block_size);
		l1[l1i] = ib;
		in->i_blocks_lo += (uint32_t)fs->sectors_per_block;
		write_block(fs, in->i_block[13], t1);
		write_block(fs, ib, t2);
	} else if (read_block(fs, l1[l1i], t2) != 0) {
		ext2_free_page(t1); ext2_free_page(t2); return 0;
	}
	uint32_t *l2 = (uint32_t *)t2;
	if (!l2[l2i]) {
		uint32_t b = leaf_alloc(fs, pg, key, file);
		if (!b) { ext2_free_page(t1); ext2_free_page(t2); return 0; }
		l2[l2i] = b;
		in->i_blocks_lo += (uint32_t)fs->sectors_per_block;
		write_block(fs, l1[l1i], t2);
	}
	uint32_t r = l2[l2i];
	ext2_free_page(t1); ext2_free_page(t2);
	return r;
}

/* Triple indirect: i_block[14], three levels of pointer blocks. */
static uint32_t inode_alloc_ind3(ext2_fs_t *fs, ext2_inode_t *in, uint32_t pg, uint32_t ppp, uint32_t lbn,
                                 uint32_t key, ext2_inode_priv_t *file)
{
	uint8_t *t1 = ext2_alloc_page(), *t2 = ext2_alloc_page(), *t3 = ext2_alloc_page();
	if (!t1 || !t2 || !t3) {
		ext2_free_page(t1); ext2_free_page(t2); ext2_free_page(t3); return 0;
	}
	if (!in->i_block[14]) {
		uint32_t ib = alloc_block(fs, pg, 1);
		if (!ib) { ext2_free_page(t1); ext2_free_page(t2); ext2_free_page(t3); return 0; }
		memset(t1, 0, fs->block_size);
		in->i_block[14] = ib;
		in->i_blocks_lo += (uint32_t)fs->sectors_per_block;
		write_block(fs, ib, t1);
	} else if (read_block(fs, in->i_block[14], t1) != 0) {
		ext2_free_page(t1); ext2_free_page(t2); ext2_free_page(t3); return 0;
	}
	uint32_t *l1 = (uint32_t *)t1;
	uint32_t l1i = lbn / (ppp * ppp);
	uint32_t l2i = (lbn / ppp) % ppp;
	uint32_t l3i = lbn % ppp;
	if (!l1[l1i]) {
		uint32_t ib = alloc_block(fs, pg, 1);
		if (!ib) { ext2_free_page(t1); ext2_free_page(t2); ext2_free_page(t3); return 0; }
		memset(t2, 0, fs->block_size);
		l1[l1i] = ib;
		in->i_blocks_lo += (uint32_t)fs->sectors_per_block;
		write_block(fs, in->i_block[14], t1);
		write_block(fs, ib, t2);
	} else if (read_block(fs, l1[l1i], t2) != 0) {
		ext2_free_page(t1); ext2_free_page(t2); ext2_free_page(t3); return 0;
	}
	uint32_t *l2 = (uint32_t *)t2;
	if (!l2[l2i]) {
		uint32_t ib = alloc_block(fs, pg, 1);
		if (!ib) { ext2_free_page(t1); ext2_free_page(t2); ext2_free_page(t3); return 0; }
		memset(t3, 0, fs->block_size);
		l2[l2i] = ib;
		in->i_blocks_lo += (uint32_t)fs->sectors_per_block;
		write_block(fs, l1[l1i], t2);
		write_block(fs, ib, t3);
	} else if (read_block(fs, l2[l2i], t3) != 0) {
		ext2_free_page(t1); ext2_free_page(t2); ext2_free_page(t3); return 0;
	}
	uint32_t *l3 = (uint32_t *)t3;
	if (!l3[l3i]) {
		uint32_t b = leaf_alloc(fs, pg, key, file);
		if (!b) { ext2_free_page(t1); ext2_free_page(t2); ext2_free_page(t3); return 0; }
		l3[l3i] = b;
		in->i_blocks_lo += (uint32_t)fs->sectors_per_block;
		write_block(fs, l2[l2i], t3);
	}
	uint32_t r = l3[l3i];
	ext2_free_page(t1); ext2_free_page(t2); ext2_free_page(t3);
	return r;
}

/* file: the block is for its contents. NULL: for a directory or a symlink's target. */
static uint32_t inode_alloc_block_how(ext2_fs_t *fs, ext2_inode_t *in, uint32_t ino, uint32_t lbn,
                                      ext2_inode_priv_t *file)
{
	uint32_t key = lbn;
	uint32_t pg = (ino - 1) / fs->inodes_per_group;
	uint32_t ppp = fs->block_size / 4; /* pointers per block */

	/* Direct */
	if (lbn < 12) {
		if (in->i_block[lbn]) return in->i_block[lbn];
		uint32_t b = leaf_alloc(fs, pg, key, file);
		if (!b) return 0;
		in->i_block[lbn] = b;
		in->i_blocks_lo += (uint32_t)fs->sectors_per_block;
		return b;
	}
	lbn -= 12;

	/* Single indirect */
	if (lbn < ppp)
		return inode_alloc_ind1(fs, in, pg, ppp, lbn, key, file);
	lbn -= ppp;

	/* Double indirect */
	if (lbn < ppp * ppp)
		return inode_alloc_ind2(fs, in, pg, ppp, lbn, key, file);
	lbn -= ppp * ppp;

	/* Triple indirect */
	return inode_alloc_ind3(fs, in, pg, ppp, lbn, key, file);
}

static uint32_t inode_alloc_block(ext2_fs_t *fs, ext2_inode_t *in, uint32_t ino, uint32_t lbn)
{
	return inode_alloc_block_how(fs, in, ino, lbn, NULL);
}

/* ── extent trees: append and free ───────────────────────────── */

#define EXT4_EXT_MAGIC 0xF30A

static inline uint64_t ext_start(const ext4_extent_t *x)
{
	return (uint64_t)x->ee_start_hi << 32 | x->ee_start_lo;
}

/* ee_len past 32768 marks an unwritten extent of ee_len - 32768 blocks */
static inline uint32_t ext_len(const ext4_extent_t *x)
{
	return x->ee_len > 32768 ? x->ee_len - 32768u : x->ee_len;
}

static void ext_put(ext4_extent_t *x, uint32_t lbn, uint64_t b)
{
	x->ee_block    = lbn;
	x->ee_len      = 1;
	x->ee_start_hi = (uint16_t)(b >> 32);
	x->ee_start_lo = (uint32_t)b;
}

static void ext_block_dirty(ext2_fs_t *fs, uint32_t ino, const ext2_inode_t *in, bc_ent_t *e)
{
	bdirty_csum(fs, e, CSUM_EXTENT, ino_seed(fs, ino, in));
}

/* Logical block lbn, past every block mapped, of an extent-mapped inode gets a
 * new block: the last extent grows when the block follows it on disk, else a new
 * extent goes in the last leaf. A full root (in the inode) moves down to a leaf
 * block of its own, as Linux's ext4_ext_grow_indepth; a full leaf block gets a
 * new sibling while its parent has room. Directories grow this way (their
 * blocks always come past the end); a regular file's tree is changed by
 * ext_map_write and the functions below it. Modifies *in; caller writes the inode. 0 if no
 * block, no room, or a tree this cannot follow. Caller holds fs->lock. */
static uint64_t ext_append(ext2_fs_t *fs, uint32_t ino, ext2_inode_t *in, uint32_t lbn)
{
	uint32_t pg = (ino - 1) / fs->inodes_per_group, spb = fs->sectors_per_block;
	uint16_t blk_max = (uint16_t)((fs->block_size - sizeof(ext4_eh_t)) / sizeof(ext4_extent_t));
	ext4_eh_t *root = (ext4_eh_t *)in->i_block, *ph[5];
	bc_ent_t *pe[5] = { NULL };   /* the block of each level; the root has none */
	uint64_t b = 0, nb = 0;
	int depth = root->eh_depth;
	if (root->eh_magic != EXT4_EXT_MAGIC || depth > 4 || root->eh_max > 4 || root->eh_entries > root->eh_max)
		return 0;
	ph[0] = root;
	for (int d = 0; d < depth; d++) {   /* down the last index entries */
		if (!ph[d]->eh_entries) goto out;
		ext4_extent_idx_t *ix = (ext4_extent_idx_t *)(ph[d] + 1) + ph[d]->eh_entries - 1;
		if (!(pe[d + 1] = bget(fs, (uint64_t)ix->ei_leaf_hi << 32 | ix->ei_leaf_lo))) goto out;
		ph[d + 1] = (ext4_eh_t *)pe[d + 1]->buf;
		if (ph[d + 1]->eh_magic != EXT4_EXT_MAGIC || ph[d + 1]->eh_depth != depth - d - 1 ||
		    ph[d + 1]->eh_max > blk_max || ph[d + 1]->eh_entries > ph[d + 1]->eh_max)
			goto out;
	}
	ext4_eh_t *leaf = ph[depth];
	ext4_extent_t *last = leaf->eh_entries ? (ext4_extent_t *)(leaf + 1) + leaf->eh_entries - 1 : NULL;
	if (last) {
		if (lbn < last->ee_block + ext_len(last)) goto out;   /* only ever past the end */
		fs->goal = ext_start(last) + ext_len(last);           /* contiguous, so one extent */
	}
	if (!(b = alloc_block(fs, pg, 1))) goto out;
	if (last && last->ee_len < 32768 && b == ext_start(last) + last->ee_len && lbn == last->ee_block + last->ee_len) {
		last->ee_len++;
	} else if (leaf->eh_entries < leaf->eh_max) {
		ext_put((ext4_extent_t *)(leaf + 1) + leaf->eh_entries++, lbn, b);
	} else {
		/* the leaf is full: the extent goes in a new leaf block */
		ext4_eh_t *parent = depth ? ph[depth - 1] : NULL;
		if (parent && parent->eh_entries >= parent->eh_max) goto undo;
		bc_ent_t *ne = (nb = alloc_block(fs, pg, 1)) ? bnew(fs, nb) : NULL;
		if (!ne) goto undo;
		memset(ne->buf, 0, fs->block_size);
		ext4_eh_t *nh = (ext4_eh_t *)ne->buf;
		nh->eh_magic = EXT4_EXT_MAGIC;
		nh->eh_max   = blk_max;
		if (!parent) {
			/* the root's extents move down and the root indexes them */
			memcpy(nh + 1, root + 1, (size_t)root->eh_entries * sizeof(ext4_extent_t));
			nh->eh_entries = root->eh_entries;
			ext4_extent_idx_t *ix = (ext4_extent_idx_t *)(root + 1);
			uint32_t first = nh->eh_entries ? ((ext4_extent_t *)(nh + 1))->ee_block : 0;
			memset(ix, 0, sizeof(*ix));
			ix->ei_block   = first;
			ix->ei_leaf_lo = (uint32_t)nb;
			ix->ei_leaf_hi = (uint16_t)(nb >> 32);
			root->eh_entries = 1;
			root->eh_depth   = 1;
		} else {
			ext4_extent_idx_t *ix = (ext4_extent_idx_t *)(parent + 1) + parent->eh_entries++;
			memset(ix, 0, sizeof(*ix));
			ix->ei_block   = lbn;
			ix->ei_leaf_lo = (uint32_t)nb;
			ix->ei_leaf_hi = (uint16_t)(nb >> 32);
			if (depth > 1) ext_block_dirty(fs, ino, in, pe[depth - 1]);
		}
		ext_put((ext4_extent_t *)(nh + 1) + nh->eh_entries++, lbn, b);
		ext_block_dirty(fs, ino, in, ne);
		bput(fs, ne);
		in->i_blocks_lo += spb;   /* the new leaf */
		leaf = NULL;               /* left as it was */
	}
	in->i_blocks_lo += spb;
	if (leaf && depth) ext_block_dirty(fs, ino, in, pe[depth]);
	goto out;
undo:
	if (nb) free_block(fs, nb);
	free_block(fs, b);
	b = 0;
out:
	for (int d = 1; d <= depth; d++) if (pe[d]) bput(fs, pe[d]);
	return b;
}

/* Every block of an extent tree and the tree's own blocks go back. cap: the
 * entries the node can hold (4 in the inode); a header claiming more, or a
 * child at the wrong depth, is corrupt and its blocks are left alone. */
static void ext_free_tree(ext2_fs_t *fs, ext2_inode_t *in, const ext4_eh_t *h, uint32_t cap, int depth)
{
	uint32_t spb = fs->sectors_per_block;
	uint32_t n = h->eh_entries, maxn = (fs->block_size - sizeof(ext4_eh_t)) / sizeof(ext4_extent_t);
	if (h->eh_magic != EXT4_EXT_MAGIC || h->eh_depth != depth || depth > 4 ||
	    h->eh_max > cap || n > h->eh_max)
		return;
	if (h->eh_depth == 0) {
		const ext4_extent_t *x = (const ext4_extent_t *)(h + 1);
		for (uint32_t i = 0; i < n; i++)
			for (uint32_t k = 0; k < ext_len(&x[i]); k++) {
				free_block(fs, ext_start(&x[i]) + k);
				if (in->i_blocks_lo >= spb) in->i_blocks_lo -= spb;
			}
		return;
	}
	const ext4_extent_idx_t *ix = (const ext4_extent_idx_t *)(h + 1);
	for (uint32_t i = 0; i < n; i++) {
		uint64_t child = (uint64_t)ix[i].ei_leaf_hi << 32 | ix[i].ei_leaf_lo;
		if (!ext2_blocks_check(fs, child, 1)) continue;   /* never freed: it is not the file's */
		bc_ent_t *e = bget(fs, child);
		if (!e) continue;   /* unreadable: its blocks stay used, which fsck can mend */
		ext_free_tree(fs, in, (const ext4_eh_t *)e->buf, maxn, depth - 1);
		bput(fs, e);
		free_block(fs, child);
		if (in->i_blocks_lo >= spb) in->i_blocks_lo -= spb;
	}
}

/* ── extent trees: map, insert, remove ───────────────────────────
 * What Linux's fs/ext4/extents.c does for a regular file, in the pieces this
 * driver needs. ext_map_write follows ext4_ext_map_blocks (allocate in a hole,
 * convert an unwritten extent), ext_make_room ext4_ext_create_new_leaf with
 * ext4_ext_split and ext4_ext_grow_indepth, ext_merge_right
 * ext4_ext_try_to_merge_right, ext_remove_range ext4_ext_remove_space (with the
 * depth collapse of ext4_ext_try_to_merge_up), ext_fallocate the unwritten
 * extents of ext4_fallocate (EXT4_GET_BLOCKS_CREATE_UNWRIT_EXT).
 * Everything runs under fs->lock. A change of the root is a change of the inode,
 * which the caller writes; a changed tree block gets its checksum here. */

#define EXT_INIT_MAX_LEN   32768u   /* the longest written extent; ee_len above it marks an unwritten one */
#define EXT_UNWRIT_MAX_LEN 32767u   /* the longest unwritten extent (ee_len = len + 32768) */
#define EXT_DEPTH_MAX      4

/* The way down to the leaf that holds (or would hold) a logical block */
typedef struct {
	bc_ent_t  *e[EXT_DEPTH_MAX + 1];   /* block of each level; the root (level 0) is in the inode */
	ext4_eh_t *h[EXT_DEPTH_MAX + 1];
	int        pos[EXT_DEPTH_MAX + 1]; /* index: the child taken; leaf: last extent starting at or before the block, -1 if none */
	int        depth;
} ext_path_t;

static inline ext4_extent_t *ext_at(ext4_eh_t *h, int i) { return (ext4_extent_t *)(h + 1) + i; }
static inline ext4_extent_idx_t *idx_at(ext4_eh_t *h, int i) { return (ext4_extent_idx_t *)(h + 1) + i; }
static inline uint64_t idx_leaf(const ext4_extent_idx_t *ix) { return (uint64_t)ix->ei_leaf_hi << 32 | ix->ei_leaf_lo; }
static inline int ext_is_unwritten(const ext4_extent_t *x) { return x->ee_len > EXT_INIT_MAX_LEN; }
static inline uint32_t ext_blk_max(const ext2_fs_t *fs) { return (fs->block_size - sizeof(ext4_eh_t)) / sizeof(ext4_extent_t); }

static void ext_set(ext4_extent_t *x, uint64_t lbn, uint32_t len, uint64_t pb, int unwritten)
{
	x->ee_block    = (uint32_t)lbn;
	x->ee_len      = (uint16_t)(len + (unwritten ? EXT_INIT_MAX_LEN : 0));
	x->ee_start_hi = (uint16_t)(pb >> 32);
	x->ee_start_lo = (uint32_t)pb;
}

/* A node read from disk is trusted only after its header is checked: a forged
 * eh_max or depth must not walk the entries off the page. */
static int ext_node_ok(const ext4_eh_t *h, int depth, uint32_t cap)
{
	return h->eh_magic == EXT4_EXT_MAGIC && h->eh_depth == depth && h->eh_max <= cap &&
	       h->eh_entries <= h->eh_max;
}

static void ext_path_put(ext2_fs_t *fs, ext_path_t *p)
{
	for (int d = 1; d <= EXT_DEPTH_MAX; d++)
		if (p->e[d]) { bput(fs, p->e[d]); p->e[d] = NULL; }
}

/* Linux ext4_find_extent: at each level the last index entry starting at or
 * before lbn (the first if there is none), then in the leaf the last extent
 * starting at or before it. The blocks stay held until ext_path_put. */
static int ext_path_find(ext2_fs_t *fs, ext2_inode_t *in, uint32_t lbn, ext_path_t *p)
{
	ext4_eh_t *h = (ext4_eh_t *)in->i_block;
	memset(p, 0, sizeof *p);
	if (h->eh_depth > EXT_DEPTH_MAX || !ext_node_ok(h, h->eh_depth, 4)) return -EIO;
	p->depth = h->eh_depth;
	p->h[0] = h;
	for (int d = 0; d < p->depth; d++) {
		h = p->h[d];
		if (!h->eh_entries) goto bad;
		int i = 0;
		while (i + 1 < h->eh_entries && idx_at(h, i + 1)->ei_block <= lbn) i++;
		p->pos[d] = i;
		if (!ext2_blocks_check(fs, idx_leaf(idx_at(h, i)), 1)) goto bad;
		bc_ent_t *e = bget(fs, idx_leaf(idx_at(h, i)));
		if (!e) goto bad;
		p->e[d + 1] = e;
		p->h[d + 1] = (ext4_eh_t *)e->buf;
		if (!ext_node_ok(p->h[d + 1], p->depth - d - 1, ext_blk_max(fs))) goto bad;
	}
	h = p->h[p->depth];
	/* every extent of the leaf: writes, truncates and punches walk on from
	 * the position, and none may reach into the metadata */
	for (int k = 0; k < h->eh_entries; k++)
		if (!ext2_blocks_check(fs, ext_start(ext_at(h, k)), ext_len(ext_at(h, k)))) goto bad;
	int i = -1;
	while (i + 1 < h->eh_entries && ext_at(h, i + 1)->ee_block <= lbn) i++;
	p->pos[p->depth] = i;
	return 0;
bad:
	ext_path_put(fs, p);
	return -EIO;
}

/* The first block of the extent after the path's position, or the end of the
 * block space if there is none: where a hole at the path ends. */
static uint64_t ext_next_start(ext_path_t *p)
{
	ext4_eh_t *h = p->h[p->depth];
	if (p->pos[p->depth] + 1 < h->eh_entries) return ext_at(h, p->pos[p->depth] + 1)->ee_block;
	for (int d = p->depth - 1; d >= 0; d--)
		if (p->pos[d] + 1 < p->h[d]->eh_entries) return idx_at(p->h[d], p->pos[d] + 1)->ei_block;
	return 0x100000000ull;
}

/* Linux ext4_ext_correct_indexes: an index entry holds the first block of its
 * child, so a changed first entry is carried up for as long as it is the first
 * of its own node. */
static void ext_sync_keys(ext2_fs_t *fs, uint32_t ino, const ext2_inode_t *in, ext_path_t *p)
{
	for (int d = p->depth; d >= 1; d--) {
		ext4_eh_t *h = p->h[d];
		if (!h->eh_entries) break;
		uint32_t key = d == p->depth ? ext_at(h, 0)->ee_block : idx_at(h, 0)->ei_block;
		ext4_extent_idx_t *ix = idx_at(p->h[d - 1], p->pos[d - 1]);
		if (ix->ei_block == key) break;
		ix->ei_block = key;
		if (d - 1 > 0) ext_block_dirty(fs, ino, in, p->e[d - 1]);
		if (p->pos[d - 1] != 0) break;
	}
}

/* Extents i and i+1 of a leaf that continue each other, logically and on disk
 * and in the same state, become one (Linux ext4_ext_try_to_merge_right). */
static void ext_merge_right(ext4_eh_t *h, int i)
{
	if (i < 0 || i + 1 >= h->eh_entries) return;
	ext4_extent_t *a = ext_at(h, i), *b = ext_at(h, i + 1);
	uint32_t la = ext_len(a), lb = ext_len(b);
	int uw = ext_is_unwritten(a);
	if (uw != ext_is_unwritten(b) || (uint64_t)a->ee_block + la != b->ee_block ||
	    ext_start(a) + la != ext_start(b) || la + lb > (uw ? EXT_UNWRIT_MAX_LEN : EXT_INIT_MAX_LEN))
		return;
	a->ee_len = (uint16_t)(la + lb + (uw ? EXT_INIT_MAX_LEN : 0));
	memmove(b, b + 1, (size_t)(h->eh_entries - i - 2) * sizeof *b);
	h->eh_entries--;
	memset(ext_at(h, h->eh_entries), 0, sizeof *b);
}

static void ext_leaf_insert(ext4_eh_t *h, int at, uint64_t lbn, uint32_t len, uint64_t pb, int uw)
{
	ext4_extent_t *x = ext_at(h, at);
	memmove(x + 1, x, (size_t)(h->eh_entries - at) * sizeof *x);
	ext_set(x, lbn, len, pb, uw);
	h->eh_entries++;
}

/* A new tree block: zeroed, with the header of an empty node of that depth */
static bc_ent_t *ext_new_node(ext2_fs_t *fs, uint32_t ino, int depth, uint64_t *nb)
{
	*nb = alloc_block(fs, (ino - 1) / fs->inodes_per_group, 1);
	if (!*nb) return NULL;
	bc_ent_t *e = bnew(fs, *nb);
	if (!e) { free_block(fs, *nb); return NULL; }
	memset(e->buf, 0, fs->block_size);
	ext4_eh_t *h = (ext4_eh_t *)e->buf;
	h->eh_magic = EXT4_EXT_MAGIC;
	h->eh_max   = (uint16_t)ext_blk_max(fs);
	h->eh_depth = (uint16_t)depth;
	return e;
}

static void ext_idx_set(ext4_extent_idx_t *ix, uint32_t key, uint64_t blk)
{
	memset(ix, 0, sizeof *ix);
	ix->ei_block   = key;
	ix->ei_leaf_lo = (uint32_t)blk;
	ix->ei_leaf_hi = (uint16_t)(blk >> 32);
}

/* A full root moves down into a block of its own and indexes it (Linux
 * ext4_ext_grow_indepth): the tree is one level deeper. */
static int ext_grow(ext2_fs_t *fs, uint32_t ino, ext2_inode_t *in)
{
	ext4_eh_t *root = (ext4_eh_t *)in->i_block;
	uint64_t nb;
	if (root->eh_depth >= EXT_DEPTH_MAX) return -ENOSPC;
	bc_ent_t *e = ext_new_node(fs, ino, root->eh_depth, &nb);
	if (!e) return -ENOSPC;
	ext4_eh_t *nh = (ext4_eh_t *)e->buf;
	uint32_t key = !root->eh_entries ? 0 : root->eh_depth ? idx_at(root, 0)->ei_block : ext_at(root, 0)->ee_block;
	nh->eh_entries = root->eh_entries;
	memcpy(nh + 1, root + 1, (size_t)root->eh_entries * sizeof(ext4_extent_t));
	ext_block_dirty(fs, ino, in, e);
	bput(fs, e);
	memset(root + 1, 0, 4 * sizeof(ext4_extent_t));
	ext_idx_set(idx_at(root, 0), key, nb);
	root->eh_entries = 1;
	root->eh_depth++;
	in->i_blocks_lo += fs->sectors_per_block;
	return 0;
}

/* The upper half of the full block at level k goes to a new sibling, indexed in
 * the parent, which has room (Linux ext4_ext_split, which moves what follows the
 * insertion point; half and half is simpler and leaves both nodes non-empty, so
 * a failure later never leaves an empty node behind). */
static int ext_split(ext2_fs_t *fs, uint32_t ino, ext2_inode_t *in, ext_path_t *p, int k)
{
	ext4_eh_t *h = p->h[k], *par = p->h[k - 1];
	int n = h->eh_entries, half = n / 2;
	uint64_t nb;
	if (n < 2) return -EIO;
	bc_ent_t *e = ext_new_node(fs, ino, h->eh_depth, &nb);
	if (!e) return -ENOSPC;
	ext4_eh_t *nh = (ext4_eh_t *)e->buf;
	nh->eh_entries = (uint16_t)(n - half);
	memcpy(nh + 1, ext_at(h, half), (size_t)(n - half) * sizeof(ext4_extent_t));
	uint32_t key = h->eh_depth ? idx_at(nh, 0)->ei_block : ext_at(nh, 0)->ee_block;
	memset(ext_at(h, half), 0, (size_t)(n - half) * sizeof(ext4_extent_t));
	h->eh_entries = (uint16_t)half;
	int at = p->pos[k - 1] + 1;
	memmove(idx_at(par, at + 1), idx_at(par, at), (size_t)(par->eh_entries - at) * sizeof(ext4_extent_idx_t));
	ext_idx_set(idx_at(par, at), key, nb);
	par->eh_entries++;
	ext_block_dirty(fs, ino, in, e);
	bput(fs, e);
	ext_block_dirty(fs, ino, in, p->e[k]);
	if (k - 1 > 0) ext_block_dirty(fs, ino, in, p->e[k - 1]);
	in->i_blocks_lo += fs->sectors_per_block;
	return 0;
}

/* The leaf for lbn gets room for `need` more extents: split, and its parents as
 * far up as they are full, or the tree deepened. Returns with the path of lbn
 * held. Only the tree's shape has changed, so a failure here (ENOSPC for a tree
 * block) leaves the file as it was. */
static int ext_make_room(ext2_fs_t *fs, uint32_t ino, ext2_inode_t *in, uint32_t lbn, int need, ext_path_t *p)
{
	for (int tries = 0; tries < 2 * EXT_DEPTH_MAX + 4; tries++) {
		int r = ext_path_find(fs, in, lbn, p);
		if (r) return r;
		ext4_eh_t *leaf = p->h[p->depth];
		if (leaf->eh_max - leaf->eh_entries >= need) return 0;
		int k = p->depth;   /* the highest of the full nodes standing one on another from the leaf */
		while (k > 0 && p->h[k - 1]->eh_entries >= p->h[k - 1]->eh_max) k--;
		r = k == 0 ? ext_grow(fs, ino, in) : ext_split(fs, ino, in, p, k);
		ext_path_put(fs, p);
		if (r) return r;
	}
	return -EIO;
}

static int ext_same_state(const ext4_extent_t *x, int uw) { return ext_is_unwritten(x) == !!uw; }

/* Blocks pb.. (len of them) hold file blocks lbn.. in a hole of the file: they
 * extend the extent before or the one after when they continue it, else become
 * an extent of their own. Counts the blocks in i_blocks. */
static int ext_insert_run(ext2_fs_t *fs, uint32_t ino, ext2_inode_t *in, uint32_t lbn, uint64_t pb,
                          uint32_t len, int uw)
{
	ext_path_t p;
	int r = ext_make_room(fs, ino, in, lbn, 1, &p);
	if (r) return r;
	ext4_eh_t *h = p.h[p.depth];
	int i = p.pos[p.depth];
	ext4_extent_t *x = i >= 0 ? ext_at(h, i) : NULL;
	ext4_extent_t *nx = i + 1 < h->eh_entries ? ext_at(h, i + 1) : NULL;
	uint32_t max = uw ? EXT_UNWRIT_MAX_LEN : EXT_INIT_MAX_LEN;
	if (x && ext_same_state(x, uw) && (uint64_t)x->ee_block + ext_len(x) == lbn &&
	    ext_start(x) + ext_len(x) == pb && ext_len(x) + len <= max) {
		x->ee_len += (uint16_t)len;
		ext_merge_right(h, i);
	} else if (nx && ext_same_state(nx, uw) && (uint64_t)lbn + len == nx->ee_block &&
	           pb + len == ext_start(nx) && ext_len(nx) + len <= max) {
		ext_set(nx, lbn, ext_len(nx) + len, pb, uw);
	} else {
		ext_leaf_insert(h, i + 1, lbn, len, pb, uw);
		ext_merge_right(h, i + 1);
		ext_merge_right(h, i);
	}
	ext_sync_keys(fs, ino, in, &p);
	if (p.depth) ext_block_dirty(fs, ino, in, p.e[p.depth]);
	ext_path_put(fs, &p);
	in->i_blocks_lo += len * fs->sectors_per_block;
	return 0;
}

/* The written extent before / after a block split off an unwritten one, when
 * the block continues it */
static int ext_joins_prev(const ext4_extent_t *pv, uint32_t lbn, uint64_t pb)
{
	return pv && !ext_is_unwritten(pv) && (uint64_t)pv->ee_block + ext_len(pv) == lbn &&
	       ext_start(pv) + ext_len(pv) == pb && ext_len(pv) < EXT_INIT_MAX_LEN;
}

static int ext_joins_next(const ext4_extent_t *nx, uint32_t lbn, uint64_t pb)
{
	return nx && !ext_is_unwritten(nx) && nx->ee_block == lbn + 1 && ext_start(nx) == pb + 1 &&
	       ext_len(nx) < EXT_INIT_MAX_LEN;
}

/* File block lbn lies in an unwritten extent and is about to be written: that
 * one block becomes written, the extent splitting around it (Linux
 * ext4_ext_convert_to_initialized, for one block; the caller zeroes the block,
 * so a partial write leaves zeros in the rest, not what the disk held). Room for
 * the pieces is made first, so a full disk fails before anything changes. */
static int ext_convert(ext2_fs_t *fs, uint32_t ino, ext2_inode_t *in, uint32_t lbn)
{
	ext_path_t p;
	int r = ext_path_find(fs, in, lbn, &p);
	if (r) return r;
	ext4_extent_t *x = ext_at(p.h[p.depth], p.pos[p.depth]);
	uint32_t len = ext_len(x), s = x->ee_block;
	ext_path_put(fs, &p);
	if ((r = ext_make_room(fs, ino, in, lbn, len == 1 ? 0 : (lbn == s || lbn == s + len - 1) ? 1 : 2, &p)))
		return r;
	ext4_eh_t *h = p.h[p.depth];
	int i = p.pos[p.depth];
	x = ext_at(h, i);
	uint64_t p0 = ext_start(x), pb = p0 + (lbn - s);
	if (len == 1) {
		x->ee_len = 1;
	} else if (lbn == s) {
		ext_set(x, s + 1, len - 1, p0 + 1, 1);
		if (ext_joins_prev(i > 0 ? ext_at(h, i - 1) : NULL, lbn, pb)) ext_at(h, i - 1)->ee_len++;
		else ext_leaf_insert(h, i, lbn, 1, pb, 0);
	} else if (lbn == s + len - 1) {
		ext_set(x, s, len - 1, p0, 1);
		ext4_extent_t *nx = i + 1 < h->eh_entries ? ext_at(h, i + 1) : NULL;
		if (ext_joins_next(nx, lbn, pb)) ext_set(nx, lbn, ext_len(nx) + 1, pb, 0);
		else ext_leaf_insert(h, i + 1, lbn, 1, pb, 0);
	} else {
		ext_set(x, s, lbn - s, p0, 1);
		ext_leaf_insert(h, i + 1, lbn, 1, pb, 0);
		ext_leaf_insert(h, i + 2, (uint64_t)lbn + 1, s + len - lbn - 1, pb + 1, 1);
	}
	for (int k = 0; k < h->eh_entries; k++) ext_merge_right(h, k);   /* pieces that now touch their neighbours */
	ext_sync_keys(fs, ino, in, &p);
	if (p.depth) ext_block_dirty(fs, ino, in, p.e[p.depth]);
	ext_path_put(fs, &p);
	return 0;
}

/* The block for a write of file block lbn (Linux ext4_ext_map_blocks with
 * EXT4_GET_BLOCKS_CREATE): the one mapped, a new one in a hole, or the block of
 * an unwritten extent made written. *fresh: its contents are not the file's
 * yet, the caller zeroes it. An error other than -EIO leaves the file as it was. */
static void ext_prezero(ext2_fs_t *fs, ext2_inode_priv_t *file, uint64_t b, uint32_t lbn)
{
	bc_ent_t *z = ino_zero_block(fs, file, b, lbn);
	if (z) bput(fs, z);
}

static int ext_map_write(ext2_fs_t *fs, ext2_inode_priv_t *file, uint32_t lbn, uint64_t *phys, int *fresh)
{
	uint32_t ino = file->ino;
	ext2_inode_t *in = &file->raw;
	ext_path_t p;
	int r = ext_path_find(fs, in, lbn, &p);
	*fresh = 0;
	if (r) return r;
	int i = p.pos[p.depth];
	ext4_extent_t *x = i >= 0 ? ext_at(p.h[p.depth], i) : NULL;
	if (x && (uint64_t)lbn - x->ee_block < ext_len(x)) {
		*phys = ext_start(x) + (lbn - x->ee_block);
		int uw = ext_is_unwritten(x);
		ext_path_put(fs, &p);
		if (!uw) return 0;
		*fresh = 1;
		ext_prezero(fs, file, *phys, lbn);   /* an unwritten block holds old contents: zero before it reads as written */
		return ext_convert(fs, ino, in, lbn);
	}
	if (x) fs->goal = ext_start(x) + ext_len(x);   /* the block after the extent before it, as Linux's goal */
	ext_path_put(fs, &p);
	uint64_t b = alloc_block(fs, (ino - 1) / fs->inodes_per_group, 0);
	if (!b) return -ENOSPC;
	ext_prezero(fs, file, b, lbn);   /* zeroed before the extent links it, see leaf_alloc */
	if ((r = ext_insert_run(fs, ino, in, lbn, b, 1, 0))) {
		free_block(fs, b);
		return r;
	}
	*phys = b;
	*fresh = 1;
	return 0;
}

/* ── removing blocks from a tree ── */

typedef struct {
	ext2_fs_t    *fs;
	uint32_t      ino;
	ext2_inode_t *in;
	uint64_t      a, b;   /* the file blocks [a, b) go */
} ext_rm_t;

static void ext_free_run(ext_rm_t *c, uint64_t pb, uint64_t n)
{
	for (uint64_t k = 0; k < n; k++) {
		free_block(c->fs, pb + k);
		if (c->in->i_blocks_lo >= c->fs->sectors_per_block) c->in->i_blocks_lo -= c->fs->sectors_per_block;
	}
}

/* One leaf: an extent inside the range goes, one crossing an end of it is cut
 * there, and one holding the whole range splits in two (the caller made room). */
static int ext_rm_leaf(ext_rm_t *c, ext4_eh_t *h)
{
	for (int i = 0; i < h->eh_entries; ) {
		ext4_extent_t *x = ext_at(h, i);
		uint64_t s = x->ee_block, len = ext_len(x), end = s + len;
		if (end <= c->a || s >= c->b) { i++; continue; }
		int uw = ext_is_unwritten(x);
		uint64_t rs = s > c->a ? s : c->a, re = end < c->b ? end : c->b, p0 = ext_start(x);
		if (rs > s && re < end && h->eh_entries >= h->eh_max) return -ENOSPC;
		ext_free_run(c, p0 + (rs - s), re - rs);
		if (rs == s && re == end) {
			memmove(x, x + 1, (size_t)(h->eh_entries - i - 1) * sizeof *x);
			h->eh_entries--;
			memset(ext_at(h, h->eh_entries), 0, sizeof *x);
			continue;
		}
		if (rs == s) {
			ext_set(x, re, end - re, p0 + (re - s), uw);
		} else if (re == end) {
			ext_set(x, s, rs - s, p0, uw);
		} else {
			ext_set(x, s, rs - s, p0, uw);
			ext_leaf_insert(h, i + 1, re, end - re, p0 + (re - s), uw);
			i++;
		}
		i++;
	}
	return 0;
}

/* A node and below it: the empty children go back with their index entries, the
 * first block of a child that lost its front is kept in its entry. */
static int ext_rm_node(ext_rm_t *c, ext4_eh_t *h, bc_ent_t *self)
{
	ext2_fs_t *fs = c->fs;
	int r = 0;
	if (h->eh_depth == 0) {
		r = ext_rm_leaf(c, h);
	} else {
		for (int i = 0; i < h->eh_entries && !r; ) {
			ext4_extent_idx_t *ix = idx_at(h, i);
			uint64_t cend = i + 1 < h->eh_entries ? idx_at(h, i + 1)->ei_block : 0x100000000ull;
			if (cend <= c->a || ix->ei_block >= c->b) { i++; continue; }
			uint64_t blk = idx_leaf(ix);
			bc_ent_t *e = bget(fs, blk);
			ext4_eh_t *ch = e ? (ext4_eh_t *)e->buf : NULL;
			if (!e || !ext_node_ok(ch, h->eh_depth - 1, ext_blk_max(fs))) {
				if (e) bput(fs, e);
				return -EIO;
			}
			if (!(r = ext_rm_node(c, ch, e))) {
				if (!ch->eh_entries) {
					bput(fs, e);
					free_block(fs, blk);
					if (c->in->i_blocks_lo >= fs->sectors_per_block) c->in->i_blocks_lo -= fs->sectors_per_block;
					memmove(ix, ix + 1, (size_t)(h->eh_entries - i - 1) * sizeof *ix);
					h->eh_entries--;
					memset(idx_at(h, h->eh_entries), 0, sizeof *ix);
					continue;
				}
				ix->ei_block = ch->eh_depth ? idx_at(ch, 0)->ei_block : ext_at(ch, 0)->ee_block;
			}
			bput(fs, e);
			i++;
		}
	}
	if (self) ext_block_dirty(fs, c->ino, c->in, self);
	return r;
}

/* A root with one index entry whose node fits in the root takes the node's
 * entries itself and the tree is a level shallower; an empty root is a leaf
 * (Linux ext4_ext_try_to_merge_up and the end of ext4_ext_remove_space). */
static void ext_collapse(ext2_fs_t *fs, ext2_inode_t *in)
{
	ext4_eh_t *root = (ext4_eh_t *)in->i_block;
	while (root->eh_depth) {
		if (!root->eh_entries) { root->eh_depth = 0; return; }
		if (root->eh_entries != 1) return;
		uint64_t blk = idx_leaf(idx_at(root, 0));
		bc_ent_t *e = bget(fs, blk);
		if (!e) return;
		ext4_eh_t *ch = (ext4_eh_t *)e->buf;
		if (!ext_node_ok(ch, root->eh_depth - 1, ext_blk_max(fs)) || ch->eh_entries > root->eh_max) {
			bput(fs, e);
			return;
		}
		memset(root + 1, 0, 4 * sizeof(ext4_extent_t));
		memcpy(root + 1, ch + 1, (size_t)ch->eh_entries * sizeof(ext4_extent_t));
		root->eh_entries = ch->eh_entries;
		root->eh_depth   = ch->eh_depth;
		bput(fs, e);
		free_block(fs, blk);
		if (in->i_blocks_lo >= fs->sectors_per_block) in->i_blocks_lo -= fs->sectors_per_block;
	}
}

/* The file blocks [a, b) lose their blocks (Linux ext4_ext_remove_space; ext4's
 * truncate and punch hole are this). A range inside one extent splits it, which
 * needs a slot: made first, so ENOSPC leaves the file as it was. The blocks go
 * to the pending list (free_block), with the tree blocks that end up empty. */
static int ext_remove_range(ext2_fs_t *fs, uint32_t ino, ext2_inode_t *in, uint64_t a, uint64_t b)
{
	if (a >= b || a > 0xFFFFFFFFull) return 0;
	if (b > 0x100000000ull) b = 0x100000000ull;
	ext_path_t p;
	int r = ext_path_find(fs, in, (uint32_t)a, &p);
	if (r) return r;
	int i = p.pos[p.depth];
	ext4_extent_t *x = i >= 0 ? ext_at(p.h[p.depth], i) : NULL;
	int inside = x && x->ee_block < a && (uint64_t)x->ee_block + ext_len(x) > b;
	ext_path_put(fs, &p);
	if (inside) {
		if ((r = ext_make_room(fs, ino, in, (uint32_t)a, 1, &p))) return r;
		ext_path_put(fs, &p);
	}
	ext_rm_t c = { fs, ino, in, a, b };
	r = ext_rm_node(&c, (ext4_eh_t *)in->i_block, NULL);
	ext_collapse(fs, in);
	return r;
}

/* ── fallocate: unwritten extents ── */

typedef struct { uint32_t lbn, len; } ext_run_t;
typedef struct { ext_run_t *v; uint32_t n, cap; int wait; } ext_runs_t;   /* wait: a commit may free enough */

/* What this call allocated, so a failure can give it back. Neighbours are one run. */
static int runs_add(ext_runs_t *r, uint32_t lbn, uint32_t len)
{
	if (r->n && r->v[r->n - 1].lbn + r->v[r->n - 1].len == lbn) { r->v[r->n - 1].len += len; return 0; }
	if (r->n == r->cap) {
		uint32_t cap = r->cap ? r->cap * 2 : 64;
		ext_run_t *v = kmalloc((size_t)cap * sizeof *v);
		if (!v) return -ENOMEM;
		if (r->n) memcpy(v, r->v, (size_t)r->n * sizeof *v);
		kfree(r->v);
		r->v = v;
		r->cap = cap;
	}
	r->v[r->n++] = (ext_run_t){ lbn, len };
	return 0;
}

/* One run of blocks goes into the tree as an unwritten extent and is noted; on
 * failure its blocks are given back and the tree is as it was. */
static int ext_flush_run(ext2_fs_t *fs, uint32_t ino, ext2_inode_t *in, uint32_t lbn, uint64_t pb, uint32_t len,
                         ext_runs_t *runs)
{
	int r = ext_insert_run(fs, ino, in, lbn, pb, len, 1);
	if (r) {
		for (uint32_t k = 0; k < len; k++) free_block(fs, pb + k);
		return r;
	}
	if ((r = runs_add(runs, lbn, len))) {   /* in the tree but not noted: out again, blocks freed */
		ext_rm_t c = { fs, ino, in, lbn, (uint64_t)lbn + len };
		ext_rm_node(&c, (ext4_eh_t *)in->i_block, NULL);
		ext_collapse(fs, in);
	}
	return r;
}

/* Blocks for the hole [from, to), taken one by one and entered as unwritten
 * extents wherever they stop being contiguous on disk. */
static int ext_alloc_hole(ext2_fs_t *fs, uint32_t ino, ext2_inode_t *in, uint32_t from, uint32_t to,
                          ext_runs_t *runs)
{
	uint32_t pg = (ino - 1) / fs->inodes_per_group, lbn = from, rl = 0, rn = 0;
	uint64_t rp = 0;
	int r = 0;
	while (lbn < to) {
		uint64_t b = alloc_block(fs, pg, 0);
		if (!b) { r = -ENOSPC; runs->wait = pend_any(fs); break; }
		if (rn && (b != rp + rn || rn >= EXT_UNWRIT_MAX_LEN)) {
			r = ext_flush_run(fs, ino, in, rl, rp, rn, runs);
			rn = 0;
			if (r) { free_block(fs, b); break; }
		}
		if (!rn) { rl = lbn; rp = b; }
		rn++;
		lbn++;
	}
	if (rn && r) {
		for (uint32_t k = 0; k < rn; k++) free_block(fs, rp + k);
	} else if (rn) {
		r = ext_flush_run(fs, ino, in, rl, rp, rn, runs);
	}
	return r;
}

/* Every hole in the file blocks [first, end) gets unwritten blocks, the mapped
 * stretches are skipped (Linux ext4_ext_map_blocks, called once per hole). */
static int ext_fallocate(ext2_fs_t *fs, uint32_t ino, ext2_inode_t *in, uint64_t first, uint64_t end,
                         ext_runs_t *runs)
{
	uint64_t cur = first;
	while (cur < end) {
		ext_path_t p;
		int r = ext_path_find(fs, in, (uint32_t)cur, &p);
		if (r) return r;
		int i = p.pos[p.depth];
		ext4_extent_t *x = i >= 0 ? ext_at(p.h[p.depth], i) : NULL;
		if (x && cur < (uint64_t)x->ee_block + ext_len(x)) {   /* mapped: on to its end */
			cur = (uint64_t)x->ee_block + ext_len(x);
			ext_path_put(fs, &p);
			continue;
		}
		uint64_t he = ext_next_start(&p);
		if (x) fs->goal = ext_start(x) + ext_len(x);
		ext_path_put(fs, &p);
		if (he > end) he = end;
		if ((r = ext_alloc_hole(fs, ino, in, (uint32_t)cur, (uint32_t)he, runs))) return r;
		cur = he;
	}
	return 0;
}

/* A new regular file on a filesystem with extents is extent-mapped, as Linux
 * does (ext4_ext_tree_init): the root in i_block, empty, room for 4 extents. */
#define EXT4_INCOMPAT_EXTENTS 0x40

static void ext_tree_init(ext2_inode_t *in)
{
	ext4_eh_t *root = (ext4_eh_t *)in->i_block;
	in->i_flags |= EXT4_EXTENTS_FL;
	memset(in->i_block, 0, sizeof in->i_block);
	root->eh_magic = EXT4_EXT_MAGIC;
	root->eh_max   = 4;
}

/* The inode's extended attribute block loses a user: freed with its last, else
 * written with one reference less (Linux's ext4_xattr_release_block). */
static uint64_t ino_file_acl(ext2_fs_t *fs, const ext2_inode_t *in)
{
	uint64_t acl = in->i_file_acl_lo;
	if (fs->geom.incompat & 0x80)   /* l_i_file_acl_high counts with 64bit only */
		acl |= (uint64_t)(in->i_osd2[2] | in->i_osd2[3] << 8) << 32;
	return acl;
}

static void xattr_release(ext2_fs_t *fs, ext2_inode_t *in)
{
	uint64_t acl = ino_file_acl(fs, in);
	if (!acl) return;
	in->i_file_acl_lo = 0;
	in->i_osd2[2] = in->i_osd2[3] = 0;
	if (in->i_blocks_lo >= fs->sectors_per_block) in->i_blocks_lo -= fs->sectors_per_block;
	bc_ent_t *e = acl < fs->total_blocks ? bget(fs, acl) : NULL;
	if (!e) return;
	uint32_t *h = (uint32_t *)e->buf;   /* h_magic, h_refcount */
	if (h[0] != 0xEA020000u) {
		kprintf(KERN_ERR "ext2: xattr block %lu is not one, run e2fsck\n", (unsigned long)acl);
		bput(fs, e);
		return;
	}
	if (h[1] <= 1) {
		bput(fs, e);
		free_block(fs, acl);
		return;
	}
	h[1]--;
	bdirty_csum(fs, e, CSUM_XATTR, 0);
	bput(fs, e);
}

/* ── extended attributes ──────────────────────────────────────────
 * kernel/fs/ext4_xattr.c knows their format. Here are the two places they are
 * kept in: the inode's slot in the inode table, past its fixed part, and the block
 * i_file_acl names. An attribute goes into the inode while it fits and into the
 * block otherwise, as Linux puts it. Caller holds fs->lock throughout. */
#define EA_EXTRA 32   /* i_extra_isize of an inode that never had one: up to i_projid */

typedef struct {
	bc_ent_t      *ie, *be;       /* the slot's block; the attribute block, NULL: none */
	uint8_t       *slot;
	ext4_ea_area_t in, blk;
	int            in_n, blk_n;   /* 1: attributes there, 0: none yet, -1: no such place */
	uint64_t       at;            /* the attribute block's number, 0: none */
} ea_ctx_t;

static void ea_close(ext2_fs_t *fs, ea_ctx_t *x)
{
	if (x->be) bput(fs, x->be);
	if (x->ie) bput(fs, x->ie);
}

/* Open p's two places. One that is damaged fails the call, so that nothing is
 * read from it or written over it. ea_close either way. */
static int ea_open(ext2_fs_t *fs, ext2_inode_priv_t *p, ea_ctx_t *x)
{
	uint32_t off, extra = p->raw.i_extra_isize;
	memset(x, 0, sizeof(*x));
	x->blk_n = -1;
	if (!(x->ie = inode_block(fs, p->ino, &off))) return -EIO;
	x->slot = x->ie->buf + off;
	x->in_n = ext4_ea_in_inode(x->slot, fs->inode_size, extra ? extra : EA_EXTRA, &x->in);
	if (!extra && x->in_n > 0) x->in_n = 0;   /* room nobody used: its bytes mean nothing */
	int bad = x->in_n > 0 && !ext4_ea_sane(&x->in);
	x->at = ino_file_acl(fs, &p->raw);
	if (x->at && !bad) {
		bad = !ext2_blocks_ok(fs, x->at, 1);
		if (!bad && !(x->be = bget(fs, x->at))) return -EIO;
		if (!bad) x->blk_n = ext4_ea_in_block(x->be->buf, fs->block_size, &x->blk);
		if (!bad) bad = x->blk_n < 0 || (x->blk_n > 0 && !ext4_ea_sane(&x->blk));
	}
	p->ea_none = !bad && x->in_n <= 0 && !x->at;
	if (!bad) return 0;
	kprintf(KERN_ERR "ext2: the attributes of inode %u are damaged, run e2fsck\n", p->ino);
	return -EUCLEAN;
}

static int ea_find(const ea_ctx_t *x, int index, const char *rest, ext4_ea_t *ea)
{
	size_t nlen = strlen(rest);
	for (uint32_t pos = 0; x->in_n > 0 && ext4_ea_next(&x->in, &pos, ea); )
		if (ext4_ea_is(ea, index, (const uint8_t *)rest, nlen)) return 1;
	for (uint32_t pos = 0; x->blk_n > 0 && ext4_ea_next(&x->blk, &pos, ea); )
		if (ext4_ea_is(ea, index, (const uint8_t *)rest, nlen)) return 1;
	return 0;
}

static int ea_is_acl(int index) { return index == EXT4_EA_ACL_ACCESS || index == EXT4_EA_ACL_DEFAULT; }

/* size 0 asks for the length only */
static ssize_t ea_get(ext2_fs_t *fs, ext2_inode_priv_t *p, const char *name, void *val, size_t size)
{
	const char *rest;
	int index = ext4_ea_split(name, &rest);
	ea_ctx_t x;
	ext4_ea_t ea;
	if (index < 0 || p->ea_none) return -ENODATA;
	ssize_t r = ea_open(fs, p, &x);
	if (!r && !ea_find(&x, index, rest, &ea)) r = -ENODATA;
	if (!r && ea_is_acl(index)) {
		r = ext4_acl_from_disk(ea.val, ea.len, NULL, 0);
		if (r < 0) r = -EUCLEAN;
		else if (size && (size_t)r > size) r = -ERANGE;
		else if (size) ext4_acl_from_disk(ea.val, ea.len, val, size);
	} else if (!r) {
		r = (ssize_t)ea.len;
		if (size && ea.len > size) r = -ERANGE;
		else if (size) memcpy(val, ea.val, ea.len);
	}
	ea_close(fs, &x);
	return r;
}

/* Every name with a prefix we know, each closed by its NUL */
static ssize_t ea_list(ext2_fs_t *fs, ext2_inode_priv_t *p, char *list, size_t size)
{
	ea_ctx_t x;
	if (p->ea_none) return 0;
	ssize_t r = ea_open(fs, p, &x);
	size_t n = 0;
	for (int i = 0; !r && i < 2; i++) {
		ext4_ea_t ea;
		for (uint32_t pos = 0; (i ? x.blk_n : x.in_n) > 0 && ext4_ea_next(i ? &x.blk : &x.in, &pos, &ea); ) {
			const char *prefix = ext4_ea_prefix(ea.index);
			if (!prefix) continue;
			size_t pl = strlen(prefix), l = pl + ea.nlen + 1;
			if (size && n + l > size) { r = -ERANGE; break; }
			if (size) {
				memcpy(list + n, prefix, pl);
				memcpy(list + n + pl, ea.name, ea.nlen);
				list[n + l - 1] = '\0';
			}
			n += l;
		}
	}
	ea_close(fs, &x);
	return r ? r : (ssize_t)n;
}

/* A place's attributes but the named one, read from a copy: ext4_ea_store is to
 * write them over the place itself. */
static int ea_gather(const ext4_ea_area_t *a, uint8_t *copy, ext4_ea_t *out, int index, const char *rest)
{
	ext4_ea_area_t c = *a;
	int n = 0;
	memcpy(copy, a->base, a->end);
	c.base = copy;
	for (uint32_t pos = 0; ext4_ea_next(&c, &pos, &out[n]); )
		if (!ext4_ea_is(&out[n], index, (const uint8_t *)rest, strlen(rest))) n++;
	return n;
}

/* The attribute block now holds these. One that other inodes use too stays as it
 * is, with a user less, and p gets its own. Fails with nothing changed. */
static int ea_block_store(ext2_fs_t *fs, ext2_inode_priv_t *p, ea_ctx_t *x, ext4_ea_t *ea, int n)
{
	ext2_inode_t *in = &p->raw;
	if (!n) { xattr_release(fs, in); return 0; }
	int own = x->be && ext4_ea_refs(x->be->buf) <= 1;
	uint64_t at = x->at;
	bc_ent_t *e = x->be;
	if (!own) {
		fs->goal = 0;
		if (!(at = alloc_block(fs, (p->ino - 1) / fs->inodes_per_group, 1))) return -ENOSPC;
		if (!(e = bnew(fs, at))) { free_block(fs, at); return -ENOMEM; }
		ext4_ea_block_init(e->buf, fs->block_size);
		xattr_release(fs, in);
		in->i_file_acl_lo = (uint32_t)at;
		in->i_osd2[2] = in->i_osd2[3] = 0;
		in->i_blocks_lo += fs->sectors_per_block;
	}
	ext4_ea_area_t a;
	ext4_ea_in_block(e->buf, fs->block_size, &a);
	ext4_ea_store(&a, ea, n);
	if (fs->csum) ext4_xattr_block_csum_set(fs->csum_seed, at, e->buf, fs->block_size);
	bdirty(fs, e);
	if (!own) bput(fs, e);
	return 0;
}

static void ea_inode_store(ext2_fs_t *fs, ext2_inode_priv_t *p, ea_ctx_t *x, ext4_ea_t *ea, int n)
{
	ext2_inode_t *in = &p->raw;
	if (!in->i_extra_isize) {
		memset((uint8_t *)in + 128, 0, sizeof(*in) - 128);
		in->i_extra_isize = EA_EXTRA;
	}
	ext4_ea_store(&x->in, ea, n);
	/* raw is the slot's first 160 bytes and goes over them at every write: when the
	 * attributes start before that (an i_extra_isize of 28), raw has some of them */
	uint32_t from = 128u + in->i_extra_isize;
	if (from < sizeof(*in)) memcpy((uint8_t *)in + from, x->slot + from, sizeof(*in) - from);
	bdirty(fs, x->ie);
}

/* Give the named attribute this value (NULL: take it away; len 0 is a value too).
 * Fails with nothing changed. The caller writes the inode. */
static int ea_put(ext2_fs_t *fs, ext2_inode_priv_t *p, ea_ctx_t *x, int index, const char *rest,
                  const void *val, size_t len)
{
	ext4_ea_t e;
	int had = ea_find(x, index, rest, &e), had_in = had && e.in_inode, cap = 2, r = 0;
	for (uint32_t pos = 0; x->in_n > 0 && ext4_ea_next(&x->in, &pos, &e); ) cap++;
	for (uint32_t pos = 0; x->blk_n > 0 && ext4_ea_next(&x->blk, &pos, &e); ) cap++;
	uint32_t in_sz = x->in_n > 0 ? x->in.end : 0, blk_sz = x->blk_n > 0 ? x->blk.end : 0;
	ext4_ea_t *li = kmalloc((size_t)cap * sizeof(*li) + in_sz + blk_sz);
	if (!li) return -ENOMEM;
	uint8_t *copy = (uint8_t *)(li + cap);
	int ni = in_sz ? ea_gather(&x->in, copy, li, index, rest) : 0;
	ext4_ea_t *lb = li + ni + 1;
	int nb = blk_sz ? ea_gather(&x->blk, copy + in_sz, lb, index, rest) : 0;
	int to_in = 0, to_blk = 0;
	if (val) {
		const ext4_ea_area_t whole = { .first = EXT4_EA_BLOCK_HEAD, .end = fs->block_size, .block = 1 };
		e = (ext4_ea_t){ .index = (uint8_t)index, .nlen = (uint8_t)strlen(rest),
		                 .name = (const uint8_t *)rest, .val = val, .len = (uint32_t)len };
		li[ni] = lb[nb] = e;
		to_in = x->in_n >= 0 && ext4_ea_fits(&x->in, li, ni + 1);
		to_blk = !to_in;
		if (to_blk && !ext4_ea_fits(&whole, lb, nb + 1)) r = -ENOSPC;
	}
	if (!r && (to_blk || (had && !had_in))) r = ea_block_store(fs, p, x, lb, nb + to_blk);
	if (!r && (to_in || had_in)) ea_inode_store(fs, p, x, li, ni + to_in);
	kfree(li);
	if (!r && val) p->ea_none = 0;
	return r;
}

/* The attribute part of a setattr */
static int ino_setxattr(ext2_fs_t *fs, ext2_inode_priv_t *p, const vfs_iattr_t *a)
{
	const char *rest;
	int remove = !(a->valid & ATTR_XATTR_SET), index = ext4_ea_split(a->xname, &rest);
	const void *val = remove ? NULL : a->xval ? a->xval : "";
	size_t len = remove ? 0 : a->xlen;
	void *acl = NULL;
	vfs_acl_t *now = NULL;   /* the access ACL this makes the one in force */
	ea_ctx_t x;
	ext4_ea_t ea;
	int r = 0;
	if (index < 0 || strlen(rest) > EXT4_EA_NAME_MAX) return -EOPNOTSUPP;
	if (!remove && index == EXT4_EA_ACL_ACCESS && !(now = vfs_acl_new(val, len))) return -ENOMEM;
	if (!remove && ea_is_acl(index)) {
		int n = (acl = kmalloc(len ? len : 1)) ? ext4_acl_to_disk(val, len, acl, len) : -1;
		if (n < 0) r = acl ? -EINVAL : -ENOMEM;
		val = acl;
		len = n < 0 ? 0 : (size_t)n;
	}
	memset(&x, 0, sizeof(x));
	if (!r) r = ea_open(fs, p, &x);
	if (!r) {
		int had = ea_find(&x, index, rest, &ea);
		if (had && !remove && (a->xflags & XATTR_CREATE)) r = -EEXIST;
		else if (!had && (remove || (a->xflags & XATTR_REPLACE))) r = -ENODATA;
		else r = ea_put(fs, p, &x, index, rest, val, len);
	}
	ea_close(fs, &x);
	if (acl) kfree(acl);
	if (!r && index == EXT4_EA_ACL_ACCESS) {   /* ino_write gives it to every copy */
		vfs_acl_put(p->acl);
		p->acl = now;
		p->acl_known = 1;
		now = NULL;
	}
	vfs_acl_put(now);
	if (!r && !remove && !fs->ext_attr) { fs->ext_attr = 1; fs->sb_dirty = 1; }
	return r;
}

/* An attribute's value in memory of its own; NULL with *n the length or error */
static uint8_t *ea_dup(ext2_fs_t *fs, ext2_inode_priv_t *p, const char *name, ssize_t *n)
{
	*n = ea_get(fs, p, name, NULL, 0);
	uint8_t *v = *n > 0 ? kmalloc((size_t)*n) : NULL;
	if (*n > 0) *n = v ? ea_get(fs, p, name, v, (size_t)*n) : -ENOMEM;
	return v;
}

/* p's access ACL, read when its first vfs_inode is made: the walk asks for it with
 * spinlocks held. One that cannot be read grants nothing. */
static int acl_load(ext2_fs_t *fs, ext2_inode_priv_t *p)
{
	ssize_t n;
	if (p->acl_known) return 0;
	uint8_t *v = S_ISLNK(p->raw.i_mode) ? (n = -ENODATA, NULL) : ea_dup(fs, p, XATTR_ACL_ACCESS, &n);
	if (n == -ENOMEM) return -ENOMEM;
	if (n != -ENODATA) p->acl = vfs_acl_new(v, n > 0 ? (size_t)n : 0);
	if (v) kfree(v);
	if (n != -ENODATA && !p->acl) return -ENOMEM;
	p->acl_known = 1;
	return 0;
}

/* A new inode's ACLs, and what they or the umask leave of its mode */
static int acl_inherit(ext2_fs_t *fs, ext2_inode_priv_t *dp, ext2_inode_priv_t *p)
{
	ssize_t n;
	mode_t m = p->raw.i_mode;
	vfs_acl_t *acc = NULL;
	if (S_ISLNK(m)) return 0;
	uint8_t *d = ea_dup(fs, dp, XATTR_ACL_DEFAULT, &n);
	int r = n < 0 && n != -ENODATA ? (int)n : vfs_acl_inherit(d, n > 0 ? (size_t)n : 0, &m, &acc);
	if (!r) p->raw.i_mode = (uint16_t)m;
	vfs_iattr_t a = { .valid = ATTR_XATTR_SET, .xname = XATTR_ACL_ACCESS };
	if (!r && acc) {
		a.xval = acc->x;
		a.xlen = acc->len;
		r = ino_setxattr(fs, p, &a);
	}
	if (!r && d && S_ISDIR(m)) {
		a.xname = XATTR_ACL_DEFAULT;
		a.xval = d;
		a.xlen = (size_t)n;
		r = ino_setxattr(fs, p, &a);
	}
	vfs_acl_put(acc);
	if (d) kfree(d);
	return r;
}

/* The block a write of file block lbn goes to, allocated if the file has none
 * there (an unwritten extent's block is made written). *created: the block's
 * contents are not on the disk yet, the caller zeroes it, and the inode is to be
 * written, which it also is after a failure that may have changed the map.
 * Block-mapped files: as ever; extent files: ext_map_write. Caller holds fs->lock. */
static int ino_block_for_write(ext2_fs_t *fs, ext2_inode_priv_t *priv, uint32_t lbn, uint64_t *phys, int *created)
{
	ext2_inode_t *in = &priv->raw;
	if (in->i_flags & EXT4_EXTENTS_FL) {
		int r = ext_map_write(fs, priv, lbn, phys, created);
		if (r) { *phys = 0; *created = 1; }
		return r;
	}
	int r = lbn < ino_max_blocks(fs) ? 0 : -EFBIG;
	*phys = r ? 0 : inode_map_read(fs, in, lbn, &r);
	*created = !*phys && !r;
	if (!*created) return r;      /* there, or a map a read does not follow either */
	if (lbn) {
		uint64_t prev = inode_map_block(fs, in, lbn - 1);
		if (prev) fs->goal = prev + 1;
	}
	*phys = inode_alloc_block_how(fs, in, priv->ino, lbn, priv);   /* zeroed before it is linked */
	return *phys ? 0 : -ENOSPC;
}

/* A block whose contents the file does not have yet: all zeros, dirty together
 * with the pointer that makes it the file's. A cached copy of an earlier life of
 * the block is zeroed too. NULL if the cache has no entry. */
static bc_ent_t *ino_zero_block(ext2_fs_t *fs, ext2_inode_priv_t *p, uint64_t phys, uint32_t lbn)
{
	bc_ent_t *e = bnew_key(fs, phys, lbn);
	if (!e) return NULL;
	memset(e->buf, 0, fs->block_size);
	bdirty_file(fs, p, e, 1);
	return e;
}

/* A write marks the times of its file, once a timer tick: the grain they have on
 * Linux. A write in the same tick as the last one leaves the inode as it is. (utimes
 * and chmod leave mtime and ctime apart, so the next write after one marks them.)
 * Caller holds fs->lock. */
static void write_mark(ext2_fs_t *fs, ext2_inode_priv_t *p, vfs_inode_t *vi)
{
	ext2_inode_t *in = &p->raw;
	uint64_t now = kernel_ticks;
	if (p->marked == now && in->i_mtime == in->i_ctime && in->i_mtime_extra == in->i_ctime_extra) return;
	p->marked = now;
	ino_stamp(fs, in, vi, 1);
	ino_touch(fs, p);
}

/* The pages under the file's bytes [pos, pos + len), held: from the first on, as
 * many as the file has and the cache holds, WRITE_RUN at most, and none the bytes
 * run past the end of the file in. Held while they are the file's, they are the
 * file's or nobody's after that, whatever a truncate does. Caller holds fs->lock. */
#define WRITE_RUN 16
static uint32_t file_pages(ext2_fs_t *fs, ext2_inode_t *in, uint64_t pos, size_t len, bc_ent_t **e)
{
	uint64_t size = ino_size(in), lbn = pos / fs->block_size;
	uint64_t end = pos + len <= size ? (pos + len - 1) / fs->block_size + 1 : size / fs->block_size;
	if (end > lbn + WRITE_RUN) end = lbn + WRITE_RUN;
	uint32_t n = 0, run = 0;
	while (lbn < end) {
		uint64_t phys = inode_map_run(fs, in, (uint32_t)lbn, &run);
		if (!phys) break;
		if (run > end - lbn) run = (uint32_t)(end - lbn);
		uint32_t got = bc_pin_run(fs, phys, run, e + n);
		n += got;
		lbn += got;
		if (got < run) break;
	}
	return n;
}

/* The size without fs->lock: the inode's own is in two halves. */
static uint64_t vn_size(const vfs_inode_t *vi) { return (uint64_t)__atomic_load_n(&vi->size, __ATOMIC_RELAXED); }

static ssize_t ext2_write(vfs_file_t *f, const void *buf, size_t len)
{
	if (!len) return 0;
	ext2_inode_priv_t *priv = f->inode->priv;
	ext2_fs_t  *fs  = priv->fs;
	ext2_inode_t *in = &priv->raw;

	const uint8_t *src = buf;
	uint64_t pos = (uint64_t)f->pos;
	uint64_t limit = ino_max_blocks(fs) * fs->block_size;
	if (pos >= limit) return -EFBIG;
	if (len > limit - pos) len = (size_t)(limit - pos);
	size_t done = 0;
	int err = 0, full = 0, marked = 0;
	uint8_t few[256], *page = NULL;
	uint64_t filled = 0, filled_end = 0;   /* where holes a mapping may have read got blocks */

	while (done < len) {
		/* Over what the file has, and the cache too, the bytes go where they belong at
		 * once. A fault leaves those before it there, as with Linux, and none past the
		 * end of the file, where a later extension must find zeros. */
		if (pos < vn_size(f->inode)) {
			bc_ent_t *run[WRITE_RUN];
			mutex_lock(&fs->lock);
			if (!marked++) write_mark(fs, priv, f->inode);
			uint32_t n = file_pages(fs, in, pos, len - done, run), i = 0;
			mutex_unlock(&fs->lock);
			while (i < n && !err) {
				uint32_t boff = (uint32_t)(pos % fs->block_size), chunk = fs->block_size - boff;
				if (chunk > len - done) chunk = (uint32_t)(len - done);
				run[i]->data = 1;
				if (fop_copy_from(run[i++]->buf + boff, src + done, chunk) != 0) err = -14;
				else { pos += chunk; done += chunk; }
			}
			if (n) bput_run(fs, priv, run, n, i);
			if (err) break;
			if (n) continue;
		}
		uint32_t lbn   = (uint32_t)(pos / fs->block_size);
		uint32_t boff  = (uint32_t)(pos % fs->block_size);
		uint32_t chunk = fs->block_size - boff;
		if (chunk > (uint32_t)(len - done)) chunk = (uint32_t)(len - done);
		/* Else the bytes are fetched before anything changes: the caller's memory may
		 * fault, on this very file even, and a fault half way changes nothing. */
		if (chunk > sizeof few && !page && !(page = ext2_alloc_page())) { err = -ENOMEM; break; }
		uint8_t *got = chunk > sizeof few ? page : few;
		if (fop_copy_from(got, src + done, chunk) != 0) { err = -14; break; }

		bc_ent_t *e = NULL;
		mutex_lock(&fs->lock);
		if (!marked++) write_mark(fs, priv, f->inode);
		uint64_t phys;
		int created, fresh = 0;
		int er = ino_block_for_write(fs, priv, lbn, &phys, &created);
		/* pinned while it is the file's: a truncate may free it once the lock goes */
		if (phys && phys < fs->total_blocks) e = bc_lookup(fs, phys, &fresh, lbn);
		if (created) {
			/* All one transaction, as a commit can fall anywhere in this loop: the
			 * pointer, the block's bytes, zeros around them (or the log would expose
			 * old contents) and a size that covers them. A block linked before its
			 * bytes and the size were there was past the end of the file in that
			 * commit, which fsck takes for damage. */
			if (e && !fresh) e = bc_ready(fs, e);
			if (e) {
				memset(e->buf, 0, boff);
				memcpy(e->buf + boff, got, chunk);
				memset(e->buf + boff + chunk, 0, fs->block_size - boff - chunk);
				if (fresh) bc_finish(fs, e, 0);
				bdirty_file(fs, priv, e, 1);
				if (ino_size(in) < pos + chunk) {
					in->i_size_lo   = (uint32_t)(pos + chunk);
					in->i_size_high = (uint32_t)((pos + chunk) >> 32);
					f->inode->size  = (off_t)(pos + chunk);
				}
			}
			ino_write(fs, priv);   /* a failed alloc may have linked indirects or split the tree */
			if (phys && priv->hole_mapped) {
				if (!filled_end) filled = pos;
				filled_end = pos + chunk;
			}
		}
		int wait = er == -ENOSPC && pend_any(fs);
		mutex_unlock(&fs->lock);
		if (wait && full++ < FULL_TRIES && frees_commit(fs)) continue;
		if (!phys) { err = er ? er : -ENOSPC; break; }
		full = 0;

		if (e && !created) {
			int whole = chunk == fs->block_size;
			if (!fresh) e = bc_ready(fs, e);
			else if (!whole) e = bc_finish(fs, e, block_read(fs->bdev, phys * fs->sectors_per_block,
			                                                 e->buf, fs->sectors_per_block));
			if (e) {
				memcpy(e->buf + boff, got, chunk);
				if (fresh && whole) bc_finish(fs, e, 0);
				bdirty_file(fs, priv, e, 0);
			}
		}
		if (!e) { err = -5; break; }
		bput(fs, e);
		pos  += chunk;
		done += chunk;
	}
	ext2_free_page(page);
	if (filled_end) vm_file_pages_changed(f->inode, filled, filled_end);

	f->pos = (off_t)pos;
	if (!marked || pos > vn_size(f->inode)) {
		mutex_lock(&fs->lock);
		if (!marked) write_mark(fs, priv, f->inode);
		/* only a write that wrote something moves the end: one that failed at its
		 * first block (ENOSPC) must not leave a hole up to its start behind */
		if (done && pos > ino_size(in)) {
			in->i_size_lo   = (uint32_t)pos;
			in->i_size_high = (uint32_t)(pos >> 32);
			f->inode->size  = (off_t)pos;
			file_ordered(fs, priv);
			ino_write(fs, priv);
		}
		mutex_unlock(&fs->lock);
	}
	if (fs->bc_dirty > fs->bc_max / 4) ext2_flush(fs, 0);
	return done ? (ssize_t)done : err;
}

/* a clean block nobody uses leaves the cache */
static void bc_drop_clean(ext2_fs_t *fs, uint64_t blkno)
{
	uint64_t f = spin_lock_irq(&fs->cache_lock);
	bc_ent_t *e = bc_find(fs, blkno);
	int go = e && !e->dirty && bc_take(fs, e);
	spin_unlock_irq(&fs->cache_lock, f);
	if (go) bc_release(e);
}

static void ext2_cache_advise(vfs_file_t *f, uint64_t off, uint64_t end, int drop)
{
	ext2_inode_priv_t *priv = f->inode->priv;
	ext2_fs_t *fs = priv->fs;
	uint64_t size = ino_size(&priv->raw), bs = fs->block_size;
	if (size > ino_max_blocks(fs) * bs) size = ino_max_blocks(fs) * bs;
	if (drop) {   /* only whole pages, the last one's end being the file's */
		off = (off + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
		end = end >= size ? size : end & ~(uint64_t)(PAGE_SIZE - 1);
	}
	if (end > size) end = size;
	if (off >= end) return;
	uint64_t b = off / bs, last = (end + bs - 1) / bs;
	/* no more than half the cache: the rest would only push out what came first */
	if (!drop && last - b > fs->bc_max / 2) last = b + fs->bc_max / 2;
	for (; b < last && !task_has_actionable_signal(); b++) {
		int err = 0;
		uint64_t phys = inode_map_read(fs, &priv->raw, (uint32_t)b, &err);
		if (err) return;
		if (phys && drop) bc_drop_clean(fs, phys);
		else if (phys) {
			bc_ent_t *e = bget_file(fs, &priv->raw, (uint32_t)b, phys, last - b - 1);
			if (!e) return;
			bput(fs, e);
		}
		cond_resched();
	}
}

/* A page for mmap, carrying one reference for the mapping. A file page is the
 * cached block itself, so every process mapping a library shares it, a private
 * mapping copying only what it writes. A hole or the space past EOF reads as
 * zeros, from a page of the mapping's own. */
/* mincore: the page's block is in the cache and valid. Like Linux's page cache
 * lookup, from any process: a page another one faulted in (LTP mincore04) is
 * in memory for this one too. Block map lookups may read metadata, never data.
 * A hole inside the file counts as in memory: it reads as zeros with no I/O,
 * which is what mincore is asked for (Linux says so once a reader touched it;
 * Ranix keeps no zero page per hole to tell). */
static int ext2_page_cached(vfs_file_t *f, off_t off)
{
	ext2_inode_priv_t *priv = f->inode->priv;
	ext2_fs_t *fs = priv->fs;
	uint64_t size = ino_size(&priv->raw);
	if (off < 0 || fs->block_size > PAGE_SIZE || (uint64_t)off >= size) return 0;
	/* smaller blocks (1 and 2 KB, as mkfs makes a small disk): every block of
	 * the page that holds file data must be there (RWF_NOWAIT asks on those) */
	uint64_t first = ((uint64_t)off & ~(uint64_t)(PAGE_SIZE - 1)) / fs->block_size;
	uint64_t last = first + PAGE_SIZE / fs->block_size;
	uint64_t eof = (size + fs->block_size - 1) / fs->block_size;
	if (last > eof) last = eof;
	int dirty = 0;
	for (uint64_t b = first; b < last && b <= 0xFFFFFFFFu; b++) {
		uint64_t phys = inode_map_block(fs, &priv->raw, (uint32_t)b);
		if (!phys) continue;   /* a hole */
		spinlock_t *l = bc_lock(fs, phys);
		uint64_t fl = spin_lock_irq(l);
		bc_ent_t *e = bc_find(fs, phys);
		int r = e && e->valid;
		if (r && e->dirty) dirty = 1;
		spin_unlock_irq(l, fl);
		if (!r) return 0;
	}
	return dirty ? 2 : 1;   /* 2: cachestat counts it dirty too */
}

/* fops->mkwrite: the blocks a shared copy's store will need, inside the size,
 * allocated and zeroed now as ext2_write would (ENOSPC: the storer's SIGBUS,
 * as Linux's ext4_page_mkwrite). A block there already, written or not, is
 * left as it is; times are not touched (the store is not a write yet). */
static int ext2_mkwrite(vfs_inode_t *vi, uint64_t off, uint64_t len)
{
	ext2_inode_priv_t *priv = vi->priv;
	ext2_fs_t *fs = priv->fs;
	int r = 0, full = 0, wait = 0;
again:
	mutex_lock(&fs->lock);
	uint64_t size = ino_size(&priv->raw);
	uint64_t end = len > size - off || off > size ? size : off + len;
	for (uint64_t lbn = off / fs->block_size; !priv->dead && lbn * fs->block_size < end && lbn <= 0xFFFFFFFFu; lbn++) {
		uint64_t phys = 0;
		int created = 0;
		int er = ino_block_for_write(fs, priv, (uint32_t)lbn, &phys, &created);
		if (created) {
			if (phys) {
				bc_ent_t *e = ino_zero_block(fs, priv, phys, (uint32_t)lbn);
				if (e) bput(fs, e);
			}
			ino_write(fs, priv);   /* a failed alloc may have linked indirects or split the tree */
		}
		if (!phys) { r = er ? er : -ENOSPC; wait = r == -ENOSPC && pend_any(fs); break; }
	}
	mutex_unlock(&fs->lock);
	if (wait && full++ < FULL_TRIES && frees_commit(fs)) { r = wait = 0; goto again; }
	return r;
}

static uint64_t ext2_mmap_page(vfs_file_t *f, off_t off, int shared_write)
{
	ext2_inode_priv_t *priv = f->inode->priv;
	ext2_fs_t *fs = priv->fs;
	ext2_inode_t *in = &priv->raw;
	uint64_t size = ino_size(in);

	if (off < 0 || (off & (PAGE_SIZE - 1))) return 0;
	/* a page is one block here: only ext2_fops_paged has this fop, and
	 * ext2_fill_vnode gives it only when block_size == PAGE_SIZE */
	if (fs->block_size != PAGE_SIZE) return 0;
	uint64_t phys = 0;
	uint32_t lbn = (uint32_t)((uint64_t)off / PAGE_SIZE);
	int inside = (uint64_t)off < size, created = 0;
	/* A shared write takes the block's cache page under fs->lock from look-up
	 * to pin. The block pointer is on the inode before ino_zero_block clears
	 * the new block's page: a sibling thread faulting the same hole without the
	 * lock saw the pointer, mapped that page and stored into it, and the zeroing
	 * then wiped what it stored. Threads writing parts of one page of a fresh
	 * file (a linker's output) lost a part at random: ranix.elf came out with
	 * .multiboot2 zeroed. Holding the lock, the sibling waits for the zeroing. */
	if (shared_write && inside) mutex_lock(&fs->lock);
	int merr = 0;
	if (inside) phys = inode_map_read(fs, in, lbn, &merr);
	if (merr) {   /* no page rather than zeros: the fault is SIGBUS, as Linux's EIO */
		if (shared_write) mutex_unlock(&fs->lock);
		return 0;
	}
	for (int full = 0; inside && !phys && shared_write; full++) {
		int er = ino_block_for_write(fs, priv, lbn, &phys, &created);
		if (created) {   /* with the pointer, as in ext2_write */
			bc_ent_t *z = phys ? ino_zero_block(fs, priv, phys, lbn) : NULL;
			if (z) bput(fs, z);
			ino_write(fs, priv);
		}
		if (phys) break;
		int wait = er == -ENOSPC && pend_any(fs);
		mutex_unlock(&fs->lock);
		if (!wait || full == FULL_TRIES || !frees_commit(fs)) return 0;
		mutex_lock(&fs->lock);
	}
	if (!phys) {   /* told under the lock: whoever fills the hole has done it by now, or sees hole_mapped */
		mutex_lock(&fs->lock);
		if ((uint64_t)off < ino_size(in)) phys = inode_map_read(fs, in, lbn, &merr);
		if (!phys && !merr) priv->hole_mapped = 1;
		mutex_unlock(&fs->lock);
		if (merr) return 0;
		size = ino_size(in);
	}
	if (!phys) {
		uint8_t *pg = ext2_alloc_page_key(lbn);
		if (!pg) return 0;
		memset(pg, 0, PAGE_SIZE);
		return VIRT_TO_PHYS((uint64_t)pg);
	}
	/* a block just allocated holds whatever was there, and must not be read */
	bc_ent_t *e = created ? bnew_key(fs, phys, lbn)
	                      : bget_file(fs, in, lbn, phys, (size - 1 - (uint64_t)off) / PAGE_SIZE);
	int filled = created && priv->hole_mapped;
	if (shared_write && inside) mutex_unlock(&fs->lock);
	if (filled) vm_file_pages_changed(f->inode, (uint64_t)off, (uint64_t)off + PAGE_SIZE);
	if (!e) return 0;
	uint64_t pa = VIRT_TO_PHYS((uint64_t)e->buf);
	pmm_hold((void *)pa);
	e->data = 1;
	if (shared_write) {
		__atomic_store_n(&priv->mapped, 1, __ATOMIC_RELEASE);
		shared_add(fs, e, priv->ino);
	}
	bput(fs, e);
	return pa;
}

/* fops->maps_changed: every link's vfs_inode, and one made after its name was dropped */
static int ext2_maps_changed(vfs_inode_t *vi)
{
	ext2_inode_priv_t *priv = vi->priv;
	int mapped = 0;
	uint64_t f = spin_lock_irq(&priv->fs->vn_lock);
	for (ext2_vnode_t *v = priv->vnodes; v; v = v->next) {
		__atomic_add_fetch(&v->vi.map_gen, 1, __ATOMIC_SEQ_CST);
		if (__atomic_load_n(&v->vi.vma_maps, __ATOMIC_SEQ_CST)) mapped = 1;
	}
	spin_unlock_irq(&priv->fs->vn_lock, f);
	return mapped;
}

/* fops->mmap_pages: the cached pages of a read-only window, a reference each,
 * as ext2_mmap_page gives them; 0 for a page not in the cache (or a hole, or
 * past the end), which the caller asks ext2_mmap_page for. Blocks are found a
 * run at a time from the extent, and the cache is searched under one hold of
 * its lock for the whole window. A page per call took the lock four times a
 * page, and four CPUs mapping libLLVM spent 40% of their time waiting on it
 * (Casper, 12-20). A page held by its refcount needs no pin: eviction leaves a
 * mapped page to its mappers. */
static int ext2_mmap_pages(vfs_file_t *f, const off_t *offs, int n, uint64_t *phys)
{
	ext2_inode_priv_t *priv = f->inode->priv;
	ext2_fs_t *fs = priv->fs;
	ext2_inode_t *in = &priv->raw;
	uint64_t size = ino_size(in), blk[FS_MAP_PAGES_MAX];
	uint32_t rlbn = 0, rlen = 0;
	uint64_t rphys = 0;
	int got = 0;

	if (n > FS_MAP_PAGES_MAX) n = FS_MAP_PAGES_MAX;
	for (int i = 0; i < n; i++) {
		phys[i] = 0;
		blk[i] = 0;
		if (fs->block_size != PAGE_SIZE || offs[i] < 0 || (offs[i] & (PAGE_SIZE - 1)) ||
		    (uint64_t)offs[i] >= size || (uint64_t)offs[i] / PAGE_SIZE > 0xFFFFFFFFu)
			continue;
		uint32_t lbn = (uint32_t)((uint64_t)offs[i] / PAGE_SIZE);
		if (!rlen || lbn < rlbn || lbn - rlbn >= rlen) {
			rlbn = lbn;
			rphys = inode_map_run(fs, in, lbn, &rlen);
			if (!rphys) { rlen = 0; continue; }
		}
		blk[i] = rphys + (lbn - rlbn);
	}
	for (int i = 0; i < n; ) {
		if (!blk[i]) { i++; continue; }
		spinlock_t *l = bc_lock(fs, blk[i]);
		uint64_t fl = spin_lock_irq(l);
		for (; i < n && blk[i] && bc_lock(fs, blk[i]) == l; i++) {
			bc_ent_t *e = bc_find(fs, blk[i]);
			if (!e || !e->valid || e->failed) continue;
			uint64_t pa = VIRT_TO_PHYS((uint64_t)e->buf);
			pmm_hold((void *)pa);
			e->data = 1;
			if (!e->used) e->used = 1;
			phys[i] = pa;
			got++;
		}
		spin_unlock_irq(l, fl);
	}
	return got;
}

/* ── directory hash ─────────────────────────────────────────────
 * ext2 keeps a directory as a list of records, so finding a name, or room for a
 * new one, reads the whole directory, and a path walk, a stat, an mkdir and an
 * unlink each did, some more than once: 16000 subdirectories took Ranix 83 s to
 * make, stat and remove where Linux's ext2 (the same lists, behind its dentry
 * and page caches) took 0.84 s, and LTP rename11/renameat01 ran out of time
 * filling a directory. A large directory gets an index in memory, built on its
 * first look-up as FreeBSD's ufs_dirhash does: each name's hash and the byte
 * position of its record, and per block the largest record a new name could
 * take. The only writers of records keep it exact: dir_add_entry and
 * dir_remove_entry (dir_retarget and dir_set_dotdot change an inode number, not
 * a name or a position). It lives under fs->lock and may be dropped at any time,
 * the next look-up builds it again. Small directories, and any once the memory
 * bound is reached, are read whole as before. A look-up that finds a name has
 * read its record, so a hit is always true; test kernels (ranix.test_hooks)
 * read the directory whole after every miss and say so if the index was wrong. */
#define DH_MIN_BLOCKS 4            /* below this a directory is read whole */
#define DH_EMPTY 0xFFFFFFFFu       /* slot never used: a probe stops here */
#define DH_GONE  0xFFFFFFFEu       /* slot whose name was removed: probes go past */

typedef struct ext2_dirhash {
	uint32_t *hv, *pos;            /* per slot: name hash, byte position of its record */
	uint32_t  nslots, live, gone;  /* nslots: a power of two, at most 3/4 used */
	uint16_t *room;                /* per block: the largest record a new name fits in */
	uint32_t  nblocks, blkcap;
	size_t    bytes;               /* what dh_total counts for it */
	struct ext2_dirhash *prev, *next;   /* fs->dh_lru */
	ext2_inode_priv_t *owner;
} ext2_dirhash_t;

static size_t dh_total;            /* bytes held by every directory hash (atomic) */
static int    dh_check = -1;       /* test kernels: every miss checked by a whole read */

/* at most 1/128 of RAM (512 KB on a 64 MB modem), at least 256 KB */
static size_t dh_cap(void)
{
	size_t c = (size_t)buddy_total_pages() * 4096 / 128;
	return c < 256 * 1024 ? 256 * 1024 : c;
}

static uint32_t dh_name_hash(const char *name, uint32_t len)
{
	uint32_t h = 2166136261u;      /* FNV-1a */
	for (uint32_t i = 0; i < len; i++) { h ^= (uint8_t)name[i]; h *= 16777619u; }
	return h;
}

/* the record a name of len bytes needs: an 8-byte header, 4-byte aligned */
static uint16_t dirent_need(uint32_t len) { return (uint16_t)((8u + len + 3u) & ~3u); }

/* Where a directory block's records end: before its checksum tail, if it has
 * one. The tail is a record of inode 0, which every reader passes over, but no
 * name may go in it. */
static uint32_t dir_end(ext2_fs_t *fs, const uint8_t *buf)
{
	return fs->csum && ext4_dirent_tail_ok(buf, fs->block_size)
	       ? fs->block_size - EXT4_DIRENT_TAIL_SIZE : fs->block_size;
}

static uint32_t dir_ino(const ext2_inode_t *dir)
{
	return ((const ext2_inode_priv_t *)((const char *)dir - __builtin_offsetof(ext2_inode_priv_t, raw)))->ino;
}

/* Block lbn of directory dino changed. Its checksum goes in the tail of a leaf,
 * in the dx_tail of an htree root or node (Linux's ext4_handle_dirty_dirblock /
 * ext4_handle_dirty_dx_node). */
static void dir_block_dirty(ext2_fs_t *fs, uint32_t dino, const ext2_inode_t *dir, uint32_t lbn, bc_ent_t *e)
{
	const ext2_dirent_t *de = (const ext2_dirent_t *)e->buf;
	int dx = (dir->i_flags & EXT4_INDEX_FL) && (lbn == 0 || (!de->inode && de->rec_len == fs->block_size));
	bdirty_csum(fs, e, dx ? CSUM_DX : CSUM_DIR, ino_seed(fs, dino, dir));
}

/* the same for new contents of the whole block, which is phys on disk */
static void dir_block_write(ext2_fs_t *fs, uint32_t dino, const ext2_inode_t *dir, uint32_t lbn,
                            uint64_t phys, const uint8_t *buf)
{
	bc_ent_t *e = bnew(fs, phys);
	if (!e) return;
	memcpy(e->buf, buf, fs->block_size);
	dir_block_dirty(fs, dino, dir, lbn, e);
	bput(fs, e);
}

/* The largest record a new name could take in a directory block: what
 * dir_add_entry's walk of the block would find, stopping where it stops. */
static uint16_t dh_block_room(ext2_fs_t *fs, const uint8_t *buf)
{
	uint16_t best = 0;
	uint32_t end = dir_end(fs, buf);
	for (uint32_t off = 0; off + 8 <= end; ) {
		const ext2_dirent_t *de = (const ext2_dirent_t *)(buf + off);
		if (de->rec_len < 8 || off + de->rec_len > end) break;
		uint16_t used = de->inode ? dirent_need(de->name_len) : 0;
		if (used > de->rec_len) break;
		if ((uint16_t)(de->rec_len - used) > best) best = (uint16_t)(de->rec_len - used);
		off += de->rec_len;
	}
	return best;
}

static void dh_unlink(ext2_fs_t *fs, ext2_dirhash_t *dh)
{
	if (dh->prev) dh->prev->next = dh->next; else fs->dh_lru = dh->next;
	if (dh->next) dh->next->prev = dh->prev;
	dh->prev = dh->next = NULL;
}

static void dh_front(ext2_fs_t *fs, ext2_dirhash_t *dh)
{
	dh->prev = NULL;
	dh->next = fs->dh_lru;
	if (fs->dh_lru) fs->dh_lru->prev = dh;
	fs->dh_lru = dh;
}

static void dh_free_mem(ext2_dirhash_t *dh)
{
	__atomic_sub_fetch(&dh_total, dh->bytes, __ATOMIC_RELAXED);
	kfree(dh->hv);
	kfree(dh->pos);
	kfree(dh->room);
	kfree(dh);
}

/* p's hash, if it has one, goes; reads are whole again until it is rebuilt */
static void dh_drop(ext2_fs_t *fs, ext2_inode_priv_t *p)
{
	ext2_dirhash_t *dh = p->dh;
	if (!dh) return;
	dh_unlink(fs, dh);
	p->dh = NULL;
	dh_free_mem(dh);
}

/* want more bytes for dh: the least recently used other hashes of this
 * filesystem go first while the bound would be passed; -1 if it still would */
static int dh_charge(ext2_fs_t *fs, ext2_dirhash_t *dh, size_t want)
{
	size_t cap = dh_cap();
	while (__atomic_load_n(&dh_total, __ATOMIC_RELAXED) + want > cap) {
		ext2_dirhash_t *v = fs->dh_lru;
		while (v && v->next) v = v->next;
		while (v && v == dh) v = v->prev;
		if (!v) return -1;
		dh_drop(fs, v->owner);
	}
	__atomic_add_fetch(&dh_total, want, __ATOMIC_RELAXED);
	dh->bytes += want;
	return 0;
}

static void dh_uncharge(ext2_dirhash_t *dh, size_t n)
{
	__atomic_sub_fetch(&dh_total, n, __ATOMIC_RELAXED);
	dh->bytes -= n;
}

static void dh_put(ext2_dirhash_t *dh, uint32_t hv, uint32_t pos)
{
	uint32_t m = dh->nslots - 1;
	for (uint32_t i = hv & m; ; i = (i + 1) & m)
		if (dh->pos[i] == DH_EMPTY || dh->pos[i] == DH_GONE) {
			if (dh->pos[i] == DH_GONE) dh->gone--;
			dh->hv[i] = hv;
			dh->pos[i] = pos;
			dh->live++;
			return;
		}
}

/* a table of n slots with the live names; the removed ones are left behind */
static int dh_resize(ext2_fs_t *fs, ext2_dirhash_t *dh, uint32_t n)
{
	size_t nb = (size_t)n * 8, ob = (size_t)dh->nslots * 8;
	if (nb > ob && dh_charge(fs, dh, nb - ob)) return -1;
	uint32_t *hv = kmalloc_buf((size_t)n * 4), *pos = kmalloc_buf((size_t)n * 4);
	if (!hv || !pos) {
		kfree(hv);
		kfree(pos);
		if (nb > ob) dh_uncharge(dh, nb - ob);
		return -1;
	}
	memset(pos, 0xFF, (size_t)n * 4);
	uint32_t *ohv = dh->hv, *opos = dh->pos, on = dh->nslots;
	dh->hv = hv;
	dh->pos = pos;
	dh->nslots = n;
	dh->live = dh->gone = 0;
	for (uint32_t i = 0; i < on; i++)
		if (opos[i] != DH_EMPTY && opos[i] != DH_GONE) dh_put(dh, ohv[i], opos[i]);
	kfree(ohv);
	kfree(opos);
	if (nb < ob) dh_uncharge(dh, ob - nb);
	return 0;
}

static int dh_insert(ext2_fs_t *fs, ext2_dirhash_t *dh, uint32_t hv, uint32_t pos)
{
	if ((dh->live + dh->gone + 1) * 4 > dh->nslots * 3) {
		uint32_t n = 64;
		while (n < (dh->live + 1) * 2) n <<= 1;
		if (dh_resize(fs, dh, n)) return -1;
	}
	dh_put(dh, hv, pos);
	return 0;
}

static void dh_delete(ext2_dirhash_t *dh, uint32_t hv, uint32_t pos)
{
	uint32_t m = dh->nslots - 1;
	for (uint32_t i = hv & m; dh->pos[i] != DH_EMPTY; i = (i + 1) & m)
		if (dh->pos[i] == pos && dh->hv[i] == hv) {
			dh->pos[i] = DH_GONE;
			dh->live--;
			dh->gone++;
			return;
		}
}

/* block lbn's room, the array grown to hold it */
static int dh_set_room(ext2_fs_t *fs, ext2_dirhash_t *dh, uint32_t lbn, uint16_t room)
{
	if (lbn >= dh->blkcap) {
		uint32_t cap = dh->blkcap ? dh->blkcap : 16;
		while (cap <= lbn) cap *= 2;
		if (dh_charge(fs, dh, (size_t)(cap - dh->blkcap) * 2)) return -1;
		uint16_t *r = kmalloc((size_t)cap * 2);
		if (!r) { dh_uncharge(dh, (size_t)(cap - dh->blkcap) * 2); return -1; }
		if (dh->room) memcpy(r, dh->room, (size_t)dh->nblocks * 2);
		kfree(dh->room);
		dh->room = r;
		dh->blkcap = cap;
	}
	dh->room[lbn] = room;
	if (lbn >= dh->nblocks) dh->nblocks = lbn + 1;
	return 0;
}

/* name's record by the hash: 1 and its position, inode and type; 0 if the
 * directory has no such name; -1 if a block could not be read (read it whole) */
static int dh_lookup(ext2_fs_t *fs, ext2_dirhash_t *dh, ext2_inode_t *dir, const char *name,
                     uint32_t nlen, uint32_t *pos_out, uint32_t *ino_out, uint8_t *ft_out)
{
	uint32_t hv = dh_name_hash(name, nlen), m = dh->nslots - 1, best = DH_EMPTY, ino = 0;
	uint8_t ft = 0;
	for (uint32_t i = hv & m; dh->pos[i] != DH_EMPTY; i = (i + 1) & m) {
		uint32_t pos = dh->pos[i];
		if (pos == DH_GONE || dh->hv[i] != hv || pos >= best) continue;
		uint32_t off = pos % fs->block_size;
		uint64_t phys = inode_map_block(fs, dir, pos / fs->block_size);
		if (!phys) continue;
		bc_ent_t *e = bget(fs, phys);
		if (!e) return -1;
		ext2_dirent_t *de = (ext2_dirent_t *)(e->buf + off);
		if (off + 8 <= fs->block_size && de->inode && off + 8u + de->name_len <= fs->block_size &&
		    de->name_len == nlen && memcmp(de->name, name, nlen) == 0) {
			best = pos;   /* the first, should a damaged directory hold it twice */
			ino = de->inode;
			ft = de->file_type;
		}
		bput(fs, e);
	}
	if (best == DH_EMPTY) return 0;
	*pos_out = best;
	*ino_out = ino;
	if (ft_out) *ft_out = ft;
	return 1;
}

/* p's hash, built if p is a large directory and memory allows, else NULL */
static ext2_dirhash_t *dh_get(ext2_fs_t *fs, ext2_inode_priv_t *p)
{
	if (p->dh) {
		dh_unlink(fs, p->dh);
		dh_front(fs, p->dh);
		return p->dh;
	}
	uint64_t size = ino_size(&p->raw);
	uint32_t bs = fs->block_size;
	if (p->dead || !S_ISDIR(p->raw.i_mode) || size < (uint64_t)DH_MIN_BLOCKS * bs || size >= DH_GONE)
		return NULL;
	ext2_dirhash_t *dh = kmalloc(sizeof *dh);
	if (!dh) return NULL;
	dh->owner = p;
	p->dh = dh;
	dh_front(fs, dh);
	/* a table from the start: a damaged directory may hold no record at all */
	if (dh_charge(fs, dh, sizeof *dh) || dh_resize(fs, dh, 64)) { dh_drop(fs, p); return NULL; }
	uint32_t nblk = (uint32_t)((size + bs - 1) / bs);
	for (uint32_t lbn = 0; lbn < nblk; lbn++) {
		uint64_t phys = inode_map_block(fs, &p->raw, lbn);
		bc_ent_t *e = phys ? bget(fs, phys) : NULL;
		if (phys && !e) { dh_drop(fs, p); return NULL; }
		if (dh_set_room(fs, dh, lbn, e ? dh_block_room(fs, e->buf) : 0)) { if (e) bput(fs, e); dh_drop(fs, p); return NULL; }
		if (!e) continue;   /* a hole: dir_add_entry passes it too */
		/* the records dir_find would match, as it walks them */
		for (uint32_t off = 0; off + 8 <= bs; ) {
			ext2_dirent_t *de = (ext2_dirent_t *)(e->buf + off);
			if (de->rec_len < 8 || off + de->rec_len > bs) break;
			if (de->inode && off + 8u + de->name_len <= bs &&
			    dh_insert(fs, dh, dh_name_hash(de->name, de->name_len), lbn * bs + off)) {
				bput(fs, e);
				dh_drop(fs, p);
				return NULL;
			}
			off += de->rec_len;
		}
		bput(fs, e);
	}
	return dh;
}

static int dh_checking(void)
{
	if (dh_check < 0) dh_check = cmdline_has("ranix.test_hooks") ? 1 : 0;
	return dh_check;
}

static uint32_t dir_find_whole(ext2_fs_t *fs, ext2_inode_t *dir, const char *name, uint8_t *ftype);

/* metadata_csum htree -> linear: block 0 (the dx root: "." and a ".." whose
 * record holds the index) keeps "." and ".." with ".." running up to a leaf
 * tail; every index node (one empty record over the whole block) becomes one
 * empty record up to a leaf tail; leaves are already linear blocks with tails.
 * Each rewritten block gets its leaf checksum. The caller clears
 * EXT4_INDEX_FL and writes the inode. -EIO when a block is not what an htree
 * has there (nothing is changed then). */
static int dir_drop_index(ext2_fs_t *fs, uint32_t dino, ext2_inode_t *dir)
{
	uint32_t bs = fs->block_size, tail_end = bs - EXT4_DIRENT_TAIL_SIZE;
	uint64_t dsz = (uint64_t)dir->i_size_lo | ((uint64_t)dir->i_size_high << 32);
	uint32_t nblk = (uint32_t)((dsz + bs - 1) / bs);
	uint8_t *blk = ext2_alloc_page();
	if (!blk) return -ENOMEM;
	uint64_t phys0 = inode_map_block(fs, dir, 0);
	const ext2_dirent_t *d0 = (const ext2_dirent_t *)blk, *dd0 = (const ext2_dirent_t *)(blk + 12);
	if (!phys0 || read_block(fs, phys0, blk) != 0 || d0->rec_len != 12 || d0->name_len != 1 ||
	    dd0->name_len != 2 || dd0->rec_len != bs - 12) {
		ext2_free_page(blk);
		return -EIO;   /* not a dx root: leave the directory as it is */
	}
	uint32_t was = dir->i_flags;
	dir->i_flags &= ~EXT4_INDEX_FL;   /* the blocks below are summed as leaves */
	for (uint32_t lbn = 0; lbn < nblk; lbn++) {
		uint64_t phys = lbn ? inode_map_block(fs, dir, lbn) : phys0;
		if (!phys || read_block(fs, phys, blk) != 0) { dir->i_flags = was; ext2_free_page(blk); return -EIO; }
		ext2_dirent_t *de = (ext2_dirent_t *)blk;
		if (lbn == 0) {
			ext2_dirent_t *dd = (ext2_dirent_t *)(blk + 12);
			memset(blk + 24, 0, bs - 24);         /* the dx root info and entries */
			dd->rec_len = (uint16_t)(tail_end - 12);
		} else if (!de->inode && de->rec_len == bs) {
			memset(blk, 0, bs);                   /* an index node */
			de->rec_len = (uint16_t)tail_end;
		} else {
			continue;                             /* a leaf */
		}
		ext4_dirent_tail_init(blk, bs);
		dir_block_write(fs, dino, dir, lbn, phys, blk);
	}
	ext2_free_page(blk);
	return 0;
}

/* Add a dirent to a directory. Modifies dir_in in memory; caller writes inode.
 * With a hash, the first block with room is known and only it is read. */
/* fscrypt files (ext4's encrypt feature). There is no way to add a key here, so
 * they are what Linux's Documentation/filesystems/fscrypt.rst ("Without the key")
 * makes them: their attributes read and they can be removed, but a regular file
 * does not open or change size, a link's target does not read, and an encrypted
 * directory takes no new names (ENOKEY). The rest of the filesystem is ordinary. */
#define EXT4_INCOMPAT_ENCRYPT 0x10000
#define EXT4_ENCRYPT_FL       0x800

static int key_missing(const ext2_inode_t *in)
{
	return in->i_flags & EXT4_ENCRYPT_FL ? -ENOKEY : 0;
}

static int dir_add_entry(ext2_fs_t *fs, uint32_t dir_ino, ext2_inode_t *dir_in,
                         uint32_t ino, const char *name, uint8_t ftype)
{
	if (key_missing(dir_in)) return -ENOKEY;
	uint8_t nlen = 0; while (name[nlen]) nlen++;
	uint16_t need = dirent_need(nlen);
	if (dir_in->i_flags & EXT4_INDEX_FL) {
		/* An htree we do not keep (Ranix finds names through its own hash,
		 * dh_*). Without checksums its nodes read as empty records, so dropping
		 * the index leaves a valid linear directory, as Linux's ext2 does on
		 * every change. With them the root and the nodes are rewritten as
		 * linear blocks with a leaf tail first (dir_drop_index), so the
		 * directory stays one Linux's ext4 and e2fsck read as valid. It took
		 * no new names before: dpkg's /var/lib/dpkg/info is an htree, and
		 * apt could install a few packages, never a desktop. */
		int dr = fs->csum ? dir_drop_index(fs, dir_ino, dir_in) : 0;
		if (dr) return dr;
		dir_in->i_flags &= ~EXT4_INDEX_FL;
	}
	uint8_t *blk = ext2_alloc_page();
	if (!blk) return -ENOMEM;

	uint64_t dsz = (uint64_t)dir_in->i_size_lo | ((uint64_t)dir_in->i_size_high << 32);
	uint32_t nblk = (uint32_t)((dsz + fs->block_size - 1) / fs->block_size);
	ext2_inode_priv_t *dp = (ext2_inode_priv_t *)((char *)dir_in - __builtin_offsetof(ext2_inode_priv_t, raw));
	ext2_dirhash_t *dh = dp->dh;
	uint32_t from = 0;
	if (dh) {   /* the first block with room, or past the last */
		while (from < dh->nblocks && dh->room[from] < need) from++;
		if (dh->nblocks != nblk) { dh_drop(fs, dp); dh = NULL; from = 0; }
	}

	for (uint32_t lbn = from; lbn < nblk; lbn++) {
		uint64_t phys = inode_map_block(fs, dir_in, lbn);
		if (!phys || read_block(fs, phys, blk) != 0) {
			/* it said this block had room: wrong, so drop it and read it all */
			if (dh) { dh_drop(fs, dp); dh = NULL; lbn = (uint32_t)-1; }
			continue;
		}
		uint32_t off = 0, end = dir_end(fs, blk);
		while (off + 8 <= end) {
			ext2_dirent_t *de = (ext2_dirent_t *)(blk + off);
			if (de->rec_len < 8 || off + de->rec_len > end) break;
			uint16_t used = de->inode ? dirent_need(de->name_len) : 0;
			if (used > de->rec_len) break;
			uint16_t avail = de->rec_len - used;
			if (avail >= need) {
				if (de->inode) { de->rec_len = used; off += used; de = (ext2_dirent_t *)(blk + off); de->rec_len = avail; }
				de->inode     = ino;
				de->name_len  = nlen;
				de->file_type = ftype;
				memcpy(de->name, name, nlen);
				dir_block_write(fs, dir_ino, dir_in, lbn, phys, blk);
				if (dh && (dh_insert(fs, dh, dh_name_hash(name, nlen), lbn * fs->block_size + off) ||
				           dh_set_room(fs, dh, lbn, dh_block_room(fs, blk))))
					dh_drop(fs, dp);
				ext2_free_page(blk);
				return 0;
			}
			off += de->rec_len;
		}
		if (dh) { dh_drop(fs, dp); dh = NULL; lbn = (uint32_t)-1; }   /* the same */
	}

	/* Allocate new block for directory: a block map's, or the end of its extents
	 * (mkfs.ext4 gives the root and lost+found extents) */
	uint64_t phys = (dir_in->i_flags & EXT4_EXTENTS_FL) ? ext_append(fs, dir_ino, dir_in, nblk)
	                                                    : inode_alloc_block(fs, dir_in, dir_ino, nblk);
	if (!phys) { ext2_free_page(blk); return -ENOSPC; }

	/* with checksums the block ends in its tail, the one record running up to it */
	uint32_t end = fs->csum ? fs->block_size - EXT4_DIRENT_TAIL_SIZE : fs->block_size;
	memset(blk, 0, fs->block_size);
	ext2_dirent_t *de = (ext2_dirent_t *)blk;
	de->inode     = ino;
	de->rec_len   = (uint16_t)end;
	de->name_len  = nlen;
	de->file_type = ftype;
	memcpy(de->name, name, nlen);
	if (fs->csum) ext4_dirent_tail_init(blk, fs->block_size);
	dir_block_write(fs, dir_ino, dir_in, nblk, phys, blk);

	dir_in->i_size_lo = (uint32_t)(dsz + fs->block_size);
	if (dh && (dh_set_room(fs, dh, nblk, (uint16_t)(end - need)) ||
	           dh_insert(fs, dh, dh_name_hash(name, nlen), nblk * fs->block_size)))
		dh_drop(fs, dp);
	ext2_free_page(blk);
	return 0;
}

/* Remove a dirent from a directory. Returns inode number of removed entry or 0. */
static uint32_t dir_remove_entry(ext2_fs_t *fs, ext2_inode_t *dir_in, const char *name)
{
	uint8_t nlen = 0; while (name[nlen]) nlen++;
	uint8_t *blk = ext2_alloc_page();
	if (!blk) return 0;

	uint64_t dsz = (uint64_t)dir_in->i_size_lo | ((uint64_t)dir_in->i_size_high << 32);
	uint32_t nblk = (uint32_t)((dsz + fs->block_size - 1) / fs->block_size);
	ext2_inode_priv_t *dp = (ext2_inode_priv_t *)((char *)dir_in - __builtin_offsetof(ext2_inode_priv_t, raw));
	ext2_dirhash_t *dh = dp->dh;
	uint32_t from = 0, only = 0;
	if (dh) {   /* with a hash only the name's block is read */
		uint32_t pos, ino;
		int r = dh_lookup(fs, dh, dir_in, name, nlen, &pos, &ino, NULL);
		if (r == 1) { from = pos / fs->block_size; only = 1; }
		else if (r == 0 && !dh_checking()) { ext2_free_page(blk); return 0; }
		else if (r < 0) { dh_drop(fs, dp); dh = NULL; }
	}

	for (uint32_t lbn = from; lbn < nblk; lbn++) {
		uint64_t phys = inode_map_block(fs, dir_in, lbn);
		if (!phys || read_block(fs, phys, blk) != 0) {
			if (only) { dh_drop(fs, dp); dh = NULL; only = 0; lbn = (uint32_t)-1; }   /* read it all */
			continue;
		}
		uint32_t off = 0;
		ext2_dirent_t *prev = NULL;
		while (off + 8 <= fs->block_size) {
			ext2_dirent_t *de = (ext2_dirent_t *)(blk + off);
			if (de->rec_len < 8 || off + de->rec_len > fs->block_size) break;
			if (de->inode && de->name_len == nlen && memcmp(de->name, name, nlen) == 0) {
				uint32_t found_ino = de->inode;
				if (prev) {
					prev->rec_len = (uint16_t)(prev->rec_len + de->rec_len);
				} else {
					de->inode = 0; /* mark as deleted */
				}
				/* a leaf only, so an htree stays valid, as with Linux's ext4 */
				dir_block_write(fs, dp->ino, dir_in, lbn, phys, blk);
				if (dh && !only) {   /* the hash said there was no such name */
					kprintf(KERN_ERR "ext2: directory %u: hash missed '%s' on removal\n", dp->ino, name);
					dh_drop(fs, dp);
				} else if (dh) {
					dh_delete(dh, dh_name_hash(name, nlen), lbn * fs->block_size + off);
					if (dh_set_room(fs, dh, lbn, dh_block_room(fs, blk))) dh_drop(fs, dp);
				}
				ext2_free_page(blk);
				return found_ino;
			}
			prev = de;
			off += de->rec_len;
		}
		/* the hash put the name in this block and it is not there */
		if (only) { dh_drop(fs, dp); dh = NULL; only = 0; lbn = (uint32_t)-1; }
	}
	ext2_free_page(blk);
	return 0;
}

/* Free the part of an indirect tree past keep logical blocks. *slot is a block
 * of pointers whose first entry maps logical block base. depth 1 points at data.
 * Caller holds fs->lock. */
static void trunc_tree(ext2_fs_t *fs, ext2_inode_t *in, uint32_t *slot, int depth,
                       uint64_t base, uint64_t keep)
{
	if (!*slot) return;
	uint32_t ppp = fs->block_size / 4;
	uint64_t span = 1;
	for (int i = 1; i < depth; i++) span *= ppp;
	uint32_t self = *slot;
	bc_ent_t *e = bget(fs, self);
	if (!e) return;
	uint32_t *p = (uint32_t *)e->buf;
	for (uint32_t i = 0; i < ppp; i++) {
		uint64_t b = base + i * span;
		if (b + span <= keep || !p[i]) continue;
		if (depth == 1) {
			free_block(fs, p[i]);
			in->i_blocks_lo -= fs->sectors_per_block;
			p[i] = 0;
		} else {
			trunc_tree(fs, in, &p[i], depth - 1, b, keep);
		}
		bdirty(fs, e);
	}
	bput(fs, e);
	if (keep <= base) {
		free_block(fs, self);
		in->i_blocks_lo -= fs->sectors_per_block;
		*slot = 0;
	}
}

/* Free every data block past the first keep. Caller holds fs->lock. */
static void inode_free_blocks(ext2_fs_t *fs, ext2_inode_t *in, uint64_t keep)
{
	if (in->i_flags & EXT4_EXTENTS_FL) {
		/* all of it goes with the file; a cut short is do_truncate's ext_remove_range */
		if (keep) return;
		ext4_eh_t *root = (ext4_eh_t *)in->i_block;
		ext_free_tree(fs, in, root, 4, root->eh_depth);
		if (root->eh_magic == EXT4_EXT_MAGIC) root->eh_entries = root->eh_depth = 0;
		return;
	}
	uint64_t ppp = fs->block_size / 4;

	/* Direct */
	for (uint32_t i = keep < 12 ? (uint32_t)keep : 12; i < 12; i++)
		if (in->i_block[i]) {
			free_block(fs, in->i_block[i]);
			in->i_blocks_lo -= fs->sectors_per_block;
			in->i_block[i] = 0;
		}

	trunc_tree(fs, in, &in->i_block[12], 1, 12, keep);
	trunc_tree(fs, in, &in->i_block[13], 2, 12 + ppp, keep);
	trunc_tree(fs, in, &in->i_block[14], 3, 12 + ppp + ppp * ppp, keep);
}

static int do_truncate(ext2_fs_t *fs, ext2_inode_priv_t *priv, vfs_inode_t *vi, uint64_t len)
{
	ext2_inode_t *in = &priv->raw;
	int ext = (in->i_flags & EXT4_EXTENTS_FL) != 0;
	if (len > ino_max_blocks(fs) * fs->block_size) return -EFBIG;
	uint64_t old = ino_size(in);
	/* truncated to the size it has, a file still loses what is past its end: what
	 * fallocate KEEP_SIZE put there, or a truncate the power cut short */
	if (len <= old) {
		uint32_t tail = (uint32_t)(len % fs->block_size);
		uint64_t keep = (len + fs->block_size - 1) / fs->block_size;
		if (ext) {
			int r = ext_remove_range(fs, priv->ino, in, keep, 0x100000000ull);
			if (r) { ino_write(fs, priv); return r; }   /* the tree may have been changed */
		} else {
			inode_free_blocks(fs, in, keep);
		}
		/* what a later extension must read as zeros; cipher text without its key
		 * (an orphan at the mount) stays whole, as its last bytes are not told apart */
		if (tail && !key_missing(in)) {
			uint64_t phys = inode_map_block(fs, in, (uint32_t)(len / fs->block_size));
			bc_ent_t *e = phys ? bget(fs, phys) : NULL;
			if (e) {
				memset(e->buf + tail, 0, fs->block_size - tail);
				bdirty_file(fs, priv, e, 1);
				bput(fs, e);
			}
		}
	}
	in->i_size_lo   = (uint32_t)len;
	in->i_size_high = (uint32_t)(len >> 32);
	if (vi) vi->size = len;
	ino_stamp(fs, in, vi, 1);
	return ino_write(fs, priv) ? -5 : 0;
}

/* The last link is gone. An open file keeps its blocks until the last close.
 * Caller holds fs->lock. */
static void ino_release(ext2_fs_t *fs, ext2_inode_priv_t *p)
{
	ext2_inode_t *in = &p->raw;
	if (p->opens) {
		if (p->orphan) {            /* on the list already: twice would make a ring */
			kprintf(KERN_ERR "ext2: inode %u released twice while open\n", p->ino);
			return;
		}
		/* on the superblock's list, for a crash before the last close */
		p->orphan = 1;
		in->i_dtime = fs->last_orphan;
		fs->last_orphan = p->ino;
		fs->sb_dirty = 1;
		ino_write(fs, p);
		return;
	}
	/* a fast symlink's text is in i_block; its only block can be an xattr one
	 * (Linux's ext4_inode_is_fast_symlink) */
	uint32_t ea = ino_file_acl(fs, in) ? fs->sectors_per_block : 0;
	int fast_link = S_ISLNK(in->i_mode) && in->i_blocks_lo == ea && !(in->i_flags & EXT4_EXTENTS_FL);
	int dev = S_ISCHR(in->i_mode) || S_ISBLK(in->i_mode) || S_ISFIFO(in->i_mode);
	if (!fast_link && !dev) inode_free_blocks(fs, in, 0);
	xattr_release(fs, in);
	int64_t s, ns;
	ranix_walltime(&s, &ns);
	in->i_dtime = (uint32_t)s;
	ino_write(fs, p);
	free_inode(fs, p->ino, S_ISDIR(in->i_mode));
	iforget(fs, p);
}

static void orphan_unlink(ext2_fs_t *fs, ext2_inode_priv_t *p)
{
	uint32_t next = p->raw.i_dtime;
	if (fs->last_orphan == p->ino) {
		fs->last_orphan = next;
		fs->sb_dirty = 1;
	} else {
		uint32_t steps = 0;
		for (uint32_t i = fs->last_orphan; i; ) {
			if (++steps > 100000) {   /* a ring in the list: stop walking it */
				kprintf(KERN_ERR "ext2: orphan list loops, inode %u not found in it\n", p->ino);
				break;
			}
			ext2_inode_priv_t *q = iget(fs, i);
			if (!q) break;
			if (q->raw.i_dtime == p->ino) {
				q->raw.i_dtime = next;
				ino_write(fs, q);
				break;
			}
			i = q->raw.i_dtime;
		}
	}
	p->orphan = 0;
	p->raw.i_dtime = 0;
}

static int ext2_open(vfs_inode_t *vi, vfs_file_t *f, int flags)
{
	ext2_inode_priv_t *priv = vi->priv;
	ext2_fs_t *fs = priv->fs;
	int r = 0;
	if (ext2_hold(fs)) return -ENOENT;   /* unmounted since the walk found it */
	mutex_lock(&fs->lock);
	if (priv->dead) {               /* freed since the walk found it */
		mutex_unlock(&fs->lock);
		ext2_drop(fs, &fs->opens);
		return -ESTALE;         /* the VFS says ENOENT, or with O_CREAT makes the file */
	}
	if (!(flags & O_PATH) && (r = key_missing(&priv->raw))) {
		mutex_unlock(&fs->lock);
		ext2_drop(fs, &fs->opens);
		return r;
	}
	priv->opens++;
	int trunc = (flags & O_TRUNC) && (flags & 3) && ino_size(&priv->raw);
	if (trunc)
		r = do_truncate(fs, priv, vi, 0);
	if (r) priv->opens--;
	mutex_unlock(&fs->lock);
	if (r) ext2_drop(fs, &fs->opens);
	else f->priv = fs;              /* counted: its close uncounts it */
	if (!r && trunc) vm_unmap_file_beyond(vi, 0);   /* mapped pages go, as truncate(2); outside fs->lock */
	return r;
}

static int ext2_close(vfs_file_t *f)
{
	ext2_inode_priv_t *priv = f->inode->priv;
	ext2_fs_t *fs = priv->fs;
	mutex_lock(&fs->lock);
	if (priv->opens && --priv->opens == 0 && priv->orphan) {
		orphan_unlink(fs, priv);
		ino_release(fs, priv);
	}
	mutex_unlock(&fs->lock);
	if (f->priv == fs) ext2_drop(fs, &fs->opens);
	return 0;
}

/* An open directory keeps the filesystem too: getdents and fchdir go on using it. */
static int ext2_dir_open(vfs_inode_t *vi, vfs_file_t *f, int flags)
{
	ext2_fs_t *fs = ((ext2_inode_priv_t *)vi->priv)->fs;
	(void)flags;
	if (ext2_hold(fs)) return -ENOENT;
	f->priv = fs;
	return 0;
}

static int ext2_dir_close(vfs_file_t *f)
{
	ext2_fs_t *fs = ((ext2_inode_priv_t *)f->inode->priv)->fs;
	if (f->priv == fs) ext2_drop(fs, &fs->opens);
	return 0;
}

static int ext2_truncate(vfs_inode_t *vi, off_t len)
{
	ext2_inode_priv_t *priv = vi->priv;
	ext2_fs_t *fs = priv->fs;
	if (len < 0) return -EINVAL;
	mutex_lock(&fs->lock);
	int r = priv->dead ? -ENOENT : key_missing(&priv->raw);
	if (!r) r = do_truncate(fs, priv, vi, (uint64_t)len);
	mutex_unlock(&fs->lock);
	return r;
}

/* name's inode in dir (type in *ftype), or 0: by the hash of a large
 * directory, else by reading it whole */
static uint32_t dir_find(ext2_fs_t *fs, ext2_inode_t *dir, const char *name, uint8_t *ftype)
{
	size_t len = strlen(name);
	if (len > 255) return 0;
	ext2_inode_priv_t *p = (ext2_inode_priv_t *)((char *)dir - __builtin_offsetof(ext2_inode_priv_t, raw));
	ext2_dirhash_t *dh = dh_get(fs, p);
	if (dh) {
		uint32_t pos, ino;
		uint8_t ft;
		int r = dh_lookup(fs, dh, dir, name, (uint32_t)len, &pos, &ino, &ft);
		if (r == 1) { if (ftype) *ftype = ft; return ino; }
		if (r == 0) {
			if (!dh_checking()) return 0;
			uint32_t w = dir_find_whole(fs, dir, name, ftype);
			if (w) {
				kprintf(KERN_ERR "ext2: directory %u: hash missed '%s'\n", p->ino, name);
				dh_drop(fs, p);
			}
			return w;
		}
		dh_drop(fs, p);   /* a block could not be read: read it whole */
	}
	return dir_find_whole(fs, dir, name, ftype);
}

static uint32_t dir_find_whole(ext2_fs_t *fs, ext2_inode_t *dir, const char *name, uint8_t *ftype)
{
	size_t len = strlen(name);
	uint8_t nlen = (uint8_t)len;
	uint64_t size = ino_size(dir);
	uint32_t found = 0;
	if (len > 255) return 0;

	for (uint32_t lbn = 0; !found && (uint64_t)lbn * fs->block_size < size; lbn++) {
		uint64_t phys = inode_map_block(fs, dir, lbn);
		if (!phys) continue;
		bc_ent_t *e = bget(fs, phys);
		if (!e) break;
		uint32_t off = 0;
		while (off + 8 <= fs->block_size) {
			ext2_dirent_t *de = (ext2_dirent_t *)(e->buf + off);
			/* rec_len/name_len come from disk; keep the header and the name
			 * inside the block so a corrupt directory can't read off the page. */
			if (de->rec_len < 8 || off + de->rec_len > fs->block_size) break;
			if (de->inode != 0 && off + 8u + de->name_len <= fs->block_size &&
			    de->name_len == nlen && memcmp(de->name, name, nlen) == 0) {
				found = de->inode;
				if (ftype) *ftype = de->file_type;
				break;
			}
			off += de->rec_len;
		}
		bput(fs, e);
	}
	return found;
}

static uint8_t mode_ftype(mode_t m)
{
	if (S_ISREG(m))  return 1;
	if (S_ISDIR(m))  return 2;
	if (S_ISCHR(m))  return 3;
	if (S_ISBLK(m))  return 4;
	if (S_ISFIFO(m)) return 5;
	if ((m & 0170000) == 0140000) return 6;
	if (S_ISLNK(m))  return 7;
	return 0;
}

/* A directory's link count for a subdirectory more or less, as Linux's
 * ext4_inc_count / ext4_dec_count keep it: with dir_nlink, 1 means "too many to
 * count" and stays 1; a directory never drops below 2. */
static void dir_nlink_inc(ext2_inode_t *d) { if (d->i_links_count != 1) d->i_links_count++; }
static void dir_nlink_dec(ext2_inode_t *d) { if (d->i_links_count > 2) d->i_links_count--; }

/* A new inode, in the table and on disk. Caller holds fs->lock. */
static ext2_inode_priv_t *ino_new(ext2_fs_t *fs, ext2_inode_priv_t *dp, uint16_t mode, uint16_t links)
{
	uint32_t ino = alloc_inode(fs, (dp->ino - 1) / fs->inodes_per_group, S_ISDIR(mode));
	if (!ino) return NULL;
	ext2_inode_priv_t *p = iget(fs, ino);
	if (!p) { free_inode(fs, ino, S_ISDIR(mode)); return NULL; }
	inode_slot_clear(fs, ino);
	mode_t m = mode;
	gid_t gid = vfs_new_inode_gid(dp->raw.i_mode, ino_gid(&dp->raw), &m);   /* a setgid dir's group */
	memset(&p->raw, 0, sizeof(p->raw));
	p->raw.i_mode        = (uint16_t)m;
	p->raw.i_links_count = links;
	process_t *t = task_current();
	ino_set_uid(&p->raw, task_fsuid(t));
	ino_set_gid(&p->raw, gid);
	if (fs->inode_size >= sizeof(ext2_inode_t)) p->raw.i_extra_isize = 32;
	/* a fresh generation, as Linux's ext4 gives each new inode: a file handle
	 * taken of the file that had this number before no longer opens this one */
	csprng_bytes(&p->raw.i_generation, sizeof(p->raw.i_generation));
	ino_stamp(fs, &p->raw, NULL, 1);
	p->raw.i_atime = p->raw.i_mtime;
	p->raw.i_atime_extra = p->raw.i_mtime_extra;
	p->ea_none = p->acl_known = 1;
	if (acl_inherit(fs, dp, p) != 0) {   /* no room for them */
		p->raw.i_links_count = 0;
		ino_release(fs, p);
		return NULL;
	}
	return p;
}

/* create, and with out set hand back the new file held as one open (its
 * unlink before the opener's own open then orphans it; create_release lets go) */
static int ext2_create_held(vfs_inode_t *dir, const char *name, mode_t mode, vfs_inode_t **out)
{
	ext2_inode_priv_t *dpriv = dir->priv;
	ext2_fs_t *fs = dpriv->fs;
	int r = -5;
	if (strlen(name) > 255) return -ENAMETOOLONG;

	mutex_lock(&fs->lock);
	if (dpriv->dead) { r = -ENOENT; goto out; }   /* a removed directory takes no names */
	if (dir_find(fs, &dpriv->raw, name, NULL)) { r = -17; goto out; }
	ext2_inode_priv_t *p = ino_new(fs, dpriv, (uint16_t)(S_IFREG | (mode & 0xFFF)), 1);
	if (!p) { r = -28; goto out; }
	if (fs->geom.incompat & EXT4_INCOMPAT_EXTENTS) ext_tree_init(&p->raw);
	if (ino_write(fs, p) != 0 ||
	    (r = dir_add_entry(fs, dpriv->ino, &dpriv->raw, p->ino, name, 1 /*EXT2_FT_REG_FILE*/)) != 0) {
		p->raw.i_links_count = 0;
		ino_release(fs, p);
		goto out;
	}
	ino_stamp(fs, &dpriv->raw, dir, 1);
	ino_write(fs, dpriv);
	dir->size = dpriv->raw.i_size_lo;
	r = 0;
	if (out && (*out = ext2_vfs_inode(fs, p)) != NULL) p->opens++;
out:
	mutex_unlock(&fs->lock);
	return r;
}

static int ext2_create(vfs_inode_t *dir, const char *name, mode_t mode)
{
	return ext2_create_held(dir, name, mode, NULL);
}

static int ext2_create_open(vfs_inode_t *dir, const char *name, mode_t mode, vfs_inode_t **out)
{
	*out = NULL;
	return ext2_create_held(dir, name, mode, out);   /* no vnode (no memory): the VFS looks it up */
}

/* O_TMPFILE: a file with no name, held as create_open's is. It is on the orphan
 * list from the start (a crash frees it at the next mount, by this driver,
 * Linux or e2fsck); its last close frees it unless linkat named it. This copy
 * is the file's only one until then, so evict takes it, out of every walk. */
static int ext2_tmpfile(vfs_inode_t *dir, mode_t mode, vfs_inode_t **out)
{
	ext2_inode_priv_t *dpriv = dir->priv;
	ext2_fs_t *fs = dpriv->fs;
	int r = 0;
	mutex_lock(&fs->lock);
	ext2_inode_priv_t *p = NULL;
	if (dpriv->dead) r = -ENOENT;
	else if (!(p = ino_new(fs, dpriv, (uint16_t)(S_IFREG | (mode & 0xFFF)), 0))) r = -ENOSPC;
	if (!r) {
		if (fs->geom.incompat & EXT4_INCOMPAT_EXTENTS) ext_tree_init(&p->raw);
		if (!(*out = ext2_vfs_inode(fs, p))) r = -ENOMEM;
		else { (*out)->cached = 1; p->opens++; }
		ino_release(fs, p);   /* held: onto the orphan list; not held: freed */
	}
	mutex_unlock(&fs->lock);
	return r;
}

static void ext2_evict(vfs_inode_t *vi)
{
	vi->cached = 0;
	vfs_inode_free(vi);
}

/* create_open's or tmpfile's hold goes: the last one on a removed file frees it, as a close */
static void ext2_create_release(vfs_inode_t *vi)
{
	ext2_inode_priv_t *priv = vi->priv;
	ext2_fs_t *fs = priv->fs;
	mutex_lock(&fs->lock);
	if (priv->opens && --priv->opens == 0 && priv->orphan) {
		orphan_unlink(fs, priv);
		ino_release(fs, priv);
	}
	mutex_unlock(&fs->lock);
}

static int ext2_mkdir(vfs_inode_t *dir, const char *name, mode_t mode)
{
	ext2_inode_priv_t *dpriv = dir->priv;
	ext2_fs_t *fs = dpriv->fs;
	int r = -5;
	if (strlen(name) > 255) return -ENAMETOOLONG;

	mutex_lock(&fs->lock);
	if (dpriv->dead) { r = -ENOENT; goto out; }   /* a removed directory takes no names */
	if (dir_find(fs, &dpriv->raw, name, NULL)) { r = -17; goto out; }
	if (dpriv->raw.i_links_count >= EXT2_LINK_MAX) { r = -31; goto out; }
	ext2_inode_priv_t *p = ino_new(fs, dpriv, (uint16_t)(S_IFDIR | (mode & 0xFFF)), 2);
	if (!p) { r = -28; goto out; }

	/* Allocate and write first block with . and .. */
	fs->goal = 0;
	uint32_t phys = inode_alloc_block(fs, &p->raw, p->ino, 0);
	bc_ent_t *e = phys ? bnew(fs, phys) : NULL;
	if (!e) { r = -28; p->raw.i_links_count = 0; ino_release(fs, p); goto out; }
	memset(e->buf, 0, fs->block_size);

	ext2_dirent_t *dot = (ext2_dirent_t *)e->buf;
	dot->inode     = p->ino;
	dot->rec_len   = 12;
	dot->name_len  = 1;
	dot->file_type = 2; /* EXT2_FT_DIR */
	dot->name[0]   = '.';

	ext2_dirent_t *dotdot = (ext2_dirent_t *)(e->buf + 12);
	dotdot->inode     = dpriv->ino;
	dotdot->rec_len   = (uint16_t)(fs->block_size - 12 - (fs->csum ? EXT4_DIRENT_TAIL_SIZE : 0));
	dotdot->name_len  = 2;
	dotdot->file_type = 2;
	dotdot->name[0]   = '.';
	dotdot->name[1]   = '.';
	if (fs->csum) ext4_dirent_tail_init(e->buf, fs->block_size);
	dir_block_dirty(fs, p->ino, &p->raw, 0, e);
	bput(fs, e);

	p->raw.i_size_lo = fs->block_size;
	r = -5;
	if (ino_write(fs, p) != 0 ||
	    (r = dir_add_entry(fs, dpriv->ino, &dpriv->raw, p->ino, name, 2 /*EXT2_FT_DIR*/)) != 0) {
		p->raw.i_links_count = 0;
		ino_release(fs, p);
		goto out;
	}
	dir_nlink_inc(&dpriv->raw);
	ino_stamp(fs, &dpriv->raw, dir, 1);
	ino_write(fs, dpriv);
	dir->size  = dpriv->raw.i_size_lo;
	dir->nlink = dpriv->raw.i_links_count;
	r = 0;
out:
	mutex_unlock(&fs->lock);
	return r;
}

/* Only . and .. left? A removed first entry leaves inode 0, so it can't be told
 * by position. */
static int dir_empty(ext2_fs_t *fs, ext2_inode_t *dir)
{
	uint64_t size = ino_size(dir);
	for (uint32_t lbn = 0; (uint64_t)lbn * fs->block_size < size; lbn++) {
		uint64_t phys = inode_map_block(fs, dir, lbn);
		if (!phys) continue;
		bc_ent_t *e = bget(fs, phys);
		if (!e) return 0;
		for (uint32_t off = 0; off + 8 <= fs->block_size; ) {
			ext2_dirent_t *de = (ext2_dirent_t *)(e->buf + off);
			if (de->rec_len < 8 || off + de->rec_len > fs->block_size) break;
			int dots = (de->name_len == 1 && de->name[0] == '.') ||
			           (de->name_len == 2 && de->name[0] == '.' && de->name[1] == '.');
			if (de->inode && !dots) { bput(fs, e); return 0; }
			off += de->rec_len;
		}
		bput(fs, e);
	}
	return 1;
}

/* A name of p is gone. Caller holds fs->lock. */
static void drop_link(ext2_fs_t *fs, ext2_inode_priv_t *p)
{
	if (S_ISDIR(p->raw.i_mode)) p->raw.i_links_count = 0;
	else if (p->raw.i_links_count > 0) p->raw.i_links_count--;
	ino_stamp(fs, &p->raw, NULL, 0);
	if (p->raw.i_links_count == 0) ino_release(fs, p);
	else ino_write(fs, p);
}

/* Point an existing name at another inode, which needs no room in the directory. */
static int dir_retarget(ext2_fs_t *fs, ext2_inode_t *dir, const char *name, uint32_t ino, uint8_t ftype)
{
	size_t nlen = strlen(name);
	uint64_t size = ino_size(dir);
	for (uint32_t lbn = 0; (uint64_t)lbn * fs->block_size < size; lbn++) {
		uint64_t phys = inode_map_block(fs, dir, lbn);
		bc_ent_t *e = phys ? bget(fs, phys) : NULL;
		if (!e) continue;
		for (uint32_t off = 0; off + 8 <= fs->block_size; ) {
			ext2_dirent_t *de = (ext2_dirent_t *)(e->buf + off);
			if (de->rec_len < 8 || off + de->rec_len > fs->block_size) break;
			if (de->inode && de->name_len == nlen && off + 8u + nlen <= fs->block_size &&
			    memcmp(de->name, name, nlen) == 0) {
				de->inode = ino;
				de->file_type = ftype;
				dir_block_dirty(fs, dir_ino(dir), dir, lbn, e);
				bput(fs, e);
				return 0;
			}
			off += de->rec_len;
		}
		bput(fs, e);
	}
	return -ENOENT;
}

/* Is ino dir itself or one of its ancestors? Caller holds fs->lock. */
static int dir_under(ext2_fs_t *fs, ext2_inode_priv_t *dir, uint32_t ino)
{
	for (int depth = 0; depth < 4096; depth++) {
		if (dir->ino == ino) return 1;
		if (dir->ino == EXT2_ROOT_INO) return 0;
		uint32_t up = dir_find(fs, &dir->raw, "..", NULL);
		if (!up || up == dir->ino || !(dir = iget(fs, up))) return 0;
	}
	return 1;   /* a loop already on disk: refuse */
}

/* Remove name from dpriv and drop the link it held. want_dir: 1 only a
 * directory, 0 only another kind, -1 either. Caller holds fs->lock. */
static int ext2_remove(ext2_fs_t *fs, ext2_inode_priv_t *dpriv, vfs_inode_t *dir, const char *name, int want_dir)
{
	uint32_t ino = dir_find(fs, &dpriv->raw, name, NULL);
	if (!ino) return -ENOENT;
	ext2_inode_priv_t *p = iget(fs, ino);
	if (!p) return -EIO;
	int isdir = S_ISDIR(p->raw.i_mode);
	if (want_dir >= 0 && want_dir != isdir) return isdir ? -EISDIR : -ENOTDIR;
	if (isdir && !dir_empty(fs, &p->raw)) return -ENOTEMPTY;

	dir_remove_entry(fs, &dpriv->raw, name);
	ino_stamp(fs, &dpriv->raw, dir, 1);
	if (isdir) dir_nlink_dec(&dpriv->raw);
	ino_write(fs, dpriv);
	if (dir) { dir->size = dpriv->raw.i_size_lo; dir->nlink = dpriv->raw.i_links_count; }
	drop_link(fs, p);
	return 0;
}

static int ext2_remove_name(vfs_inode_t *dir, const char *name, int want_dir)
{
	ext2_inode_priv_t *dpriv = dir->priv;
	ext2_fs_t *fs = dpriv->fs;
	mutex_lock(&fs->lock);
	int r = dpriv->dead ? -ENOENT : ext2_remove(fs, dpriv, dir, name, want_dir);
	mutex_unlock(&fs->lock);
	return r;
}

static int ext2_unlink(vfs_inode_t *dir, const char *name) { return ext2_remove_name(dir, name, -1); }

/* a moved directory's .. (the block's second entry) names its new parent */
static void dir_set_dotdot(ext2_fs_t *fs, ext2_inode_priv_t *p, uint32_t parent)
{
	uint64_t phys = inode_map_block(fs, &p->raw, 0);
	bc_ent_t *e = phys ? bget(fs, phys) : NULL;
	if (!e) return;
	uint32_t first = ((ext2_dirent_t *)e->buf)->rec_len;
	if (first >= 8 && first + 8 <= fs->block_size) {
		ext2_dirent_t *dd = (ext2_dirent_t *)(e->buf + first);
		dd->inode = parent;
		/* in an htree this is the root, whose dx_tail sum covers .. too */
		dir_block_dirty(fs, p->ino, &p->raw, 0, e);
	}
	bput(fs, e);
}

/* fs->lock held */
static int ext2_rename_locked(vfs_inode_t *odir, const char *oname, vfs_inode_t *ndir, const char *nname)
{
	ext2_inode_priv_t *op = odir->priv, *np = ndir->priv;
	ext2_fs_t *fs = op->fs;
	int r = 0;
	uint8_t ft = 0;
	if (op->dead || np->dead) { r = -ENOENT; goto out; }
	if (key_missing(&op->raw) || key_missing(&np->raw)) { r = -ENOKEY; goto out; }
	uint32_t ino = dir_find(fs, &op->raw, oname, &ft);
	if (!ino) { r = -2; goto out; }
	ext2_inode_priv_t *p = iget(fs, ino);
	if (!p) { r = -5; goto out; }
	int isdir = S_ISDIR(p->raw.i_mode);
	if (isdir && op != np && dir_under(fs, np, ino)) { r = -22; goto out; }

	uint32_t tino = dir_find(fs, &np->raw, nname, NULL);
	if (tino == ino) goto out;   /* two names of one file: nothing to do */
	/* a directory moved into another parent adds a link to it (its ..): at the
	 * limit that is EMLINK, as for mkdir, unless it replaces a directory there,
	 * which takes one away (Linux ext2_rename; LTP renameat01) */
	if (isdir && op != np && !tino && np->raw.i_links_count >= EXT2_LINK_MAX) { r = -EMLINK; goto out; }
	uint8_t nft = ft ? ft : mode_ftype(p->raw.i_mode);
	if (tino) {
		ext2_inode_priv_t *t = iget(fs, tino);
		if (!t) { r = -5; goto out; }
		int tdir = S_ISDIR(t->raw.i_mode);
		if (isdir && !tdir) { r = -20; goto out; }
		if (!isdir && tdir) { r = -21; goto out; }
		if (tdir && !dir_empty(fs, &t->raw)) { r = -39; goto out; }
		/* in place, so a full disk cannot leave the target gone and the file unnamed */
		r = dir_retarget(fs, &np->raw, nname, ino, nft);
		if (r) goto out;
		if (tdir) {
			dir_nlink_dec(&np->raw);
			ndir->nlink = np->raw.i_links_count;
		}
		drop_link(fs, t);
	} else {
		r = dir_add_entry(fs, np->ino, &np->raw, ino, nname, nft);
		if (r) goto out;
	}
	dir_remove_entry(fs, &op->raw, oname);
	ino_stamp(fs, &op->raw, odir, 1);
	ino_stamp(fs, &np->raw, ndir, 1);
	ino_stamp(fs, &p->raw, NULL, 0);
	ino_write(fs, p);

	if (isdir && op != np) {
		dir_set_dotdot(fs, p, np->ino);
		dir_nlink_dec(&op->raw);
		dir_nlink_inc(&np->raw);
		odir->nlink = op->raw.i_links_count;
		ndir->nlink = np->raw.i_links_count;
	}
	ino_write(fs, op);
	if (np != op) ino_write(fs, np);
	odir->size = op->raw.i_size_lo;
	ndir->size = np->raw.i_size_lo;
out:
	return r;
}

static int ext2_rename(vfs_inode_t *odir, const char *oname, vfs_inode_t *ndir, const char *nname)
{
	ext2_fs_t *fs = ((ext2_inode_priv_t *)odir->priv)->fs;
	if (strlen(nname) > 255) return -ENAMETOOLONG;
	mutex_lock(&fs->lock);
	int r = ext2_rename_locked(odir, oname, ndir, nname);
	mutex_unlock(&fs->lock);
	return r;
}

/* RENAME_EXCHANGE: the two entries trade inodes in place, fs->lock held. A
 * directory that changes parent gets its .. and both parents their link
 * counts; neither may land under itself, nor a parent pass the link limit. */
static int ext2_exchange_locked(vfs_inode_t *odir, const char *oname, vfs_inode_t *ndir, const char *nname)
{
	ext2_inode_priv_t *op = odir->priv, *np = ndir->priv;
	ext2_fs_t *fs = op->fs;
	if (op->dead || np->dead) return -ENOENT;
	if (key_missing(&op->raw) || key_missing(&np->raw)) return -ENOKEY;
	uint8_t ft1 = 0, ft2 = 0;
	uint32_t i1 = dir_find(fs, &op->raw, oname, &ft1), i2 = dir_find(fs, &np->raw, nname, &ft2);
	if (!i1 || !i2) return -ENOENT;
	if (i1 == i2) return 0;
	ext2_inode_priv_t *p1 = iget(fs, i1), *p2 = iget(fs, i2);
	if (!p1 || !p2) return -EIO;
	int d1 = S_ISDIR(p1->raw.i_mode), d2 = S_ISDIR(p2->raw.i_mode);
	if (op != np) {
		if ((d1 && dir_under(fs, np, i1)) || (d2 && dir_under(fs, op, i2))) return -EINVAL;
		if ((d1 && !d2 && np->raw.i_links_count >= EXT2_LINK_MAX) ||
		    (d2 && !d1 && op->raw.i_links_count >= EXT2_LINK_MAX)) return -EMLINK;
	}
	if (!ft1) ft1 = mode_ftype(p1->raw.i_mode);
	if (!ft2) ft2 = mode_ftype(p2->raw.i_mode);
	int r = dir_retarget(fs, &op->raw, oname, i2, ft2);
	if (r) return r;
	r = dir_retarget(fs, &np->raw, nname, i1, ft1);
	if (r) { dir_retarget(fs, &op->raw, oname, i1, ft1); return r; }
	if (op != np) {
		if (d1) dir_set_dotdot(fs, p1, np->ino);
		if (d2) dir_set_dotdot(fs, p2, op->ino);
		if (d1 && !d2) { dir_nlink_dec(&op->raw); dir_nlink_inc(&np->raw); }
		if (d2 && !d1) { dir_nlink_inc(&op->raw); dir_nlink_dec(&np->raw); }
		odir->nlink = op->raw.i_links_count;
		ndir->nlink = np->raw.i_links_count;
	}
	ino_stamp(fs, &op->raw, odir, 1);
	ino_stamp(fs, &np->raw, ndir, 1);
	ino_stamp(fs, &p1->raw, NULL, 0);
	ino_stamp(fs, &p2->raw, NULL, 0);
	ino_write(fs, p1);
	ino_write(fs, p2);
	ino_write(fs, op);
	if (np != op) ino_write(fs, np);
	odir->size = op->raw.i_size_lo;
	ndir->size = np->raw.i_size_lo;
	return 0;
}

static int ext2_rename2(vfs_inode_t *odir, const char *oname, vfs_inode_t *ndir, const char *nname, unsigned flags)
{
	ext2_fs_t *fs = ((ext2_inode_priv_t *)odir->priv)->fs;
	if (strlen(nname) > 255) return -ENAMETOOLONG;
	mutex_lock(&fs->lock);
	int r;
	if (flags & VFS_RENAME_EXCHANGE) r = ext2_exchange_locked(odir, oname, ndir, nname);
	else if (dir_find(fs, &((ext2_inode_priv_t *)ndir->priv)->raw, nname, NULL)) r = -EEXIST;   /* NOREPLACE */
	else r = ext2_rename_locked(odir, oname, ndir, nname);
	mutex_unlock(&fs->lock);
	return r;
}

static int ext2_link(vfs_inode_t *dir, const char *name, vfs_inode_t *target)
{
	ext2_inode_priv_t *dpriv = dir->priv, *p = vi_file(target);
	ext2_fs_t *fs = dpriv->fs;
	if (S_ISDIR(target->mode)) return -1;
	if (strlen(name) > 255) return -ENAMETOOLONG;
	mutex_lock(&fs->lock);
	/* a file whose last name is gone stays gone: a new name would put an orphan
	 * back in the tree, and its next unlink would release it twice. An O_TMPFILE
	 * file never had one: its first takes it off the orphan list. */
	int gone = p->raw.i_links_count == 0 || p->orphan;
	int r = dpriv->dead || p->dead || (gone && !(target->linkable && p->orphan)) ? -2
	      : dir_find(fs, &dpriv->raw, name, NULL) ? -17
	      : p->raw.i_links_count >= EXT2_LINK_MAX ? -31
	      : dir_add_entry(fs, dpriv->ino, &dpriv->raw, p->ino, name, mode_ftype(target->mode));
	if (r == 0) {
		if (p->orphan) orphan_unlink(fs, p);
		target->linkable = 0;
		p->raw.i_links_count++;
		target->nlink = p->raw.i_links_count;
		ino_stamp(fs, &p->raw, target, 0);
		ino_write(fs, p);
		ino_stamp(fs, &dpriv->raw, dir, 1);
		ino_write(fs, dpriv);
		dir->size = dpriv->raw.i_size_lo;
	}
	mutex_unlock(&fs->lock);
	return r;
}

/* FIFOs (make's jobserver), device nodes (a distribution's /dev in a chroot,
 * debootstrap's first check) and socket names. The device number goes where
 * Linux puts it: the old 8+8 bit form in i_block[0] when it fits, else the new one
 * in i_block[1]. */
static int ext2_mknod(vfs_inode_t *dir, const char *name, mode_t mode, dev_t dev)
{
	ext2_inode_priv_t *dpriv = dir->priv;
	ext2_fs_t *fs = dpriv->fs;
	int r = -5;
	int type = mode & 0170000;
	if (type != S_IFIFO && type != S_IFCHR && type != S_IFBLK && type != 0140000) return -1;
	if (strlen(name) > 255) return -ENAMETOOLONG;
	uint8_t ft = type == S_IFIFO ? 5 : type == S_IFCHR ? 3 : type == S_IFBLK ? 4 : 6;

	mutex_lock(&fs->lock);
	if (dpriv->dead) { r = -ENOENT; goto out; }   /* a removed directory takes no names */
	if (dir_find(fs, &dpriv->raw, name, NULL)) { r = -17; goto out; }
	ext2_inode_priv_t *p = ino_new(fs, dpriv, (uint16_t)(type | (mode & 0xFFF)), 1);
	if (!p) { r = -28; goto out; }
	if (type == S_IFCHR || type == S_IFBLK) {
		uint32_t maj = (uint32_t)((dev >> 8) & 0xfff), min = (uint32_t)((dev & 0xff) | ((dev >> 12) & 0xfff00));
		if (maj < 256 && min < 256) p->raw.i_block[0] = maj << 8 | min;
		else p->raw.i_block[1] = (min & 0xff) | (maj << 8) | ((min & ~0xffu) << 12);
	}
	if (ino_write(fs, p) != 0 ||
	    (r = dir_add_entry(fs, dpriv->ino, &dpriv->raw, p->ino, name, ft)) != 0) {
		p->raw.i_links_count = 0;
		ino_release(fs, p);
		goto out;
	}
	ino_stamp(fs, &dpriv->raw, dir, 1);
	ino_write(fs, dpriv);
	dir->size = dpriv->raw.i_size_lo;
	r = 0;
out:
	mutex_unlock(&fs->lock);
	return r;
}

static int ext2_symlink(vfs_inode_t *dir, const char *name, const char *target)
{
	ext2_inode_priv_t *dpriv = dir->priv;
	ext2_fs_t *fs = dpriv->fs;
	size_t len = strlen(target);
	int r;
	if (len == 0 || len >= fs->block_size || strlen(name) > 255) return -ENAMETOOLONG;

	mutex_lock(&fs->lock);
	if (dpriv->dead) { r = -ENOENT; goto out; }   /* a removed directory takes no names */
	if (dir_find(fs, &dpriv->raw, name, NULL)) { r = -17; goto out; }
	ext2_inode_priv_t *p = ino_new(fs, dpriv, (uint16_t)(S_IFLNK | 0777), 1);
	if (!p) { r = -28; goto out; }
	p->raw.i_size_lo = (uint32_t)len;
	if (len < 60) {
		memcpy(p->raw.i_block, target, len);
	} else {
		fs->goal = 0;
		uint32_t phys = inode_alloc_block(fs, &p->raw, p->ino, 0);
		bc_ent_t *e = phys ? bnew(fs, phys) : NULL;
		if (!e) { r = -28; p->raw.i_links_count = 0; ino_release(fs, p); goto out; }
		memset(e->buf, 0, fs->block_size);
		memcpy(e->buf, target, len);
		bput_dirty(fs, e);
	}
	r = -5;
	if (ino_write(fs, p) != 0 ||
	    (r = dir_add_entry(fs, dpriv->ino, &dpriv->raw, p->ino, name, 7 /*EXT2_FT_SYMLINK*/)) != 0) {
		p->raw.i_links_count = 0;
		ino_release(fs, p);
		goto out;
	}
	ino_stamp(fs, &dpriv->raw, dir, 1);
	ino_write(fs, dpriv);
	dir->size = dpriv->raw.i_size_lo;
	r = 0;
out:
	mutex_unlock(&fs->lock);
	return r;
}

/* A metadata change of p, in vi and on the disk. The attribute first: it is the
 * only part that can be refused. Caller holds fs->lock. */
static int ino_setattr(ext2_fs_t *fs, ext2_inode_priv_t *p, vfs_inode_t *vi, const vfs_iattr_t *a)
{
	ext2_inode_t *in = &p->raw;
	vfs_iattr_t rest = *a;
	rest.valid &= ~(uint32_t)(ATTR_XATTR_SET | ATTR_XATTR_REMOVE);
	if (rest.valid != a->valid) {
		int r = ino_setxattr(fs, p, a);
		if (r) return r;
	}
	vfs_iattr_apply(vi, &rest);
	int ns = has_nsec(fs, in);
	if (a->valid & ATTR_MODE) in->i_mode = (uint16_t)((in->i_mode & 0xF000) | (vi->mode & 0xFFF));
	if (a->valid & ATTR_UID)  ino_set_uid(in, vi->uid);
	if (a->valid & ATTR_GID)  ino_set_gid(in, vi->gid);
	if (a->valid & ATTR_ATIME) { in->i_atime = (uint32_t)vi->atime; if (ns) in->i_atime_extra = vi->atime_nsec << 2; }
	if (a->valid & ATTR_MTIME) { in->i_mtime = (uint32_t)vi->mtime; if (ns) in->i_mtime_extra = vi->mtime_nsec << 2; }
	if (a->valid & ATTR_CTIME) { in->i_ctime = (uint32_t)vi->ctime; if (ns) in->i_ctime_extra = vi->ctime_nsec << 2; }
	return ino_touch(fs, p) ? -EIO : 0;
}

static int ext2_setattr(vfs_inode_t *vi, const vfs_iattr_t *a)
{
	ext2_inode_priv_t *priv = vi_file(vi);
	ext2_fs_t *fs = priv->fs;
	mutex_lock(&fs->lock);
	/* dead: its slot may be another file's */
	int r = priv->dead ? -ENOENT : ino_setattr(fs, priv, vi, a);
	mutex_unlock(&fs->lock);
	return r;
}

/* Swap on a file: where byte pos lies on the filesystem's own disk. Swap then
 * reads and writes those sectors itself, past the block cache. 0: a hole. */
static uint64_t ext2_bmap(vfs_file_t *f, uint64_t pos, void **bdev)
{
	ext2_inode_priv_t *priv = f->inode->priv;
	ext2_fs_t *fs = priv->fs;
	if (pos / fs->block_size > 0xFFFFFFFFu) return 0;
	mutex_lock(&fs->lock);
	uint64_t blk = inode_map_alloc(fs, &priv->raw, (uint32_t)(pos / fs->block_size));   /* preallocated blocks too */
	mutex_unlock(&fs->lock);
	*bdev = fs->bdev;
	return blk ? blk * fs->sectors_per_block + (pos % fs->block_size) / BLOCK_SIZE : 0;
}

/* ── FS_IOC_FIEMAP ───────────────────────────────────────────────
 * Linux ext4_fiemap / ext2_fiemap (iomap_fiemap): the allocated runs of the
 * file with their byte positions on the filesystem's device, runs that touch
 * each other joined, FIEMAP_EXTENT_LAST on the file's final one. An extent
 * file is read from its tree (the whole extent, even where it starts before the
 * range), a block-mapped one from its block map. */
#define FIEMAP_EXTENT_LAST      0x1
#define FIEMAP_EXTENT_UNWRITTEN 0x800

typedef struct { uint64_t lb, pb; uint32_t len; int unwritten; } fm_run_t;

/* The first extent at or after logical block lb in a tree node: 1 found.
 * Index nodes read their children into a page each, at most 5 levels down. */
static int fm_ext_next(ext2_fs_t *fs, const uint8_t *node, uint64_t lb, fm_run_t *out, int depth)
{
	const ext4_eh_t *eh = (const ext4_eh_t *)node;
	if (eh->eh_magic != EXT4_EXT_MAGIC || depth > 5) return 0;
	int n = eh->eh_entries;
	if (eh->eh_max && n > eh->eh_max) n = eh->eh_max;
	int maxn = (int)((fs->block_size - sizeof(ext4_eh_t)) / sizeof(ext4_extent_t));
	if (n > maxn) n = maxn;
	if (eh->eh_depth == 0) {
		const ext4_extent_t *x = (const ext4_extent_t *)(eh + 1);
		for (int i = 0; i < n; i++) {
			uint32_t len = ext_len(&x[i]);
			if (!len || (uint64_t)x[i].ee_block + len <= lb) continue;
			out->lb = x[i].ee_block; out->len = len; out->pb = ext_start(&x[i]);
			out->unwritten = x[i].ee_len > 32768;
			return 1;
		}
		return 0;
	}
	const ext4_extent_idx_t *ix = (const ext4_extent_idx_t *)(eh + 1);
	uint8_t *pg = ext2_alloc_page();
	if (!pg) return 0;
	int found = 0;
	for (int i = 0; i < n && !found; i++) {
		if (i + 1 < n && ix[i + 1].ei_block <= lb) continue;   /* this child ends before lb */
		uint64_t child = ((uint64_t)ix[i].ei_leaf_hi << 32) | ix[i].ei_leaf_lo;
		if (read_block(fs, child, pg) == 0) found = fm_ext_next(fs, pg, lb, out, depth + 1);
	}
	ext2_free_page(pg);
	return found;
}

/* The first run of a block-mapped file at or after lb (below nb blocks) */
static int fm_map_next(ext2_fs_t *fs, ext2_inode_t *in, uint64_t lb, uint64_t nb, fm_run_t *out)
{
	for (; lb < nb; lb++) {
		uint64_t pb = inode_map_block(fs, in, (uint32_t)lb);
		if (!pb) continue;
		uint32_t len = 1;
		while (lb + len < nb && inode_map_block(fs, in, (uint32_t)(lb + len)) == pb + len) len++;
		out->lb = lb; out->pb = pb; out->len = len; out->unwritten = 0;
		return 1;
	}
	return 0;
}

static void fm_emit(vfs_extent_t *out, uint32_t max, int *total, const vfs_extent_t *e)
{
	if ((uint32_t)*total < max) out[*total] = *e;
	(*total)++;
}

static int ext2_extents(vfs_file_t *f, uint64_t start, uint64_t len, vfs_extent_t *out, uint32_t max)
{
	ext2_inode_priv_t *priv = f->inode->priv;
	ext2_fs_t *fs = priv->fs;
	ext2_inode_t *in = &priv->raw;
	uint64_t bs = fs->block_size;
	uint64_t nb = ((uint64_t)f->inode->size + bs - 1) / bs;
	uint64_t end = len > ~0ULL - start ? ~0ULL : start + len;
	int tree = (in->i_flags & EXT4_EXTENTS_FL) != 0;
	uint8_t *pg = tree ? ext2_alloc_page() : NULL;
	if (tree && !pg) return -ENOMEM;

	vfs_extent_t cur = {0};
	int have = 0, total = 0, more = 0;
	uint64_t lb = start / bs;
	mutex_lock(&fs->lock);
	while (lb <= 0xFFFFFFFFu) {
		fm_run_t r;
		int ok;
		if (tree) {
			memset(pg, 0, bs);
			memcpy(pg, in->i_block, 15 * sizeof(uint32_t));
			ok = fm_ext_next(fs, pg, lb, &r, 0);
		} else {
			ok = fm_map_next(fs, in, lb, nb, &r);
		}
		if (!ok) break;
		if (r.lb * bs >= end) { more = 1; break; }
		uint64_t rs = r.lb * bs, rl = (uint64_t)r.len * bs, rp = r.pb * bs;
		uint32_t fl = r.unwritten ? FIEMAP_EXTENT_UNWRITTEN : 0;
		if (have && cur.logical + cur.length == rs && cur.physical + cur.length == rp && cur.flags == fl) {
			cur.length += rl;
		} else {
			if (have) fm_emit(out, max, &total, &cur);
			cur.logical = rs; cur.physical = rp; cur.length = rl; cur.flags = fl;
			have = 1;
		}
		lb = r.lb + r.len;
	}
	mutex_unlock(&fs->lock);
	if (have) {
		if (!more) cur.flags |= FIEMAP_EXTENT_LAST;
		fm_emit(out, max, &total, &cur);
	}
	if (pg) ext2_free_page(pg);
	return total;
}

/* The file's next allocated run at or after logical block lb (an extent file
 * from its tree, a block-mapped one from its map below nb blocks): 1 found.
 * pg is a scratch page for the tree root; fs->lock held. */
static int fm_next(ext2_fs_t *fs, ext2_inode_t *in, uint8_t *pg, uint64_t lb, uint64_t nb, fm_run_t *r)
{
	if (!pg) return fm_map_next(fs, in, lb, nb, r);
	memset(pg, 0, fs->block_size);
	memcpy(pg, in->i_block, 15 * sizeof(uint32_t));
	return fm_ext_next(fs, pg, lb, r, 0);
}

/* lseek SEEK_DATA / SEEK_HOLE (Linux ext4_llseek -> iomap_seek_data/hole with
 * ext4_iomap_report_ops): data is a written block, a hole is a block with no
 * block behind it or an unwritten (preallocated) one, which reads as zeros;
 * EOF is a hole and an offset at or past it is ENXIO. Block granular, so a
 * position inside a data block is returned as it is. */
static off_t ext2_seek_data(vfs_inode_t *vi, off_t off, int hole)
{
	ext2_inode_priv_t *priv = vi->priv;
	ext2_fs_t *fs = priv->fs;
	ext2_inode_t *in = &priv->raw;
	uint64_t size = vi->size, bs = fs->block_size;
	if (off < 0 || (uint64_t)off >= size) return -ENXIO;
	uint64_t nb = (size + bs - 1) / bs, pos = (uint64_t)off / bs;
	int tree = (in->i_flags & EXT4_EXTENTS_FL) != 0;
	uint8_t *pg = tree ? ext2_alloc_page() : NULL;
	if (tree && !pg) return -ENOMEM;
	fm_run_t r;
	mutex_lock(&fs->lock);
	if (hole) {
		/* walk the written runs that cover pos, one after another */
		while (pos < nb && fm_next(fs, in, pg, pos, nb, &r) && !r.unwritten && r.lb <= pos)
			pos = r.lb + r.len;
	} else {
		/* the first written run at or after pos; unwritten ones are skipped */
		for (;;) {
			if (pos >= nb || !fm_next(fs, in, pg, pos, nb, &r)) { pos = nb; break; }
			if (!r.unwritten) { if (r.lb > pos) pos = r.lb; break; }
			pos = r.lb + r.len;
		}
	}
	mutex_unlock(&fs->lock);
	if (pg) ext2_free_page(pg);
	if (!hole && pos >= nb) return -ENXIO;
	uint64_t at = pos * bs;
	if (at < (uint64_t)off) at = (uint64_t)off;
	return (off_t)(at < size ? at : size);
}

/* fallocate (Linux ext4_fallocate, modes 0 and KEEP_SIZE; the syscall layer
 * turns the other modes away): the holes of the range get real, unwritten blocks
 * that read as zeros, and the size grows unless KEEP_SIZE. A block-mapped file is
 * EOPNOTSUPP in every mode, as ext2/ext3 have no ->fallocate and ext4_fallocate
 * refuses an indirect file (only extents can mark blocks unwritten or sit past
 * i_size). A disk that fills up midway gives back what this call took: ENOSPC and
 * the file as it was. */
static int ext2_fallocate(vfs_inode_t *vi, int mode, uint64_t off, uint64_t len)
{
	ext2_inode_priv_t *priv = vi->priv;
	ext2_fs_t *fs = priv->fs;
	ext2_inode_t *in = &priv->raw;
	if (!(in->i_flags & EXT4_EXTENTS_FL) || (mode & ~1)) return -EOPNOTSUPP;
	uint64_t end = off + len;
	if (!len) return -EINVAL;
	if (end < off || end > ino_max_blocks(fs) * fs->block_size) return -EFBIG;
	int full = 0;
again:;
	ext_runs_t runs = { 0 };
	mutex_lock(&fs->lock);
	int r = priv->dead ? -ENOENT : ext_fallocate(fs, priv->ino, in, off / fs->block_size,
	                                             (end + fs->block_size - 1) / fs->block_size, &runs);
	if (r) {
		for (uint32_t k = runs.n; k-- > 0; )
			if (ext_remove_range(fs, priv->ino, in, runs.v[k].lbn, (uint64_t)runs.v[k].lbn + runs.v[k].len))
				kprintf(KERN_ERR "ext2: fallocate could not give back blocks of inode %u, run e2fsck\n", priv->ino);
	} else if (!(mode & 1) && end > ino_size(in)) {
		in->i_size_lo   = (uint32_t)end;
		in->i_size_high = (uint32_t)(end >> 32);
		vi->size        = (off_t)end;
	}
	if (!r) ino_stamp(fs, in, vi, 1);
	if (ino_write(fs, priv) && !r) r = -EIO;
	mutex_unlock(&fs->lock);
	kfree(runs.v);
	if (runs.wait && full++ < FULL_TRIES && frees_commit(fs)) goto again;
	return r;
}

/* Zero the bytes [from, to) of file block lbn if it is written; a hole or an
 * unwritten block already reads as zeros. */
static void ino_zero_range(ext2_fs_t *fs, ext2_inode_priv_t *p, uint32_t lbn, uint32_t from, uint32_t to)
{
	uint64_t phys = inode_map_block(fs, &p->raw, lbn);
	bc_ent_t *e = phys && from < to ? bget_key(fs, phys, lbn) : NULL;
	if (!e) return;
	memset(e->buf + from, 0, to - from);
	bdirty_file(fs, p, e, 1);
	bput(fs, e);
}

/* PUNCH_HOLE (Linux ext4_punch_hole for extent files; the size stays): whole
 * blocks in the range go back to the disk, the partial blocks at its ends are
 * zeroed. Past the end of the file nothing is punched. Block-mapped files:
 * EOPNOTSUPP, as Linux ext2/3 and ext4 on indirect files. */
static int ext2_punch_hole(vfs_inode_t *vi, uint64_t off, uint64_t len)
{
	ext2_inode_priv_t *priv = vi->priv;
	ext2_fs_t *fs = priv->fs;
	ext2_inode_t *in = &priv->raw;
	uint32_t bs = fs->block_size;
	if (!(in->i_flags & EXT4_EXTENTS_FL)) return -EOPNOTSUPP;
	mutex_lock(&fs->lock);
	int r = priv->dead ? -ENOENT : 0;
	uint64_t size = ino_size(in), gone = 0, gone_end = 0;
	if (!r && off < size && len) {
		if (len > size - off) len = size - off;
		uint64_t end = off + len, first = (off + bs - 1) / bs, last = end / bs;
		r = ext_remove_range(fs, priv->ino, in, first, last);
		if (first < last) { gone = first * bs; gone_end = last * bs; }
		if (first > last) {   /* inside one block */
			ino_zero_range(fs, priv, (uint32_t)(off / bs), (uint32_t)(off % bs), (uint32_t)(end % bs));
		} else if (!r) {
			if (off % bs) ino_zero_range(fs, priv, (uint32_t)(first - 1), (uint32_t)(off % bs), bs);
			if (end % bs) ino_zero_range(fs, priv, (uint32_t)last, 0, (uint32_t)(end % bs));
		}
		ino_stamp(fs, in, vi, 1);
		if (ino_write(fs, priv) && !r) r = -EIO;
	}
	mutex_unlock(&fs->lock);
	if (gone_end) vm_file_pages_changed(vi, gone, gone_end);   /* mapped pages of the old blocks */
	return r;
}

/* EXT4_IOC_RESIZE_FS on any file of the filesystem: its new size in blocks. Images
 * ask at their first boot (systemd-growfs), most of them for the size they have.
 * It does not grow here (resize2fs does that unmounted) and says so; making a
 * mounted one smaller is EINVAL on Linux too. */
#define EXT4_IOC_RESIZE_FS 0x40086610u   /* _IOW('f', 16, __u64) */

static int ext2_ioctl(vfs_file_t *f, uint32_t cmd, uint64_t arg)
{
	if (cmd != EXT4_IOC_RESIZE_FS) return -ENOTTY;
	const ext2_fs_t *fs = ((ext2_inode_priv_t *)f->inode->priv)->fs;
	uint64_t n;
	if (copy_from_user(&n, (void *)(uintptr_t)arg, sizeof n)) return -EFAULT;
	if (!capable_task(task_current(), CAP_SYS_RESOURCE)) return -EPERM;
	if (fs->rdonly || (f->mnt && (f->mnt->flags & MS_RDONLY))) return -EROFS;
	return n == fs->total_blocks ? 0 : n < fs->total_blocks ? -EINVAL : -EOPNOTSUPP;
}

static vfs_fops_t ext2_fops = {
	.ioctl = ext2_ioctl,
	.seek_data = ext2_seek_data,
	.extents = ext2_extents,
	.open  = ext2_open,
	.close = ext2_close,
	.path_hold = ext2_open,      /* an O_PATH keeps a removed file, as an open does */
	.path_release = ext2_close,
	.read  = ext2_read,
	.write = ext2_write,
	.seek  = ext2_seek,
	.bmap  = ext2_bmap,
	.page_cached = ext2_page_cached,   /* 1-2 KB blocks too: mincore, RWF_NOWAIT */
	.cache_advise = ext2_cache_advise,
	.mkwrite = ext2_mkwrite,           /* shared mappings here are copies (filecopy) */
	.fallocate = ext2_fallocate,
	.punch_hole = ext2_punch_hole,
};

/* the rest is the VFS's: read gives EISDIR, getdents goes through iops */
static vfs_fops_t ext2_dir_fops = {
	.ioctl = ext2_ioctl,
	.open  = ext2_dir_open,
	.close = ext2_dir_close,
};

/* Pages are blocks, so mapping needs no copy. */
static vfs_fops_t ext2_fops_paged = {
	.ioctl = ext2_ioctl,
	.seek_data = ext2_seek_data,
	.open  = ext2_open,
	.close = ext2_close,
	.path_hold = ext2_open,      /* an O_PATH keeps a removed file, as an open does */
	.path_release = ext2_close,
	.read  = ext2_read,
	.write = ext2_write,
	.seek  = ext2_seek,
	.mmap_page = ext2_mmap_page,
	.mmap_ask_write = 1,
	.maps_changed = ext2_maps_changed,
	.mmap_pages = ext2_mmap_pages,
	.page_cached = ext2_page_cached,
	.cache_advise = ext2_cache_advise,
	.bmap  = ext2_bmap,
	.extents = ext2_extents,
	.fallocate = ext2_fallocate,
	.punch_hole = ext2_punch_hole,
};

/* ── ext2 iops ───────────────────────────────────────────────── */

static vfs_inode_t *ext2_lookup(vfs_inode_t *dir, const char *name)
{
	ext2_inode_priv_t *priv = dir->priv;
	ext2_fs_t         *fs   = priv->fs;
	vfs_inode_t       *vi   = NULL;

	mutex_lock(&fs->lock);
	uint32_t ino = priv->dead ? 0 : dir_find(fs, &priv->raw, name, NULL);
	ext2_inode_priv_t *p = ino ? iget(fs, ino) : NULL;
	if (p) vi = ext2_vfs_inode(fs, p);
	mutex_unlock(&fs->lock);
	return vi;
}

/* idx is a byte offset into the directory data (0 = start).
   out->next_off is set to the byte offset of the next entry. */
static int ext2_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	ext2_inode_priv_t *priv = dir->priv;
	ext2_fs_t         *fs   = priv->fs;
	ext2_inode_t      *in   = &priv->raw;
	uint64_t           size = ino_size(in);
	/* removed: its blocks may be another file's now. ENOENT, not the end: a
	 * listing of a removed directory fails, as Linux's (getdents02) */
	if (priv->dead) return -ENOENT;
	uint8_t *blk = ext2_alloc_page();
	if (!blk) return -1;

	uint32_t byte_off = idx;
	int loaded_blk = -1;

	while ((uint64_t)byte_off < size) {
		uint32_t log_blk = byte_off / fs->block_size;
		uint32_t blk_off = byte_off % fs->block_size;

		if ((int)log_blk != loaded_blk) {
			uint64_t phys = inode_map_block(fs, in, log_blk);
			if (read_block(fs, phys, blk) != 0) break;
			loaded_blk = (int)log_blk;
		}

		ext2_dirent_t *de = (ext2_dirent_t *)(blk + blk_off);
		/* rec_len/name_len come from disk and the offset from the caller:
		 * the header, then the record, then the name must lie inside the
		 * block before any of them is used, as the other dirent walks */
		if (blk_off + 8u > fs->block_size || de->rec_len < 8 ||
		    blk_off + de->rec_len > fs->block_size || 8u + de->name_len > de->rec_len) break;

		byte_off += de->rec_len;

		if (de->inode == 0) continue; /* deleted entry, skip */

		out->ino      = de->inode;
		out->next_off = byte_off;
		uint32_t nl = de->name_len;
		memcpy(out->name, de->name, nl);
		out->name[nl] = '\0';
		switch (de->file_type) {
		case 1: out->mode = S_IFREG; break;
		case 2: out->mode = S_IFDIR; break;
		case 7: out->mode = S_IFLNK; break;
		default: out->mode = S_IFREG; break;
		}
		ext2_free_page(blk);
		return 0;
	}

	ext2_free_page(blk);
	return -1;
}

/* st_blocks, 512-byte units, as Linux ext4_inode_blocks: i_blocks_lo, with
 * huge_file its high half (l_i_blocks_high, osd2 bytes 0-1) and, for an inode
 * with EXT4_HUGE_FILE_FL, counted in filesystem blocks */
static uint64_t ino_blocks512(const ext2_fs_t *fs, const ext2_inode_t *in)
{
	uint64_t b = in->i_blocks_lo;
	if (!fs->huge_file) return b;
	b |= (uint64_t)(in->i_osd2[0] | in->i_osd2[1] << 8) << 32;
	if (in->i_flags & 0x40000) b *= fs->block_size / 512;
	return b;
}

static int ext2_stat(vfs_inode_t *vi, vfs_stat_t *out)
{
	ext2_inode_priv_t *priv = vi_file(vi);
	ext2_fs_t *fs = priv->fs;
	ext2_inode_t *in = &priv->raw;
	int ns = has_nsec(fs, in);
	out->ino   = vi->ino;
	out->mode  = in->i_mode;
	out->nlink = in->i_links_count;
	/* a removed file still open says 0 links, as Linux; the VFS shows a bare 0
	 * as 1 (filesystems with no link count), so it is said so */
	if (!in->i_links_count && !S_ISDIR(in->i_mode)) out->unlinked = 1;
	out->uid   = ino_uid(in);
	out->gid   = ino_gid(in);
	out->size  = ino_size(in);
	out->rdev  = vi->rdev;
	out->blksize = fs->block_size;   /* Linux: i_blkbits = the fs block (lstat03) */
	out->blocks  = ino_blocks512(fs, in);   /* what the file holds: holes count nothing */
	out->blocks_known = 1;
	out->atime = in->i_atime; out->atime_nsec = ns ? in->i_atime_extra >> 2 : 0;
	out->mtime = in->i_mtime; out->mtime_nsec = ns ? in->i_mtime_extra >> 2 : 0;
	out->ctime = in->i_ctime; out->ctime_nsec = ns ? in->i_ctime_extra >> 2 : 0;
	out->generation = in->i_generation;
	return 0;
}

/* Attributes are read from the disk for every kind of file; list: the names */
static ssize_t vi_ea(vfs_inode_t *vi, const char *name, void *buf, size_t size, int list)
{
	ext2_inode_priv_t *p = vi_file(vi);
	ext2_fs_t *fs = p->fs;
	mutex_lock(&fs->lock);
	ssize_t r = p->dead ? -ENOENT : list ? ea_list(fs, p, buf, size) : ea_get(fs, p, name, buf, size);
	mutex_unlock(&fs->lock);
	return r;
}

static ssize_t ext2_getxattr(vfs_inode_t *vi, const char *name, void *val, size_t size)
{
	return vi_ea(vi, name, val, size, 0);
}

static ssize_t ext2_listxattr(vfs_inode_t *vi, char *list, size_t size)
{
	return vi_ea(vi, NULL, list, size, 1);
}

/* FIFOs, sockets and device nodes: attributes and names only */
static vfs_iops_t ext2_node_iops = {
	.stat = ext2_stat,
	.setattr = ext2_setattr,
	.getxattr = ext2_getxattr,
	.listxattr = ext2_listxattr,
	.release = ext2_release,
};

static ext2_fs_t *ext2_all;
static spinlock_t ext2_all_spin;

static int ext2_readlink(vfs_inode_t *vi, char *buf, size_t bufsize)
{
	ext2_inode_priv_t *priv = vi->priv;
	ext2_inode_t      *in   = &priv->raw;
	uint64_t           len  = vi->size;

	if (priv->dead) return -ENOENT;
	if (key_missing(in)) return -ENOKEY;
	if (len == 0 || len >= bufsize) return -1;

	if (len < 60) {
		memcpy(buf, in->i_block, (size_t)len);
		buf[len] = '\0';
		return 0;
	}

	ext2_fs_t *fs = priv->fs;
	if (len > fs->block_size) return -EUCLEAN;   /* the text is one block (ext4 disk layout, "Symbolic Links") */
	uint8_t *blk = ext2_alloc_page();
	if (!blk) return -1;
	uint64_t phys = inode_map_block(fs, in, 0);
	if (read_block(fs, phys, blk) != 0) {
		ext2_free_page(blk);
		return -1;
	}
	size_t copy = len < bufsize - 1 ? (size_t)len : bufsize - 1;
	memcpy(buf, blk, copy);
	buf[copy] = '\0';
	ext2_free_page(blk);
	return 0;
}

/* statfs: report real geometry and the in-core free counts. */
static int ext2_statfs(vfs_inode_t *inode, vfs_statfs_t *out)
{
	ext2_inode_priv_t *priv = inode->priv;
	if (!priv || !priv->fs) return -ENOSYS;
	ext2_fs_t *fs = priv->fs;
	uint64_t rsvd = fs->reserved_blocks;

	out->bsize   = fs->block_size;
	out->blocks  = fs->total_blocks;
	out->bfree   = fs->free_blocks;
	out->bavail  = (fs->free_blocks > rsvd) ? fs->free_blocks - rsvd : 0;
	out->files   = fs->total_inodes;
	out->ffree   = fs->free_inodes;
	out->namelen = 255;
	return 0;
}

static vfs_iops_t ext2_iops = {
	.lookup   = ext2_lookup,
	.readdir  = ext2_readdir,
	.stat     = ext2_stat,
	.readlink = ext2_readlink,
	.create   = ext2_create,
	.create_open    = ext2_create_open,
	.create_release = ext2_create_release,
	.tmpfile  = ext2_tmpfile,
	.mkdir    = ext2_mkdir,
	.mknod    = ext2_mknod,
	.unlink   = ext2_unlink,
	.remove   = ext2_remove_name,
	.statfs   = ext2_statfs,
	.rename   = ext2_rename,
	.link     = ext2_link,
	.rename2  = ext2_rename2,
	.symlink  = ext2_symlink,
	.truncate = ext2_truncate,
	.setattr  = ext2_setattr,
	.getxattr = ext2_getxattr,
	.listxattr = ext2_listxattr,
	.fileattr_get = ext2_fileattr_get,
	.may_delete   = ext2_may_delete,
	.fileattr_set = ext2_fileattr_set,
	.release  = ext2_release,
	.evict    = ext2_evict,
};

/* ── writeback ───────────────────────────────────────────────── */

static ext2_fs_t *ext2_all;
static mutex_t    ext2_all_lock = MUTEX_INIT;    /* held across a flush */
static spinlock_t ext2_all_spin = SPINLOCK_INIT; /* the list; the OOM path can't sleep */

/* Everything written so far reaches the devices; a write that failed since the
 * last call is reported once. An empty list proves nothing: ext2_write's own flush
 * may have taken it and still be writing, and ext2_flush waits for that. */
int ext2_sync_all(void)
{
	int r = 0;
	mutex_lock(&ext2_all_lock);
	for (ext2_fs_t *fs = ext2_all; fs; fs = fs->next) {
		ext2_flush(fs, 1);
		if (fs->err) { if (!r) r = fs->err; fs->err = 0; }
		if (fs->aborted && !r) r = -5;
	}
	mutex_unlock(&ext2_all_lock);
	return r;
}

/* The commit tid is on the disk when this returns, made now if nobody else did: one
 * serves all who wait for it. 1: and so is everything written before the call. */
static int commit_to(ext2_fs_t *fs, uint32_t tid)
{
	int durable = 0;
	if (!tid_after(tid, __atomic_load_n(&fs->tid_done, __ATOMIC_ACQUIRE))) return 0;
	mutex_lock(&fs->flush_lock);
	if (!fs->frozen && !fs->aborted && tid_after(tid, fs->tid_done)) durable = flush_all(fs, 0);
	mutex_unlock(&fs->flush_lock);
	return durable;
}

/* The contents of p written until now are with the disk (in its cache, maybe). */
static void file_out(ext2_fs_t *fs, ext2_inode_priv_t *p)
{
	data_out(fs, p, OUT_ALL);
	uint64_t f = spin_lock_irq(&fs->cache_lock);
	uint32_t last = p->mapped ? fs->batches : p->batch;   /* mapped: any may have taken a page of it, see data_out */
	spin_unlock_irq(&fs->cache_lock, f);
	batches_wait(fs, last);
}

/* The flusher writes the contents of files whose owner asked for it and does not
 * wait: many at a time, in disk order. */
static spinlock_t   ext2_ask_lock = SPINLOCK_INIT;
static int          ext2_asked;
static wait_queue_t ext2_ask_wait = WAIT_QUEUE_INIT;

static void file_ask(ext2_fs_t *fs, ext2_inode_priv_t *p)
{
	uint64_t f = spin_lock_irq(&fs->cache_lock);
	int ask = p->dirty.head && !p->asked;
	if (ask) p->asked = 1;
	spin_unlock_irq(&fs->cache_lock, f);
	if (!ask) return;
	f = spin_lock_irq(&ext2_ask_lock);
	ext2_asked = 1;
	spin_unlock_irq(&ext2_ask_lock, f);
	wq_wake(&ext2_ask_wait);
}

/* The flusher's: sleeps until some are asked for, or the tick `until`. */
static void ext2_flush_asked(uint64_t until)
{
	uint64_t f = spin_lock_irq(&ext2_ask_lock);
	if (!ext2_asked && kernel_ticks < until) {
		sleep_on_locked_until(&ext2_ask_wait, &ext2_ask_lock, f, until);
		f = spin_lock_irq(&ext2_ask_lock);
	}
	int asked = ext2_asked;
	ext2_asked = 0;
	spin_unlock_irq(&ext2_ask_lock, f);
	if (!asked) return;
	mutex_lock(&ext2_all_lock);
	for (ext2_fs_t *fs = ext2_all; fs; fs = fs->next) data_out(fs, NULL, OUT_ASKED);
	mutex_unlock(&ext2_all_lock);
}

/* fsync and its relatives (VFS_SYNC_*): the file's own contents, and for those that
 * promise something the commit that has its last change, if that is not on the disk
 * yet. 1 for an inode that is not an ext2 file or directory (a FIFO or device node on
 * ext2 has nothing here to write). An open file keeps its mount. */
int ext2_sync_inode(vfs_inode_t *in, int how)
{
	ext2_inode_priv_t *p = in && in->iops == &ext2_iops ? in->priv : NULL;
	ext2_fs_t *fs = p ? p->fs : NULL;
	if (!fs) return 1;
	if (__atomic_load_n(&p->mapped, __ATOMIC_ACQUIRE)) shared_scan(fs, p);
	if (how == VFS_SYNC_START) file_ask(fs, p);
	else file_out(fs, p);
	if (how >= VFS_SYNC_OUT) return fs->aborted ? -5 : 0;   /* an error is the next fsync's to say */
	int r = 0, b = 0;
	if (!commit_to(fs, __atomic_load_n(how == VFS_SYNC_DATA ? &p->map_tid : &p->tid, __ATOMIC_ACQUIRE)))
		b = block_flush(fs->bdev);   /* contents written over in place made no commit */
	if (fs->err) { r = fs->err; fs->err = 0; }
	if (fs->aborted && !r) r = -5;
	return r ? r : b;
}

/* What the superblock says about how this mount ended. Direct, as the log is
 * being retired and a later cache flush must not undo it. */
static void sb_state(ext2_fs_t *fs, int clean)
{
	uint32_t off = fs->block_size == 1024 ? 0 : 1024;
	uint64_t blk = fs->block_size == 1024 ? 1 : 0;
	bc_ent_t *e = bget(fs, blk);
	if (!e) return;
	ext2_super_t *sb = (ext2_super_t *)(e->buf + off);
	int64_t s, ns;
	ranix_walltime(&s, &ns);
	if (clean) {
		if (!fs->unchecked) sb->s_state |= EXT2_VALID_FS;
		sb->s_feature_incompat &= ~EXT2_IN_RECOVER;
		sb->s_wtime = (uint32_t)s;
	} else {
		sb->s_state &= (uint16_t)~EXT2_VALID_FS;
		if (fs->jmap) sb->s_feature_incompat |= EXT2_IN_RECOVER;
		sb->s_mnt_count++;
		sb->s_mtime = (uint32_t)s;
	}
	if (fs->csum) ext4_sb_csum_set((uint8_t *)sb);
	if (block_write(fs->bdev, blk * fs->sectors_per_block, e->buf, fs->sectors_per_block) && !fs->err)
		fs->err = -5;
	bput(fs, e);
}

/* Everything is on the disk: it now reads as cleanly unmounted. Caller holds
 * fs->flush_lock. */
static void sb_clean(ext2_fs_t *fs)
{
	/* empty log first: e2fsck refuses one with no recovery flag */
	if (fs->jmap) { jsb_store(fs, 0, fs->jseq); block_flush(fs->bdev); }
	sb_state(fs, 1);
	block_flush(fs->bdev);
}

/* The counts in core are the disk's now. */
static void rest_begin(ext2_fs_t *fs)
{
	fs->rest_blocks = fs->free_blocks;
	fs->rest_inodes = fs->free_inodes;
	fs->resting = 1;
}

static void set_resting(ext2_fs_t *fs, int on)
{
	uint64_t f = spin_lock_irq(&fs->cache_lock);
	fs->resting = on;
	spin_unlock_irq(&fs->cache_lock, f);
}

/* Remounted read-only. A boot that checks its root does so now, and e2fsck wants
 * no log to replay and a filesystem marked clean, as ext4 leaves it on Linux.
 * Another mount of it, or a later remount, may write again: the first write that
 * goes to the disk takes the mark off before it (ext2_rouse), whoever makes it.
 * Not with a file unlinked and still open: e2fsck would take its blocks. */
static void ext2_rest(void *priv)
{
	ext2_fs_t *fs = priv;
	if (fs->rdonly) return;
	ext2_flush(fs, 1);
	mutex_lock(&fs->flush_lock);
	mutex_lock(&fs->lock);
	int can = !fs->frozen && !fs->aborted && !fs->resting && !fs->err && !fs->last_orphan &&
	          !fs->sb_dirty && !fs->ichanged && !fs->pend->n;
	uint64_t f = spin_lock_irq(&fs->cache_lock);
	can = can && !fs->dirty_head && !fs->dfiles && !fs->data.head && !fs->running;
	if (can) rest_begin(fs);
	spin_unlock_irq(&fs->cache_lock, f);
	if (can) sb_clean(fs);
	mutex_unlock(&fs->lock);
	mutex_unlock(&fs->flush_lock);
}

/* In use again. What e2fsck noted in the superblock meanwhile is kept. Caller
 * holds fs->flush_lock and fs->lock. */
static void ext2_rouse(ext2_fs_t *fs)
{
	uint32_t off = fs->block_size == 1024 ? 0 : 1024;
	uint64_t blk = fs->block_size == 1024 ? 1 : 0;
	uint8_t *d = ext2_alloc_page();
	bc_ent_t *e = bget(fs, blk);
	if (d && e && block_read(fs->bdev, blk * fs->sectors_per_block, d, fs->sectors_per_block) == 0) {
		ext2_super_t *sb = (ext2_super_t *)(e->buf + off), *now = (ext2_super_t *)(d + off);
		sb->s_mnt_count = now->s_mnt_count;
		sb->s_lastcheck = now->s_lastcheck;
		sb->s_state = now->s_state;   /* its verdict: checked, or an error taken away */
		if (now->s_state & EXT2_VALID_FS) fs->unchecked = 0;
		if (!(now->s_state & EXT2_ERROR_FS)) fs->sb_error = 0;
		/* The counts by as much as it put them right: ours may have moved since
		 * the rest began, by what is about to be written. */
		uint64_t blocks, inodes;
		sb_counts(now, &blocks, &inodes);
		fs->free_blocks += blocks - fs->rest_blocks;
		fs->free_inodes += inodes - fs->rest_inodes;
		sb_counts_set(fs, sb);
	}
	if (e) bput(fs, e);
	ext2_free_page(d);
	sb_state(fs, 0);
	/* the recovery flag first, as at the mount; without the log no more writes */
	if (block_flush(fs->bdev) || (fs->jmap && jsb_store(fs, fs->jhead, fs->jseq))) {
		kprintf(KERN_ERR "ext2: %s: cannot be marked in use, no further writes\n", fs->bdev->name);
		fs->aborted = 1;
	}
	set_resting(fs, 0);
}

static void ext2_wake(ext2_fs_t *fs)
{
	mutex_lock(&fs->flush_lock);
	mutex_lock(&fs->lock);
	if (fs->resting && !fs->frozen && !fs->aborted) ext2_rouse(fs);
	mutex_unlock(&fs->lock);
	mutex_unlock(&fs->flush_lock);
}

static const vfs_sb_ops_t ext2_sb_ops = { .rest = ext2_rest };

/* The last flush of a mount: on disk it now reads as cleanly unmounted. */
static void ext2_seal(ext2_fs_t *fs)
{
	if (fs->rdonly) return;
	ext2_flush(fs, 1);
	mutex_lock(&fs->flush_lock);
	if (!fs->frozen) {
		uint64_t f = spin_lock_irq(&fs->cache_lock);
		fs->frozen = 1;
		uint32_t last = fs->batches;
		spin_unlock_irq(&fs->cache_lock, f);
		batches_wait(fs, last);   /* an fsync's */
		if (fs->aborted) { mutex_unlock(&fs->flush_lock); return; }
		if (!fs->resting) sb_clean(fs);
	}
	mutex_unlock(&fs->flush_lock);
}

/* Going down: whatever runs after this stays in memory. */
void ext2_shutdown_all(void)
{
	mutex_lock(&ext2_all_lock);
	for (ext2_fs_t *fs = ext2_all; fs; fs = fs->next) ext2_seal(fs);
	mutex_unlock(&ext2_all_lock);
}

/* For /proc/meminfo: the block cache's pages, and how many wait to be written. */
void ext2_cache_stats(uint64_t *pages, uint64_t *dirty)
{
	uint64_t p = 0, d = 0;
	uint64_t f = spin_lock_irq(&ext2_all_spin);
	for (ext2_fs_t *fs = ext2_all; fs; fs = fs->next) { p += fs->bc_pages; d += fs->bc_dirty; }
	spin_unlock_irq(&ext2_all_spin, f);
	*pages = p;
	*dirty = d;
}

/* The same from an allocation that found no free page (buddy_alloc): every lock
 * only if free, as its caller may hold one of them. Before, the allocation
 * failed with gigabytes of clean cache in RAM: Casper's update service saw fork
 * fail with ENOMEM, 'mm: buddy out of memory' and 3.6 GB cached (11-30). */
uint64_t ext2_try_shrink(uint64_t want)
{
	uint64_t got = 0, f;
	if (!spin_trylock_irq(&ext2_all_spin, &f)) return 0;
	for (ext2_fs_t *fs = ext2_all; fs && got < want; fs = fs->next)
		got += bc_evict_how(fs, want - got, 1, NULL);
	spin_unlock_irq(&ext2_all_spin, f);
	return got;
}

/* A cgroup over a limit: give back clean, unmapped blocks charged in its
 * subtree, from every filesystem. try: as ext2_try_shrink, for a caller that
 * may hold a lock (a charge). */
uint64_t ext2_shrink_cg(void *cg, uint64_t want, int try)
{
	uint64_t got = 0, f;
	if (want < 32) want = 32;   /* as Linux reclaims for a charge (SWAP_CLUSTER_MAX): not a walk for each page */
	if (try) { if (!spin_trylock_irq(&ext2_all_spin, &f)) return 0; }
	else f = spin_lock_irq(&ext2_all_spin);
	for (ext2_fs_t *fs = ext2_all; fs && got < want; fs = fs->next)
		got += bc_evict_how(fs, want - got, try, cg);
	spin_unlock_irq(&ext2_all_spin, f);
	return got;
}

/* Memory pressure: give back clean, unmapped blocks. */
uint64_t ext2_shrink(uint64_t want)
{
	uint64_t got = 0;
	uint64_t f = spin_lock_irq(&ext2_all_spin);
	for (ext2_fs_t *fs = ext2_all; fs && got < want; fs = fs->next)
		got += bc_evict(fs, want - got);
	spin_unlock_irq(&ext2_all_spin, f);
	return got;
}

static void ext2_flushd(void)
{
	/* frequent enough that metadata stays well within a log */
	for (uint32_t n = 1;; n++) {
		uint64_t until = kernel_ticks + TIMER_HZ;
		while (kernel_ticks < until) ext2_flush_asked(until);
		int due = n % EXT2_FLUSH_SECS == 0;
		mutex_lock(&ext2_all_lock);
		for (ext2_fs_t *fs = ext2_all; fs; fs = fs->next)
			if (due || (fs->jmap && fs->bc_meta > fs->jlen / 4)) ext2_flush(fs, 1);
		mutex_unlock(&ext2_all_lock);
	}
}

/* ── mount ───────────────────────────────────────────────────── */

/* Out of the flusher's list, everything on disk, marked clean. */
static void ext2_shut(ext2_fs_t *fs)
{
	mutex_lock(&ext2_all_lock);
	uint64_t f = spin_lock_irq(&ext2_all_spin);
	for (ext2_fs_t **pp = &ext2_all; *pp; pp = &(*pp)->next)
		if (*pp == fs) { *pp = fs->next; break; }
	spin_unlock_irq(&ext2_all_spin, f);
	mutex_unlock(&ext2_all_lock);
	ext2_seal(fs);
}

/* What a copy of a gone filesystem's inode can still do: nothing. */
static vfs_iops_t ext2_gone_iops = { .evict = ext2_evict };

static void ext2_free(ext2_fs_t *fs)
{
	/* Copies of its inodes can outlive it: in the dentries it leaves behind, or
	 * in a file whose close came last and is still being taken down. They keep
	 * their attributes and lose every operation, so none reaches back here. */
	uint64_t f = spin_lock_irq(&fs->vn_lock);
	for (int i = 0; i <= EXT2_IHASH_SIZE; i++)   /* the last: the dead ones */
		for (ext2_inode_priv_t *p = i < EXT2_IHASH_SIZE ? fs->ihash[i] : fs->idead; p; p = p->hnext)
			for (ext2_vnode_t *v = p->vnodes; v; v = v->next) {
				int node = v->vi.iops == &ext2_node_iops;
				v->p = NULL;
				v->vi.iops = &ext2_gone_iops;
				if (node) continue;   /* a pipe or a driver serves its open files */
				v->vi.fops = NULL;
				v->vi.priv = NULL;
			}
	while (fs->idead) {
		ext2_inode_priv_t *p = fs->idead;
		fs->idead = p->hnext;
		kfree(p);
	}
	spin_unlock_irq(&fs->vn_lock, f);
	while (fs->lru_head) {
		bc_ent_t *e = fs->lru_head;
		lru_drop(fs, e);
		bc_release(e);
	}
	for (int i = 0; i < EXT2_IHASH_SIZE; i++)
		while (fs->ihash[i]) {
			ext2_inode_priv_t *p = fs->ihash[i];
			fs->ihash[i] = p->hnext;
			if (p->dh) dh_free_mem(p->dh);
			kfree(p);
		}
	while (fs->ifree) {
		ext2_inode_priv_t *p = fs->ifree;
		fs->ifree = p->hnext;
		kfree(p);
	}
	if (fs->ra_buf) buddy_free(VIRT_TO_PHYS((uint64_t)fs->ra_buf), fs->ra_order);
	if (fs->jrun) buddy_free(VIRT_TO_PHYS((uint64_t)fs->jrun), fs->ra_order);
	ext2_free_page(fs->jsb);
	ext2_free_page(fs->jbuf);
	kfree(fs->jmap);
	kfree(fs->jm);
	for (ext2_pend_t *p = fs->pend; p; p = fs->pend) { fs->pend = p->next; ext2_free_page(p); }
	kfree(fs->zones);
	kfree(fs->hash);
	kfree(fs->gd);
	ext2_free_page((uint8_t *)fs->hlocks);
	kfree(fs);
}

static void ext2_free_deferred(vfs_deferred_t *d)
{
	ext2_free((ext2_fs_t *)((char *)d - __builtin_offsetof(ext2_fs_t, gone)));
}

/* One more file open on fs; -1 once it is going. */
static int ext2_hold(ext2_fs_t *fs)
{
	uint64_t f = spin_lock_irq(&fs->ref_lock);
	int dead = fs->dead;
	if (!dead) fs->opens++;
	spin_unlock_irq(&fs->ref_lock, f);
	return dead ? -1 : 0;
}

/* One mount entry or open file fewer (count is &fs->mounts or &fs->opens). The
 * last one seals the filesystem; its memory waits for the walks that may still
 * point into it. fs must not be touched after this. */
static void ext2_drop(ext2_fs_t *fs, uint32_t *count)
{
	uint64_t f = spin_lock_irq(&fs->ref_lock);
	(*count)--;
	int last = !fs->mounts && !fs->opens;
	if (last) fs->dead = 1;
	spin_unlock_irq(&fs->ref_lock, f);
	if (!last) return;
	ext2_shut(fs);
	fs->gone.fn = ext2_free_deferred;
	vfs_defer(&fs->gone);
}

/* A namespace copy or a bind shows the filesystem once more. */
static void ext2_get_sb(void *priv)
{
	ext2_fs_t *fs = priv;
	uint64_t f = spin_lock_irq(&fs->ref_lock);
	fs->mounts++;
	spin_unlock_irq(&fs->ref_lock, f);
}

static void ext2_kill_sb(void *priv)
{
	if (priv) ext2_drop(priv, &((ext2_fs_t *)priv)->mounts);
}

/* A block of the cache mapped into some process: the page has a holder besides
 * the cache. */
static int ext2_mapped(ext2_fs_t *fs)
{
	int mapped = 0;
	uint64_t f = spin_lock_irq(&fs->cache_lock);
	for (bc_ent_t *e = fs->lru_head; e && !mapped; e = e->lnext) mapped = bc_page_mapped(e);
	spin_unlock_irq(&fs->cache_lock, f);
	return mapped;
}

/* umount of the last entry showing fs, while a file is open or a page mapped:
 * EBUSY, as Linux. Another entry still showing it keeps it alive, so that umount
 * may go. Called under vfs_lock: spinlocks only. O(cached blocks). */
static int ext2_busy(void *priv)
{
	ext2_fs_t *fs = priv;
	int mapped = ext2_mapped(fs);
	uint64_t f = spin_lock_irq(&fs->ref_lock);
	int busy = fs->mounts == 1 && (fs->opens || mapped);
	spin_unlock_irq(&fs->ref_lock, f);
	return busy;
}

/* The log's feature bits: 0 if we can write and replay it. v2 and v3 are
 * incompat bits (v3: 16-byte tags, v2: 16-bit tag checksums), v1 is compat 0x1
 * (a crc in each commit block); async commit and fast commit need more than a
 * mount of ours may guess. */
static int jload_csum(ext2_fs_t *fs, uint32_t incompat)
{
	const uint8_t *j = fs->jsb;
	uint32_t bad = incompat & ~(JBD_IN_REVOKE | JBD_IN_64BIT | JBD_IN_CSUM_V2 | JBD_IN_CSUM_V3);
	if (bad) {
		kprintf(KERN_WARN "ext2: log feature 0x%x not supported (async or fast commit), read-only\n", bad);
		return 1;
	}
	if (be32(j + 0x24) & 0x1) {
		kprintf(KERN_WARN "ext2: log uses the v1 commit block checksum, read-only\n");
		return 1;
	}
	if ((incompat & JBD_IN_CSUM_V2) && (incompat & JBD_IN_CSUM_V3)) return 1;
	if (!(incompat & (JBD_IN_CSUM_V2 | JBD_IN_CSUM_V3))) return 0;
	if (j[JSB_CSUM_TYPE] != JBD_CRC32C || be32(j + JSB_CSUM) != jsb_csum(j)) {
		kprintf(KERN_WARN "ext2: log superblock checksum is wrong, read-only\n");
		return 1;
	}
	fs->jcsum = incompat & JBD_IN_CSUM_V3 ? 3 : 2;
	fs->jseed = crc32c_update(~0u, j + 0x30, 16);
	return 0;
}

/* Find the log. Returns 0 with fs->jmap set, 1 if there is none we can use. */
static int jload(ext2_fs_t *fs, uint32_t inum)
{
	ext2_inode_t in;
	if (read_inode(fs, inum, &in) != 0) return 1;
	uint32_t blocks = (uint32_t)(ino_size(&in) / fs->block_size);
	if (!blocks) return 1;
	fs->jsb  = ext2_alloc_page();
	fs->jbuf = ext2_alloc_page();
	fs->jmap = kmalloc((size_t)blocks * sizeof(*fs->jmap));
	fs->jm   = kmalloc((size_t)blocks * sizeof(*fs->jm));
	if (!fs->jsb || !fs->jbuf || !fs->jmap || !fs->jm) return 1;
	for (uint32_t i = 0; i < blocks; i++)
		if (!(fs->jmap[i] = inode_map_block(fs, &in, i))) return 1;
	if (jread(fs, 0, fs->jsb)) return 1;
	uint8_t *j = fs->jsb;
	uint32_t type = be32(j + 4), incompat = 0;
	if (be32(j) != JBD_MAGIC || (type != JBD_SB_V1 && type != JBD_SB_V2)) return 1;
	if (be32(j + 0xC) != fs->block_size) return 1;
	if (type == JBD_SB_V2) {
		incompat = be32(j + 0x28);
		if (jload_csum(fs, incompat)) return 1;
		memcpy(fs->juuid, j + 0x30, 16);
	}
	fs->jlen   = be32(j + 0x10);
	fs->jfirst = be32(j + 0x14);
	if (fs->jlen > blocks || !fs->jfirst || fs->jfirst >= fs->jlen) return 1;
	fs->j64    = !!(incompat & JBD_IN_64BIT);
	/* Linux's journal_tag_bytes */
	fs->jtag   = fs->jcsum == 3 ? 16 : (12 + (fs->jcsum == 2 ? 2 : 0) - (fs->j64 ? 0 : 4));
	fs->jseq   = be32(j + JSB_SEQUENCE);
	fs->jhead  = fs->jfirst;
	return 0;
}

static inline uint32_t jnext(ext2_fs_t *fs, uint32_t pos, uint32_t n)
{
	pos += n;
	return pos >= fs->jlen ? pos - fs->jlen + fs->jfirst : pos;
}

/* Whether the tag at t matches the block as read from the log. */
static int jtag_ok(const ext2_fs_t *fs, const uint8_t *t, uint32_t seq, const uint8_t *data, int esc)
{
	uint32_t c = jtag_csum(fs, seq, data, esc);
	if (fs->jcsum == 3) return be32(t + 12) == c;
	return ((uint32_t)t[4] << 8 | t[5]) == (c & 0xFFFF);
}

/* What the revoke records of a log say: transactions up to seq must not write
 * their copy of blk home. The block was freed after them, may hold a file's
 * contents by now, and those are in no log. A hash of the block numbers with twice
 * the room the records need; 0, the superblock's, is nobody's and marks a free slot. */
typedef struct {
	struct { uint64_t blk; uint32_t seq; } *slot;
	uint32_t mask, n;
} jrev_t;

static uint32_t jrev_find(const jrev_t *rv, uint64_t blk)
{
	uint32_t i = (uint32_t)((blk * 0x9E3779B97F4A7C15ull) >> 32) & rv->mask;
	while (rv->slot[i].blk && rv->slot[i].blk != blk) i = (i + 1) & rv->mask;
	return i;
}

static void jrev_note(jrev_t *rv, uint64_t blk, uint32_t seq)
{
	if (!blk) return;
	uint32_t i = jrev_find(rv, blk);
	if (!rv->slot[i].blk || (int32_t)(seq - rv->slot[i].seq) > 0) rv->slot[i].seq = seq;
	rv->slot[i].blk = blk;
}

static int jrevoked(const jrev_t *rv, uint64_t blk, uint32_t seq)
{
	if (!rv->slot || !blk) return 0;
	uint32_t i = jrev_find(rv, blk);
	return rv->slot[i].blk && (int32_t)(rv->slot[i].seq - seq) >= 0;
}

/* Room for the records counted in rv->n. */
static int jrev_room(jrev_t *rv)
{
	if (!rv->n) return 0;
	uint32_t cap = 16;
	while (cap < 1u << 30 && cap / 2 < rv->n) cap <<= 1;
	rv->slot = kmalloc((size_t)cap * sizeof(*rv->slot));
	if (!rv->slot) return -1;
	memset(rv->slot, 0, (size_t)cap * sizeof(*rv->slot));
	rv->mask = cap - 1;
	return 0;
}

/* The three walks a replay makes, in Linux's order. */
enum { JW_SCAN, JW_REVOKE, JW_REPLAY };

/* The records of a revoke block: counted by the scan, noted by the walk after it. */
static int jrevoke_block(const ext2_fs_t *fs, const uint8_t *d, uint32_t seq, int pass, jrev_t *rv)
{
	uint32_t used = be32(d + 12), w = fs->j64 ? 8 : 4;
	if (used < 16 || used > fs->block_size - (fs->jcsum ? 4 : 0)) return -1;
	if (pass == JW_SCAN) rv->n += (used - 16) / w;
	if (pass != JW_REVOKE) return 0;
	for (uint32_t o = 16; o + w <= used; o += w)
		jrev_note(rv, fs->j64 ? (uint64_t)be32(d + o) << 32 | be32(d + o + 4) : be32(d + o), seq);
	return 0;
}

/* Blocks a descriptor maps; with apply, write them home too, but for those revoked.
 * A block whose tag checksum is wrong is skipped and counted in *bad, as Linux does:
 * the others still go home, and the replay fails in the end. */
static int jdesc(ext2_fs_t *fs, const uint8_t *d, uint32_t pos, int apply, const jrev_t *rv,
                 uint8_t *tmp, uint32_t *bad)
{
	uint32_t off = 12, n = 0, bs = fs->block_size, seq = be32(d + 8);
	while (off + fs->jtag <= bs - (fs->jcsum ? 4 : 0)) {
		const uint8_t *t = d + off;
		uint32_t fl = (uint32_t)t[6] << 8 | t[7];
		uint64_t blk = be32(t);
		if (fs->j64) blk |= (uint64_t)be32(t + 8) << 32;
		off += fs->jtag;
		if (!(fl & JBD_FLAG_SAME)) off += 16;
		n++;
		if (apply && !jrevoked(rv, blk, seq)) {
			if (jread(fs, jnext(fs, pos, n), tmp)) return -1;
			if (fs->jcsum && !jtag_ok(fs, t, seq, tmp, !!(fl & JBD_FLAG_ESCAPE))) {
				kprintf(KERN_ERR "ext2: log: bad checksum on the copy of block %lu, skipped\n",
				        (unsigned long)blk);
				(*bad)++;
			} else {
				if (fl & JBD_FLAG_ESCAPE) put_be32(tmp, JBD_MAGIC);
				if (write_block(fs, blk, tmp)) return -1;
			}
		}
		if (fl & JBD_FLAG_LAST) break;
	}
	return (int)n;
}

/* One walk of the log from start. The scan (Linux's PASS_SCAN) finds where the committed transactions end, as do_one_pass does: a commit block with
 * a wrong checksum ends the log before its transaction, unless its time is
 * older than the last good commit's (then it is a leftover of an older log and
 * the log simply ends there); a descriptor or revoke block with a wrong checksum is
 * a leftover too if its commit's time is older, corruption if not. The second walk
 * notes what is revoked, the third writes the transactions before *end home. -1 on
 * failure. */
static int jwalk(ext2_fs_t *fs, uint32_t start, uint32_t seq, int pass, uint32_t *end,
                 uint32_t *nblk, uint32_t *bad, jrev_t *rv, uint8_t *tmp)
{
	int scan = pass == JW_SCAN, apply = pass == JW_REPLAY;
	uint8_t *d = fs->jbuf;
	uint32_t pos = start, s = seq;
	uint64_t last_ct = 0;
	int stale_desc = 0;
	for (uint32_t steps = 0; steps < fs->jlen && (scan || s != *end); steps++) {
		if (jread(fs, pos, d)) return -1;
		if (be32(d) != JBD_MAGIC || be32(d + 8) != s) break;
		uint32_t type = be32(d + 4);
		if (type == JBD_DESCRIPTOR) {
			if (fs->jcsum && !jblk_csum_ok(fs, d, fs->block_size - 4)) {
				if (!scan) return -1;
				stale_desc = 1;
			}
			int c = jdesc(fs, d, pos, apply, rv, tmp, bad);
			if (c < 0 || (uint32_t)c >= fs->jlen - fs->jfirst) return -1;
			pos = jnext(fs, pos, (uint32_t)c + 1);
			if (apply) *nblk += (uint32_t)c;
		} else if (type == JBD_COMMIT) {
			uint64_t ct = (uint64_t)be32(d + JC_SEC) << 32 | be32(d + JC_SEC + 4);
			if (scan && (stale_desc || (fs->jcsum && !jblk_csum_ok(fs, d, JC_CSUM)))) {
				if (stale_desc && ct >= last_ct) {
					kprintf(KERN_ERR "ext2: log: transaction %u has a descriptor or revoke block with a wrong checksum\n", s);
					return -1;
				}
				break;   /* damaged commit, or a block of an older log */
			}
			if (scan) last_ct = ct;
			pos = jnext(fs, pos, 1);
			s++;
			if (scan) *end = s;
		} else if (type == JBD_REVOKE) {
			if (fs->jcsum && !jblk_csum_ok(fs, d, fs->block_size - 4)) {
				if (!scan) return -1;
				stale_desc = 1;
			} else if (jrevoke_block(fs, d, s, pass, rv)) {
				kprintf(KERN_ERR "ext2: log: revoke block with a wrong length\n");
				return -1;
			}
			pos = jnext(fs, pos, 1);
		} else {
			break;
		}
	}
	if (scan) fs->jctime = fs->jctime > last_ct ? fs->jctime : last_ct;
	return 0;
}

/* Bring the metadata to the last transaction that committed, ours or Linux's. */
static int jrecover(ext2_fs_t *fs)
{
	uint32_t start = be32(fs->jsb + JSB_START), seq = be32(fs->jsb + JSB_SEQUENCE);
	uint32_t end = seq, n = 0, bad = 0;
	if (!start) return 0;
	if (start < fs->jfirst || start >= fs->jlen) return -1;
	uint8_t *tmp = ext2_alloc_page();
	if (!tmp) return -1;
	jrev_t rv = { 0 };
	int r = jwalk(fs, start, seq, JW_SCAN, &end, &n, &bad, &rv, tmp);
	if (!r && rv.n) r = jrev_room(&rv) ? -1 : jwalk(fs, start, seq, JW_REVOKE, &end, &n, &bad, &rv, tmp);
	if (!r) r = jwalk(fs, start, seq, JW_REPLAY, &end, &n, &bad, &rv, tmp);
	kfree(rv.slot);
	ext2_free_page(tmp);
	if (r) return -1;
	uint64_t *jm = fs->jmap;
	fs->jmap = NULL;           /* straight home, not into the log being replayed */
	ext2_flush(fs, 0);
	fs->jmap = jm;
	if (fs->err || block_flush(fs->bdev)) return -1;   /* not all home: the log is still needed */
	if (bad) {
		/* Linux fails the recovery too, and leaves the log for e2fsck */
		kprintf(KERN_ERR "ext2: log replay skipped %u blocks with a wrong checksum\n", bad);
		return -1;
	}
	/* the next commits must not be mistaken for what was just replayed */
	fs->jseq = end + 1;
	if (jsb_store(fs, 0, fs->jseq) || block_flush(fs->bdev)) return -1;
	kprintf(KERN_INFO "ext2: log replayed, %u blocks in %u transactions\n", n, end - seq);
	return 0;
}

/* The superblock on disk after recovery; in-core counts come from it. */
static void sb_reload(ext2_fs_t *fs)
{
	uint32_t off = fs->block_size == 1024 ? 0 : 1024;
	bc_ent_t *e = bget(fs, fs->block_size == 1024 ? 1 : 0);
	if (!e) return;
	ext2_super_t *sb = (ext2_super_t *)(e->buf + off);
	sb_counts(sb, &fs->free_blocks, &fs->free_inodes);
	fs->last_orphan = sb->s_last_orphan;
	bput(fs, e);
}

/* What the machine went down in the middle of, finished. An inode on the list with
 * no name left was unlinked while open: it is released. One that still has names is
 * a file Linux was truncating, or writing past its end: it keeps its size and loses
 * the blocks beyond it. */
static void orphans_reap(ext2_fs_t *fs)
{
	uint32_t gone = 0, cut = 0;
	mutex_lock(&fs->lock);
	while (fs->last_orphan && gone + cut < fs->total_inodes) {
		uint32_t ino = fs->last_orphan;
		ext2_inode_priv_t *p = ino >= fs->first_ino && ino <= fs->total_inodes && inode_used(fs, ino) ? iget(fs, ino) : NULL;
		fs->last_orphan = p ? p->raw.i_dtime : 0;
		fs->sb_dirty = 1;
		if (!p) {
			kprintf(KERN_ERR "ext2: %s: orphan list names inode %u, run e2fsck\n", fs->bdev->name, ino);
			fs->sb_error = 1;   /* what came after it on the list is lost */
			break;
		}
		p->raw.i_dtime = 0;
		if (!p->raw.i_links_count) {
			p->raw.i_size_lo = p->raw.i_size_high = 0;
			ino_release(fs, p);
			gone++;
			continue;
		}
		int blocks = S_ISREG(p->raw.i_mode) || S_ISDIR(p->raw.i_mode);
		if (blocks ? do_truncate(fs, p, NULL, ino_size(&p->raw)) : ino_write(fs, p))
			kprintf(KERN_ERR "ext2: %s: inode %u keeps blocks past its end, run e2fsck\n", fs->bdev->name, ino);
		cut++;
	}
	mutex_unlock(&fs->lock);
	if (gone || cut) kprintf(KERN_INFO "ext2: %u orphan inodes released, %u truncated\n", gone, cut);
}

/* A filesystem in core for the superblock sb of bdev, block size bs: its
 * geometry, locks and block cache, nothing read yet. NULL without memory. */
static ext2_fs_t *ext2_fs_new(block_device_t *bdev, const ext2_super_t *sb, uint32_t bs)
{
	ext2_fs_t *fs = kmalloc(sizeof(*fs));
	if (!fs) return NULL;
	memset(fs, 0, sizeof(*fs));
	fs->bdev              = bdev;
	fs->block_size        = bs;
	fs->sectors_per_block = bs / 512;
	fs->blocks_per_group  = sb->s_blocks_per_group;
	fs->inodes_per_group  = sb->s_inodes_per_group;
	fs->inode_size        = (sb->s_rev_level > 0) ? sb->s_inode_size : 128;
	fs->first_data_block  = sb->s_first_data_block;
	fs->first_ino         = sb->s_rev_level > 0 ? sb->s_first_ino : 11;
	fs->total_inodes      = sb->s_inodes_count;
	fs->total_blocks      = sb->s_blocks_count_lo;
	if (sb->s_feature_incompat & 0x80)   /* INCOMPAT_64BIT */
		fs->total_blocks |= (uint64_t)sb->s_blocks_count_hi << 32;
	/* as Linux counts them: groups from the first data block, a descriptor
	 * past 32 bytes only with 64bit; the checksums cover desc_size bytes */
	ext4_geom_from_sb(&fs->geom, (const uint8_t *)sb);
	fs->num_groups        = fs->geom.num_groups;
	fs->desc_size         = (uint16_t)fs->geom.desc_size;
	fs->csum              = !!(sb->s_feature_ro_compat & EXT4_RO_COMPAT_METADATA_CSUM);
	fs->huge_file         = !!(sb->s_feature_ro_compat & 0x8);
	if (fs->csum) fs->csum_seed = ext4_csum_seed((const uint8_t *)sb);
	fs->free_blocks       = sb->s_free_blocks_count_lo;
	fs->reserved_blocks   = sb->s_r_blocks_count_lo;
	if (sb->s_feature_incompat & 0x80)
		fs->free_blocks |= (uint64_t)sb->s_free_blocks_count_hi << 32;
	fs->free_inodes       = sb->s_free_inodes_count;
	fs->cache_lock  = (spinlock_t)SPINLOCK_INIT;
	fs->vn_lock     = (spinlock_t)SPINLOCK_INIT;
	fs->lock        = (mutex_t)MUTEX_INIT;
	fs->flush_lock  = (mutex_t)MUTEX_INIT;
	fs->io_lock     = (mutex_t)MUTEX_INIT;
	fs->scan_lock   = (mutex_t)MUTEX_INIT;
	wait_queue_init(&fs->batch_wait);
	fs->tid         = 1;
	fs->ref_lock    = (spinlock_t)SPINLOCK_INIT;
	fs->mounts      = 1;   /* the mount being made; a failed one drops it */
	fs->bc_max = buddy_free_pages() / 2;
	/* four blocks a slot when the cache is full */
	fs->hash_bits = BC_HASH_BITS_MIN;
	while (fs->hash_bits < BC_HASH_BITS_MAX && (4ULL << fs->hash_bits) < fs->bc_max) fs->hash_bits++;
	_Static_assert(BC_LOCKS * sizeof(bc_lock_t) <= PAGE_SIZE, "the locks fit a page");
	fs->hlocks = (bc_lock_t *)ext2_alloc_page();
	fs->hash = kmalloc(sizeof(*fs->hash) << fs->hash_bits);
	size_t ngd = ((size_t)fs->num_groups * fs->desc_size + bs - 1) / bs * sizeof(*fs->gd);
	fs->gd = kmalloc(ngd);
	if (!fs->hash || !fs->hlocks || !fs->gd) {
		kfree(fs->hash);
		kfree(fs->gd);
		ext2_free_page((uint8_t *)fs->hlocks);
		kfree(fs);
		return NULL;
	}
	memset(fs->hash, 0, sizeof(*fs->hash) << fs->hash_bits);
	memset(fs->gd, 0, ngd);
	for (int i = 0; i < BC_LOCKS; i++) fs->hlocks[i].l = (spinlock_t)SPINLOCK_INIT;

	/* one contiguous scratch big enough for a full transfer; if the allocation
	 * fails, reads and writes fall back to 1 block a command. */
	int ra_order = 0;
	uint64_t ra_bytes = (uint64_t)EXT2_RA_MAX * fs->block_size;
	while ((4096ULL << ra_order) < ra_bytes) ra_order++;
	void *rp = buddy_alloc(ra_order);
	fs->ra_buf   = rp ? (uint8_t *)PHYS_TO_VIRT((uint64_t)rp) : NULL;
	fs->ra_order = ra_order;
	void *jp = buddy_alloc(ra_order);
	fs->jrun     = jp ? (uint8_t *)PHYS_TO_VIRT((uint64_t)jp) : NULL;
	return fs;
}

static const char *ext2_rw_refusal(ext2_fs_t *fs);

/* A disk that cannot be trusted with a write, or a log that could not be replayed:
 * read-only for good. No mount of it can be made writable (ro_lock), and nothing
 * that is dirtied all the same leaves memory (frozen): a write past a log that is
 * still to be replayed is lost to the replay, or torn by it. */
static void ext2_never_write(ext2_fs_t *fs)
{
	ext2_free_page(fs->jsb); ext2_free_page(fs->jbuf);
	kfree(fs->jmap); kfree(fs->jm);
	fs->jsb = fs->jbuf = NULL; fs->jmap = NULL; fs->jm = NULL;
	fs->rdonly = 1;
	fs->frozen = 1;
}

/* What fs lets a mount of it be */
static void ext2_mount_mode(vfs_mount_t *mnt, const ext2_fs_t *fs)
{
	if (!fs->rdonly) return;
	mnt->flags |= MS_RDONLY;
	mnt->ro_lock = fs->bdev->ro ? 1 : MNT_RO_FS;
}

/* The log replayed if the last mount crashed: 0 when the disk may be written. A
 * mount asked for read-only replays too, as on Linux: without it, it would show
 * the state before the crash. */
static int ext2_recover(ext2_fs_t *fs, int have_log)
{
	const char *why = fs->rdonly ? (fs->bdev->ro ? "the disk is read-only (ranix.safe writes only the boot disk)"
	                                             : "it is only ever read here")
	                : !have_log ? "its log cannot be used here" : NULL;
	if (!why && jrecover(fs) == 0) return 0;
	/* say which filesystem and why: on a laptop booted from a USB stick in
	 * ranix.safe every other disk is read-only, and an unexplained "not
	 * replayed" reads like a fault (Nitro, 11-24) */
	if (why) kprintf(KERN_WARN "ext2: %s: journal needs recovery, not replayed: %s; mounted read-only as it "
	                 "was before the last unclean shutdown\n", fs->bdev->name, why);
	else kprintf(KERN_ERR "ext2: %s: recovery failed, read-only until e2fsck has seen it\n", fs->bdev->name);
	return -1;
}

/* Open the jbd2 log if there is one we can use, replay it if the last mount
 * crashed, and get a writable filesystem going: marked in use, log armed,
 * orphans released. One asked for read-only starts at rest (ext2_rest): nothing is
 * written until something is changed, after a remount or through another mount. */
static void ext2_log_start(ext2_fs_t *fs, int ask_ro, uint32_t compat, uint32_t jinum, uint32_t incompat,
                           uint16_t state)
{
	const char *why = NULL;
	int has_log = (compat & EXT2_FEAT_HAS_JOURNAL) && jinum;
	int have_log = has_log && jload(fs, jinum) == 0;
	/* a log that exists but can't be used: writing past it would lie to e2fsck */
	int never = fs->rdonly || (has_log && !have_log);
	if ((incompat & EXT2_IN_RECOVER) && ext2_recover(fs, have_log)) never = 1;
	sb_reload(fs);
	/* asked only now: the log held newer superblocks and descriptors */
	if (!never && (why = ext2_rw_refusal(fs)))
		kprintf(KERN_INFO "ext2: %s: read-only: %s\n", fs->bdev->name, why);
	if (never || why) {
		ext2_never_write(fs);
		return;
	}
	/* written all the same, as Linux does by default, and never marked clean here */
	fs->unchecked = !has_log && !(state & EXT2_VALID_FS);
	if (fs->unchecked || (state & EXT2_ERROR_FS))
		kprintf(KERN_WARN "ext2: %s: %s, run e2fsck\n", fs->bdev->name,
		        state & EXT2_ERROR_FS ? "an earlier error is noted on it" : "not cleanly unmounted, and it has no log");
	if (ask_ro && !(incompat & EXT2_IN_RECOVER) && !fs->last_orphan) {
		rest_begin(fs);
		return;
	}
	sb_state(fs, 0);
	/* the recovery flag first: e2fsck refuses a live log without it */
	if (block_flush(fs->bdev)) kprintf(KERN_ERR "ext2: flush failed at mount\n");
	if (fs->jmap && jsb_store(fs, fs->jfirst, fs->jseq)) {
		kfree(fs->jmap);
		fs->jmap = NULL;
	}
	char arg[16];
	if (cmdline_get("ranix.fscrash", arg, sizeof(arg))) {
		uint64_t secs = 0;
		for (char *c = arg; *c >= '0' && *c <= '9'; c++) secs = secs * 10 + (uint64_t)(*c - '0');
		fscrash_tick = kernel_ticks + secs * TIMER_HZ;
	}
	if (fs->jmap) kprintf(KERN_INFO "ext2: log active, %u blocks\n", fs->jlen);
	orphans_reap(fs);
	if (ask_ro) ext2_rest(fs);
}

/* A second mount of a disk already mounted shows the same filesystem, as on
 * Linux (one superblock per device): its own root dentry over the shared
 * inode and block caches. A second instance would read the disk under the
 * live one's cache, see the live log's recovery flag as a crash, and keep a
 * stale read-only copy (Nitro, 11-24: the USB's root and home mounted again
 * by a partition scan, "journal needs recovery, not replayed" for both). */
static int ext2_mount_shared(vfs_mount_t *mnt, ext2_fs_t *fs)
{
	mutex_lock(&fs->lock);
	ext2_inode_priv_t *root_priv = iget(fs, EXT2_ROOT_INO);
	mutex_unlock(&fs->lock);
	vfs_inode_t *root_vi = root_priv ? ext2_vfs_inode(fs, root_priv) : NULL;
	vfs_dentry_t *root_dentry = root_vi ? vfs_dentry_create(NULL, "/", root_vi) : NULL;
	if (!root_dentry) {
		if (root_vi) { ext2_release(root_vi); kfree(root_vi); }
		ext2_kill_sb(fs);
		return -1;
	}
	mnt->priv    = fs;
	mnt->kill_sb = ext2_kill_sb;
	mnt->get_sb  = ext2_get_sb;
	mnt->sb_ops  = &ext2_sb_ops;
	mnt->busy    = ext2_busy;
	mnt->root    = root_dentry;
	mnt->sdev    = fs->sdev;
	ext2_mount_mode(mnt, fs);
	kprintf(KERN_DEBUG "ext2: %s mounted already, sharing it\n", fs->bdev->name);
	return 0;
}

/* An incompatible feature that is not kept here, or NULL. Allowed: filetype
 * needs_recovery extent 64bit flex_bg encrypt, and the checksum seed */
static const char *ext2_incompat_refusal(const ext2_super_t *sb)
{
	uint32_t ok = 0x2 | 0x4 | 0x40 | 0x80 | 0x200 | EXT4_INCOMPAT_ENCRYPT;
	if (sb->s_feature_ro_compat & EXT4_RO_COMPAT_METADATA_CSUM) ok |= EXT4_INCOMPAT_CSUM_SEED;
	return sb->s_feature_incompat & ~ok ? "incompatible features not supported" : NULL;
}

/* Why this driver must not write the filesystem, or NULL. ro_compat is an
 * allowlist of what it maintains. Run after ext2_fs_new: the
 * group descriptors are read through the cache. */
static const char *ext2_sb_rw_refusal(ext2_fs_t *fs, const ext2_super_t *sb)
{
	const uint8_t *raw = (const uint8_t *)sb;
	uint32_t ro = sb->s_feature_ro_compat;
	/* sparse_super large_file huge_file dir_nlink extra_isize */
	uint32_t ro_ok = 0x1 | 0x2 | 0x8 | 0x20 | 0x40;
	/* gdt_csum beside metadata_csum is redundant: Linux uses the latter */
	if (fs->csum) ro_ok |= EXT4_RO_COMPAT_METADATA_CSUM | EXT4_RO_COMPAT_GDT_CSUM;
	uint64_t blocks = sb->s_blocks_count_lo | (sb->s_feature_incompat & 0x80 ? (uint64_t)sb->s_blocks_count_hi << 32 : 0);
	if (blocks != fs->total_blocks) return "its log held a resize, mount it again";
	/* The orphan file is Linux's; ours is the s_last_orphan list, which Linux
	 * and e2fsck process as well. A filesystem with entries in the orphan file
	 * (unclean Linux shutdown) must be cleaned there first. */
	if (ro & EXT4_RO_COMPAT_ORPHAN_PRESENT) return "its orphan file is in use, run e2fsck";
	if ((ro & EXT4_RO_COMPAT_GDT_CSUM) && !fs->csum) return "uninit_bg (crc16 group checksums) is not kept";
	if (ro & ~ro_ok) return "read-only compatible features not kept here (quota, bigalloc, project...)";
	/* the allocator and block maps hand out 32-bit block numbers */
	if (fs->total_blocks > 0xFFFFFFFFull) return "more than 2^32 blocks";
	if (!fs->csum) return NULL;
	if (raw[0x175] != 1) return "checksum type is not crc32c";
	if (!ext4_sb_csum_ok(raw)) return "superblock checksum does not match";
	for (uint32_t g = 0; g < fs->num_groups; g++) {
		bc_ent_t *be;
		ext2_bgd_t *b = bgd_get(fs, g, &be);
		if (!b) return "group descriptors unreadable";
		if (b->bg_checksum != ext4_gd_csum(fs->csum_seed, g, (const uint8_t *)b, fs->desc_size))
			return "a group descriptor checksum does not match, run e2fsck";
	}
	return NULL;
}

/* The same of the superblock as it is now, a replayed log included */
static const char *ext2_rw_refusal(ext2_fs_t *fs)
{
	bc_ent_t *e = bget(fs, fs->block_size == 1024 ? 1 : 0);
	if (!e) return "superblock unreadable";
	const ext2_super_t *sb = (const ext2_super_t *)(e->buf + (fs->block_size == 1024 ? 0 : 1024));
	const char *why = ext2_incompat_refusal(sb);
	if (!why) why = ext2_sb_rw_refusal(fs, sb);
	bput(fs, e);
	return why;
}

/* Why the superblock cannot be mounted, or NULL: every size and count in it
 * that the driver indexes with is checked first (the descriptor table and
 * inode tables through ext4_geom_refusal, as Linux's ext4_fill_super). */
static const char *ext2_sb_refusal(const ext2_super_t *sb)
{
	if (sb->s_log_block_size > 2) return "block size not supported";
	uint32_t bs = 1024u << sb->s_log_block_size;
	uint16_t isz = sb->s_rev_level > 0 ? sb->s_inode_size : 128;
	if (!sb->s_blocks_per_group || sb->s_blocks_per_group > bs * 8 ||
	    !sb->s_inodes_per_group || sb->s_inodes_per_group > bs * 8 ||
	    isz < 128 || isz > bs || (isz & (isz - 1)) || sb->s_desc_size > bs ||
	    !sb->s_inodes_count || !sb->s_blocks_count_lo ||
	    sb->s_first_data_block >= sb->s_blocks_count_lo)
		return "superblock makes no sense";
	ext4_geom_t geom;
	ext4_geom_from_sb(&geom, (const uint8_t *)sb);
	return ext4_geom_refusal(&geom, (const uint8_t *)sb);
}

int ext2_mount(vfs_mount_t *mnt, void *data)
{
	static int flushd_up;
	block_device_t *bdev = data;
	if (!bdev) return -1;

	/* The filesystem still mounted from this disk is shared, as Linux's one
	 * superblock per device. One that is only kept by files left open after a
	 * lazy unmount is not mounted again: the disk may have been written since
	 * its caches were read, and a second instance beside it would write the
	 * same blocks. EBUSY until those files are closed. */
	ext2_fs_t *live = NULL;
	int shared = 0;
	uint64_t lf = spin_lock_irq(&ext2_all_spin);
	for (ext2_fs_t *x = ext2_all; x && !live; x = x->next)
		if (x->bdev == bdev && !x->dead) live = x;
	if (live) {
		uint64_t rf = spin_lock_irq(&live->ref_lock);
		if (live->mounts) { live->mounts++; shared = 1; }
		spin_unlock_irq(&live->ref_lock, rf);
	}
	spin_unlock_irq(&ext2_all_spin, lf);
	if (shared) return ext2_mount_shared(mnt, live);
	if (live) return -EBUSY;

	/* superblock at byte 1024, i.e. LBA 2 for 512-byte sectors */
	uint8_t *sb_buf = ext2_alloc_page();
	if (!sb_buf) return -1;

	/* read 2 sectors to cover byte 1024..2047 */
	if (block_read(bdev, 2, sb_buf, 2) != 0) {
		ext2_free_page(sb_buf);
		return -1;
	}

	ext2_super_t *sb = (ext2_super_t *)sb_buf;
	if (sb->s_magic != EXT2_MAGIC) {
		ext2_free_page(sb_buf);
		return -1;
	}

	const char *sb_bad = ext2_sb_refusal(sb);
	if (sb_bad) {
		kprintf(KERN_ERR "ext2: %s\n", sb_bad);
		ext2_free_page(sb_buf);
		return -1;
	}
	uint32_t bs = 1024u << sb->s_log_block_size;

	ext2_fs_t *fs = ext2_fs_new(bdev, sb, bs);
	if (!fs) { ext2_free_page(sb_buf); return -1; }

	kprintf(KERN_DEBUG "ext2: bs=%u ino_sz=%u groups=%u desc=%u %s%s\n",
	        bs, fs->inode_size, fs->num_groups, fs->desc_size,
	        (sb->s_feature_incompat & 0x80) ? "64bit" : "32bit",
	        (sb->s_feature_compat & 0x4) ? " journal" : "");

	/* Only what this driver keeps correct is written: a feature it does not
	 * maintain (a checksum it would not update, quota, bigalloc...) would be
	 * corrupted by a write. An unknown incompatible one forbids even the replay of
	 * the log; the others are looked at after it (ext2_log_start). */
	uint32_t incompat = sb->s_feature_incompat;
	uint32_t compat = sb->s_feature_compat, jinum = sb->s_journal_inum;
	uint16_t state = sb->s_state;
	const char *why = ext2_incompat_refusal(sb);
	fs->rdonly = bdev->ro || why || fs->total_blocks * fs->sectors_per_block > bdev->size_blocks;
	if (why && !bdev->ro) kprintf(KERN_INFO "ext2: %s: read-only: %s\n", bdev->name, why);
	fs->pend = (ext2_pend_t *)ext2_alloc_page();
	if (!fs->pend) { ext2_free_page(sb_buf); kfree(fs->hash); kfree(fs); return -1; }
	fs->pend->n = 0;
	fs->pend->next = NULL;
	ext2_free_page(sb_buf);

	ext2_log_start(fs, !!(mnt->flags & MS_RDONLY), compat, jinum, incompat, state);
	ext2_zone_build(fs, (compat & 0x4) ? jinum : 0);   /* has_journal */

	/* read root inode */
	mutex_lock(&fs->lock);
	ext2_inode_priv_t *root_priv = iget(fs, EXT2_ROOT_INO);
	mutex_unlock(&fs->lock);
	if (!root_priv) {
		kprintf(KERN_ERR "ext2: cannot read root inode\n");
		ext2_kill_sb(fs);
		return -1;
	}

	vfs_inode_t *root_vi = ext2_vfs_inode(fs, root_priv);
	if (!root_vi) { ext2_kill_sb(fs); return -1; }

	vfs_dentry_t *root_dentry = vfs_dentry_create(NULL, "/", root_vi);
	if (!root_dentry) { ext2_release(root_vi); kfree(root_vi); ext2_kill_sb(fs); return -1; }

	uint64_t f = spin_lock_irq(&ext2_all_spin);
	fs->next = ext2_all;
	ext2_all = fs;
	spin_unlock_irq(&ext2_all_spin, f);
	if (!__atomic_exchange_n(&flushd_up, 1, __ATOMIC_ACQ_REL))
		proc_create("ext2_flush", ext2_flushd);

	mnt->priv    = fs;
	mnt->kill_sb = ext2_kill_sb;
	mnt->get_sb  = ext2_get_sb;
	mnt->sb_ops  = &ext2_sb_ops;
	mnt->busy    = ext2_busy;
	mnt->root    = root_dentry;
	fs->sdev     = mnt->sdev;
	ext2_mount_mode(mnt, fs);
	kprintf(KERN_DEBUG "ext2: mounted (ino root=%u)\n", EXT2_ROOT_INO);
	return 0;
}

void ext2_register(void)
{
	static vfs_fstype_t types[] = {
		{ .name = "ext2", .props = FS_ON_DISK, .fill = ext2_mount },
		{ .name = "ext3", .props = FS_ON_DISK, .fill = ext2_mount },   /* ext2 with a journal, which this replays */
		{ .name = "ext4", .props = FS_ON_DISK, .fill = ext2_mount },   /* ext4 is ext2-compatible */
	};
	for (size_t i = 0; i < sizeof types / sizeof types[0]; i++) vfs_register_fstype(&types[i]);
}
