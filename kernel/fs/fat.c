/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * FAT filesystem — FAT12 / FAT16 / FAT32 with long names (VFAT), read and write,
 * as Linux's fs/fat (msdos_fs + vfat) with its default mount options. The one
 * on-disk format Linux ships for every removable/EFI medium; Ranix mounts it so
 * USB sticks, SD cards and ESP partitions are usable.
 *
 * Layout: [reserved (incl. boot sector)] [FATs] [root dir (12/16 fixed; 32 in
 * the data area)] [data clusters]. A file/dir is a singly-linked chain of
 * clusters threaded through the FAT. Directory entries are 32 bytes; a VFAT long
 * name is a run of 0x0F-attribute entries (UTF-16, in reverse) preceding the 8.3
 * entry.
 *
 * Writes go straight to the device (no cache of our own), so fsync has only
 * the disk's cache to flush. One mutex per mount (fs->lock) serialises everything that
 * reads or changes the FAT, a directory or a file's chain.
 *
 * A file's identity is its 8.3 directory entry. All the vfs_inodes of one entry
 * share one fat_priv_t (the "node"): size, first cluster, times and the entry's
 * place live there, and every change is copied to all of its inodes.
 */
#include <kernel/vfs.h>
#include <kernel/hal.h>
#include <kernel/block.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/sync.h>
#include <kernel/time.h>
#include <kernel/errno.h>

#ifndef S_IFDIR
#define S_IFDIR 0040000
#define S_IFREG 0100000
#endif

#define FAT_HASH      256
#define FAT_NAME_MAX  (255 * 3 + 1)     /* UTF-8 of 255 UTF-16 units */
#define FAT_MAX_SLOTS 21                /* 20 long-name entries and the 8.3 one */
#define FAT_MAX_DIR   65536             /* entries in a directory, as Linux */
#define FAT_LFN_UNITS 255               /* longest long name, in UTF-16 units */
#define ATTR_RO_BIT   0x01
#define ATTR_LABEL    0x08
#define ATTR_DIR_BIT  0x10
#define ATTR_ARCH_BIT 0x20
#define FAT_EPOCH80   315532800LL       /* 1980-01-01, the earliest FAT time */

struct fat_priv;
struct fat_vnode;

typedef struct fat_fs {
	block_device_t *bdev;
	int       type;            /* 12, 16 or 32 */
	int       ro;
	uint32_t  bytes_per_sec;
	uint32_t  sec_per_clus;
	uint32_t  rsvd_sec;
	uint32_t  num_fats;
	uint32_t  fat_sz;          /* sectors per FAT */
	uint32_t  root_ent_cnt;    /* FAT12/16 */
	uint32_t  root_clus;       /* FAT32 */
	uint64_t  fat_lba;         /* first FAT sector */
	uint64_t  root_lba;        /* FAT12/16 fixed root-dir sector */
	uint64_t  data_lba;        /* first data sector (cluster 2) */
	uint32_t  total_clus;
	uint32_t  max_clus;        /* one past the last usable cluster number */
	/* the owner and mode of every file, as a Linux mount without options: the
	 * mounter's ids and umask */
	uid_t     uid;
	gid_t     gid;
	mode_t    fmask, dmask;
	/* FAT32 FSInfo: free count (0xFFFFFFFF unknown) and where to look next */
	uint32_t  fsinfo_sec;
	uint32_t  free_clus;
	uint32_t  next_free;
	int       info_dirty;
	/* the volume's dirty bit in the boot sector: set before the first write, taken
	 * away at the unmount unless it was there when the volume was found */
	int       vol_marked, vol_was_dirty;
	/* one cached sector of the first FAT */
	uint32_t  fc_idx;
	int       fc_ok;
	int       fc_dirty;        /* fc_buf is newer than the disk (fat_fc_flush) */
	uint8_t   fc_buf[512];
	mutex_t     lock;
	spinlock_t  vn_lock;       /* the node lists and each node's vnodes; taken under lock, never around it */
	struct fat_priv *hash[FAT_HASH];
	struct fat_priv *all;
	struct fat_priv *root;
	uint32_t  nnodes, reap_at;
} fat_fs_t;

typedef struct fat_priv {
	fat_fs_t *fs;
	struct fat_priv *hnext, *anext;
	struct fat_vnode *vnodes;  /* live vfs_inodes of this entry, under fs->vn_lock */
	uint64_t  ino;
	uint32_t  first_clus;
	uint32_t  size;
	uint64_t  de_lba;          /* where the 8.3 entry is; 0: none (root, or gone) */
	uint16_t  de_off;
	uint8_t   attr;
	uint8_t   cs;              /* creation time, 10 ms part */
	uint16_t  cdate, ctime;
	int64_t   mt, at;          /* modify time, access date (unix) */
	uint8_t   is_dir, dead, orphan;
	uint32_t  opens;
	uint32_t  nclus, last;     /* chain length and its last cluster; nclus ~0: not counted yet */
	/* where the last read or write left off, (cluster index << 32) | cluster: a
	 * file read in small pieces walks its chain once, not from the start on every
	 * read (a 4 MB log took minutes). Cleared when the chain shrinks. */
	uint64_t  hint;
	vfs_turn_t turn;           /* of what moves its end, on every vfs_inode too */
} fat_priv_t;

typedef fat_priv_t fat_node_t;

/* A vfs_inode of ours: the VFS frees it with kfree, so it comes first. */
typedef struct fat_vnode {
	vfs_inode_t       vi;
	struct fat_vnode *next;
} fat_vnode_t;

/* one directory entry as the walker sees it, with where its slots are */
typedef struct {
	uint8_t  de[32];
	uint64_t lba, llba[FAT_MAX_SLOTS - 1];
	uint16_t off, loff[FAT_MAX_SLOTS - 1];
	uint32_t idx;              /* slot number of the 8.3 entry in its directory */
	int      nlfn;             /* long-name slots in front of it (0: no valid long name) */
	char     sname[16];
	char     name[FAT_NAME_MAX];
} fat_ent_t;

typedef int (*fat_cb)(fat_ent_t *e, void *arg);

typedef struct { uint8_t s[FAT_MAX_SLOTS][32]; int n; } fat_slots_t;

static vfs_iops_t fat_iops;
static vfs_fops_t fat_file_fops;

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)(p[0] | (p[1]<<8) | (p[2]<<16) | ((uint32_t)p[3]<<24)); }
static void wr16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) { wr16(p, v); wr16(p + 2, v >> 16); }

/* ── sectors ─────────────────────────────────────────────── */
/* read one 512-byte sector */
static int fat_rd_sec(fat_fs_t *fs, uint64_t lba, uint8_t *buf)
{
	return block_read(fs->bdev, lba, buf, 1);   /* range check, the device lock, the counters */
}

static void fat_mark(fat_fs_t *fs, int dirty);
static int fat_put_secs(fat_fs_t *fs, uint64_t lba, const uint8_t *buf, uint32_t n)
{
	if (fs->ro) return -EROFS;
	if (!fs->vol_marked) { fs->vol_marked = 1; fat_mark(fs, 1); }
	int r = block_write(fs->bdev, lba, buf, n);
	return r == 0 ? 0 : r < 0 ? r : -EIO;
}

/* The FAT sector in fc_buf, if it changed, to every copy, as Linux keeps them in
 * step. A run of entries changes one sector many times and goes out once: when
 * another FAT sector is needed, before any other sector is written (so nothing
 * on the disk names a cluster whose entry is not there yet) and at the end of
 * each operation (fat_commit). */
static int fat_fc_flush(fat_fs_t *fs)
{
	if (!fs->fc_dirty) return 0;
	fs->fc_dirty = 0;
	for (uint32_t i = 0; i < fs->num_fats; i++) {
		int r = fat_put_secs(fs, fs->fat_lba + (uint64_t)i * fs->fat_sz + fs->fc_idx, fs->fc_buf, 1);
		if (r) { fs->fc_ok = 0; return r; }
	}
	return 0;
}

static int fat_wr_secs(fat_fs_t *fs, uint64_t lba, const uint8_t *buf, uint32_t n)
{
	int r = fat_fc_flush(fs);
	return r ? r : fat_put_secs(fs, lba, buf, n);
}

static int fat_wr_sec(fat_fs_t *fs, uint64_t lba, const uint8_t *buf) { return fat_wr_secs(fs, lba, buf, 1); }

static int64_t now_secs(void)
{
	int64_t s, ns;
	ranix_walltime(&s, &ns);
	return s;
}

/* ── time: FAT's local date and time, taken as UTC ──────────── */
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d)
{
	y -= m <= 2;
	int64_t era = (y >= 0 ? y : y - 399) / 400;
	unsigned yoe = (unsigned)(y - era * 400);
	unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
	unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return era * 146097 + doe - 719468;
}

static void civil_from_days(int64_t z, int64_t *y, unsigned *m, unsigned *d)
{
	z += 719468;
	int64_t era = (z >= 0 ? z : z - 146096) / 146097;
	unsigned doe = (unsigned)(z - era * 146097);
	unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	unsigned mp = (5 * doy + 2) / 153;
	*d = doy - (153 * mp + 2) / 5 + 1;
	*m = mp < 10 ? mp + 3 : mp - 9;
	*y = (int64_t)yoe + era * 400 + (*m <= 2);
}

static int64_t fat2unix(uint16_t date, uint16_t time)
{
	unsigned m = (date >> 5) & 15, d = date & 31;
	if (m < 1 || m > 12) m = 1;
	if (d < 1) d = 1;
	return days_from_civil(1980 + (date >> 9), m, d) * 86400 +
	       (int64_t)(time >> 11) * 3600 + (int64_t)((time >> 5) & 63) * 60 + (time & 31) * 2;
}

static void unix2fat(int64_t t, uint16_t *date, uint16_t *time)
{
	if (t < FAT_EPOCH80) t = FAT_EPOCH80;
	int64_t days = t / 86400, rem = t % 86400, y;
	unsigned m, d;
	civil_from_days(days, &y, &m, &d);
	if (y > 2107) { y = 2107; m = 12; d = 31; }
	*date = (uint16_t)(((y - 1980) << 9) | (m << 5) | d);
	*time = (uint16_t)((rem / 3600 << 11) | (rem % 3600 / 60 << 5) | (rem % 60 / 2));
}

/* ── the FAT ─────────────────────────────────────────────── */
static int fat_fc_load(fat_fs_t *fs, uint64_t idx)
{
	if (fs->fc_ok && fs->fc_idx == idx) return 0;
	int r = fat_fc_flush(fs);
	if (r) return r;
	fs->fc_ok = 0;
	if (idx >= fs->fat_sz || fat_rd_sec(fs, fs->fat_lba + idx, fs->fc_buf) != 0) return -EIO;
	fs->fc_idx = (uint32_t)idx;
	fs->fc_ok = 1;
	return 0;
}

/* next cluster in the chain, or >= EOC sentinel when the chain ends */
static uint32_t fat_next(fat_fs_t *fs, uint32_t clus)
{
	if (fs->type == 32) {
		uint64_t off = (uint64_t)clus * 4;
		if (fat_fc_load(fs, off / 512) != 0) return 0x0FFFFFFF;
		return rd32(fs->fc_buf + (off % 512)) & 0x0FFFFFFF;
	} else if (fs->type == 16) {
		uint64_t off = (uint64_t)clus * 2;
		if (fat_fc_load(fs, off / 512) != 0) return 0xFFFF;
		return rd16(fs->fc_buf + (off % 512));
	} else { /* FAT12: 1.5 bytes/entry, may straddle a sector boundary */
		uint64_t off = (uint64_t)clus + (clus / 2);
		if (fat_fc_load(fs, off / 512) != 0) return 0xFFF;
		uint8_t lo = fs->fc_buf[off % 512];
		if (fat_fc_load(fs, (off + 1) / 512) != 0) return 0xFFF;
		uint8_t hi = fs->fc_buf[(off + 1) % 512];
		uint16_t v = (uint16_t)(lo | (hi << 8));
		return (clus & 1) ? (v >> 4) : (v & 0x0FFF);
	}
}

