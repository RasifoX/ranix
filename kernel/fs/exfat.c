/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * exFAT, read and write, as Linux's fs/exfat with its default mount options.
 * What most USB sticks and SD cards over 32 GB come formatted with. Written from
 * Microsoft's published exFAT specification.
 *
 * Layout: a boot sector names the FAT, the cluster heap and the root directory's
 * first cluster. A file is a run of clusters: either a chain through the 32-bit FAT,
 * or, when its stream extension says NoFatChain, simply contiguous. Which clusters
 * are in use is the allocation bitmap's word, not the FAT's. A directory is a file
 * of 32-byte entries; one file is an entry set: a File entry (0x85), a Stream
 * Extension (0xC0) with the first cluster and the sizes, and File Name entries
 * (0xC1) of 15 UTF-16 units each, all under one SetChecksum. Names are compared
 * through the volume's Up-case table.
 *
 * Writes go straight to the device (no cache of our own), so fsync has only
 * the disk's cache to flush. One mutex per mount (fs->lock) serialises everything that
 * reads or changes the bitmap, the FAT, a directory or a file's chain.
 *
 * A file's identity is its entry set. All the vfs_inodes of one entry share one
 * exfat_node_t: size, first cluster, times and the set's place live there, and
 * every change is copied to all of its inodes. A node holds its parent directory's
 * node, so the set can be found again to be rewritten.
 *
 * Differences from Linux that are on purpose: a volume whose bitmap or Up-case
 * table is missing or damaged mounts read-only (Linux refuses it); the entry-set
 * checksum of a set that is only read is not verified.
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
#include <kernel/proc.h>

#define EX_EOC       0xFFFFFFFFu
#define RUN_MAX      (64 * 1024)          /* bytes moved to or from the device in one go */
#define EX_HASH      256
#define EX_MAX_SET   19                   /* File, Stream and 17 name entries */
#define EX_MAX_NAME  255                  /* UTF-16 units */
#define EX_MAX_DIR   (256u << 20)         /* bytes of a directory: 8M entries, as Linux */
#define EX_ATTR_RO   0x01
#define EX_ATTR_DIR  0x10
#define EX_ATTR_ARCH 0x20
#define EX_TZ_UTC    0x80                 /* "offset valid", offset 0: what Linux writes */
#define EX_UMASK     022                  /* root's umask, as a mount without options */
#define EX_MIN_TS    315532800LL          /* 1980-01-01 00:00:00 */
#define EX_MAX_TS    4354819198LL         /* 2107-12-31 23:59:58 */
#define EX_VOL_DIRTY 0x0002

struct exfat_node;
struct exfat_vnode;

typedef struct exfat_fs {
	block_device_t *bdev;
	int      ro;
	uint32_t sec_shift;               /* log2 bytes per sector, 9..12 */
	uint32_t clus_shift;              /* log2 sectors per cluster */
	uint64_t fat_lba;                 /* in 512-byte units */
	uint64_t heap_lba;
	uint64_t bm_lba;                  /* the allocation bitmap, contiguous */
	uint32_t bm_secs;                 /* its length in 512-byte units */
	uint32_t clus_count;
	uint32_t root_clus;
	uint32_t used;                    /* clusters in use, exact */
	uint32_t next_free;               /* where the next search for a free cluster starts */
	int      marked;                  /* the dirty bit is on the disk: set before the first write */
	uint16_t vol_flags;               /* VolumeFlags as found: the bits we do not own stay */
	uint16_t *upcase;                 /* 65536 entries */
	uint32_t fc_idx;                  /* one cached sector of the FAT */
	int      fc_ok;
	uint8_t  fc_buf[512];
	uint32_t bm_cur;                  /* the bitmap sector in bm_buf, ~0 none */
	uint8_t  bm_buf[512];
	mutex_t     lock;
	spinlock_t  vn_lock;              /* the node lists and each node's vnodes; taken under lock, never around it */
	struct exfat_node *hash[EX_HASH];
	struct exfat_node *all;
	struct exfat_node *root;
	uint32_t nnodes, reap_at;
} exfat_fs_t;

typedef struct exfat_node {
	exfat_fs_t *fs;
	struct exfat_node *hnext, *anext;
	struct exfat_node *parent;        /* holds a pin on it; NULL for the root and for a removed entry */
	struct exfat_vnode *vnodes;       /* live vfs_inodes of this entry, under fs->vn_lock */
	uint32_t pins;                    /* nodes naming this one as their parent */
	uint32_t eidx, ecnt;              /* the File entry's index in the parent, and its secondary count; ecnt 0: no entry */
	uint32_t first, nclus;            /* first cluster (0: none) and clusters held */
	uint64_t size;                    /* DataLength */
	uint64_t valid;                   /* ValidDataLength: past it, zeros */
	uint64_t hint;                    /* (index << 32) | cluster of the last one found on a FAT chain */
	uint16_t attr;
	uint8_t  nofat, is_dir, dead, orphan;
	uint32_t opens;
	int64_t  mt_s, at_s, cr_s, ct_s;  /* modify, access, create (disk) and change (memory only) time */
	uint32_t mt_ns, cr_ns, ct_ns;
	vfs_turn_t turn;                  /* of what moves its end, on every vfs_inode too */
} exfat_node_t;

/* A vfs_inode of ours: the VFS frees it with kfree, so it comes first. */
typedef struct exfat_vnode {
	vfs_inode_t         vi;
	struct exfat_vnode *next;
} exfat_vnode_t;

/* one entry set as found: its File and Stream entries and where it is */
typedef struct {
	uint8_t  fe[32], se[32];
	uint32_t idx, count;
} dent_t;

typedef struct { uint16_t u[EX_MAX_NAME]; int len; uint16_t hash; } uname_t;

/* reads a directory's entries in order; the sector holding entry i is kept */
typedef struct {
	exfat_node_t *dir;
	uint8_t  sec[512];
	uint64_t at;                      /* sector index of sec, or ~0 */
} dwalk_t;

static vfs_iops_t exfat_iops;
static vfs_fops_t exfat_file_fops;

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | (uint64_t)rd32(p + 4) << 32; }
static void wr16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) { wr16(p, v); wr16(p + 2, v >> 16); }
static void wr64(uint8_t *p, uint64_t v) { wr32(p, (uint32_t)v); wr32(p + 4, (uint32_t)(v >> 32)); }

static uint32_t clus_bytes(const exfat_fs_t *fs) { return 1u << (fs->sec_shift + fs->clus_shift); }

static uint64_t clus_lba(const exfat_fs_t *fs, uint32_t c)
{
	return fs->heap_lba + ((uint64_t)(c - 2) << (fs->sec_shift + fs->clus_shift - 9));
}

static int clus_ok(const exfat_fs_t *fs, uint32_t c) { return c >= 2 && c < fs->clus_count + 2; }

static int rd_sec(exfat_fs_t *fs, uint64_t lba, uint8_t *buf) { return block_read(fs->bdev, lba, buf, 1) ? -EIO : 0; }

static void boot_update(exfat_fs_t *fs, int dirty);

/* Before the first write: dirty until a clean unmount. */
static void vol_mark(exfat_fs_t *fs)
{
	if (fs->marked) return;
	fs->marked = 1;
	boot_update(fs, 1);
}

static int wr_sec(exfat_fs_t *fs, uint64_t lba, const uint8_t *buf)
{
	if (fs->ro) return -EROFS;
	vol_mark(fs);
	int r = block_write(fs->bdev, lba, buf, 1);
	if (!r) task_io_dirtied(512);
	return r == 0 ? 0 : r < 0 ? r : -EIO;
}

/* ── time: local date and time with a UTC offset, kept as UTC ────────────── */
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

static void ts_clamp(int64_t *s, uint32_t *ns)
{
	if (*s < EX_MIN_TS) { *s = EX_MIN_TS; *ns = 0; }
	else if (*s > EX_MAX_TS) { *s = EX_MAX_TS; *ns = 0; }
	*ns -= *ns % 10000000;                       /* the 10 ms the disk keeps */
}

/* the 4-byte timestamp (time, then date) and the 10 ms increment of one second */
static void ts_pack(int64_t s, uint32_t ns, uint8_t *dt, uint8_t *cs)
{
	ts_clamp(&s, &ns);
	int64_t days = s / 86400, rem = s % 86400, y;
	unsigned m, d;
	civil_from_days(days, &y, &m, &d);
	wr16(dt, (uint32_t)((rem / 3600 << 11) | (rem % 3600 / 60 << 5) | (rem % 60 / 2)));
	wr16(dt + 2, (uint32_t)(((y - 1980) << 9) | (m << 5) | d));
	if (cs) *cs = (uint8_t)((rem & 1) * 100 + ns / 10000000);
}

static void ts_unpack(const uint8_t *dt, uint8_t cs, uint8_t tz, int64_t *s, uint32_t *ns)
{
	unsigned t = rd16(dt), date = rd16(dt + 2);
	unsigned m = (date >> 5) & 15, d = date & 31;
	if (m < 1 || m > 12) m = 1;
	if (d < 1) d = 1;
	int64_t sec = days_from_civil(1980 + (date >> 9), m, d) * 86400 + (int64_t)(t >> 11) * 3600 +
	              (int64_t)((t >> 5) & 63) * 60 + (t & 31) * 2;
	if (tz & 0x80) {                              /* local time at this offset, in 15 minutes */
		unsigned off = tz & 0x7F;
		sec += off <= 0x3F ? -(int64_t)off * 900 : (int64_t)(0x80 - off) * 900;
	}
	if (cs > 199) cs = 0;
	*s = sec + cs / 100;
	*ns = (uint32_t)(cs % 100) * 10000000;
}