static int fat_is_eoc(fat_fs_t *fs, uint32_t c)
{
	if (fs->type == 32) return c >= 0x0FFFFFF8;
	if (fs->type == 16) return c >= 0xFFF8;
	return c >= 0xFF8;
}

static int fat_c_ok(fat_fs_t *fs, uint32_t c) { return c >= 2 && c < fs->max_clus && !fat_is_eoc(fs, c); }

static uint64_t clus_to_lba(fat_fs_t *fs, uint32_t clus)
{
	return fs->data_lba + (uint64_t)(clus - 2) * fs->sec_per_clus;
}

static int fat_mod(fat_fs_t *fs, uint64_t off, uint8_t mask, uint8_t bits)
{
	int r = fat_fc_load(fs, off / 512);
	if (r) return r;
	uint8_t *p = &fs->fc_buf[off % 512];
	*p = (uint8_t)((*p & mask) | bits);
	fs->fc_dirty = 1;
	return 0;
}

/* set one FAT entry in every copy (FAT32 keeps the top 4 bits as they were) */
static int fat_put(fat_fs_t *fs, uint32_t clus, uint32_t val)
{
	if (fs->type == 12) {
		uint64_t off = (uint64_t)clus + clus / 2;
		int r;
		if (clus & 1) {
			r = fat_mod(fs, off, 0x0F, (uint8_t)((val & 0x0F) << 4));
			return r ? r : fat_mod(fs, off + 1, 0, (uint8_t)(val >> 4));
		}
		r = fat_mod(fs, off, 0, (uint8_t)val);
		return r ? r : fat_mod(fs, off + 1, 0xF0, (uint8_t)((val >> 8) & 0x0F));
	}
	uint64_t off = (uint64_t)clus * (fs->type == 32 ? 4 : 2);
	int r = fat_fc_load(fs, off / 512);
	if (r) return r;
	uint8_t *p = fs->fc_buf + off % 512;
	if (fs->type == 32) wr32(p, (rd32(p) & 0xF0000000u) | (val & 0x0FFFFFFF));
	else wr16(p, val);
	fs->fc_dirty = 1;
	return 0;
}

static uint32_t fat_eoc_val(fat_fs_t *fs) { return fs->type == 32 ? 0x0FFFFFFF : fs->type == 16 ? 0xFFFF : 0xFFF; }

/* a free cluster at or after the hint, wrapping; 0 when the disk is full */
static uint32_t fat_find_free(fat_fs_t *fs)
{
	uint32_t n = fs->max_clus - 2, start = fs->next_free;
	if (start < 2 || start >= fs->max_clus) start = 2;
	for (uint32_t i = 0; i < n; i++) {
		uint32_t c = start + i;
		if (c >= fs->max_clus) c -= n;
		if (fat_next(fs, c) == 0) return c;
	}
	return 0;
}

/* take a free cluster, end the chain there, and link prev (if any) to it */
static int fat_alloc(fat_fs_t *fs, uint32_t prev, uint32_t *out)
{
	if (fs->ro) return -EROFS;
	uint32_t c = fat_find_free(fs);
	if (!c) return -ENOSPC;
	int r = fat_put(fs, c, fat_eoc_val(fs));
	if (r) return r;
	if (prev && (r = fat_put(fs, prev, c)) != 0) { fat_put(fs, c, 0); return r; }
	fs->next_free = c + 1 < fs->max_clus ? c + 1 : 2;
	if (fs->free_clus != 0xFFFFFFFFu && fs->free_clus) fs->free_clus--;
	fs->info_dirty = 1;
	*out = c;
	return 0;
}

static void fat_free_chain(fat_fs_t *fs, uint32_t clus)
{
	uint32_t guard = fs->max_clus;
	while (fat_c_ok(fs, clus) && guard--) {
		uint32_t nx = fat_next(fs, clus);
		if (fat_put(fs, clus, 0) != 0) break;
		if (fs->free_clus != 0xFFFFFFFFu) fs->free_clus++;
		clus = nx;
	}
	fs->info_dirty = 1;
}

#define FAT_IO_SECS 128u   /* at most this many sectors in one command: 64 KB */

/* How many sectors from sector sec of clus on lie one after another on the disk,
 * at most max: the chain's next clusters count while each follows the last. */
static uint32_t fat_run(fat_fs_t *fs, uint32_t clus, uint32_t sec, uint32_t max)
{
	uint32_t n = fs->sec_per_clus - sec;
	while (n < max && fat_c_ok(fs, clus + 1) && fat_next(fs, clus) == clus + 1) { clus++; n += fs->sec_per_clus; }
	return n < max ? n : max;
}

/* The cluster holding byte *in of clus, once *in has moved past its end; *last
 * is the one before it, the chain's last when there is none. */
static uint32_t fat_step(fat_fs_t *fs, uint32_t clus, uint64_t *in, uint32_t *last)
{
	uint32_t cb = fs->sec_per_clus * 512;
	for (; *in >= cb && fat_c_ok(fs, clus); *in -= cb) { *last = clus; clus = fat_next(fs, clus); }
	return clus;
}

static int fat_zero_clus(fat_fs_t *fs, uint32_t clus)
{
	uint8_t z[512];
	memset(z, 0, sizeof z);
	for (uint32_t s = 0; s < fs->sec_per_clus; s++) {
		int r = fat_wr_sec(fs, clus_to_lba(fs, clus) + s, z);
		if (r) return r;
	}
	return 0;
}

/* FSInfo: the free count and next-free hint, written when they changed. Unknown
 * counts go out as 0xFFFFFFFF, which every reader takes as "count it yourself". */
static void fat_commit(fat_fs_t *fs)
{
	uint8_t s[512];
	fat_fc_flush(fs);
	if (!fs->info_dirty || !fs->fsinfo_sec || fs->ro) { fs->info_dirty = 0; return; }
	fs->info_dirty = 0;
	if (fat_rd_sec(fs, fs->fsinfo_sec, s) != 0) return;
	if (rd32(s) != 0x41615252 || rd32(s + 484) != 0x61417272) return;
	wr32(s + 488, fs->free_clus);
	wr32(s + 492, fs->next_free);
	fat_wr_sec(fs, fs->fsinfo_sec, s);
}

/* ── nodes ───────────────────────────────────────────────── */
static uint32_t node_hash(uint64_t lba, uint16_t off) { return (uint32_t)((lba * 16 + off / 32) % FAT_HASH); }

static uint32_t de_first(fat_fs_t *fs, const uint8_t *de)
{
	return (fs->type == 32 ? ((uint32_t)rd16(de + 20) << 16) : 0) | rd16(de + 26);
}

static mode_t fat_perm(fat_fs_t *fs, const fat_node_t *n)
{
	mode_t m = 0777 & ~(n->is_dir ? fs->dmask : fs->fmask);
	if ((n->attr & ATTR_RO_BIT) && !n->is_dir) m &= ~0222;
	return m;
}

/* copy the node's state into every vfs_inode of it */
static void fat_fill_all(fat_node_t *n)
{
	fat_fs_t *fs = n->fs;
	uint64_t f = spin_lock_irq(&fs->vn_lock);
	for (fat_vnode_t *v = n->vnodes; v; v = v->next) {
		vfs_inode_t *vi = &v->vi;
		vi->mode  = (n->is_dir ? S_IFDIR : S_IFREG) | fat_perm(fs, n);
		vi->uid   = fs->uid;
		vi->gid   = fs->gid;
		vi->size  = n->is_dir ? 0 : n->size;
		vi->nlink = n->dead ? 0 : n->is_dir ? 2 : 1;
		vi->mtime = n->mt;  vi->atime = n->at;
		vi->ctime = n->cdate ? fat2unix(n->cdate, n->ctime) : 0;
		vi->mtime_nsec = vi->atime_nsec = vi->ctime_nsec = 0;
	}
	spin_unlock_irq(&fs->vn_lock, f);
}

static fat_node_t *fat_node_find(fat_fs_t *fs, uint64_t lba, uint16_t off)
{
	uint64_t f = spin_lock_irq(&fs->vn_lock);
	fat_node_t *n = fs->hash[node_hash(lba, off)];
	while (n && !(n->de_lba == lba && n->de_off == off)) n = n->hnext;
	spin_unlock_irq(&fs->vn_lock, f);
	return n;
}

static void hash_del_locked(fat_fs_t *fs, fat_node_t *n)
{
	if (!n->de_lba) return;
	for (fat_node_t **pp = &fs->hash[node_hash(n->de_lba, n->de_off)]; *pp; pp = &(*pp)->hnext)
		if (*pp == n) { *pp = n->hnext; break; }
}

static void hash_add_locked(fat_fs_t *fs, fat_node_t *n)
{
	if (!n->de_lba) return;
	uint32_t h = node_hash(n->de_lba, n->de_off);
	n->hnext = fs->hash[h];
	fs->hash[h] = n;
}

/* Free nodes no vfs_inode points at. fs->lock held: nothing else holds a node. */
static void fat_reap(fat_fs_t *fs)
{
	fat_node_t *dead = NULL;
	uint64_t f = spin_lock_irq(&fs->vn_lock);
	fat_node_t **pp = &fs->all;
	while (*pp) {
		fat_node_t *n = *pp;
		if (!n->vnodes && n != fs->root) {
			*pp = n->anext;
			hash_del_locked(fs, n);
			n->anext = dead; dead = n;
			fs->nnodes--;
		} else pp = &n->anext;
	}
	spin_unlock_irq(&fs->vn_lock, f);
	while (dead) { fat_node_t *n = dead; dead = n->anext; kfree(n); }
	fs->reap_at = fs->nnodes * 2 > 64 ? fs->nnodes * 2 : 64;
}

/* The node of the entry at (lba, off), made from de when no inode of it is live.
 * fs->lock held. */
static fat_node_t *fat_node_for(fat_fs_t *fs, uint64_t lba, uint16_t off, const uint8_t *de)
{
	fat_node_t *n = fat_node_find(fs, lba, off);
	if (n) return n;
	if (fs->nnodes >= fs->reap_at) fat_reap(fs);
	n = kmalloc(sizeof(*n));
	if (!n) return NULL;
	n->fs = fs;
	n->de_lba = lba; n->de_off = off;
	n->ino = lba * 16 + off / 32;
	n->attr = de[11];
	n->is_dir = (de[11] & ATTR_DIR_BIT) != 0;
	n->first_clus = de_first(fs, de);
	n->size = n->is_dir ? 0 : rd32(de + 28);
	n->cs = de[13]; n->ctime = rd16(de + 14); n->cdate = rd16(de + 16);
	n->at = fat2unix(rd16(de + 18), 0);
	n->mt = fat2unix(rd16(de + 24), rd16(de + 22));
	n->nclus = ~0u;
	uint64_t f = spin_lock_irq(&fs->vn_lock);
	hash_add_locked(fs, n);
	n->anext = fs->all; fs->all = n;
	fs->nnodes++;
	spin_unlock_irq(&fs->vn_lock, f);
	return n;
}

static vfs_inode_t *fat_vnode(fat_node_t *n)
{
	fat_vnode_t *vn = kmalloc(sizeof(*vn));
	if (!vn) return NULL;
	vfs_inode_t *vi = &vn->vi;
	vi->ino      = n->ino;
	vi->refcount = 1;
	vi->priv     = n;
	vi->priv_static = 1;          /* the node is shared: fat_release lets go of it, not kfree */
	vi->iops     = &fat_iops;
	vi->fops     = n->is_dir ? NULL : &fat_file_fops;
	vi->turn     = n->is_dir ? NULL : &n->turn;
	uint64_t f = spin_lock_irq(&n->fs->vn_lock);
	vn->next = n->vnodes; n->vnodes = vn;
	spin_unlock_irq(&n->fs->vn_lock, f);
	fat_fill_all(n);
	return vi;
}

/* iops->release: the VFS is freeing this copy; the node goes at the next reap */
static void fat_release(vfs_inode_t *vi)
{
	fat_node_t *n = vi->priv;
	uint64_t f = spin_lock_irq(&n->fs->vn_lock);
	for (fat_vnode_t **pp = &n->vnodes; *pp; pp = &(*pp)->next)
		if (&(*pp)->vi == vi) { *pp = (*pp)->next; break; }
	spin_unlock_irq(&n->fs->vn_lock, f);
}

/* the 32 bytes of n's entry, except the name and the NT case byte */
static void fat_node_to_de(const fat_node_t *n, uint8_t *de)
{
	uint16_t d, t;
	de[11] = n->attr;
	de[13] = n->cs;
	wr16(de + 14, n->ctime); wr16(de + 16, n->cdate);
	unix2fat(n->at, &d, &t); wr16(de + 18, d);
	wr16(de + 20, n->fs->type == 32 ? n->first_clus >> 16 : 0);
	unix2fat(n->mt, &d, &t); wr16(de + 22, t); wr16(de + 24, d);
	wr16(de + 26, n->first_clus & 0xFFFF);
	wr32(de + 28, n->is_dir ? 0 : n->size);
}

/* write the node's fields to its directory entry; a node without one has none */
static int fat_node_sync(fat_node_t *n)
{
	uint8_t sec[512];
	fat_fs_t *fs = n->fs;
	fat_fill_all(n);
	if (!n->de_lba) return 0;
	int r = fat_rd_sec(fs, n->de_lba, sec) ? -EIO : 0;
	if (r) return r;
	fat_node_to_de(n, sec + n->de_off);
	return fat_wr_sec(fs, n->de_lba, sec);
}

/* a directory's own times change when it gains or loses a name */
static void fat_touch(fat_node_t *n)
{
	n->mt = now_secs();
	fat_node_sync(n);
}

/* ── names ───────────────────────────────────────────────── */
/* Decode an 8.3 entry name into out, as stored (the NT case bits give lowercase
 * base / extension). Non-ASCII bytes of the OEM codepage show as '_'. */
static void fat_sname(const uint8_t *de, char *out)
{
	int n = 0;
	uint8_t lc = de[12];
	for (int i = 0; i < 8 && de[i] != ' '; i++) {
		uint8_t c = de[i];
		if (i == 0 && c == 0x05) c = 0xE5;
		if (c >= 0x80) c = '_';
		else if ((lc & 0x08) && c >= 'A' && c <= 'Z') c += 32;
		out[n++] = (char)c;
	}
	if (de[8] != ' ') {
		out[n++] = '.';
		for (int i = 8; i < 11 && de[i] != ' '; i++) {
			uint8_t c = de[i];
			if (c >= 0x80) c = '_';
			else if ((lc & 0x10) && c >= 'A' && c <= 'Z') c += 32;
			out[n++] = (char)c;
		}
	}
	out[n] = '\0';
}

static uint8_t fat_sum(const uint8_t *name)
{
	uint8_t s = 0;
	for (int i = 0; i < 11; i++) s = (uint8_t)(((s & 1) << 7) + (s >> 1) + name[i]);
	return s;
}

/* UTF-16 to UTF-8 into o of cap bytes (the NUL included); a lone surrogate
 * shows as '?'. -ENAMETOOLONG, o untouched past cap, when it does not fit. */
static int fat_16_to_8(const uint16_t *u, int n, char *o, int cap)
{
	int k = 0;
	for (int i = 0; i < n; i++) {
		uint32_t c = u[i];
		if (c >= 0xD800 && c < 0xDC00 && i + 1 < n && u[i + 1] >= 0xDC00 && u[i + 1] < 0xE000) {
			c = 0x10000 + ((c - 0xD800) << 10) + (u[i + 1] - 0xDC00);
			i++;
		} else if (c >= 0xD800 && c < 0xE000) c = '?';
		int need = c < 0x80 ? 1 : c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
		if (k + need >= cap) return -ENAMETOOLONG;
		if (c < 0x80) o[k++] = (char)c;
		else if (c < 0x800) { o[k++] = (char)(0xC0 | c >> 6); o[k++] = (char)(0x80 | (c & 63)); }
		else if (c < 0x10000) { o[k++] = (char)(0xE0 | c >> 12); o[k++] = (char)(0x80 | (c >> 6 & 63)); o[k++] = (char)(0x80 | (c & 63)); }
		else { o[k++] = (char)(0xF0 | c >> 18); o[k++] = (char)(0x80 | (c >> 12 & 63));
		       o[k++] = (char)(0x80 | (c >> 6 & 63)); o[k++] = (char)(0x80 | (c & 63)); }
	}
	o[k] = '\0';
	return k;
}

/* UTF-8 to UTF-16, at most max units; -EINVAL for bad UTF-8, ENAMETOOLONG when too long */
static int fat_8_to_16(const char *s, int len, uint16_t *u, int max)
{
	int k = 0;
	for (int i = 0; i < len; ) {
		uint32_t c = (uint8_t)s[i];
		int more = c < 0x80 ? 0 : (c & 0xE0) == 0xC0 ? 1 : (c & 0xF0) == 0xE0 ? 2 : (c & 0xF8) == 0xF0 ? 3 : -1;
		if (more < 0) return -EINVAL;
		if (more > 0) {
			c &= 0x3F >> more;
			for (int j = 1; j <= more; j++) {
				if (i + j >= len || (s[i + j] & 0xC0) != 0x80) return -EINVAL;
				c = c << 6 | (s[i + j] & 63);
			}
			if ((more == 1 && c < 0x80) || (more == 2 && c < 0x800) || (more == 3 && c < 0x10000) ||
			    c > 0x10FFFF || (c >= 0xD800 && c < 0xE000)) return -EINVAL;
		}
		i += more + 1;
		if (k + (c >= 0x10000 ? 2 : 1) > max) return -ENAMETOOLONG;
		if (c >= 0x10000) { c -= 0x10000; u[k++] = (uint16_t)(0xD800 + (c >> 10)); u[k++] = (uint16_t)(0xDC00 + (c & 0x3FF)); }
		else u[k++] = (uint16_t)c;
	}
	return k;
}

/* names compare without regard to ASCII case, as Linux vfat */
static int fat_eqi(const char *a, const char *b)
{
	for (;; a++, b++) {
		char x = *a, y = *b;
		if (x >= 'A' && x <= 'Z') x += 32;
		if (y >= 'A' && y <= 'Z') y += 32;
		if (x != y) return 0;
		if (!x) return 1;
	}
}

/* the name as the walker and Linux's vfat_striptail_len see it: trailing dots go */
static int fat_clean(const char *name, char *out)
{
	size_t l = strlen(name);
	while (l && name[l - 1] == '.') l--;
	if (l >= FAT_NAME_MAX) return -ENAMETOOLONG;
	memcpy(out, name, l);
	out[l] = '\0';
	return (int)l;
}

/* ── directories ─────────────────────────────────────────── */
/* A directory holds at most FAT_MAX_DIR entries, as Linux. A walk that gets
 * further is going round a loop in the chain on the disk: it ends with -EIO. */
static int fat_dir_full(uint32_t idx) { return idx >= FAT_MAX_DIR; }

static int fat_is_fixed(fat_fs_t *fs, const fat_node_t *dir) { return dir == fs->root && fs->type != 32; }

/* Walk a directory's entries. For each real entry fill *e and call cb(e, arg);
 * stop when cb returns non-zero. Returns 1 if cb stopped it, 0 at the end, <0 on
 * an I/O error. */
static int fat_walk(fat_fs_t *fs, fat_node_t *dir, fat_ent_t *e, fat_cb cb, void *arg)
{
	uint8_t sec[512];
	uint16_t u[20 * 13];
	int nl = 0, want = 0;
	uint8_t ck = 0;
	uint32_t idx = 0, clus = dir->first_clus, fdone = 0;
	uint32_t fixed_secs = (fs->root_ent_cnt * 32 + 511) / 512;
	int fixed = fat_is_fixed(fs, dir);

	for (;;) {
		uint32_t secs_this;
		uint64_t base_lba;
		if (fixed) {
			if (fdone >= fixed_secs) break;
			base_lba = fs->root_lba + fdone;
			secs_this = 1;
		} else {
			if (!fat_c_ok(fs, clus)) break;
			base_lba = clus_to_lba(fs, clus);
			secs_this = fs->sec_per_clus;
		}
		for (uint32_t s = 0; s < secs_this; s++) {
			if (fat_rd_sec(fs, base_lba + s, sec) != 0) return -EIO;
			for (int off = 0; off < 512; off += 32, idx++) {
				const uint8_t *de = sec + off;
				if (fat_dir_full(idx)) return -EIO;
				if (de[0] == 0x00) return 0;                 /* end of directory */
				if (de[0] == 0xE5) { nl = want = 0; continue; }
				if ((de[11] & 0x3F) == 0x0F) {               /* long-name slot */
					int ord = de[0] & 0x1F;
					if (de[0] & 0x40) { nl = 0; want = (ord >= 1 && ord <= 20) ? ord : 0; ck = de[13]; }
					if (!want || ord != want || de[13] != ck || nl >= FAT_MAX_SLOTS - 1) { want = nl = 0; continue; }
					static const uint8_t pos[13] = { 1,3,5,7,9, 14,16,18,20,22,24, 28,30 };
					for (int i = 0; i < 13; i++) u[(ord - 1) * 13 + i] = rd16(de + pos[i]);
					e->llba[nl] = base_lba + s; e->loff[nl] = (uint16_t)off;
					nl++; want--;
					continue;
				}
				if (de[11] & ATTR_LABEL) { nl = want = 0; continue; }
				memcpy(e->de, de, 32);
				e->lba = base_lba + s; e->off = (uint16_t)off; e->idx = idx;
				fat_sname(de, e->sname);
				e->nlfn = (nl > 0 && want == 0 && ck == fat_sum(de)) ? nl : 0;
				/* the long name is the disk's: one longer than 255 units, as
				 * no FAT writer makes, or one that does not fit is not used,
				 * and the entry goes by its 8.3 name (its slots stay its own) */
				int len = 0;
				while (len < nl * 13 && u[len] != 0 && u[len] != 0xFFFF) len++;
				if (!e->nlfn || len > FAT_LFN_UNITS || fat_16_to_8(u, len, e->name, sizeof e->name) < 0)
					memcpy(e->name, e->sname, strlen(e->sname) + 1);
				nl = want = 0;
				if (cb(e, arg)) return 1;
			}
		}
		if (fixed) fdone++;
		else clus = fat_next(fs, clus);
	}
	return 0;
}