static void now_ts(int64_t *s, uint32_t *ns)
{
	int64_t sec, nsec;
	ranix_walltime(&sec, &nsec);
	*s = sec;
	*ns = (uint32_t)nsec;
	ts_clamp(s, ns);
}

/* ── the FAT ─────────────────────────────────────────────────────────────── */
static int fc_load(exfat_fs_t *fs, uint32_t idx)
{
	if (fs->fc_ok && fs->fc_idx == idx) return 0;
	fs->fc_ok = 0;
	if (rd_sec(fs, fs->fat_lba + idx, fs->fc_buf)) return -EIO;
	fs->fc_idx = idx; fs->fc_ok = 1;
	return 0;
}

static uint32_t fat_next(exfat_fs_t *fs, uint32_t c)
{
	uint64_t off = (uint64_t)c * 4;
	if (fc_load(fs, (uint32_t)(off / 512))) return EX_EOC;
	return rd32(fs->fc_buf + off % 512);
}

static int fat_set(exfat_fs_t *fs, uint32_t c, uint32_t v)
{
	uint64_t off = (uint64_t)c * 4;
	if (!clus_ok(fs, c)) return -EIO;
	int r = fc_load(fs, (uint32_t)(off / 512));
	if (r) return r;
	wr32(fs->fc_buf + off % 512, v);
	r = wr_sec(fs, fs->fat_lba + off / 512, fs->fc_buf);
	if (r) fs->fc_ok = 0;
	return r;
}

/* ── the allocation bitmap ───────────────────────────────────────────────── */
static int bm_load(exfat_fs_t *fs, uint32_t s)
{
	if (fs->bm_cur == s) return 0;
	fs->bm_cur = ~0u;
	if (s >= fs->bm_secs || rd_sec(fs, fs->bm_lba + s, fs->bm_buf)) return -EIO;
	fs->bm_cur = s;
	return 0;
}

/* n clusters from c made used or free; the sector is written once per run */
static int bm_range(exfat_fs_t *fs, uint32_t c, uint32_t n, int val)
{
	uint32_t c0 = c;
	if (c < 2 || (uint64_t)c - 2 + n > fs->clus_count) return -EIO;
	while (n) {
		uint32_t bit = c - 2, b = bit % 4096;
		int r = bm_load(fs, bit / 4096);
		if (r) return r;
		for (; n && b < 4096; b++, c++, n--) {
			uint8_t m = (uint8_t)(1u << (b & 7)), *p = &fs->bm_buf[b >> 3];
			if (val && !(*p & m)) { *p |= m; fs->used++; }
			else if (!val && (*p & m)) { *p &= (uint8_t)~m; fs->used--; }
		}
		r = wr_sec(fs, fs->bm_lba + fs->bm_cur, fs->bm_buf);
		if (r) { fs->bm_cur = ~0u; return r; }
	}
	if (!val && c0 < fs->next_free) fs->next_free = c0;
	return 0;
}

/* is cluster c in use (an unreadable bitmap says yes) */
static int bm_used(exfat_fs_t *fs, uint32_t c)
{
	if (!clus_ok(fs, c) || bm_load(fs, (c - 2) / 4096)) return 1;
	uint32_t b = (c - 2) % 4096;
	return (fs->bm_buf[b >> 3] >> (b & 7)) & 1;
}

/* the first free cluster at or after from, wrapping once; 0 when there is none */
static uint32_t bm_find(exfat_fs_t *fs, uint32_t from)
{
	uint32_t total = fs->clus_count;
	if (fs->used >= total) return 0;
	uint32_t idx = from >= 2 && from < total + 2 ? from - 2 : 0;
	for (uint32_t left = total; left; ) {
		if (bm_load(fs, idx / 4096)) return 0;
		uint32_t b = idx % 4096;
		if (!(b & 7) && fs->bm_buf[b >> 3] == 0xFF && left >= 8 && idx + 8 <= total) { idx += 8; left -= 8; }
		else {
			if (!((fs->bm_buf[b >> 3] >> (b & 7)) & 1)) return idx + 2;
			idx++; left--;
		}
		if (idx >= total) idx = 0;
	}
	return 0;
}

/* a free cluster, hint itself if it is free; marked used. -ENOSPC when none */
static int clus_alloc(exfat_fs_t *fs, uint32_t hint, uint32_t *out)
{
	uint32_t c = hint && !bm_used(fs, hint) ? hint : bm_find(fs, fs->next_free);
	if (!c) return -ENOSPC;
	int r = bm_range(fs, c, 1, 1);
	if (r) return r;
	fs->next_free = c + 1;
	*out = c;
	return 0;
}

/* ── a file's clusters ───────────────────────────────────────────────────── */
/* The cluster holding the n-th cluster-sized piece of a file, 0 past the end. */
static uint32_t nth_clus(exfat_node_t *pv, uint64_t n)
{
	exfat_fs_t *fs = pv->fs;
	if (!pv->first || n >= pv->nclus) return 0;
	if (pv->nofat) return pv->first + (uint32_t)n < fs->clus_count + 2 ? pv->first + (uint32_t)n : 0;
	uint64_t want = n, h = pv->hint;
	uint32_t c = pv->first;
	if (h && (h >> 32) <= want) { c = (uint32_t)h; n -= h >> 32; }
	while (n-- && clus_ok(fs, c)) c = fat_next(fs, c);
	if (!clus_ok(fs, c)) return 0;
	pv->hint = want << 32 | c;
	return c;
}

/* a contiguous file becomes a FAT chain: its run gets the FAT entries it never had */
static int chain_convert(exfat_node_t *n)
{
	for (uint32_t i = 0; i < n->nclus; i++) {
		int r = fat_set(n->fs, n->first + i, i + 1 < n->nclus ? n->first + i + 1 : EX_EOC);
		if (r) return r;
	}
	return 0;
}

/* one more cluster at the end of n's chain; next to the last one if that is free */
static int chain_append(exfat_node_t *n, uint32_t *out)
{
	exfat_fs_t *fs = n->fs;
	uint32_t c, last = 0;
	if (n->nclus) {
		last = nth_clus(n, n->nclus - 1);
		if (!last) return -EIO;
	}
	int r = clus_alloc(fs, last ? last + 1 : 0, &c);
	if (r) return r;
	if (!n->nclus) { n->first = c; n->hint = 0; }
	else if (n->nofat && c != last + 1) {         /* it cannot stay contiguous: as Linux, a chain from now on */
		r = chain_convert(n);
		if (r) { bm_range(fs, c, 1, 0); return r; }
		n->nofat = 0;
	}
	if (!n->nofat) {
		r = n->nclus ? fat_set(fs, last, c) : 0;
		if (!r) r = fat_set(fs, c, EX_EOC);
		if (r) { bm_range(fs, c, 1, 0); return r; }
	}
	n->nclus++;
	*out = c;
	return 0;
}

/* free the clusters from the keep-th on; keep 0 leaves an empty contiguous file */
static void chain_trim(exfat_node_t *n, uint32_t keep)
{
	exfat_fs_t *fs = n->fs;
	if (keep >= n->nclus) return;
	if (n->nofat) bm_range(fs, n->first + keep, n->nclus - keep, 0);
	else {
		uint32_t c = keep ? nth_clus(n, keep - 1) : 0;
		uint32_t cur = keep ? (c ? fat_next(fs, c) : 0) : n->first;
		if (keep && c) fat_set(fs, c, EX_EOC);
		uint32_t run = 0, rs = 0;
		for (uint32_t i = keep; i < n->nclus && clus_ok(fs, cur); i++) {
			uint32_t nx = fat_next(fs, cur);
			fat_set(fs, cur, 0);
			if (run && cur == rs + run) run++;
			else { if (run) bm_range(fs, rs, run, 0); rs = cur; run = 1; }
			cur = nx;
		}
		if (run) bm_range(fs, rs, run, 0);
	}
	if (!keep) { n->first = 0; n->nofat = 1; }
	n->nclus = keep;
	n->hint = 0;
}

/* Make the chain reach byte end. Returns how far it got: end unless the disk
 * filled up first. */
static uint64_t cover(exfat_node_t *n, uint64_t end)
{
	uint64_t cb = clus_bytes(n->fs), want = (end + cb - 1) / cb;
	while (n->nclus < want) {
		uint32_t c;
		if (chain_append(n, &c)) break;
	}
	return (uint64_t)n->nclus * cb < end ? (uint64_t)n->nclus * cb : end;
}

/* ── nodes ───────────────────────────────────────────────────────────────── */
static uint32_t node_hash(const exfat_node_t *parent, uint32_t eidx)
{
	return (uint32_t)(((uintptr_t)parent >> 4) + eidx * 7) % EX_HASH;
}

/* the inode number of an entry: where it is, as Linux's i_pos */
static uint64_t ino_of(const exfat_node_t *dir, uint32_t idx) { return (uint64_t)dir->first << 24 | idx; }

static mode_t node_perm(const exfat_node_t *n)
{
	mode_t m = 0777 & ~EX_UMASK;
	if ((n->attr & EX_ATTR_RO) && !n->is_dir) m &= ~0222;
	return m;
}

/* copy the node's state into every vfs_inode of it */
static void fill_all(exfat_node_t *n)
{
	exfat_fs_t *fs = n->fs;
	uint64_t f = spin_lock_irq(&fs->vn_lock);
	for (exfat_vnode_t *v = n->vnodes; v; v = v->next) {
		vfs_inode_t *vi = &v->vi;
		vi->mode  = (n->is_dir ? S_IFDIR : S_IFREG) | node_perm(n);
		vi->uid   = 0;
		vi->gid   = 0;
		vi->size  = n->size;
		vi->nlink = n->dead ? 0 : n->is_dir ? 2 : 1;
		vi->mtime = n->mt_s; vi->mtime_nsec = n->mt_ns;
		vi->atime = n->at_s; vi->atime_nsec = 0;
		vi->ctime = n->ct_s; vi->ctime_nsec = n->ct_ns;
	}
	spin_unlock_irq(&fs->vn_lock, f);
}