static int find_cb(fat_ent_t *e, void *arg)
{
	const char *want = arg;
	return fat_eqi(e->name, want) || (e->nlfn && fat_eqi(e->sname, want));
}

/* the entry called name in dir (case-insensitive) into *e; 0 or -ENOENT */
static int fat_find(fat_fs_t *fs, fat_node_t *dir, const char *name, fat_ent_t *e)
{
	char *cl = kmalloc(FAT_NAME_MAX);
	if (!cl) return -ENOMEM;
	int l = fat_clean(name, cl);
	int r = l <= 0 ? -ENOENT : fat_walk(fs, dir, e, find_cb, cl);
	kfree(cl);
	return r < 0 ? r : r == 1 ? 0 : -ENOENT;
}

static int notdot_cb(fat_ent_t *e, void *arg)
{
	(void)arg;
	return strcmp(e->name, ".") != 0 && strcmp(e->name, "..") != 0;
}

/* 1 when the directory holds nothing but "." and ".." */
static int fat_dir_empty(fat_fs_t *fs, fat_node_t *dir, fat_ent_t *scratch)
{
	return fat_walk(fs, dir, scratch, notdot_cb, NULL) == 0;
}

struct sfn_ctx { const uint8_t *sfn; };

static int sfn_cb(fat_ent_t *e, void *arg)
{
	return memcmp(e->de, ((struct sfn_ctx *)arg)->sfn, 11) == 0;
}

static int fat_sfn_exists(fat_fs_t *fs, fat_node_t *dir, fat_ent_t *scr, const uint8_t *sfn)
{
	struct sfn_ctx c = { sfn };
	return fat_walk(fs, dir, scr, sfn_cb, &c) != 0;
}

/* a character of an 8.3 name: upper-cased, bad ones become '_' (and make the
 * name "lossy": it needs a ~N alias); spaces and dots are dropped, lossy too */
static int sfn_ch(uint16_t c, int *lossy, uint8_t *o)
{
	if (c == ' ' || c == '.') { *lossy = 1; return 0; }
	if (c >= 0x80) { *lossy = 1; *o = '_'; return 1; }
	if (c >= 'a' && c <= 'z') c -= 32;
	else if (c < 0x20 || strchr("+,;=[]\"*:<>?|\\/", c)) { *lossy = 1; c = '_'; }
	*o = (uint8_t)c;
	return 1;
}

/* Linux vfat_create_shortname, shortname=mixed: the 8.3 form of a long name.
 * Returns 1 when that form alone holds the name (no lowercase, nothing lost), 0
 * when long-name entries must go with it, <0 on an error. */
static int fat_gen_sfn(fat_fs_t *fs, fat_node_t *dir, fat_ent_t *scr, const uint16_t *u, int ulen, uint8_t sfn[11])
{
	uint8_t base[8], ext[3], o;
	int bl = 0, el = 0, lossy = 0, lower = 0, sz = ulen, es = -1;

	for (int i = ulen - 1; i >= 0; i--) if (u[i] == '.') { es = i; break; }
	if (es >= 0) {                     /* a name of nothing but dots before it is all base */
		int j = 0;
		while (j < es && (u[j] == ' ' || u[j] == '.')) j++;
		if (j != es) { sz = es; es++; } else es = -1;
	}
	for (int i = 0; i < ulen; i++) if (u[i] >= 'a' && u[i] <= 'z') lower = 1;
	for (int i = 0; i < sz; i++) {
		if (!sfn_ch(u[i], &lossy, &o)) continue;
		if (bl >= 8) { lossy = 1; break; }
		base[bl++] = o;
	}
	for (int i = es; es >= 0 && i < ulen; i++) {
		if (!sfn_ch(u[i], &lossy, &o)) continue;
		if (el >= 3) { lossy = 1; break; }
		ext[el++] = o;
	}
	if (bl == 0) return -EINVAL;
	if (base[0] == 0xE5) base[0] = 0x05;

	memset(sfn, ' ', 11);
	if (!lossy) {
		memcpy(sfn, base, (size_t)bl);
		memcpy(sfn + 8, ext, (size_t)el);
		if (fat_sfn_exists(fs, dir, scr, sfn)) return -EEXIST;
		if (!lower) return 1;
		return 0;
	}
	for (uint32_t t = 1; t < 1000000; t++) {   /* BASE~N: the base shrinks as the number grows */
		char dg[8];
		int nd = 0, tl;
		for (uint32_t v = t; v; v /= 10) dg[nd++] = (char)('0' + v % 10);
		tl = nd + 1;
		int b = bl < 8 - tl ? bl : 8 - tl;
		memset(sfn, ' ', 11);
		memcpy(sfn, base, (size_t)b);
		sfn[b] = '~';
		for (int i = 0; i < nd; i++) sfn[b + 1 + i] = (uint8_t)dg[nd - 1 - i];
		memcpy(sfn + 8, ext, (size_t)el);
		if (!fat_sfn_exists(fs, dir, scr, sfn)) return 0;
	}
	return -EEXIST;
}

/* the entries for a new name: long-name slots (when needed), then the 8.3 one,
 * whose other fields come from tmpl */
static int fat_build_slots(fat_fs_t *fs, fat_node_t *dir, fat_ent_t *scr, const char *name,
                           const uint8_t *tmpl, fat_slots_t *sl)
{
	uint16_t u[260];
	uint8_t sfn[11];
	char *cl = kmalloc(FAT_NAME_MAX);
	if (!cl) return -ENOMEM;
	int l = fat_clean(name, cl);
	int ulen = l < 0 ? l : l == 0 ? -EINVAL : fat_8_to_16(cl, l, u, FAT_LFN_UNITS);
	if (ulen > 0 && cl[l - 1] == ' ') ulen = -EINVAL;
	for (int i = 0; i < ulen; i++)
		if (u[i] < 0x20 || (u[i] < 0x80 && strchr("\"*:<>?|\\/", u[i]))) { ulen = -EINVAL; break; }
	kfree(cl);
	if (ulen < 0) return ulen;
	int sh = fat_gen_sfn(fs, dir, scr, u, ulen, sfn);
	if (sh < 0) return sh;

	int nl = sh ? 0 : (ulen + 12) / 13;
	memset(sl, 0, sizeof(*sl));
	uint8_t *d = sl->s[nl];
	memcpy(d, tmpl, 32);
	memcpy(d, sfn, 11);
	d[12] = 0;
	for (int k = nl; k >= 1; k--) {
		uint8_t *s = sl->s[nl - k];
		static const uint8_t pos[13] = { 1,3,5,7,9, 14,16,18,20,22,24, 28,30 };
		s[0] = (uint8_t)(k | (k == nl ? 0x40 : 0));
		s[11] = 0x0F;
		s[13] = fat_sum(sfn);
		for (int j = 0; j < 13; j++) {
			int p = (k - 1) * 13 + j;
			wr16(s + pos[j], p < ulen ? u[p] : p == ulen ? 0 : 0xFFFF);
		}
	}
	sl->n = nl + 1;
	return 0;
}

static int fat_put_slot(fat_fs_t *fs, uint64_t lba, uint16_t off, const uint8_t *de)
{
	uint8_t sec[512];
	if (fat_rd_sec(fs, lba, sec) != 0) return -EIO;
	memcpy(sec + off, de, 32);
	return fat_wr_sec(fs, lba, sec);
}

static int fat_set_b0(fat_fs_t *fs, uint64_t lba, uint16_t off, uint8_t v)
{
	uint8_t sec[512];
	if (fat_rd_sec(fs, lba, sec) != 0) return -EIO;
	sec[off] = v;
	return fat_wr_sec(fs, lba, sec);
}

/* mark every slot of an entry deleted (0xE5), as Linux does */
static int fat_kill_slots(fat_fs_t *fs, const fat_ent_t *e)
{
	int r = 0;
	for (int i = 0; i < e->nlfn && !r; i++) r = fat_set_b0(fs, e->llba[i], e->loff[i], 0xE5);
	return r ? r : fat_set_b0(fs, e->lba, e->off, 0xE5);
}

/* undo fat_kill_slots: the first bytes were the only thing it changed */
static void fat_unkill(fat_fs_t *fs, const fat_ent_t *e)
{
	for (int i = 0; i < e->nlfn; i++)
		fat_set_b0(fs, e->llba[i], e->loff[i], (uint8_t)((e->nlfn - i) | (i == 0 ? 0x40 : 0)));
	fat_set_b0(fs, e->lba, e->off, e->de[0]);
}

/* Find (growing the directory if need be) need consecutive free slots. */
static int fat_reserve(fat_fs_t *fs, fat_node_t *dir, int need, uint64_t *plba, uint16_t *poff)
{
	uint8_t sec[512];
	int run = 0, eod = 0, fixed = fat_is_fixed(fs, dir);
	uint32_t clus = dir->first_clus, last = 0, idx = 0, fdone = 0;
	uint32_t fixed_secs = (fs->root_ent_cnt * 32 + 511) / 512;

	for (;;) {
		uint64_t base;
		uint32_t secs;
		if (fixed) {
			if (fdone >= fixed_secs) break;
			base = fs->root_lba + fdone; secs = 1;
		} else {
			if (!fat_c_ok(fs, clus)) break;
			base = clus_to_lba(fs, clus); secs = fs->sec_per_clus; last = clus;
		}
		for (uint32_t s = 0; s < secs; s++) {
			if (fat_rd_sec(fs, base + s, sec) != 0) return -EIO;
			for (int off = 0; off < 512; off += 32, idx++) {
				if (fat_dir_full(idx)) return -EIO;
				if (sec[off] == 0x00) eod = 1;
				if (eod || sec[off] == 0xE5) {
					plba[run] = base + s; poff[run] = (uint16_t)off;
					if (++run == need) return 0;
				} else run = 0;
			}
		}
		if (fixed) fdone++; else clus = fat_next(fs, clus);
	}
	if (fixed || !last) return -ENOSPC;            /* the fixed root does not grow */
	while (run < need) {
		uint32_t c;
		if (idx + (uint32_t)(need - run) > FAT_MAX_DIR) return -ENOSPC;
		int r = fat_alloc(fs, last, &c);
		if (!r) r = fat_zero_clus(fs, c);
		if (r) return r;
		last = c;
		for (uint32_t k = 0; k < fs->sec_per_clus * 16 && run < need; k++, idx++) {
			plba[run] = clus_to_lba(fs, c) + k / 16; poff[run] = (uint16_t)(k % 16 * 32);
			run++;
		}
	}
	return 0;
}

/* Add a name to dir: the new entry's other fields come from tmpl. Its place goes
 * to *olba / *ooff. fs->lock held. */
static int fat_add_entry(fat_fs_t *fs, fat_node_t *dir, fat_ent_t *scr, const char *name,
                         const uint8_t *tmpl, uint64_t *olba, uint16_t *ooff)
{
	fat_slots_t *sl = kmalloc(sizeof(*sl));
	if (!sl) return -ENOMEM;
	uint64_t plba[FAT_MAX_SLOTS];
	uint16_t poff[FAT_MAX_SLOTS];
	int r = fat_build_slots(fs, dir, scr, name, tmpl, sl);
	if (!r) r = fat_reserve(fs, dir, sl->n, plba, poff);
	for (int i = 0; !r && i < sl->n; i++) r = fat_put_slot(fs, plba[i], poff[i], sl->s[i]);
	if (!r) { *olba = plba[sl->n - 1]; *ooff = poff[sl->n - 1]; }
	kfree(sl);
	return r;
}

/* a fresh entry's fields: times now, a first cluster, no size */
static void fat_new_de(fat_fs_t *fs, uint8_t *de, uint8_t attr, uint32_t first)
{
	uint16_t d, t;
	int64_t now = now_secs();
	memset(de, 0, 32);
	de[11] = attr;
	de[13] = (uint8_t)((now & 1) * 100);
	unix2fat(now, &d, &t);
	wr16(de + 14, t); wr16(de + 16, d); wr16(de + 18, d); wr16(de + 22, t); wr16(de + 24, d);
	wr16(de + 20, fs->type == 32 ? first >> 16 : 0);
	wr16(de + 26, first & 0xFFFF);
}

/* ── lookup ──────────────────────────────────────────────── */
/* ".." of a directory: the node of its parent, from the ".." entry's cluster */
static fat_node_t *fat_parent_node(fat_fs_t *fs, fat_node_t *dir)
{
	if (dir == fs->root) return dir;
	uint8_t sec[512];
	uint32_t c = 0;
	if (fat_c_ok(fs, dir->first_clus) && fat_rd_sec(fs, clus_to_lba(fs, dir->first_clus), sec) == 0)
		c = de_first(fs, sec + 32);
	if (c == 0 || (fs->type == 32 && c == fs->root_clus)) return fs->root;
	uint64_t f = spin_lock_irq(&fs->vn_lock);
	fat_node_t *n = fs->all;
	while (n && !(n->is_dir && n->first_clus == c && !n->dead && n != fs->root)) n = n->anext;
	spin_unlock_irq(&fs->vn_lock, f);
	if (n) return n;
	/* no live inode of it: a node with no entry of its own (its times and size stay in core) */
	n = kmalloc(sizeof(*n));
	if (!n) return NULL;
	n->fs = fs; n->ino = (1ULL << 40) | c; n->attr = ATTR_DIR_BIT; n->is_dir = 1;
	n->first_clus = c; n->nclus = ~0u;
	f = spin_lock_irq(&fs->vn_lock);
	n->anext = fs->all; fs->all = n; fs->nnodes++;
	spin_unlock_irq(&fs->vn_lock, f);
	return n;
}

static vfs_inode_t *fat_lookup(vfs_inode_t *dirv, const char *name)
{
	fat_node_t *dir = dirv->priv;
	fat_fs_t *fs = dir->fs;
	vfs_inode_t *vi = NULL;
	if (!dir->is_dir) return NULL;
	fat_ent_t *e = kmalloc(sizeof(*e));
	if (!e) return NULL;
	mutex_lock(&fs->lock);
	if (!strcmp(name, ".")) vi = fat_vnode(dir);
	else if (!strcmp(name, "..")) { fat_node_t *p = fat_parent_node(fs, dir); vi = p ? fat_vnode(p) : NULL; }
	else if (!dir->dead && fat_find(fs, dir, name, e) == 0) {
		fat_node_t *n = fat_node_for(fs, e->lba, e->off, e->de);
		vi = n ? fat_vnode(n) : NULL;
	}
	mutex_unlock(&fs->lock);
	kfree(e);
	return vi;
}

/* ── readdir ─────────────────────────────────────────────── */
/* The cursor is a slot number, not a count: names removed while a caller walks
 * the directory (rm -r) do not shift the ones after them. */
static int readdir_cb(fat_ent_t *e, void *arg)
{
	return e->idx >= *(uint32_t *)arg;
}

static int fat_readdir(vfs_inode_t *dirv, uint32_t idx, vfs_dirent_t *out)
{
	fat_node_t *dir = dirv->priv;
	fat_fs_t *fs = dir->fs;
	if (!dir->is_dir) return -1;
	/* removed: its clusters may be another file's now. ENOENT, not the end,
	 * as Linux's IS_DEADDIR (getdents02); ext2_readdir does the same */
	if (dir->dead) return -ENOENT;
	fat_ent_t *e = kmalloc(sizeof(*e));
	if (!e) return -1;
	mutex_lock(&fs->lock);
	int r = fat_walk(fs, dir, e, readdir_cb, &idx);
	if (r == 1) {
		uint32_t first = de_first(fs, e->de);
		out->ino      = first ? first : e->lba * 16 + e->off / 32;
		out->mode     = (e->de[11] & ATTR_DIR_BIT) ? (S_IFDIR | (0777 & ~fs->dmask)) : (S_IFREG | (0777 & ~fs->fmask));
		out->next_off = e->idx + 1;
		size_t l = strlen(e->name); if (l > 255) l = 255;
		memcpy(out->name, e->name, l); out->name[l] = '\0';
	}
	mutex_unlock(&fs->lock);
	kfree(e);
	return r == 1 ? 0 : r < 0 ? r : -1;   /* -1 is the end; a corrupt directory says so */
}

/* ── file data ───────────────────────────────────────────── */
/* The cluster holding byte pos of the file, from the hint when it is at or before
 * it. 0 when the chain ends first. */
static uint32_t fat_clus_at(fat_priv_t *pv, uint64_t pos)
{
	fat_fs_t *fs = pv->fs;
	uint64_t want = pos / (fs->sec_per_clus * 512);
	uint64_t h = pv->hint;
	uint64_t idx = 0;
	uint32_t clus = pv->first_clus;
	if (h && (h >> 32) <= want) { idx = h >> 32; clus = (uint32_t)h; }
	while (idx < want) {
		if (!fat_c_ok(fs, clus)) return 0;
		clus = fat_next(fs, clus);
		idx++;
	}
	return fat_c_ok(fs, clus) ? clus : 0;
}

/* clus holds byte pos: the next read or write near it starts there */
static void fat_hint(fat_priv_t *pv, uint64_t pos, uint32_t clus)
{
	uint64_t idx = pos / (pv->fs->sec_per_clus * 512);
	if (fat_c_ok(pv->fs, clus) && idx <= 0xFFFFFFFFu) pv->hint = (idx << 32) | clus;
}

/* I/O ended at byte end, in clus: the next starts there. At the chain's end there
 * is no clus yet, and the hint is its last cluster: an append kept none and
 * walked the chain from the start for every piece it wrote. */
static void fat_hint_end(fat_priv_t *pv, uint64_t end, uint32_t clus, uint32_t last)
{
	if (fat_c_ok(pv->fs, clus)) fat_hint(pv, end, clus);
	else fat_hint(pv, end - 1, last);
}

/* Count the chain and find its last cluster, once; kept up to date after. */
static void fat_chain_info(fat_node_t *n)
{
	fat_fs_t *fs = n->fs;
	if (n->nclus != ~0u) return;
	uint32_t c = n->first_clus, cnt = 0, last = 0;
	while (fat_c_ok(fs, c) && cnt <= fs->max_clus) { last = c; cnt++; c = fat_next(fs, c); }
	n->nclus = cnt; n->last = last;
}

/* Make the chain reach byte end (zero is no cluster). Returns how far it got: end
 * unless the disk filled up first. fs->lock held. */
static uint64_t fat_cover(fat_node_t *n, uint64_t end)
{
	fat_fs_t *fs = n->fs;
	uint64_t cb = (uint64_t)fs->sec_per_clus * 512, want = (end + cb - 1) / cb;
	fat_chain_info(n);
	while (n->nclus < want) {
		uint32_t c;
		if (fat_alloc(fs, n->last, &c) != 0) break;
		if (!n->first_clus) n->first_clus = c;
		n->last = c; n->nclus++;
	}
	return (uint64_t)n->nclus * cb < end ? (uint64_t)n->nclus * cb : end;
}

/* Bytes [pos, pos+len) of the chain, which must cover them: from the kernel's src,
 * or zeros when src is NULL. Whole sectors go out a run at a time. Returns bytes
 * done, or an error if none. */
static ssize_t fat_data_wr(fat_node_t *n, uint64_t pos, const uint8_t *src, size_t len)
{
	fat_fs_t *fs = n->fs;
	size_t done = 0;
	uint8_t sec[512];
	int err = 0;
	uint32_t clus = fat_clus_at(n, pos), most = FAT_IO_SECS;
	uint64_t in_clus = pos % (fs->sec_per_clus * 512);
	uint8_t *zeros = NULL;
	if (!src && len >= 1024) {
		uint64_t want = len / 512;
		if (want < most) most = (uint32_t)want;
		zeros = kmalloc_buf(most * 512);
		if (!zeros) return -ENOMEM;
		memset(zeros, 0, most * 512);
	}

	while (done < len && fat_c_ok(fs, clus)) {
		uint32_t s = (uint32_t)(in_clus / 512), soff = in_clus % 512, k = 512 - soff;
		uint64_t lba = clus_to_lba(fs, clus) + s, whole = (len - done) / 512;
		if (!soff && whole && (src || zeros)) {
			uint32_t secs = fat_run(fs, clus, s, whole < most ? (uint32_t)whole : most);
			err = fat_wr_secs(fs, lba, src ? src + done : zeros, secs);
			k = secs * 512;
		} else {
			if (k > len - done) k = (uint32_t)(len - done);
			if (k < 512 && fat_rd_sec(fs, lba, sec) != 0) { err = -EIO; break; }   /* a partial sector keeps the rest */
			if (src) memcpy(sec + soff, src + done, k);
			else memset(sec + soff, 0, k);
			err = fat_wr_sec(fs, lba, sec);
		}
		if (err) break;
		done += k; in_clus += k;
		uint32_t last = clus;
		clus = fat_step(fs, clus, &in_clus, &last);
		fat_hint_end(n, pos + done, clus, last);
	}
	kfree(zeros);
	return done ? (ssize_t)done : err;
}

/* fs->lock held */
static ssize_t fat_write_locked(fat_node_t *n, uint64_t pos, const void *buf, size_t len)
{
	if (n->dead && !n->orphan) return -ENOENT;
	if (pos >= 0xFFFFFFFFu) return -EFBIG;
	if (pos + len > 0xFFFFFFFFu) len = (size_t)(0xFFFFFFFFu - pos);
	uint64_t end = fat_cover(n, pos + len);
	if (end <= pos) { fat_commit(n->fs); return -ENOSPC; }
	if (end < pos + len) len = (size_t)(end - pos);
	if (pos > n->size) {                                /* the gap reads as zeros */
		ssize_t z = fat_data_wr(n, n->size, NULL, (size_t)(pos - n->size));
		if (z < 0) { fat_commit(n->fs); return z; }
	}
	ssize_t w = fat_data_wr(n, pos, buf, len);
	if (w > 0) {
		if (pos + (uint64_t)w > n->size) n->size = (uint32_t)(pos + (uint64_t)w);
		n->mt = now_secs();
	}
	int r = fat_node_sync(n);
	fat_commit(n->fs);
	return w != 0 ? w : r;
}