static exfat_node_t *node_find(exfat_fs_t *fs, const exfat_node_t *dir, uint32_t idx)
{
	for (exfat_node_t *n = fs->hash[node_hash(dir, idx)]; n; n = n->hnext)
		if (n->parent == dir && n->eidx == idx) return n;
	return NULL;
}

static void hash_del_locked(exfat_fs_t *fs, exfat_node_t *n)
{
	for (exfat_node_t **pp = &fs->hash[node_hash(n->parent, n->eidx)]; *pp; pp = &(*pp)->hnext)
		if (*pp == n) { *pp = n->hnext; break; }
}

static void hash_add_locked(exfat_fs_t *fs, exfat_node_t *n)
{
	uint32_t h = node_hash(n->parent, n->eidx);
	n->hnext = fs->hash[h];
	fs->hash[h] = n;
}

/* Free the nodes no vfs_inode and no child points at. fs->lock held, and no node
 * pointer held by the caller that has neither. */
static void node_reap(exfat_fs_t *fs)
{
	for (int more = 1; more; ) {
		more = 0;
		exfat_node_t *dead = NULL;
		uint64_t f = spin_lock_irq(&fs->vn_lock);
		for (exfat_node_t **pp = &fs->all; *pp; ) {
			exfat_node_t *n = *pp;
			if (!n->vnodes && !n->pins && n != fs->root) {
				*pp = n->anext;
				if (n->parent) { hash_del_locked(fs, n); n->parent->pins--; }
				n->anext = dead; dead = n;
				fs->nnodes--;
				more = 1;
			} else pp = &n->anext;
		}
		spin_unlock_irq(&fs->vn_lock, f);
		while (dead) { exfat_node_t *n = dead; dead = n->anext; kfree(n); }
	}
	fs->reap_at = fs->nnodes * 2 > 64 ? fs->nnodes * 2 : 64;
}

/* the node's fields from an entry set (the set's place is the caller's) */
static void node_load(exfat_node_t *n, exfat_fs_t *fs, const dent_t *d)
{
	uint64_t cb = clus_bytes(fs);
	uint32_t ns;
	n->fs = fs;
	n->attr = rd16(d->fe + 4);
	n->is_dir = (n->attr & EX_ATTR_DIR) != 0;
	n->nofat = (d->se[1] & 2) != 0 || !rd32(d->se + 20);   /* an empty file starts contiguous */
	n->first = rd32(d->se + 20);
	n->size = rd64(d->se + 24);
	n->valid = rd64(d->se + 8);
	if (n->valid > n->size || n->is_dir) n->valid = n->size;
	n->nclus = n->first ? (uint32_t)((n->size + cb - 1) / cb) : 0;
	n->eidx = d->idx; n->ecnt = d->count;
	ts_unpack(d->fe + 12, d->fe[21], d->fe[23], &n->mt_s, &n->mt_ns);
	ts_unpack(d->fe + 8, d->fe[20], d->fe[22], &n->cr_s, &n->cr_ns);
	ts_unpack(d->fe + 16, 0, d->fe[24], &n->at_s, &ns);
	n->ct_s = n->mt_s; n->ct_ns = n->mt_ns;       /* the disk keeps no change time: it is the modify time */
}

/* The node of the entry d of dir, made when no inode of it is live. fs->lock held. */
static exfat_node_t *node_for(exfat_fs_t *fs, exfat_node_t *dir, const dent_t *d)
{
	exfat_node_t *n = node_find(fs, dir, d->idx);
	if (n) return n;
	n = kmalloc(sizeof(*n));
	if (!n) return NULL;
	node_load(n, fs, d);
	n->parent = dir;
	uint64_t f = spin_lock_irq(&fs->vn_lock);
	dir->pins++;
	hash_add_locked(fs, n);
	n->anext = fs->all; fs->all = n;
	fs->nnodes++;
	spin_unlock_irq(&fs->vn_lock, f);
	return n;
}

static vfs_inode_t *node_vnode(exfat_node_t *n)
{
	exfat_vnode_t *vn = kmalloc(sizeof(*vn));
	if (!vn) return NULL;
	vfs_inode_t *vi = &vn->vi;
	vi->ino      = n == n->fs->root ? 1 : ino_of(n->parent ? n->parent : n, n->eidx);
	vi->refcount = 1;
	vi->priv     = n;
	vi->priv_static = 1;          /* the node is shared: exfat_release lets go of it, not kfree */
	vi->iops     = &exfat_iops;
	vi->fops     = n->is_dir ? NULL : &exfat_file_fops;
	vi->turn     = n->is_dir ? NULL : &n->turn;
	uint64_t f = spin_lock_irq(&n->fs->vn_lock);
	vn->next = n->vnodes; n->vnodes = vn;
	spin_unlock_irq(&n->fs->vn_lock, f);
	fill_all(n);
	return vi;
}

/* iops->release: the VFS is freeing this copy; the node goes at the next reap */
static void exfat_release(vfs_inode_t *vi)
{
	exfat_node_t *n = vi->priv;
	uint64_t f = spin_lock_irq(&n->fs->vn_lock);
	for (exfat_vnode_t **pp = &n->vnodes; *pp; pp = &(*pp)->next)
		if (&(*pp)->vi == vi) { *pp = (*pp)->next; break; }
	spin_unlock_irq(&n->fs->vn_lock, f);
}

/* ── names ───────────────────────────────────────────────────────────────── */
static uint16_t up(const exfat_fs_t *fs, uint16_t c) { return fs->upcase[c]; }

static uint16_t name_hash(const exfat_fs_t *fs, const uint16_t *u, int len)
{
	uint16_t h = 0;
	for (int i = 0; i < len; i++) {
		uint16_t c = up(fs, u[i]);
		h = (uint16_t)((h << 15 | h >> 1) + (c & 0xFF));
		h = (uint16_t)((h << 15 | h >> 1) + (c >> 8));
	}
	return h;
}

/* one code point of UTF-8; the bytes it took, 0 when malformed */
static int utf8_next(const uint8_t *s, size_t n, uint32_t *cp)
{
	uint32_t c = s[0];
	int len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
	if (!len || (size_t)len > n) return 0;
	if (len > 1) c &= 0x3F >> (len - 1);
	for (int i = 1; i < len; i++) {
		if ((s[i] & 0xC0) != 0x80) return 0;
		c = c << 6 | (s[i] & 0x3F);
	}
	if ((len == 2 && c < 0x80) || (len == 3 && c < 0x800) || (len == 4 && (c < 0x10000 || c > 0x10FFFF))) return 0;
	if (c >= 0xD800 && c < 0xE000) return 0;
	*cp = c;
	return len;
}

static int bad_char(uint32_t c)
{
	return c < 0x20 || c == '"' || c == '*' || c == '/' || c == ':' || c == '<' || c == '>' || c == '?' || c == '\\' || c == '|';
}

/* A name as the caller typed it to UTF-16, trailing dots dropped as Linux does.
 * strict (a name to be made): the characters Windows forbids are EINVAL. */
static int uname_make(const exfat_fs_t *fs, const char *s, int strict, uname_t *o)
{
	size_t n = strlen(s);
	if (n > EX_MAX_NAME * 4) return -ENAMETOOLONG;
	while (n && s[n - 1] == '.') n--;
	if (!n) return -EINVAL;
	int len = 0;
	for (size_t k = 0; k < n; ) {
		uint32_t cp = 0;
		int used = utf8_next((const uint8_t *)s + k, n - k, &cp);
		if (!used) return -EINVAL;
		k += (size_t)used;
		if (strict && bad_char(cp)) return -EINVAL;
		if (len + (cp >= 0x10000 ? 2 : 1) > EX_MAX_NAME) return -ENAMETOOLONG;
		if (cp >= 0x10000) {
			cp -= 0x10000;
			o->u[len++] = (uint16_t)(0xD800 + (cp >> 10));
			o->u[len++] = (uint16_t)(0xDC00 + (cp & 0x3FF));
		} else o->u[len++] = (uint16_t)cp;
	}
	o->len = len;
	o->hash = name_hash(fs, o->u, len);
	return 0;
}

static void put_utf8(char *out, size_t *n, size_t cap, uint32_t c)
{
	if (c < 0x80) { if (*n + 1 < cap) out[(*n)++] = (char)c; }
	else if (c < 0x800) { if (*n + 2 < cap) { out[(*n)++] = (char)(0xC0 | c >> 6); out[(*n)++] = (char)(0x80 | (c & 0x3F)); } }
	else if (c < 0x10000) { if (*n + 3 < cap) { out[(*n)++] = (char)(0xE0 | c >> 12); out[(*n)++] = (char)(0x80 | (c >> 6 & 0x3F)); out[(*n)++] = (char)(0x80 | (c & 0x3F)); } }
	else if (*n + 4 < cap) { out[(*n)++] = (char)(0xF0 | c >> 18); out[(*n)++] = (char)(0x80 | (c >> 12 & 0x3F)); out[(*n)++] = (char)(0x80 | (c >> 6 & 0x3F)); out[(*n)++] = (char)(0x80 | (c & 0x3F)); }
}

static void utf16_to_utf8(const uint16_t *u, int len, char *out, size_t cap)
{
	size_t n = 0;
	uint32_t hi = 0;
	for (int i = 0; i < len; i++) {
		uint32_t c = u[i];
		if (c >= 0xD800 && c < 0xDC00) { hi = c; continue; }
		if (c >= 0xDC00 && c < 0xE000 && hi) { c = 0x10000 + ((hi - 0xD800) << 10) + (c - 0xDC00); hi = 0; }
		put_utf8(out, &n, cap, c);
	}
	out[n] = '\0';
}