static ssize_t fat_write(vfs_file_t *f, const void *buf, size_t len)
{
	fat_node_t *n = f->inode->priv;
	fat_fs_t *fs = n->fs;
	if (fs->ro) return -EROFS;
	if (!len) return 0;
	/* The caller's bytes are copied in before fs->lock is taken: a buffer that
	 * is itself a mapping of a file on this mount faults through fat_read,
	 * which takes the same lock (LTP writev03 hung here). */
	size_t chunk = len < 65536 ? len : 65536, done = 0;
	uint8_t *kb = kmalloc_buf(chunk);
	if (!kb) return -ENOMEM;
	ssize_t r = 0;
	while (done < len) {
		size_t k = len - done < chunk ? len - done : chunk;
		if (fop_copy_from(kb, (const uint8_t *)buf + done, k) != 0) { r = -EFAULT; break; }
		mutex_lock(&fs->lock);
		r = fat_write_locked(n, (uint64_t)f->pos, kb, k);
		mutex_unlock(&fs->lock);
		if (r <= 0) break;
		f->pos += (off_t)r;
		done += (size_t)r;
		if ((size_t)r < k) break;
	}
	kfree(kb);
	return done ? (ssize_t)done : r;
}

/* Up to len bytes at pos into the kernel buffer dst. fs->lock held. */
static size_t fat_read_locked(fat_node_t *pv, uint64_t pos, uint8_t *dst, size_t len)
{
	fat_fs_t *fs = pv->fs;
	if (pos >= pv->size) return 0;
	if (pos + len > pv->size) len = (size_t)(pv->size - pos);

	size_t   done = 0;
	uint8_t  sec[512];
	uint32_t clus = fat_clus_at(pv, pos);    /* the cluster holding pos */
	uint64_t in_clus = pos % (fs->sec_per_clus * 512);
	while (done < len && fat_c_ok(fs, clus)) {
		uint32_t s = (uint32_t)(in_clus / 512), soff = in_clus % 512, k = 512 - soff;
		uint64_t lba = clus_to_lba(fs, clus) + s, whole = (len - done) / 512;
		if (!soff && whole) {              /* whole sectors, a run at a time */
			uint32_t secs = fat_run(fs, clus, s, whole < FAT_IO_SECS ? (uint32_t)whole : FAT_IO_SECS);
			if (block_read(fs->bdev, lba, dst + done, secs) != 0) break;
			k = secs * 512;
		} else {
			if (k > len - done) k = (uint32_t)(len - done);
			if (fat_rd_sec(fs, lba, sec) != 0) break;
			memcpy(dst + done, sec + soff, k);
		}
		done += k; in_clus += k;
		uint32_t last = clus;
		clus = fat_step(fs, clus, &in_clus, &last);
		fat_hint_end(pv, pos + done, clus, last);
	}
	return done;
}

/* The bytes go to the caller after fs->lock is dropped: a destination that is a
 * mapping of a file on this mount faults back into this driver (as fat_write). */
static ssize_t fat_read(vfs_file_t *f, void *buf, size_t len)
{
	fat_node_t *pv = f->inode->priv;
	fat_fs_t   *fs = pv->fs;
	if (!len) return 0;
	size_t chunk = len < 65536 ? len : 65536, done = 0;
	uint8_t *kb = kmalloc_buf(chunk);
	if (!kb) return -ENOMEM;
	while (done < len) {
		size_t k = len - done < chunk ? len - done : chunk;
		mutex_lock(&fs->lock);
		size_t got = fat_read_locked(pv, (uint64_t)f->pos, kb, k);
		mutex_unlock(&fs->lock);
		if (!got) break;
		if (fop_copy_to((uint8_t *)buf + done, kb, got) != 0) break;
		f->pos += (off_t)got;
		done += got;
		if (got < k) break;
	}
	kfree(kb);
	return (ssize_t)done;
}

/* Cut the chain to what newsize needs (the clusters beyond go free) and set the
 * size. fs->lock held. */
static void fat_shrink(fat_node_t *n, uint32_t newsize)
{
	fat_fs_t *fs = n->fs;
	uint64_t cb = (uint64_t)fs->sec_per_clus * 512;
	uint32_t keep = (uint32_t)(((uint64_t)newsize + cb - 1) / cb);
	fat_chain_info(n);
	if (keep < n->nclus) {
		uint32_t rest;
		if (keep == 0) { rest = n->first_clus; n->first_clus = 0; n->last = 0; }
		else {
			uint32_t c = n->first_clus;
			for (uint32_t i = 1; i < keep; i++) c = fat_next(fs, c);
			rest = fat_next(fs, c);
			fat_put(fs, c, fat_eoc_val(fs));
			n->last = c;
		}
		fat_free_chain(fs, rest);
		n->nclus = keep;
	}
	n->hint = 0;
	n->size = newsize;
}

/* fs->lock held */
static int fat_truncate_locked(fat_node_t *n, off_t len)
{
	if (n->is_dir) return -EISDIR;
	if (n->dead && !n->orphan) return -ENOENT;
	if (len < 0) return -EINVAL;
	if ((uint64_t)len > 0xFFFFFFFFu) return -EFBIG;
	uint32_t old = n->size;
	if ((uint64_t)len > old) {
		uint64_t end = fat_cover(n, (uint64_t)len);
		if (end < (uint64_t)len) { fat_shrink(n, old); fat_commit(n->fs); return -ENOSPC; }
		ssize_t z = fat_data_wr(n, old, NULL, (size_t)len - old);
		if (z < 0) { fat_shrink(n, old); fat_commit(n->fs); return (int)z; }
		n->size = (uint32_t)len;
	} else fat_shrink(n, (uint32_t)len);
	n->mt = now_secs();
	int r = fat_node_sync(n);
	fat_commit(n->fs);
	return r;
}

static int fat_truncate(vfs_inode_t *vi, off_t len)
{
	fat_node_t *n = vi->priv;
	fat_fs_t *fs = n->fs;
	if (fs->ro) return -EROFS;
	mutex_lock(&fs->lock);
	int r = fat_truncate_locked(n, len);
	mutex_unlock(&fs->lock);
	return r;
}

/* fallocate: FAT has no holes, so allocating is making the chain (and the size)
 * reach off+len, with the new clusters zeroed; a full disk is ENOSPC and the file
 * is cut back to what it was (fat_truncate_locked does both). KEEP_SIZE is
 * EOPNOTSUPP: the clusters would sit past the size, a chain longer than the size
 * needs, which fsck.fat reports as extra clusters and cuts off. */
static int fat_fallocate(vfs_inode_t *vi, int mode, uint64_t off, uint64_t len)
{
	fat_node_t *n = vi->priv;
	fat_fs_t *fs = n->fs;
	if (mode) return -EOPNOTSUPP;
	if (fs->ro) return -EROFS;
	if (off > 0xFFFFFFFFu || len > 0xFFFFFFFFu - off) return -EFBIG;
	mutex_lock(&fs->lock);
	int r = off + len > n->size ? fat_truncate_locked(n, (off_t)(off + len)) : 0;
	mutex_unlock(&fs->lock);
	return r;
}

static int fat_open(vfs_inode_t *vi, vfs_file_t *f, int flags)
{
	fat_node_t *n = vi->priv;
	fat_fs_t *fs = n->fs;
	(void)f; (void)flags;
	mutex_lock(&fs->lock);
	if (n->dead && !n->orphan) { mutex_unlock(&fs->lock); return -ENOENT; }
	n->opens++;
	mutex_unlock(&fs->lock);
	return 0;
}

/* the last close of a file unlinked while open releases its clusters */
static int fat_close(vfs_file_t *f)
{
	fat_node_t *n = f->inode->priv;
	fat_fs_t *fs = n->fs;
	mutex_lock(&fs->lock);
	if (n->opens && --n->opens == 0 && n->orphan) {
		fat_free_chain(fs, n->first_clus);
		n->orphan = 0; n->first_clus = 0; n->size = 0; n->nclus = 0; n->hint = 0;
		fat_fill_all(n);
		fat_commit(fs);
	}
	mutex_unlock(&fs->lock);
	return 0;
}

/* ── namespace ───────────────────────────────────────────── */
/* An entry goes: its slots, its node's place, its clusters (or the last close
 * frees them, when the file is open). fs->lock held. */
static int fat_rm_entry(fat_fs_t *fs, const fat_ent_t *e)
{
	int r = fat_kill_slots(fs, e);
	if (r) return r;
	fat_node_t *n = fat_node_find(fs, e->lba, e->off);
	uint32_t first = n ? n->first_clus : de_first(fs, e->de);
	if (n) {
		uint64_t f = spin_lock_irq(&fs->vn_lock);
		hash_del_locked(fs, n);
		n->de_lba = 0;
		spin_unlock_irq(&fs->vn_lock, f);
		n->dead = 1;
		if (n->opens) { n->orphan = 1; first = 0; }
		else { n->first_clus = 0; n->size = 0; n->nclus = 0; n->hint = 0; }
		fat_fill_all(n);
	}
	if (first) fat_free_chain(fs, first);
	return 0;
}

static fat_node_t *fat_dir_node(vfs_inode_t *dirv, int *err)
{
	fat_node_t *dir = dirv->priv;
	*err = 0;
	if (!dir->is_dir) *err = -ENOTDIR;
	else if (dir->fs->ro) *err = -EROFS;
	else if (dir->dead) *err = -ENOENT;
	return dir;
}

static int fat_create(vfs_inode_t *dirv, const char *name, mode_t mode)
{
	int r;
	fat_node_t *dir = fat_dir_node(dirv, &r);
	fat_fs_t *fs = dir->fs;
	(void)mode;                         /* FAT keeps no mode: the mount's masks decide */
	if (r) return r;
	fat_ent_t *e = kmalloc(sizeof(*e));
	if (!e) return -ENOMEM;
	mutex_lock(&fs->lock);
	r = fat_find(fs, dir, name, e);
	if (r == 0) r = -EEXIST;
	else if (r == -ENOENT) {
		uint8_t de[32];
		uint64_t lba; uint16_t off;
		fat_new_de(fs, de, ATTR_ARCH_BIT, 0);
		r = fat_add_entry(fs, dir, e, name, de, &lba, &off);
		if (!r) fat_touch(dir);
	}
	fat_commit(fs);
	mutex_unlock(&fs->lock);
	kfree(e);
	return r;
}

static int fat_mkdir(vfs_inode_t *dirv, const char *name, mode_t mode)
{
	int r;
	fat_node_t *dir = dirv->priv;
	fat_fs_t *fs = dir->fs;
	(void)mode;
	fat_dir_node(dirv, &r);
	if (r) return r;
	fat_ent_t *e = kmalloc(sizeof(*e));
	if (!e) return -ENOMEM;
	mutex_lock(&fs->lock);
	r = fat_find(fs, dir, name, e);
	if (r == 0) r = -EEXIST;
	else if (r == -ENOENT) {
		uint32_t c;
		uint8_t de[32], sec[512];
		uint64_t lba; uint16_t off;
		r = fat_alloc(fs, 0, &c);
		if (!r) r = fat_zero_clus(fs, c);
		if (!r) {                       /* "." and "..": the parent's cluster is 0 for the root */
			memset(sec, 0, sizeof sec);
			fat_new_de(fs, sec, ATTR_DIR_BIT, c);
			memcpy(sec + 32, sec, 32);
			wr16(sec + 32 + 20, dir == fs->root || fs->type != 32 ? 0 : dir->first_clus >> 16);
			wr16(sec + 32 + 26, dir == fs->root ? 0 : dir->first_clus & 0xFFFF);
			memset(sec, ' ', 11); sec[0] = '.';
			memset(sec + 32, ' ', 11); sec[32] = '.'; sec[33] = '.';
			r = fat_wr_sec(fs, clus_to_lba(fs, c), sec);
		}
		if (!r) {
			fat_new_de(fs, de, ATTR_DIR_BIT, c);
			r = fat_add_entry(fs, dir, e, name, de, &lba, &off);
			if (r) fat_free_chain(fs, c);
			else fat_touch(dir);
		} else if (c) fat_free_chain(fs, c);
	}
	fat_commit(fs);
	mutex_unlock(&fs->lock);
	kfree(e);
	return r;
}

static int fat_remove(vfs_inode_t *dirv, const char *name, int want_dir)
{
	int r;
	fat_node_t *dir = fat_dir_node(dirv, &r);
	fat_fs_t *fs = dir->fs;
	if (r) return r;
	fat_ent_t *e = kmalloc(2 * sizeof(*e));
	if (!e) return -ENOMEM;
	mutex_lock(&fs->lock);
	r = fat_find(fs, dir, name, e);
	int isdir = r == 0 && (e->de[11] & ATTR_DIR_BIT);
	if (r == 0 && want_dir >= 0 && want_dir != isdir) r = isdir ? -EISDIR : -ENOTDIR;
	if (r == 0 && isdir) {
		fat_node_t *tn = fat_node_for(fs, e->lba, e->off, e->de);
		if (!tn) r = -ENOMEM;
		else if (!fat_dir_empty(fs, tn, e + 1)) r = -ENOTEMPTY;
	}
	if (r == 0) r = fat_rm_entry(fs, e);
	if (r == 0) fat_touch(dir);
	fat_commit(fs);
	mutex_unlock(&fs->lock);
	kfree(e);
	return r;
}

static int fat_unlink(vfs_inode_t *dirv, const char *name) { return fat_remove(dirv, name, -1); }

/* a moved directory's ".." names its new parent (0 for the root) */
static int fat_set_dotdot(fat_fs_t *fs, uint32_t dclus, fat_node_t *parent)
{
	uint8_t sec[512];
	uint32_t pc = parent == fs->root ? 0 : parent->first_clus;
	if (!fat_c_ok(fs, dclus) || fat_rd_sec(fs, clus_to_lba(fs, dclus), sec) != 0) return -EIO;
	wr16(sec + 32 + 20, fs->type == 32 ? pc >> 16 : 0);
	wr16(sec + 32 + 26, pc & 0xFFFF);
	return fat_wr_sec(fs, clus_to_lba(fs, dclus), sec);
}

/* what rename may do to its target, as Linux: kinds must match, a directory
 * target must be empty. */
static int fat_rename_check(fat_fs_t *fs, const fat_ent_t *o, const fat_ent_t *t, fat_ent_t *scr)
{
	int od = (o->de[11] & ATTR_DIR_BIT) != 0, td = (t->de[11] & ATTR_DIR_BIT) != 0;
	if (od && !td) return -ENOTDIR;
	if (!od && td) return -EISDIR;
	if (td) {
		fat_node_t *tn = fat_node_for(fs, t->lba, t->off, t->de);
		if (!tn) return -ENOMEM;
		if (!fat_dir_empty(fs, tn, scr)) return -ENOTEMPTY;
	}
	return 0;
}

/* fs->lock held; e[0], e[1], e[2]: the old entry, the target, scratch */
static int fat_rename_locked(fat_fs_t *fs, fat_node_t *od, const char *oname, fat_node_t *nd,
                             const char *nname, fat_ent_t *e)
{
	int r = fat_find(fs, od, oname, &e[0]);
	if (r) return r;
	int has_t = fat_find(fs, nd, nname, &e[1]) == 0;
	int same = has_t && e[1].lba == e[0].lba && e[1].off == e[0].off;
	if (has_t && !same && (r = fat_rename_check(fs, &e[0], &e[1], &e[2])) != 0) return r;

	fat_node_t *n = fat_node_find(fs, e[0].lba, e[0].off);
	uint8_t de[32];
	if (n) { memcpy(de, e[0].de, 32); fat_node_to_de(n, de); }
	else memcpy(de, e[0].de, 32);
	uint32_t first = de_first(fs, de);
	int isdir = (de[11] & ATTR_DIR_BIT) != 0;

	if (has_t && !same && (r = fat_rm_entry(fs, &e[1])) != 0) return r;
	if (same && (r = fat_kill_slots(fs, &e[0])) != 0) return r;
	uint64_t lba; uint16_t off;
	r = fat_add_entry(fs, nd, &e[2], nname, de, &lba, &off);
	if (r) {
		if (same) fat_unkill(fs, &e[0]);   /* the old name comes back */
		return r;
	}
	if (!same && (r = fat_kill_slots(fs, &e[0])) != 0) return r;
	if (n) {
		uint64_t f = spin_lock_irq(&fs->vn_lock);
		hash_del_locked(fs, n);
		n->de_lba = lba; n->de_off = off;
		hash_add_locked(fs, n);
		spin_unlock_irq(&fs->vn_lock, f);
	}
	if (isdir && od != nd) r = fat_set_dotdot(fs, first, nd);
	fat_touch(od);
	if (nd != od) fat_touch(nd);
	return r;
}

static int fat_rename(vfs_inode_t *odv, const char *oname, vfs_inode_t *ndv, const char *nname)
{
	int r;
	fat_node_t *od = fat_dir_node(odv, &r);
	if (r) return r;
	fat_node_t *nd = fat_dir_node(ndv, &r);
	if (r) return r;
	fat_fs_t *fs = od->fs;
	fat_ent_t *e = kmalloc(3 * sizeof(*e));
	if (!e) return -ENOMEM;
	mutex_lock(&fs->lock);
	r = fat_rename_locked(fs, od, oname, nd, nname, e);
	fat_commit(fs);
	mutex_unlock(&fs->lock);
	kfree(e);
	return r;
}

/* NOREPLACE is the VFS's to check; an exchange is not something FAT can do */
static int fat_rename2(vfs_inode_t *odv, const char *oname, vfs_inode_t *ndv, const char *nname, unsigned flags)
{
	if (flags & ~(unsigned)VFS_RENAME_NOREPLACE) return -EINVAL;
	return fat_rename(odv, oname, ndv, nname);
}

/* ── attributes ──────────────────────────────────────────── */
/* Linux fat_sanitize_mode: a chmod FAT cannot keep changes nothing. What it can
 * keep: all the r and x bits the mask allows, and for a file the write bits all
 * on or all off (the read-only attribute). Returns the mode to store, or -1. */
static int fat_sanitize(fat_fs_t *fs, const fat_node_t *n, mode_t mode)
{
	mode_t mask = n->is_dir ? fs->dmask : fs->fmask;
	mode_t perm = mode & ~mask & 0777;
	mode_t cur = fat_perm(fs, n);
	if ((perm & 0555) != (cur & 0555)) return -1;
	if (n->is_dir) { if ((perm & 0222) != (0222 & ~mask)) return -1; }
	else if ((perm & 0222) && (perm & 0222) != (0222 & ~mask)) return -1;
	return (int)perm;
}

static int fat_setattr(vfs_inode_t *vi, const vfs_iattr_t *a)
{
	fat_node_t *n = vi->priv;
	fat_fs_t *fs = n->fs;
	if (a->valid & (ATTR_XATTR_SET | ATTR_XATTR_REMOVE)) return -EOPNOTSUPP;
	/* ids cannot change; setuid, setgid and sticky have nowhere to live: EPERM, as Linux */
	if (((a->valid & ATTR_UID) && a->uid != fs->uid) || ((a->valid & ATTR_GID) && a->gid != fs->gid) ||
	    ((a->valid & ATTR_MODE) && (a->mode & ~(mode_t)0777)))
		return -EPERM;
	if (fs->ro) return -EROFS;
	mutex_lock(&fs->lock);
	if ((a->valid & ATTR_MODE) && !n->is_dir) {
		int m = fat_sanitize(fs, n, a->mode);
		if (m >= 0) n->attr = (m & 0222) ? (uint8_t)(n->attr & ~ATTR_RO_BIT) : (uint8_t)(n->attr | ATTR_RO_BIT);
	}
	if (a->valid & ATTR_ATIME) {                      /* the date only; FAT has nothing before 1980 */
		int64_t t = a->atime - (a->atime % 86400 + 86400) % 86400;
		n->at = t < FAT_EPOCH80 ? FAT_EPOCH80 : t;
	}
	if (a->valid & ATTR_MTIME) n->mt = a->mtime < FAT_EPOCH80 ? FAT_EPOCH80 : (a->mtime & ~1LL);   /* two seconds */
	int r = n->dead ? 0 : fat_node_sync(n);
	mutex_unlock(&fs->lock);
	return r;
}

static uint32_t fat_chain_len(fat_fs_t *fs, uint32_t c)
{
	uint32_t cnt = 0;
	while (fat_c_ok(fs, c) && cnt <= fs->max_clus) { cnt++; c = fat_next(fs, c); }
	return cnt;
}

static int subdir_cb(fat_ent_t *e, void *arg)
{
	if ((e->de[11] & ATTR_DIR_BIT) && notdot_cb(e, NULL)) (*(uint32_t *)arg)++;
	return 0;
}

static int fat_stat(vfs_inode_t *vi, vfs_stat_t *out)
{
	fat_node_t *n = vi->priv;
	fat_fs_t *fs = n->fs;
	uint64_t cb = (uint64_t)fs->sec_per_clus * 512;
	mutex_lock(&fs->lock);
	out->ino = vi->ino; out->mode = vi->mode; out->uid = vi->uid; out->gid = vi->gid;
	out->atime = vi->atime; out->mtime = vi->mtime; out->ctime = vi->ctime;
	out->nlink = n->dead ? 0 : 1;
	/* removed, still open: 0 links, as Linux (clear_nlink); the VFS shows a
	 * bare 0 as 1, so it is told */
	if (n->dead && !n->is_dir) out->unlinked = 1;
	if (n->is_dir) {
		uint32_t subs = 0;
		fat_ent_t *e = kmalloc(sizeof(*e));
		if (e && !n->dead) fat_walk(fs, n, e, subdir_cb, &subs);
		kfree(e);
		out->nlink = n->dead ? 0 : subs + 2;
		out->size = fat_is_fixed(fs, n) ? (uint64_t)fs->root_ent_cnt * 32 : fat_chain_len(fs, n->first_clus) * cb;
		out->blocks = out->size / 512;
	} else {
		out->size = n->size;
		out->blocks = (n->size + cb - 1) / cb * fs->sec_per_clus;
	}
	out->blocks_known = 1;
	out->blksize = (uint32_t)cb;   /* Linux fat/exfat getattr: the cluster */
	mutex_unlock(&fs->lock);
	return 0;
}

static int fat_statfs(vfs_inode_t *vi, vfs_statfs_t *out)
{
	fat_fs_t *fs = ((fat_node_t *)vi->priv)->fs;
	mutex_lock(&fs->lock);
	if (fs->free_clus == 0xFFFFFFFFu) {         /* unknown: count it, once */
		uint32_t cnt = 0;
		for (uint32_t c = 2; c < fs->max_clus; c++) if (fat_next(fs, c) == 0) cnt++;
		fs->free_clus = cnt;   /* on the disk with the next change: asking writes nothing */
	}
	out->bsize  = fs->sec_per_clus * 512;
	out->blocks = fs->total_clus;
	out->bfree  = out->bavail = fs->free_clus;
	out->files  = out->ffree = 0;
	/* Linux fat_statfs: FAT_LFN_LEN * NLS_MAX_CHARSET_SIZE, the most bytes a
	 * 255-unit long name can take in any charset; the name limit itself is
	 * still 255 UTF-16 units (ENAMETOOLONG) */
	out->namelen = 255 * 6;
	mutex_unlock(&fs->lock);
	return 0;
}