/* ── directories ─────────────────────────────────────────────────────────── */
static int dw_get(dwalk_t *w, uint32_t i, uint8_t *out)
{
	uint64_t byte = (uint64_t)i * 32, s = byte / 512;
	if (byte >= w->dir->size) return -1;          /* the root has no size entry: its chain's length is the size */
	if (w->at != s) {
		exfat_fs_t *fs = w->dir->fs;
		uint32_t cb = clus_bytes(fs), c = nth_clus(w->dir, byte / cb);
		if (!c || block_read(fs->bdev, clus_lba(fs, c) + (byte % cb) / 512, w->sec, 1) != 0) return -1;
		w->at = s;
	}
	memcpy(out, w->sec + byte % 512, 32);
	return 0;
}

static void dw_init(dwalk_t *w, exfat_node_t *dir) { w->dir = dir; w->at = ~0ULL; }

/* n entries from idx of dir, read or written (a sector at a time) */
static int dir_io(exfat_node_t *dir, uint32_t idx, uint32_t n, uint8_t *buf, int write)
{
	exfat_fs_t *fs = dir->fs;
	uint8_t sec[512];
	uint32_t cb = clus_bytes(fs);
	while (n) {
		uint64_t byte = (uint64_t)idx * 32;
		uint32_t c = byte < dir->size ? nth_clus(dir, byte / cb) : 0;
		if (!c) return -EIO;
		uint64_t lba = clus_lba(fs, c) + (byte % cb) / 512;
		uint32_t off = (uint32_t)(byte % 512), cnt = (512 - off) / 32;
		if (cnt > n) cnt = n;
		int r = rd_sec(fs, lba, sec);
		if (r) return r;
		if (write) {
			memcpy(sec + off, buf, cnt * 32);
			r = wr_sec(fs, lba, sec);
			if (r) return r;
		} else memcpy(buf, sec + off, cnt * 32);
		idx += cnt; n -= cnt; buf += cnt * 32;
	}
	return 0;
}

/* The next entry set at or after *i. 1 found, 0 end of directory. */
static int dir_next(dwalk_t *w, uint32_t *i, dent_t *d)
{
	for (;;) {
		if (dw_get(w, *i, d->fe) || d->fe[0] == 0x00) return 0;   /* end of directory */
		if (d->fe[0] != 0x85) { (*i)++; continue; }               /* not a file: bitmap, upcase, label, unused */
		d->idx = *i; d->count = d->fe[1];
		*i += 1 + d->count;
		if (d->count < 2 || d->count > EX_MAX_SET - 1) continue;
		if (dw_get(w, d->idx + 1, d->se) || d->se[0] != 0xC0) continue;
		return 1;
	}
}

/* the name of a set, in UTF-16; its length, or -1 when the set is damaged */
static int set_name16(dwalk_t *w, const dent_t *d, uint16_t *u)
{
	int nlen = d->se[3], k = 0;
	uint32_t ne = ((uint32_t)nlen + 14) / 15;
	uint8_t f[32];
	if (!nlen || ne > d->count - 1) return -1;
	for (uint32_t e = 0; e < ne; e++) {
		if (dw_get(w, d->idx + 2 + e, f) || f[0] != 0xC1) return -1;
		for (int j = 0; j < 15 && k < nlen; j++) u[k++] = rd16(f + 2 + 2 * j);
	}
	return nlen;
}

static int name_same(const exfat_fs_t *fs, const uint16_t *a, const uint16_t *b, int len)
{
	for (int i = 0; i < len; i++)
		if (a[i] != b[i] && up(fs, a[i]) != up(fs, b[i])) return 0;
	return 1;
}

static int dir_find(exfat_fs_t *fs, exfat_node_t *dir, const uname_t *nm, dent_t *d)
{
	dwalk_t w;
	uint16_t u[EX_MAX_NAME];
	dw_init(&w, dir);
	for (uint32_t i = 0; dir_next(&w, &i, d); ) {
		if (d->se[3] != nm->len || rd16(d->se + 4) != nm->hash) continue;
		if (set_name16(&w, d, u) == nm->len && name_same(fs, u, nm->u, nm->len)) return 0;
	}
	return -ENOENT;
}

static int dir_empty_ent(exfat_node_t *dir)
{
	dwalk_t w;
	dent_t d;
	uint32_t i = 0;
	dw_init(&w, dir);
	return !dir_next(&w, &i, &d);
}

/* the clusters of a set that is not a live node: the same operations through a stand-in */
static void node_load_tmp(exfat_node_t *t, exfat_fs_t *fs, const dent_t *d)
{
	memset(t, 0, sizeof *t);
	node_load(t, fs, d);
}

static int zero_clus(exfat_fs_t *fs, uint32_t c)
{
	uint32_t secs = 1u << (fs->sec_shift + fs->clus_shift - 9), done = 0;
	uint8_t *z = kmalloc(8192);
	if (!z) return -ENOMEM;
	int r = fs->ro ? -EROFS : 0;
	while (!r && done < secs) {
		uint32_t k = secs - done < 16 ? secs - done : 16;
		vol_mark(fs);
		r = block_write(fs->bdev, clus_lba(fs, c) + done, z, k) ? -EIO : 0;
		done += k;
	}
	kfree(z);
	return r;
}

/* ── entry sets ──────────────────────────────────────────────────────────── */
static uint16_t set_sum(const uint8_t *buf, uint32_t nent)
{
	uint16_t s = 0;
	for (uint32_t i = 0; i < nent * 32; i++) {
		if (i == 2 || i == 3) continue;
		s = (uint16_t)((s << 15 | s >> 1) + buf[i]);
	}
	return s;
}

/* A whole set into buf from a File and a Stream entry and a name: the name
 * entries, the name's length and hash, the count, the checksum. Entries in set. */
static uint32_t set_pack(uint8_t *buf, const uint8_t *fe, const uint8_t *se, const uname_t *nm)
{
	uint32_t ne = ((uint32_t)nm->len + 14) / 15;
	memset(buf, 0, (2 + ne) * 32);
	memcpy(buf, fe, 32);
	memcpy(buf + 32, se, 32);
	buf[1] = (uint8_t)(1 + ne);
	buf[32 + 3] = (uint8_t)nm->len;
	wr16(buf + 32 + 4, nm->hash);
	for (uint32_t e = 0; e < ne; e++) {
		uint8_t *f = buf + (2 + e) * 32;
		f[0] = 0xC1;
		for (int j = 0; j < 15 && e * 15 + (uint32_t)j < (uint32_t)nm->len; j++) wr16(f + 2 + 2 * j, nm->u[e * 15 + (uint32_t)j]);
	}
	wr16(buf + 2, set_sum(buf, 2 + ne));
	return 2 + ne;
}

/* the File and Stream entries of a new file or directory */
static void entry_new(uint8_t *fe, uint8_t *se, uint16_t attr, uint32_t first, uint64_t size)
{
	int64_t s;
	uint32_t ns;
	now_ts(&s, &ns);
	memset(fe, 0, 32); memset(se, 0, 32);
	fe[0] = 0x85;
	wr16(fe + 4, attr);
	ts_pack(s, ns, fe + 8, &fe[20]);
	ts_pack(s, ns, fe + 12, &fe[21]);
	ts_pack(s, 0, fe + 16, NULL);
	fe[22] = fe[23] = fe[24] = EX_TZ_UTC;
	se[0] = 0xC0;
	se[1] = first ? 3 : 1;                        /* allocation possible; no FAT chain, once it has clusters (fsck wants an empty file without) */
	wr64(se + 8, size);
	wr32(se + 20, first);
	wr64(se + 24, size);
}

/* write the node's fields into its entry set */
static int node_sync(exfat_node_t *n)
{
	uint8_t buf[EX_MAX_SET * 32];
	if (!n->ecnt || n->dead || !n->parent) return 0;
	int r = dir_io(n->parent, n->eidx, n->ecnt + 1, buf, 0);
	if (r) return r;
	wr16(buf + 4, n->attr);
	ts_pack(n->mt_s, n->mt_ns, buf + 12, &buf[21]);
	ts_pack(n->at_s, 0, buf + 16, NULL);
	buf[23] = buf[24] = EX_TZ_UTC;
	buf[32 + 1] = (uint8_t)(1 | (n->nofat && n->first ? 2 : 0));
	wr64(buf + 32 + 8, n->valid);
	wr32(buf + 32 + 20, n->first);
	wr64(buf + 32 + 24, n->size);
	wr16(buf + 2, set_sum(buf, n->ecnt + 1));
	return dir_io(n->parent, n->eidx, n->ecnt + 1, buf, 1);
}

/* a directory's own times change when it gains or loses a name */
static void node_touch(exfat_node_t *n)
{
	now_ts(&n->mt_s, &n->mt_ns);
	n->ct_s = n->mt_s; n->ct_ns = n->mt_ns;
	n->at_s = n->mt_s & ~1LL;
	node_sync(n);
	fill_all(n);
}

/* one more cluster for a directory, zeroed */
static int dir_grow(exfat_node_t *dir)
{
	uint32_t c;
	if (dir->size >= EX_MAX_DIR) return -ENOSPC;
	int r = chain_append(dir, &c);
	if (r) return r;
	r = zero_clus(dir->fs, c);
	if (r) { chain_trim(dir, dir->nclus - 1); return r; }
	dir->size += clus_bytes(dir->fs);
	dir->valid = dir->size;
	r = node_sync(dir);
	fill_all(dir);
	return r;
}