static int fat_fsync(vfs_inode_t *in, int how)
{
	fat_priv_t *n = in->priv;
	return n && how < VFS_SYNC_OUT ? block_flush(n->fs->bdev) : 0;
}

static vfs_iops_t fat_iops = {
	.fsync    = fat_fsync,
	.lookup   = fat_lookup,
	.spellings = 1,
	.readdir  = fat_readdir,
	.create   = fat_create,
	.mkdir    = fat_mkdir,
	.unlink   = fat_unlink,
	.remove   = fat_remove,
	.rename   = fat_rename,
	.rename2  = fat_rename2,
	.truncate = fat_truncate,
	.setattr  = fat_setattr,
	.stat     = fat_stat,
	.statfs   = fat_statfs,
	.release  = fat_release,
	/* symlink, link and mknod stay unset: EPERM, as Linux's vfat */
};
/* FIBMAP and swap: the device sector holding byte pos of the file, 0 past its
 * chain. As Linux's fat_bmap. */
static uint64_t fat_bmap(vfs_file_t *f, uint64_t pos, void **bdev)
{
	fat_node_t *pv = f->inode->priv;
	fat_fs_t *fs = pv->fs;
	uint32_t cb = fs->sec_per_clus * 512;
	mutex_lock(&fs->lock);
	uint32_t clus = pos < pv->size ? fat_clus_at(pv, pos) : 0;
	if (clus) fat_hint(pv, pos, clus);   /* asked block after block, not a walk from the start each time */
	mutex_unlock(&fs->lock);
	*bdev = fs->bdev;
	return clus ? clus_to_lba(fs, clus) + (pos % cb) / 512 : 0;
}

/* FS_IOC_FIEMAP, as Linux's fat_fiemap: the file's cluster chain as runs of
 * clusters that follow each other on the disk, in bytes on the filesystem's
 * device, FIEMAP_EXTENT_LAST on the final one. Swap files on vfat need it (LTP
 * swapon/swapoff's vfat runs were EOPNOTSUPP). */
static int fat_extents(vfs_file_t *f, uint64_t start, uint64_t len, vfs_extent_t *out, uint32_t max)
{
	fat_node_t *pv = f->inode->priv;
	fat_fs_t *fs = pv->fs;
	uint64_t cb = (uint64_t)fs->sec_per_clus * 512;
	uint64_t end = len > ~0ULL - start ? ~0ULL : start + len;
	uint64_t nclus = (pv->size + cb - 1) / cb;
	vfs_extent_t cur = {0};
	int have = 0, total = 0, more = 0;
	mutex_lock(&fs->lock);
	uint32_t c = pv->first_clus;
	for (uint64_t i = 0; i < nclus && fat_c_ok(fs, c); i++, c = fat_next(fs, c)) {
		uint64_t lo = i * cb, ph = clus_to_lba(fs, c) * 512;
		if (lo + cb <= start) continue;
		if (lo >= end) { more = 1; break; }
		if (have && cur.logical + cur.length == lo && cur.physical + cur.length == ph) {
			cur.length += cb;
			continue;
		}
		if (have) { if ((uint32_t)total < max) out[total] = cur; total++; }
		cur.logical = lo; cur.physical = ph; cur.length = cb; cur.flags = 0;
		have = 1;
	}
	mutex_unlock(&fs->lock);
	if (have) {
		if (!more) cur.flags |= 0x1;   /* FIEMAP_EXTENT_LAST */
		if ((uint32_t)total < max) out[total] = cur;
		total++;
	}
	return total;
}

static vfs_fops_t fat_file_fops = { .read = fat_read, .write = fat_write, .open = fat_open, .close = fat_close, .fallocate = fat_fallocate,
                                    .bmap = fat_bmap, .extents = fat_extents };

/* ── mount ───────────────────────────────────────────────── */
static uint32_t fat_state_at(const fat_fs_t *fs) { return fs->type == 32 ? 65 : 37; }

static void fat_mark(fat_fs_t *fs, int dirty)
{
	uint8_t s[512];
	if (fs->ro || fat_rd_sec(fs, 0, s) != 0) return;
	s[fat_state_at(fs)] = (uint8_t)((s[fat_state_at(fs)] & ~1) | (dirty ? 1 : 0));
	if (block_write(fs->bdev, 0, s, 1)) kprintf(KERN_WARN "fat: %s: its dirty bit cannot be written\n", fs->bdev->name);
}

/* FAT32's FSInfo: the free count and hint, when its signatures are right and the
 * numbers possible; else unknown */
static void fat_load_info(fat_fs_t *fs, uint32_t sec)
{
	uint8_t s[512];
	fs->free_clus = 0xFFFFFFFFu;
	fs->next_free = 2;
	if (!sec || sec >= fs->rsvd_sec || fat_rd_sec(fs, sec, s) != 0) return;
	if (rd32(s) != 0x41615252 || rd32(s + 484) != 0x61417272) return;
	fs->fsinfo_sec = sec;
	if (rd32(s + 488) <= fs->total_clus) fs->free_clus = rd32(s + 488);
	if (rd32(s + 492) >= 2 && rd32(s + 492) < fs->max_clus) fs->next_free = rd32(s + 492);
}

static void fat_kill_sb(void *priv)
{
	fat_fs_t *fs = priv;
	mutex_lock(&fs->lock);
	fat_commit(fs);
	if (fs->vol_marked && !fs->vol_was_dirty) fat_mark(fs, 0);
	mutex_unlock(&fs->lock);
}

static int fat_geometry_ok(const fat_fs_t *fs, uint8_t spc, uint32_t tot_sec, uint32_t fat_sz16)
{
	if (!spc || (spc & (spc - 1))) return 0;
	if (!fs->rsvd_sec || !fs->num_fats || !fs->fat_sz) return 0;
	if ((fs->root_ent_cnt * 32) % fs->bytes_per_sec) return 0;
	if (fat_sz16 && !fs->root_ent_cnt) return 0;   /* FAT12/16 have a fixed root */
	if (fs->data_lba >= tot_sec) return 0;
	return (tot_sec - fs->data_lba) / spc != 0;
}

int fat_mount(vfs_mount_t *mnt, void *data)
{
	block_device_t *bdev = data;
	if (!bdev) return -1;
	uint8_t bpb[512];
	if (block_read(bdev, 0, bpb, 1) != 0) return -1;

	uint32_t bps = rd16(bpb + 11);
	if (bps != 512) return -1;                       /* we assume 512-byte sectors */
	if (bpb[510] != 0x55 || bpb[511] != 0xAA) return -1;

	fat_fs_t *fs = kmalloc(sizeof(*fs));    /* one per mount: two sticks, or a stick and the ESP */
	if (!fs) return -1;
	memset(fs, 0, sizeof(*fs));
	fs->bdev          = bdev;
	fs->ro            = bdev->ro != 0;
	fs->lock          = (mutex_t)MUTEX_INIT;
	fs->vn_lock       = (spinlock_t)SPINLOCK_INIT;
	fs->bytes_per_sec = bps;
	fs->sec_per_clus  = bpb[13] ? bpb[13] : 1;
	fs->rsvd_sec      = rd16(bpb + 14);
	fs->num_fats      = bpb[16];
	fs->root_ent_cnt  = rd16(bpb + 17);
	uint32_t fat_sz16 = rd16(bpb + 22);
	uint32_t tot16    = rd16(bpb + 19);
	uint32_t tot32    = rd32(bpb + 32);
	uint32_t fat_sz32 = rd32(bpb + 36);
	fs->fat_sz   = fat_sz16 ? fat_sz16 : fat_sz32;
	fs->root_clus = rd32(bpb + 44);

	uint32_t tot_sec   = tot16 ? tot16 : tot32;
	uint32_t root_secs = (fs->root_ent_cnt * 32 + bps - 1) / bps;
	fs->fat_lba  = fs->rsvd_sec;
	fs->root_lba = fs->rsvd_sec + (uint64_t)fs->num_fats * fs->fat_sz;
	fs->data_lba = fs->root_lba + root_secs;
	/* the boot sector's geometry, as Linux's fat_fill_super checks it: every
	 * area inside the volume, a power-of-two cluster, a whole number of root
	 * entries per sector */
	if (!fat_geometry_ok(fs, bpb[13], tot_sec, fat_sz16)) {
		kprintf(KERN_ERR "fat: boot sector geometry makes no sense\n");
		kfree(fs);
		return -1;
	}
	uint32_t data_sec = tot_sec - (uint32_t)fs->data_lba;
	fs->total_clus = data_sec / fs->sec_per_clus;
	fs->type = (fs->total_clus < 4085) ? 12 : (fs->total_clus < 65525) ? 16 : 32;
	fs->uid = 0; fs->gid = 0;
	fs->fmask = fs->dmask = 022;                    /* root's umask, as a mount without options */
	/* the last cluster number the FAT has room for */
	uint64_t cap = fs->type == 32 ? (uint64_t)fs->fat_sz * 128 : fs->type == 16 ? (uint64_t)fs->fat_sz * 256
	                                                                           : (uint64_t)fs->fat_sz * 512 * 2 / 3;
	fs->max_clus = (uint64_t)fs->total_clus + 2 < cap ? fs->total_clus + 2 : (uint32_t)cap;
	fs->reap_at = 64;
	fs->free_clus = 0xFFFFFFFFu;                    /* FAT12/16 keep no count: statfs makes one */
	fs->next_free = 2;
	if (fs->type == 32) fat_load_info(fs, rd16(bpb + 48));
	fs->vol_was_dirty = bpb[fat_state_at(fs)] & 1;
	if (fs->vol_was_dirty) {
		fs->free_clus = 0xFFFFFFFFu;            /* counted before whatever cut the last use short */
		kprintf(KERN_WARN "fat: %s: not cleanly unmounted, run fsck.fat\n", bdev->name);
	}

	uint32_t root_first = (fs->type == 32) ? fs->root_clus : 0;
	if (fs->type == 32 && root_first < 2) { kfree(fs); return -1; }
	fat_node_t *rn = kmalloc(sizeof(*rn));
	if (!rn) { kfree(fs); return -1; }
	rn->fs = fs; rn->ino = 1; rn->attr = ATTR_DIR_BIT; rn->is_dir = 1;
	rn->first_clus = root_first; rn->nclus = ~0u;
	fs->root = rn; fs->all = rn; fs->nnodes = 1;
	vfs_inode_t *root_vi = fat_vnode(rn);
	if (!root_vi) { kfree(rn); kfree(fs); return -1; }
	vfs_dentry_t *root_dentry = vfs_dentry_create(NULL, "/", root_vi);
	if (!root_dentry) { kfree(root_vi); kfree(rn); kfree(fs); return -1; }
	mnt->root = root_dentry;
	mnt->priv = fs;
	mnt->kill_sb = fat_kill_sb;
	if (fs->ro) mnt->flags |= MS_RDONLY;

	kprintf(KERN_INFO "fat: fat%d, clus=%u spc=%u\n", fs->type, fs->total_clus, fs->sec_per_clus);
	return 0;
}

void fat_register(void)
{
	static vfs_fstype_t types[] = {
		{ .name = "vfat", .props = FS_ON_DISK, .fill = fat_mount },
		{ .name = "fat", .props = FS_ON_DISK, .fill = fat_mount },
		{ .name = "msdos", .props = FS_ON_DISK, .fill = fat_mount },
	};
	for (size_t i = 0; i < sizeof types / sizeof types[0]; i++) vfs_register_fstype(&types[i]);
}