/* Room for need entries in a row: the first run of unused entries long enough, or
 * the end of the directory, grown as far as it takes. */
static int dir_slots(exfat_node_t *dir, uint32_t need, uint32_t *start)
{
	dwalk_t w;
	uint8_t e[32];
	uint32_t i = 0, run = 0, rs = 0;
	dw_init(&w, dir);
	for (;; i++) {
		if (dw_get(&w, i, e)) { if (!run) rs = i; break; }
		if (e[0] & 0x80) { run = 0; continue; }       /* in use */
		if (!run) rs = i;
		run++;
		if (e[0] == 0x00) {                           /* the end marker: all the rest is free */
			if ((uint32_t)(dir->size / 32) - rs >= need) { *start = rs; return 0; }
			break;
		}
		if (run >= need) { *start = rs; return 0; }
	}
	while ((uint32_t)(dir->size / 32) < rs + need) {
		int r = dir_grow(dir);
		if (r) return r;
	}
	*start = rs;
	return 0;
}

static int dir_put_set(exfat_node_t *dir, uint8_t *buf, uint32_t nent, uint32_t *idx)
{
	int r = dir_slots(dir, nent, idx);
	return r ? r : dir_io(dir, *idx, nent, buf, 1);
}

/* the set's entries marked unused, as Windows does: the in-use bit cleared */
static int dir_del_set(exfat_node_t *dir, uint32_t idx, uint32_t count)
{
	uint8_t buf[EX_MAX_SET * 32];
	int r = dir_io(dir, idx, count + 1, buf, 0);
	if (r) return r;
	for (uint32_t i = 0; i <= count; i++) buf[i * 32] &= 0x7F;
	return dir_io(dir, idx, count + 1, buf, 1);
}

/* ── lookup and readdir ──────────────────────────────────────────────────── */
static vfs_inode_t *exfat_lookup(vfs_inode_t *dirv, const char *name)
{
	exfat_node_t *dir = dirv->priv;
	exfat_fs_t *fs = dir->fs;
	vfs_inode_t *vi = NULL;
	dent_t *d;
	uname_t *nm;
	if (!dir->is_dir) return NULL;
	d = kmalloc(sizeof(*d));
	nm = kmalloc(sizeof(*nm));
	mutex_lock(&fs->lock);
	if (fs->nnodes >= fs->reap_at) node_reap(fs);
	if (!strcmp(name, ".")) vi = node_vnode(dir);
	else if (!strcmp(name, "..")) vi = node_vnode(dir->parent ? dir->parent : dir);
	else if (d && nm && !dir->dead && uname_make(fs, name, 0, nm) == 0 && dir_find(fs, dir, nm, d) == 0) {
		exfat_node_t *n = node_for(fs, dir, d);
		vi = n ? node_vnode(n) : NULL;
	}
	mutex_unlock(&fs->lock);
	kfree(d); kfree(nm);
	return vi;
}

/* idx is the cookie: the entry index to go on from, so names removed while a
 * caller walks the directory (rm -r) do not shift the ones after them */
static int exfat_readdir(vfs_inode_t *dirv, uint32_t idx, vfs_dirent_t *out)
{
	exfat_node_t *dir = dirv->priv;
	exfat_fs_t *fs = dir->fs;
	/* removed: its clusters may be another file's now. ENOENT, not the end,
	 * as Linux's IS_DEADDIR (getdents02); ext2_readdir does the same */
	if (dir->dead) return -ENOENT;
	dwalk_t *w = kmalloc(sizeof(*w));
	dent_t *d = kmalloc(sizeof(*d));
	uint16_t *u = kmalloc(sizeof(uint16_t) * EX_MAX_NAME);
	int rc = -1;
	if (!dir->is_dir || !w || !d || !u) goto out;
	mutex_lock(&fs->lock);
	dw_init(w, dir);
	uint32_t i = idx;
	while (rc && dir_next(w, &i, d)) {
		int len = set_name16(w, d, u);
		if (len < 0) continue;
		out->ino = ino_of(dir, d->idx);
		out->mode = (rd16(d->fe + 4) & EX_ATTR_DIR) ? (S_IFDIR | 0755) : (S_IFREG | 0755);
		out->next_off = i;
		utf16_to_utf8(u, len, out->name, sizeof out->name);
		rc = 0;
	}
	mutex_unlock(&fs->lock);
out:
	kfree(w); kfree(d); kfree(u);
	return rc;
}

/* ── file data ───────────────────────────────────────────────────────────── */
/* How many bytes from p are one device run: to the end of the cluster, or as far
 * as a contiguous file goes. Under RUN_MAX with a sector of slack at each end. */
static uint64_t run_span(const exfat_node_t *n, uint64_t p, uint64_t want)
{
	uint64_t s = clus_bytes(n->fs) - p % clus_bytes(n->fs);
	if (n->nofat) s = want;
	if (s > want) s = want;
	if (s > RUN_MAX - 1024) s = RUN_MAX - 1024;
	return s;
}

/* Up to len bytes at pos into the kernel buffer dst; scratch is RUN_MAX bytes.
 * fs->lock held. */
static size_t read_locked(exfat_node_t *n, uint64_t pos, uint8_t *dst, size_t len, uint8_t *scratch)
{
	exfat_fs_t *fs = n->fs;
	uint32_t cb = clus_bytes(fs);
	size_t done = 0;
	if (pos >= n->size) return 0;
	if (len > n->size - pos) len = (size_t)(n->size - pos);
	while (done < len) {
		uint64_t p = pos + done;
		size_t want = len - done;
		if (p >= n->valid) { memset(dst + done, 0, want); done += want; break; }   /* allocated, never written: zeros */
		if (want > n->valid - p) want = (size_t)(n->valid - p);
		uint32_t c = nth_clus(n, p / cb);
		if (!c) break;
		uint64_t in = p % cb, span = run_span(n, p, want);
		uint64_t lba = clus_lba(fs, c) + in / 512;
		uint64_t secs = (in % 512 + span + 511) / 512;
		if (block_read(fs->bdev, lba, scratch, secs) != 0) break;
		memcpy(dst + done, scratch + in % 512, (size_t)span);
		done += (size_t)span;
	}
	return done;
}

/* The bytes go to the caller after fs->lock is dropped: a destination that is a
 * mapping of a file on this mount faults back into this driver. */
static ssize_t exfat_read(vfs_file_t *f, void *buf, size_t len)
{
	exfat_node_t *n = f->inode->priv;
	exfat_fs_t *fs = n->fs;
	if (!len) return 0;
	size_t chunk = len < RUN_MAX ? len : RUN_MAX, done = 0;
	uint8_t *kb = kmalloc_buf(chunk), *scratch = kmalloc_buf(RUN_MAX);
	if (!kb || !scratch) { kfree(kb); kfree(scratch); return -ENOMEM; }
	while (done < len) {
		size_t k = len - done < chunk ? len - done : chunk;
		mutex_lock(&fs->lock);
		size_t got = read_locked(n, (uint64_t)f->pos, kb, k, scratch);
		mutex_unlock(&fs->lock);
		if (!got) break;
		if (fop_copy_to((uint8_t *)buf + done, kb, got) != 0) break;
		f->pos += (off_t)got;
		done += got;
		if (got < k) break;
	}
	kfree(kb); kfree(scratch);
	return (ssize_t)done;
}

/* Bytes [pos, pos+len) of the chain, which must cover them: from src, or zeros
 * when src is NULL. Returns bytes done, or an error if none. */
static ssize_t data_wr(exfat_node_t *n, uint64_t pos, const uint8_t *src, size_t len, uint8_t *scratch)
{
	exfat_fs_t *fs = n->fs;
	uint32_t cb = clus_bytes(fs);
	size_t done = 0;
	int err = 0;
	while (done < len) {
		uint64_t p = pos + done;
		uint32_t c = nth_clus(n, p / cb);
		if (!c) { err = -EIO; break; }
		uint64_t in = p % cb, span = run_span(n, p, len - done);
		uint64_t lba = clus_lba(fs, c) + in / 512, off = in % 512;
		uint64_t secs = (off + span + 511) / 512;
		if (off && (err = rd_sec(fs, lba, scratch))) break;                 /* a partial sector keeps the rest */
		if ((off + span) % 512 && (secs > 1 || !off) &&
		    (err = rd_sec(fs, lba + secs - 1, scratch + (secs - 1) * 512))) break;
		if (src) memcpy(scratch + off, src + done, (size_t)span);
		else memset(scratch + off, 0, (size_t)span);
		if (fs->ro) { err = -EROFS; break; }
		vol_mark(fs);
		if (block_write(fs->bdev, lba, scratch, secs) != 0) { err = -EIO; break; }
		done += (size_t)span;
	}
	return done ? (ssize_t)done : err;
}

/* fs->lock held */
static ssize_t write_locked(exfat_node_t *n, uint64_t pos, const uint8_t *buf, size_t len, uint8_t *scratch)
{
	uint64_t cap = (uint64_t)n->fs->clus_count * clus_bytes(n->fs);
	if (n->dead && !n->orphan) return -ENOENT;
	if (pos >= cap) return -ENOSPC;
	if (len > cap - pos) len = (size_t)(cap - pos);
	uint64_t end = cover(n, pos + len);
	if (end <= pos) return -ENOSPC;
	if (end < pos + len) len = (size_t)(end - pos);
	if (pos > n->valid) {                         /* what becomes valid before pos reads as zeros */
		ssize_t z = data_wr(n, n->valid, NULL, (size_t)(pos - n->valid), scratch);
		if (z < 0) return z;
		n->valid += (uint64_t)z;
		if (n->valid < pos) return -EIO;
	}
	ssize_t w = data_wr(n, pos, buf, len, scratch);
	if (w > 0) {
		if (pos + (uint64_t)w > n->valid) n->valid = pos + (uint64_t)w;
		if (pos + (uint64_t)w > n->size) n->size = pos + (uint64_t)w;
		now_ts(&n->mt_s, &n->mt_ns);
		n->ct_s = n->mt_s; n->ct_ns = n->mt_ns;
	}
	int r = node_sync(n);
	fill_all(n);
	return w != 0 ? w : r;
}

static ssize_t exfat_write(vfs_file_t *f, const void *buf, size_t len)
{
	exfat_node_t *n = f->inode->priv;
	exfat_fs_t *fs = n->fs;
	if (fs->ro) return -EROFS;
	if (!len) return 0;
	/* The caller's bytes are copied in before fs->lock is taken: a buffer that
	 * is itself a mapping of a file on this mount faults through exfat_read,
	 * which takes the same lock. */
	size_t chunk = len < RUN_MAX ? len : RUN_MAX, done = 0;
	uint8_t *kb = kmalloc_buf(chunk), *scratch = kmalloc_buf(RUN_MAX);
	if (!kb || !scratch) { kfree(kb); kfree(scratch); return -ENOMEM; }
	ssize_t r = 0;
	while (done < len) {
		size_t k = len - done < chunk ? len - done : chunk;
		if (fop_copy_from(kb, (const uint8_t *)buf + done, k) != 0) { r = -EFAULT; break; }
		mutex_lock(&fs->lock);
		r = write_locked(n, (uint64_t)f->pos, kb, k, scratch);
		mutex_unlock(&fs->lock);
		if (r <= 0) break;
		f->pos += (off_t)r;
		done += (size_t)r;
		if ((size_t)r < k) break;
	}
	kfree(kb); kfree(scratch);
	return done ? (ssize_t)done : r;
}

/* fs->lock held */
static int truncate_locked(exfat_node_t *n, off_t len)
{
	exfat_fs_t *fs = n->fs;
	uint64_t cb = clus_bytes(fs), old = n->size;
	uint32_t oldc = n->nclus;
	if (n->is_dir) return -EISDIR;
	if (n->dead && !n->orphan) return -ENOENT;
	if (len < 0) return -EINVAL;
	if ((uint64_t)len > (uint64_t)fs->clus_count * cb) return -ENOSPC;
	if ((uint64_t)len > old) {                    /* the new part reads as zeros: ValidDataLength stays */
		if (cover(n, (uint64_t)len) < (uint64_t)len) { chain_trim(n, oldc); return -ENOSPC; }
		n->size = (uint64_t)len;
	} else {
		chain_trim(n, (uint32_t)(((uint64_t)len + cb - 1) / cb));
		n->size = (uint64_t)len;
		if (n->valid > n->size) n->valid = n->size;
	}
	now_ts(&n->mt_s, &n->mt_ns);
	n->ct_s = n->mt_s; n->ct_ns = n->mt_ns;
	int r = node_sync(n);
	fill_all(n);
	return r;
}

static int exfat_truncate(vfs_inode_t *vi, off_t len)
{
	exfat_node_t *n = vi->priv;
	exfat_fs_t *fs = n->fs;
	if (fs->ro) return -EROFS;
	mutex_lock(&fs->lock);
	int r = truncate_locked(n, len);
	mutex_unlock(&fs->lock);
	return r;
}

static int exfat_open(vfs_inode_t *vi, vfs_file_t *f, int flags)
{
	exfat_node_t *n = vi->priv;
	exfat_fs_t *fs = n->fs;
	(void)f; (void)flags;
	mutex_lock(&fs->lock);
	if (n->dead && !n->orphan) { mutex_unlock(&fs->lock); return -ENOENT; }
	n->opens++;
	mutex_unlock(&fs->lock);
	return 0;
}

/* the last close of a file unlinked while open releases its clusters */
static int exfat_close(vfs_file_t *f)
{
	exfat_node_t *n = f->inode->priv;
	exfat_fs_t *fs = n->fs;
	mutex_lock(&fs->lock);
	if (n->opens && --n->opens == 0 && n->orphan) {
		chain_trim(n, 0);
		n->orphan = 0; n->size = n->valid = 0;
		fill_all(n);
	}
	mutex_unlock(&fs->lock);
	return 0;
}

/* ── namespace ───────────────────────────────────────────────────────────── */
static exfat_node_t *dir_node(vfs_inode_t *dirv, int *err)
{
	exfat_node_t *dir = dirv->priv;
	*err = 0;
	if (!dir->is_dir) *err = -ENOTDIR;
	else if (dir->fs->ro) *err = -EROFS;
	else if (dir->dead) *err = -ENOENT;
	return dir;
}

/* An entry set goes: its entries, its node's place, its clusters (or the last
 * close frees them, when the file is open). fs->lock held. */
static int rm_set(exfat_fs_t *fs, exfat_node_t *dir, const dent_t *d)
{
	int r = dir_del_set(dir, d->idx, d->count);
	if (r) return r;
	exfat_node_t *n = node_find(fs, dir, d->idx), tmp;
	if (!n) {
		node_load_tmp(&tmp, fs, d);
		chain_trim(&tmp, 0);
		return 0;
	}
	uint64_t f = spin_lock_irq(&fs->vn_lock);
	hash_del_locked(fs, n);
	n->parent->pins--;
	n->parent = NULL;
	spin_unlock_irq(&fs->vn_lock, f);
	n->ecnt = 0;
	n->dead = 1;
	if (n->opens) n->orphan = 1;
	else { chain_trim(n, 0); n->size = n->valid = 0; }
	fill_all(n);
	return 0;
}

static int exfat_create(vfs_inode_t *dirv, const char *name, mode_t mode)
{
	int r;
	exfat_node_t *dir = dir_node(dirv, &r);
	exfat_fs_t *fs = dir->fs;
	(void)mode;                         /* exFAT keeps no mode: the mount's masks decide */
	if (r) return r;
	uname_t *nm = kmalloc(sizeof(*nm));
	dent_t *d = kmalloc(sizeof(*d));
	if (!nm || !d) { kfree(nm); kfree(d); return -ENOMEM; }
	r = uname_make(fs, name, 1, nm);
	mutex_lock(&fs->lock);
	if (!r) r = dir_find(fs, dir, nm, d) == 0 ? -EEXIST : 0;
	if (!r) {
		uint8_t fe[32], se[32], buf[EX_MAX_SET * 32];
		uint32_t idx;
		entry_new(fe, se, EX_ATTR_ARCH, 0, 0);
		r = dir_put_set(dir, buf, set_pack(buf, fe, se, nm), &idx);
		if (!r) node_touch(dir);
	}
	mutex_unlock(&fs->lock);
	kfree(nm); kfree(d);
	return r;
}

/* a new directory: one zeroed cluster, contiguous, as Linux */
static int mkdir_locked(exfat_fs_t *fs, exfat_node_t *dir, const uname_t *nm)
{
	uint8_t fe[32], se[32], buf[EX_MAX_SET * 32];
	uint32_t c, idx;
	int r = clus_alloc(fs, 0, &c);
	if (r) return r;
	r = zero_clus(fs, c);
	if (!r) {
		entry_new(fe, se, EX_ATTR_DIR, c, clus_bytes(fs));
		r = dir_put_set(dir, buf, set_pack(buf, fe, se, nm), &idx);
	}
	if (r) bm_range(fs, c, 1, 0);
	else node_touch(dir);
	return r;
}

static int exfat_mkdir(vfs_inode_t *dirv, const char *name, mode_t mode)
{
	int r;
	exfat_node_t *dir = dir_node(dirv, &r);
	exfat_fs_t *fs = dir->fs;
	(void)mode;
	if (r) return r;
	uname_t *nm = kmalloc(sizeof(*nm));
	dent_t *d = kmalloc(sizeof(*d));
	if (!nm || !d) { kfree(nm); kfree(d); return -ENOMEM; }
	r = uname_make(fs, name, 1, nm);
	mutex_lock(&fs->lock);
	if (!r) r = dir_find(fs, dir, nm, d) == 0 ? -EEXIST : 0;
	if (!r) r = mkdir_locked(fs, dir, nm);
	mutex_unlock(&fs->lock);
	kfree(nm); kfree(d);
	return r;
}

/* is the set d a directory with nothing in it */
static int ent_dir_empty(exfat_fs_t *fs, const dent_t *d)
{
	exfat_node_t t;
	node_load_tmp(&t, fs, d);
	return dir_empty_ent(&t);
}

static int exfat_remove(vfs_inode_t *dirv, const char *name, int want_dir)
{
	int r;
	exfat_node_t *dir = dir_node(dirv, &r);
	exfat_fs_t *fs = dir->fs;
	if (r) return r;
	uname_t *nm = kmalloc(sizeof(*nm));
	dent_t *d = kmalloc(sizeof(*d));
	if (!nm || !d) { kfree(nm); kfree(d); return -ENOMEM; }
	r = uname_make(fs, name, 0, nm);
	if (r == -EINVAL) r = -ENOENT;
	mutex_lock(&fs->lock);
	if (!r) r = dir_find(fs, dir, nm, d);
	int isdir = !r && (rd16(d->fe + 4) & EX_ATTR_DIR);
	if (!r && want_dir >= 0 && want_dir != isdir) r = isdir ? -EISDIR : -ENOTDIR;
	if (!r && isdir && !ent_dir_empty(fs, d)) r = -ENOTEMPTY;
	if (!r) r = rm_set(fs, dir, d);
	if (!r) node_touch(dir);
	mutex_unlock(&fs->lock);
	kfree(nm); kfree(d);
	return r;
}

static int exfat_unlink(vfs_inode_t *dirv, const char *name) { return exfat_remove(dirv, name, -1); }

/* what rename may do to its target, as Linux: kinds must match, a directory
 * target must be empty */
static int rename_check(exfat_fs_t *fs, const dent_t *o, const dent_t *t)
{
	int od = (rd16(o->fe + 4) & EX_ATTR_DIR) != 0, td = (rd16(t->fe + 4) & EX_ATTR_DIR) != 0;
	if (od && !td) return -ENOTDIR;
	if (!od && td) return -EISDIR;
	if (td && !ent_dir_empty(fs, t)) return -ENOTEMPTY;
	return 0;
}

/* a directory may not go into itself: nd must not be o or below it */
static int rename_loop(exfat_fs_t *fs, exfat_node_t *od, const dent_t *o, exfat_node_t *nd)
{
	exfat_node_t *on = node_find(fs, od, o->idx);
	for (exfat_node_t *p = nd; on && p; p = p->parent)
		if (p == on) return -EINVAL;
	return 0;
}

/* fs->lock held; o and t: scratch for the old entry and the target */
static int rename_locked(exfat_fs_t *fs, exfat_node_t *od, const uname_t *on, exfat_node_t *nd,
                         const uname_t *nn, dent_t *o, dent_t *t)
{
	uint8_t buf[EX_MAX_SET * 32];
	uint32_t idx;
	int r = dir_find(fs, od, on, o);
	if (r) return r;
	int has_t = dir_find(fs, nd, nn, t) == 0;
	int same = has_t && od == nd && o->idx == t->idx;
	if (has_t && !same && (r = rename_check(fs, o, t)) != 0) return r;
	if ((rd16(o->fe + 4) & EX_ATTR_DIR) && (r = rename_loop(fs, od, o, nd)) != 0) return r;
	uint32_t nent = set_pack(buf, o->fe, o->se, nn);
	if ((r = dir_put_set(nd, buf, nent, &idx)) != 0) return r;    /* nothing is changed yet */
	if ((r = dir_del_set(od, o->idx, o->count)) != 0) return r;
	if (has_t && !same && (r = rm_set(fs, nd, t)) != 0) return r;
	exfat_node_t *n = node_find(fs, od, o->idx);
	if (n) {
		uint64_t f = spin_lock_irq(&fs->vn_lock);
		hash_del_locked(fs, n);
		if (n->parent != nd) { n->parent->pins--; nd->pins++; n->parent = nd; }
		n->eidx = idx; n->ecnt = nent - 1;
		hash_add_locked(fs, n);
		spin_unlock_irq(&fs->vn_lock, f);
	}
	node_touch(od);
	if (nd != od) node_touch(nd);
	return 0;
}

static int exfat_rename(vfs_inode_t *odv, const char *oname, vfs_inode_t *ndv, const char *nname)
{
	int r;
	exfat_node_t *od = dir_node(odv, &r);
	if (r) return r;
	exfat_node_t *nd = dir_node(ndv, &r);
	if (r) return r;
	exfat_fs_t *fs = od->fs;
	uname_t *nm = kmalloc(2 * sizeof(*nm));
	dent_t *d = kmalloc(2 * sizeof(*d));
	if (!nm || !d) { kfree(nm); kfree(d); return -ENOMEM; }
	r = uname_make(fs, oname, 0, &nm[0]);
	if (r == -EINVAL) r = -ENOENT;
	if (!r) r = uname_make(fs, nname, 1, &nm[1]);
	if (!r) {
		mutex_lock(&fs->lock);
		r = rename_locked(fs, od, &nm[0], nd, &nm[1], &d[0], &d[1]);
		mutex_unlock(&fs->lock);
	}
	kfree(nm); kfree(d);
	return r;
}

/* NOREPLACE is the VFS's to check; an exchange is not something this driver does */
static int exfat_rename2(vfs_inode_t *odv, const char *oname, vfs_inode_t *ndv, const char *nname, unsigned flags)
{
	if (flags & ~(unsigned)VFS_RENAME_NOREPLACE) return -EINVAL;
	return exfat_rename(odv, oname, ndv, nname);
}

/* ── attributes ──────────────────────────────────────────────────────────── */
/* Linux exfat_sanitize_mode: a chmod exFAT cannot keep changes nothing. What it
 * can keep: all the r and x bits the mask allows, and for a file the write bits
 * all on or all off (the read-only attribute). Returns the mode to store, or -1. */
static int sanitize_mode(const exfat_node_t *n, mode_t mode)
{
	mode_t perm = mode & ~(mode_t)EX_UMASK & 0777, cur = node_perm(n);
	if ((perm & 0555) != (cur & 0555)) return -1;
	if (n->is_dir) { if ((perm & 0222) != (0222 & ~(mode_t)EX_UMASK)) return -1; }
	else if ((perm & 0222) && (perm & 0222) != (0222 & ~(mode_t)EX_UMASK)) return -1;
	return (int)perm;
}

static int exfat_setattr(vfs_inode_t *vi, const vfs_iattr_t *a)
{
	exfat_node_t *n = vi->priv;
	exfat_fs_t *fs = n->fs;
	if (a->valid & (ATTR_XATTR_SET | ATTR_XATTR_REMOVE)) return -EOPNOTSUPP;
	/* ids cannot change; setuid, setgid and sticky have nowhere to live: EPERM, as Linux */
	if (((a->valid & ATTR_UID) && a->uid != 0) || ((a->valid & ATTR_GID) && a->gid != 0) ||
	    ((a->valid & ATTR_MODE) && (a->mode & ~(mode_t)0777)))
		return -EPERM;
	if (fs->ro) return -EROFS;
	mutex_lock(&fs->lock);
	if ((a->valid & ATTR_MODE) && !n->is_dir) {
		int m = sanitize_mode(n, a->mode);
		if (m >= 0) n->attr = (m & 0222) ? (uint16_t)(n->attr & ~EX_ATTR_RO) : (uint16_t)(n->attr | EX_ATTR_RO);
	}
	if (a->valid & ATTR_ATIME) {                  /* two seconds, no fraction */
		uint32_t z = 0;
		n->at_s = a->atime;
		ts_clamp(&n->at_s, &z);
		n->at_s &= ~1LL;
	}
	if (a->valid & ATTR_MTIME) { n->mt_s = a->mtime; n->mt_ns = a->mtime_nsec; ts_clamp(&n->mt_s, &n->mt_ns); }
	if (a->valid & ATTR_CTIME) { n->ct_s = a->ctime; n->ct_ns = a->ctime_nsec; }
	else if (a->valid & (ATTR_MODE | ATTR_MTIME)) now_ts(&n->ct_s, &n->ct_ns);
	int r = node_sync(n);
	fill_all(n);
	mutex_unlock(&fs->lock);
	return r;
}

static int exfat_stat(vfs_inode_t *vi, vfs_stat_t *out)
{
	exfat_node_t *n = vi->priv;
	exfat_fs_t *fs = n->fs;
	uint64_t cb = clus_bytes(fs);
	mutex_lock(&fs->lock);
	out->ino = vi->ino; out->mode = vi->mode; out->uid = vi->uid; out->gid = vi->gid;
	out->atime = vi->atime; out->mtime = vi->mtime; out->ctime = vi->ctime;
	out->atime_nsec = vi->atime_nsec; out->mtime_nsec = vi->mtime_nsec; out->ctime_nsec = vi->ctime_nsec;
	out->nlink = n->dead ? 0 : 1;
	if (n->dead && !n->is_dir) out->unlinked = 1;   /* removed, still open: 0, as Linux (fat_stat) */
	out->size = n->size;
	if (n->is_dir && !n->dead) {
		uint32_t subs = 0, i = 0;
		dwalk_t *w = kmalloc(sizeof(*w));
		dent_t *d = kmalloc(sizeof(*d));
		if (w && d) {
			dw_init(w, n);
			while (dir_next(w, &i, d)) if (rd16(d->fe + 4) & EX_ATTR_DIR) subs++;
		}
		kfree(w); kfree(d);
		out->nlink = subs + 2;
	} else if (n->is_dir) out->nlink = 0;
	out->blocks = (uint64_t)n->nclus * cb / 512;
	out->blocks_known = 1;
	out->blksize = (uint32_t)cb;   /* Linux fat/exfat getattr: the cluster */
	mutex_unlock(&fs->lock);
	return 0;
}

static int exfat_statfs(vfs_inode_t *vi, vfs_statfs_t *out)
{
	exfat_fs_t *fs = ((exfat_node_t *)vi->priv)->fs;
	mutex_lock(&fs->lock);
	out->bsize  = clus_bytes(fs);
	out->blocks = fs->clus_count;
	out->bfree  = out->bavail = fs->clus_count - fs->used;
	out->files  = out->ffree = 0;
	/* Linux exfat_statfs: EXFAT_MAX_FILE_LEN * NLS_MAX_CHARSET_SIZE, the most bytes a
	 * 255-unit name can take in any charset; the limit itself is 255 UTF-16 units */
	out->namelen = 255 * 6;
	mutex_unlock(&fs->lock);
	return 0;
}

static int exfat_fsync(vfs_inode_t *in, int how)
{
	exfat_node_t *n = in->priv;
	return n && how < VFS_SYNC_OUT ? block_flush(n->fs->bdev) : 0;
}

static vfs_iops_t exfat_iops = {
	.fsync    = exfat_fsync,
	.lookup   = exfat_lookup,
	.spellings = 1,
	.readdir  = exfat_readdir,
	.create   = exfat_create,
	.mkdir    = exfat_mkdir,
	.unlink   = exfat_unlink,
	.remove   = exfat_remove,
	.rename   = exfat_rename,
	.rename2  = exfat_rename2,
	.truncate = exfat_truncate,
	.setattr  = exfat_setattr,
	.stat     = exfat_stat,
	.statfs   = exfat_statfs,
	.release  = exfat_release,
	/* symlink, link and mknod stay unset: EPERM, as Linux's exfat */
};
/* FIBMAP and swap: the device sector holding byte pos, 0 past the file, as
 * Linux's exfat_aop_bmap. LTP checks a swap file through FIBMAP first; without
 * it the exfat runs of swapon/swapoff broke on a FIEMAP exfat has not either. */
static uint64_t exfat_bmap(vfs_file_t *f, uint64_t pos, void **bdev)
{
	exfat_node_t *n = f->inode->priv;
	exfat_fs_t *fs = n->fs;
	uint32_t cb = clus_bytes(fs);
	mutex_lock(&fs->lock);
	uint32_t c = pos < n->size ? nth_clus(n, pos / cb) : 0;
	mutex_unlock(&fs->lock);
	*bdev = fs->bdev;
	return c ? clus_lba(fs, c) + (pos % cb) / 512 : 0;
}

static vfs_fops_t exfat_file_fops = { .read = exfat_read, .write = exfat_write, .open = exfat_open, .close = exfat_close,
                                      .bmap = exfat_bmap };

/* ── mount ───────────────────────────────────────────────────────────────── */
/* VolumeFlags' dirty bit and PercentInUse, in the boot sector only (the backup is
 * left; neither is in the boot region's checksum) */
static void boot_update(exfat_fs_t *fs, int dirty)
{
	uint8_t bs[512];
	if (fs->ro || rd_sec(fs, 0, bs)) return;
	/* a volume that was dirty when we got it stays so, as Linux's persistent flags */
	wr16(bs + 106, dirty ? fs->vol_flags | EX_VOL_DIRTY : fs->vol_flags);
	bs[112] = fs->used > fs->clus_count ? 0xFF : (uint8_t)((uint64_t)fs->used * 100 / fs->clus_count);
	wr_sec(fs, 0, bs);
}

/* the Up-case table: a run of UTF-16 values, 0xFFFF then a count skipping that many
 * unchanged ones. Its checksum must be right or the volume stays read-only. */
static int load_upcase(exfat_fs_t *fs, uint32_t first, uint64_t size, uint32_t want_sum)
{
	uint8_t sec[512];
	uint32_t sum = 0, idx = 0, skip = 0;
	uint16_t *t = fs->upcase;
	if (!clus_ok(fs, first) || !size || size > 2 * 65536 || (size & 1)) return -1;
	for (uint64_t off = 0; off < size; off += 512) {
		uint64_t n = size - off < 512 ? size - off : 512;
		if (block_read(fs->bdev, clus_lba(fs, first) + off / 512, sec, 1) != 0) return -1;
		for (uint64_t i = 0; i < n; i++) sum = (sum << 31 | sum >> 1) + sec[i];
		for (uint64_t i = 0; i < n; i += 2) {
			uint32_t v = rd16(sec + i);
			if (skip) { idx += v; skip = 0; }
			else if (v == 0xFFFF) skip = 1;
			else if (idx < 65536) t[idx++] = (uint16_t)v;
		}
	}
	return sum == want_sum ? 0 : -1;
}

static void upcase_ascii(exfat_fs_t *fs)
{
	for (uint32_t i = 0; i < 65536; i++) fs->upcase[i] = (uint16_t)i;
	for (uint32_t i = 'a'; i <= 'z'; i++) fs->upcase[i] = (uint16_t)(i - 32);
}

/* clusters in use, from the bitmap */
static int count_used(exfat_fs_t *fs)
{
	uint8_t *b = kmalloc_buf(RUN_MAX);
	uint32_t used = 0, bit = 0;
	if (!b) return -ENOMEM;
	for (uint32_t s = 0; s < fs->bm_secs && bit < fs->clus_count; s += RUN_MAX / 512) {
		uint32_t k = fs->bm_secs - s < RUN_MAX / 512 ? fs->bm_secs - s : RUN_MAX / 512;
		if (block_read(fs->bdev, fs->bm_lba + s, b, k) != 0) { kfree(b); return -EIO; }
		for (uint32_t i = 0; i < k * 4096 && bit < fs->clus_count; i++, bit++)
			used += (b[i >> 3] >> (i & 7)) & 1;
	}
	kfree(b);
	fs->used = used;
	return 0;
}

/* The bitmap and the Up-case table are named by entries of the root directory.
 * Without a good one of each the volume is read-only. */
static void load_meta(exfat_fs_t *fs, exfat_node_t *root)
{
	dwalk_t w;
	uint8_t e[32];
	int bm = 0, uc = 0;
	dw_init(&w, root);
	upcase_ascii(fs);                             /* what the table does not name stays as it is */
	for (uint32_t i = 0; dw_get(&w, i, e) == 0 && e[0] != 0x00; i++) {
		if (e[0] == 0x81 && !bm && !(e[1] & 1)) {
			uint32_t c = rd32(e + 20);
			uint64_t sz = rd64(e + 24);
			if (clus_ok(fs, c) && sz >= ((uint64_t)fs->clus_count + 7) / 8 && sz <= 0xFFFFFFFFull) {
				fs->bm_lba = clus_lba(fs, c);
				fs->bm_secs = (uint32_t)(((uint64_t)fs->clus_count + 4095) / 4096);
				bm = count_used(fs) == 0;
			}
		} else if (e[0] == 0x82 && !uc) uc = load_upcase(fs, rd32(e + 20), rd64(e + 24), rd32(e + 4)) == 0;
	}
	if (!uc) upcase_ascii(fs);
	if (!bm || !uc) {
		kprintf(KERN_WARN "exfat: %s missing or damaged, read-only\n", bm ? "up-case table" : "allocation bitmap");
		fs->ro = 1;
	}
}

static void exfat_kill_sb(void *priv)
{
	exfat_fs_t *fs = priv;
	mutex_lock(&fs->lock);
	if (fs->marked) boot_update(fs, 0);
	mutex_unlock(&fs->lock);
}

/* the root's size is the length of its chain, which no entry records */
static int root_init(exfat_fs_t *fs, exfat_node_t *rn)
{
	uint32_t n = 0, c = fs->root_clus;
	while (clus_ok(fs, c) && n <= fs->clus_count) { n++; c = fat_next(fs, c); }
	if (!n || n > fs->clus_count) return -1;
	rn->fs = fs; rn->is_dir = 1; rn->attr = EX_ATTR_DIR;
	rn->first = fs->root_clus; rn->nclus = n;
	rn->size = rn->valid = (uint64_t)n * clus_bytes(fs);
	now_ts(&rn->mt_s, &rn->mt_ns);
	rn->at_s = rn->cr_s = rn->ct_s = rn->mt_s; rn->ct_ns = rn->cr_ns = rn->mt_ns;
	return 0;
}

static int boot_geometry(exfat_fs_t *fs, const uint8_t *bs)
{
	uint32_t sec_shift = bs[108], clus_shift = bs[109];
	if (memcmp(bs + 3, "EXFAT   ", 8) != 0 || bs[510] != 0x55 || bs[511] != 0xAA) return -1;
	if (sec_shift < 9 || sec_shift > 12 || sec_shift + clus_shift > 25) return -1;
	fs->sec_shift  = sec_shift;
	fs->clus_shift = clus_shift;
	fs->fat_lba    = (uint64_t)rd32(bs + 80) << (sec_shift - 9);
	fs->heap_lba   = (uint64_t)rd32(bs + 88) << (sec_shift - 9);
	fs->clus_count = rd32(bs + 92);
	fs->root_clus  = rd32(bs + 96);
	fs->vol_flags  = rd16(bs + 106);
	return clus_ok(fs, fs->root_clus) ? 0 : -1;
}

int exfat_mount(vfs_mount_t *mnt, void *data)
{
	block_device_t *bdev = data;
	uint8_t bs[512];
	if (!bdev || block_read(bdev, 0, bs, 1) != 0) return -1;
	exfat_fs_t *fs = kmalloc(sizeof(*fs));
	exfat_node_t *rn = kmalloc(sizeof(*rn));
	uint16_t *up_tbl = kmalloc(65536 * sizeof(uint16_t));
	vfs_inode_t *root = NULL;
	if (!fs || !rn || !up_tbl || boot_geometry(fs, bs) != 0) goto bad;
	fs->bdev = bdev;
	fs->ro = bdev->ro != 0;
	fs->lock = (mutex_t)MUTEX_INIT;
	fs->vn_lock = (spinlock_t)SPINLOCK_INIT;
	fs->bm_cur = ~0u;
	fs->next_free = 2;
	fs->reap_at = 64;
	fs->upcase = up_tbl;
	if (root_init(fs, rn)) goto bad;
	fs->root = rn; fs->all = rn; fs->nnodes = 1;
	load_meta(fs, rn);
	root = node_vnode(rn);
	vfs_dentry_t *rd = root ? vfs_dentry_create(NULL, "/", root) : NULL;
	if (!rd) goto bad;
	mnt->root = rd;
	mnt->priv = fs;
	mnt->kill_sb = exfat_kill_sb;
	if (fs->ro) mnt->flags |= MS_RDONLY;
	if (fs->vol_flags & EX_VOL_DIRTY) kprintf(KERN_WARN "exfat: %s: not cleanly unmounted, run fsck.exfat\n", bdev->name);
	kprintf(KERN_INFO "exfat: %u clusters of %u bytes\n", fs->clus_count, clus_bytes(fs));
	return 0;
bad:
	kfree(root); kfree(up_tbl); kfree(rn); kfree(fs);
	return -1;
}

void exfat_register(void)
{
	static vfs_fstype_t type = { .name = "exfat", .props = FS_ON_DISK, .fill = exfat_mount };
	vfs_register_fstype(&type);
}
