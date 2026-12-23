/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * ISO 9660: the filesystem of CDs and DVDs, of install images and of the disk a
 * cloud hands a new machine its configuration on. Read-only. Written after
 * ECMA-119 (the format), IEEE P1281 and P1282 (SUSP and Rock Ridge, 1.12) and
 * the Joliet specification.
 *
 * A disc can name its files in three ways, and the best one there is used, as
 * on Linux: Rock Ridge (POSIX names, modes, owners, links and devices, beside
 * each plain name), else Joliet (a second tree of directories, with Unicode
 * names), else the plain names, in lower case and without the ";1" version.
 *
 * A directory is a run of records in sectors of 2048 bytes, each saying where
 * its file's data lies; a file over 4 GB has one record per extent. Every length
 * read is checked against what holds it: a disc comes from anywhere.
 */
#include <kernel/vfs.h>
#include <kernel/block.h>
#include <kernel/errno.h>
#include <kernel/kout.h>
#include <kernel/kprintf.h>
#include <kernel/hal.h>
#include <kernel/sync.h>
#include <kernel/fs/devfs.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/fsopts.h>
#include <kernel/lib/string.h>
#include <uapi/limits.h>

#define ISO_SHIFT      11                    /* a sector, log2 */
#define ISO_SECTOR     (1u << ISO_SHIFT)
#define DISK_PER_ISO   (ISO_SECTOR / BLOCK_SIZE)
#define ISO_DESC_FIRST 16                    /* the sector of the first volume descriptor */
#define ISO_DESC_MAX   64                    /* how many are looked through */
#define ISO_CACHE      64                    /* sectors of directories kept, per filesystem */
#define ISO_BOUNCE     (128u * 1024)         /* file data read in one go */
#define ISO_DIR_MAX    (1u << 30)            /* no real directory comes near */
#define ISO_CE_MAX     32                    /* continuation areas followed for one record */
#define XA_LEN         14                    /* a CD-ROM XA disc's attributes, before Rock Ridge's entries */

/* a volume descriptor: byte offsets (ECMA-119 8.4) */
#define VD_TYPE     0
#define VD_ID       1
#define VD_BLOCKS   80
#define VD_ESCAPE   88
#define VD_BLKSIZE  128
#define VD_ROOT     156
enum { VD_PRIMARY = 1, VD_SUPPLEMENTARY = 2, VD_END = 255 };

/* a directory record (ECMA-119 9.1) */
#define REC_XATTR    1
#define REC_EXTENT   2
#define REC_SIZE     10
#define REC_DATE     18
#define REC_FLAGS    25
#define REC_NAMELEN  32
#define REC_NAME     33
#define REC_HIDDEN   0x01
#define REC_DIR      0x02
#define REC_ASSOC    0x04
#define REC_MORE     0x80                    /* the file goes on in the next record */

/* what a component of a Rock Ridge symlink stands for */
#define SL_CONTINUE  0x01
#define SL_DOT       0x02
#define SL_DOTDOT    0x04
#define SL_ROOT      0x08

typedef struct {
	int      norock, nojoliet, relaxed, hide, showassoc, rawnames, override;
	int      uid_set, gid_set, mode_set, dmode_set, sbsector_set, session_set, check_set;
	uint32_t uid, gid, mode, dmode, sbsector, session;
	char     map;
} iso_opts_t;

typedef struct { uint64_t sector; uint32_t used; uint8_t *data; } iso_buf_t;

typedef struct {
	block_device_t *bd;
	uint32_t        refs;                /* mounts and inodes: a file open after the last mount is gone still reads */
	uint32_t        mounts;              /* those showing it: binds and namespace copies too */
	vfs_dentry_t   *root;
	iso_opts_t      opt;
	int             rock;                /* records are looked at for Rock Ridge's entries */
	int             joliet;              /* the names are Joliet's, and there is no Rock Ridge then */
	uint32_t        skip;                /* bytes before those entries in a record (SP) */
	int             blk_shift;           /* a logical block, log2: what extents count in */
	uint32_t        blocks;              /* the volume's, in logical blocks */
	mutex_t         lock;                /* cache, area */
	uint32_t        tick;
	iso_buf_t       cache[ISO_CACHE];
	uint8_t         area[ISO_SECTOR];    /* a continuation area being read */
} iso_sb_t;

typedef struct { uint64_t at; uint32_t size; } iso_run_t;   /* at: bytes from the start of the disc */

/* an inode's priv, one block that goes with it; a symlink's is its text */
typedef struct {
	uint32_t  hint;                      /* a directory: where the last name was found, the next is near */
	uint32_t  nrun;
	iso_run_t run[];
} iso_node_t;

/* a directory record and where it lies in its directory */
typedef struct { uint32_t pos, next; uint8_t b[256]; } iso_rec_t;

/* one name of a directory, with all its records say of it */
typedef struct {
	char     name[256];
	size_t   len;
	mode_t   mode;
	uid_t    uid;
	gid_t    gid;
	uint32_t nlink;
	dev_t    rdev;
	int64_t  atime, mtime, ctime;
	uint64_t at;                         /* its data */
	uint32_t size;
	uint64_t ino;
	int      moved;                      /* a directory shown only where it was moved from (RE) */
	uint32_t child;                      /* the block it was moved to (CL), 0: none */
	char    *target;                     /* PATH_MAX for a symlink's text, or NULL: not wanted */
} iso_ent_t;

static vfs_iops_t iso_dir_iops, iso_file_iops, iso_link_iops;
static vfs_fops_t iso_file_fops;

static uint32_t rd32le(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16le(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

/* ── the disc ────────────────────────────────────────────── */

static int disc_read(iso_sb_t *sb, uint64_t sector, void *buf)
{
	return block_read(sb->bd, sector * DISK_PER_ISO, buf, DISK_PER_ISO) == 0 ? 0 : -EIO;
}

/* A sector of a directory, kept for the next look: NULL when it cannot be read.
 * Good until the lock is dropped or another sector is asked for. Caller holds
 * sb->lock. */
static const uint8_t *iso_sector(iso_sb_t *sb, uint64_t sector)
{
	iso_buf_t *old = &sb->cache[0];
	for (int i = 0; i < ISO_CACHE; i++) {
		iso_buf_t *c = &sb->cache[i];
		if (c->data && c->used && c->sector == sector) { c->used = ++sb->tick; return c->data; }
		if (c->used < old->used) old = c;
	}
	if (!old->data && !(old->data = kmalloc(ISO_SECTOR))) return NULL;
	old->used = 0;
	if (disc_read(sb, sector, old->data)) return NULL;
	old->sector = sector;
	old->used   = ++sb->tick;
	return old->data;
}

/* The record at pos in the directory whose data is d, or the first after it: 1;
 * 0 at the end; -EIO for one that cannot be read or does not fit its own
 * length. Caller holds sb->lock. */
static int rec_next(iso_sb_t *sb, const iso_run_t *d, uint64_t pos, iso_rec_t *r)
{
	while (pos < d->size) {
		uint64_t at = d->at + pos;
		const uint8_t *s = iso_sector(sb, at >> ISO_SHIFT);
		if (!s) return -EIO;
		uint32_t off = (uint32_t)(at & (ISO_SECTOR - 1)), len = s[off];
		if (!len) {   /* no record crosses a sector: the rest of this one is empty */
			pos += ISO_SECTOR - off;
			continue;
		}
		if (off + len > ISO_SECTOR || len <= REC_NAME || (uint32_t)REC_NAME + s[off + REC_NAMELEN] > len) return -EIO;
		memcpy(r->b, s + off, len);
		r->pos  = (uint32_t)pos;
		r->next = (uint32_t)pos + len;
		return 1;
	}
	return 0;
}

static uint64_t rec_data(const iso_sb_t *sb, const uint8_t *b)
{
	return ((uint64_t)rd32le(b + REC_EXTENT) + b[REC_XATTR]) << sb->blk_shift;
}

/* the entries a directory begins with, for itself and its parent */
static int rec_is_dot(const uint8_t *b)
{
	return b[REC_NAMELEN] == 1 && b[REC_NAME] <= 1;
}

/* ── times ───────────────────────────────────────────────── */

static int64_t civil_seconds(int year, int mon, int day, int h, int m, int s)
{
	static const uint16_t before[] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
	if (mon < 1 || mon > 12 || year < 1900) return 0;
	int y = mon > 2 ? year : year - 1;   /* the last leap day that has passed */
	int64_t days = 365LL * (year - 1970) + (y / 4 - 1969 / 4) - (y / 100 - 1969 / 100) + (y / 400 - 1969 / 400) +
	               before[mon - 1] + day - 1;
	return days * 86400 + h * 3600 + m * 60 + s;
}

/* seven bytes, the year from 1900; the last is the zone, in quarters of an hour
 * east of Greenwich, and what does not name one is taken for zero, as Linux */
static int64_t date7(const uint8_t *p)
{
	int zone = (int8_t)p[6];
	if (zone < -52 || zone > 52) zone = 0;
	return civil_seconds(1900 + p[0], p[1], p[2], p[3], p[4], p[5]) - zone * 15 * 60;
}

static int digits(const uint8_t *p, int n)
{
	int v = 0;
	while (n--) v = v * 10 + (*p >= '0' && *p <= '9' ? *p - '0' : 0), p++;
	return v;
}

/* seventeen: digits, hundredths, the zone */
static int64_t date17(const uint8_t *p)
{
	int zone = (int8_t)p[16];
	if (zone < -52 || zone > 52) zone = 0;
	return civil_seconds(digits(p, 4), digits(p + 4, 2), digits(p + 6, 2), digits(p + 8, 2), digits(p + 10, 2),
	                     digits(p + 12, 2)) - zone * 15 * 60;
}

/* ── names ───────────────────────────────────────────────── */

/* The plain name: lower case, the version ";1" gone and with it the dot of an
 * empty extension; any other ';' and a '/' become dots. map=off: as it is. */
static void name_plain(const iso_sb_t *sb, const uint8_t *s, size_t n, iso_ent_t *e)
{
	size_t k = 0;
	for (size_t i = 0; i < n; i++) {
		char c = (char)s[i];
		if (!sb->opt.rawnames) {
			size_t left = n - i;
			if (c == ';' && left == 2 && s[i + 1] == '1') break;
			if (c == '.' && left == 3 && s[i + 1] == ';' && s[i + 2] == '1') break;
			if (c >= 'A' && c <= 'Z') c = (char)(c + 'a' - 'A');
			if (c == ';') c = '.';
		}
		e->name[k++] = c == '/' ? '.' : c;
	}
	e->len = k;
}

static size_t put_utf8(char *o, uint32_t c)
{
	if (c < 0x80) { o[0] = (char)c; return 1; }
	if (c < 0x800) { o[0] = (char)(0xC0 | c >> 6); o[1] = (char)(0x80 | (c & 63)); return 2; }
	if (c < 0x10000) {
		o[0] = (char)(0xE0 | c >> 12); o[1] = (char)(0x80 | (c >> 6 & 63)); o[2] = (char)(0x80 | (c & 63));
		return 3;
	}
	o[0] = (char)(0xF0 | c >> 18); o[1] = (char)(0x80 | (c >> 12 & 63));
	o[2] = (char)(0x80 | (c >> 6 & 63)); o[3] = (char)(0x80 | (c & 63));
	return 4;
}

/* The Joliet name: UTF-16, high byte first; without ";1" and dots at its end */
static void name_joliet(const uint8_t *s, size_t n, iso_ent_t *e)
{
	size_t k = 0;
	for (size_t i = 0; i + 1 < n && k + 4 < sizeof e->name; i += 2) {
		uint32_t c = (uint32_t)s[i] << 8 | s[i + 1];
		if (c >= 0xD800 && c < 0xDC00 && i + 3 < n && s[i + 2] >= 0xDC && s[i + 2] < 0xE0) {
			c = 0x10000 + ((c - 0xD800) << 10) + ((uint32_t)(s[i + 2] - 0xDC) << 8 | s[i + 3]);
			i += 2;
		} else if (c >= 0xD800 && c < 0xE000) {
			c = 0xFFFD;   /* half of a pair */
		}
		if (!c) break;
		k += put_utf8(e->name + k, c == '/' ? '.' : c);
	}
	if (k > 2 && e->name[k - 1] == '1' && e->name[k - 2] == ';') k -= 2;
	while (k > 1 && e->name[k - 1] == '.') k--;
	e->len = k;
}

/* ── Rock Ridge ──────────────────────────────────────────── */

/* the reading of one record's system use entries */
typedef struct {
	iso_sb_t  *sb;
	iso_ent_t *e;
	int        found;                    /* RR_ENTRIES: some of its own were there; RR_SAID: the disc says it has it (ER) */
	int        named;                    /* a name was: it replaces the plain one */
	int        joined;                   /* the symlink's next component belongs to the last */
	size_t     tlen;                     /* of the symlink's text */
	uint32_t   ce_block, ce_off, ce_len; /* where the entries go on */
} susp_t;

static void rr_name(susp_t *x, const uint8_t *p, size_t n)
{
	iso_ent_t *e = x->e;
	if (n < 5 || (p[4] & 0x06)) return;   /* "." and ".." go by themselves */
	if (!x->named) e->len = 0;
	x->named = 1;
	for (size_t i = 5; i < n && p[i]; i++)
		if (e->len + 1 < sizeof e->name) e->name[e->len++] = (char)p[i];
}

static void target_add(susp_t *x, const char *s, size_t n)
{
	for (size_t i = 0; i < n && x->tlen + 1 < PATH_MAX; i++) x->e->target[x->tlen++] = s[i];
}

/* a symlink's components, {flags, length, text} each */
static void rr_symlink(susp_t *x, const uint8_t *p, size_t n)
{
	if (!x->e->target) return;
	for (size_t i = 5; i + 2 <= n;) {
		uint8_t fl = p[i], len = p[i + 1];
		if (i + 2 + len > n) return;
		if (!x->joined && x->tlen && x->e->target[x->tlen - 1] != '/') target_add(x, "/", 1);
		if (fl & SL_ROOT) { x->tlen = 0; target_add(x, "/", 1); }
		else if (fl & SL_DOTDOT) target_add(x, "..", 2);
		else if (fl & SL_DOT) target_add(x, ".", 1);
		else target_add(x, (const char *)p + i + 2, len);
		x->joined = fl & SL_CONTINUE;
		i += 2u + len;
	}
}

/* the times it has, in the order of their bits: made, changed, read, its
 * attributes changed (then backup, expiry, effect: not kept) */
static void rr_times(susp_t *x, const uint8_t *p, size_t n)
{
	size_t each = n > 4 && (p[4] & 0x80) ? 17 : 7, i = 5;
	for (int bit = 0; n > 4 && bit < 4; bit++) {
		if (!(p[4] >> bit & 1)) continue;
		if (i + each > n) return;
		int64_t t = each == 17 ? date17(p + i) : date7(p + i);
		if (bit == 1) x->e->mtime = t;
		else if (bit == 2) x->e->atime = t;
		else x->e->ctime = t;
		i += each;
	}
}

static void rr_posix(susp_t *x, const uint8_t *p, size_t n)
{
	if (n < 36) return;
	mode_t m = (mode_t)rd32le(p + 4);
	if (S_ISREG(m) || S_ISDIR(m) || S_ISLNK(m) || S_ISCHR(m) || S_ISBLK(m) || S_ISFIFO(m) || S_ISSOCK(m))
		x->e->mode = m & 0177777;
	x->e->nlink = rd32le(p + 12);
	x->e->uid   = rd32le(p + 20);
	x->e->gid   = rd32le(p + 28);
}

static void rr_device(susp_t *x, const uint8_t *p, size_t n)
{
	if (n < 20) return;
	uint32_t hi = rd32le(p + 4), lo = rd32le(p + 12);
	if (!hi && lo > 0xff) { hi = lo >> 8; lo &= 0xff; }   /* both in one, as some write them */
	x->e->rdev = (dev_t)sdev_encode(SDEV_MKDEV(hi, lo));
}

#define SIG(a, b) ((a) | (b) << 8)
enum { RR_ENTRIES = 1, RR_SAID = 2 };

/* The entries in p[0..n): {signature, length, version, ...} each. 0: that was the
 * last of them (ST), or the rest is not one. */
static void susp_entries(susp_t *x, const uint8_t *p, size_t n)
{
	while (n >= 4) {
		size_t len = p[2];
		if (len < 4 || len > n) return;
		switch (rd16le(p)) {
		case SIG('S', 'T'): return;
		case SIG('C', 'E'):
			if (len < 28) break;
			x->ce_block = rd32le(p + 4);
			x->ce_off   = rd32le(p + 12);
			x->ce_len   = rd32le(p + 20);
			break;
		case SIG('S', 'P'):
			if (len >= 7 && p[4] == 0xBE && p[5] == 0xEF) x->sb->skip = p[6];
			break;
		case SIG('E', 'R'): x->found |= RR_SAID; break;
		case SIG('R', 'R'): x->found |= RR_ENTRIES; break;
		case SIG('P', 'X'): x->found |= RR_ENTRIES; rr_posix(x, p, len); break;
		case SIG('P', 'N'): rr_device(x, p, len); break;
		case SIG('N', 'M'): x->found |= RR_ENTRIES; rr_name(x, p, len); break;
		case SIG('S', 'L'): rr_symlink(x, p, len); break;
		case SIG('T', 'F'): rr_times(x, p, len); break;
		case SIG('C', 'L'): if (len >= 12) x->e->child = rd32le(p + 4); break;
		case SIG('R', 'E'): x->e->moved = 1; break;
		}
		p += len;
		n -= len;
	}
}

/* All of a record's entries, from its own tail and the areas it leads on to.
 * Caller holds sb->lock. What was found, RR_*. */
static int rr_read(iso_sb_t *sb, const uint8_t *b, uint32_t skip, iso_ent_t *e)
{
	susp_t x = { .sb = sb, .e = e };
	uint32_t from = (uint32_t)REC_NAME + b[REC_NAMELEN] + !(b[REC_NAMELEN] & 1) + skip;
	if (from < b[0]) susp_entries(&x, b + from, b[0] - from);
	for (int hop = 0; x.ce_len && hop < ISO_CE_MAX; hop++) {
		uint64_t at = ((uint64_t)x.ce_block << sb->blk_shift) + x.ce_off;
		uint32_t n = x.ce_len < ISO_SECTOR ? x.ce_len : ISO_SECTOR, got = 0;
		x.ce_len = 0;
		while (got < n) {   /* it may lie across two sectors */
			const uint8_t *s = iso_sector(sb, (at + got) >> ISO_SHIFT);
			uint32_t off = (uint32_t)((at + got) & (ISO_SECTOR - 1)), k = ISO_SECTOR - off;
			if (!s) goto out;
			if (k > n - got) k = n - got;
			memcpy(sb->area + got, s + off, k);
			got += k;
		}
		susp_entries(&x, sb->area, n);
	}
out:
	if (e->target) e->target[x.tlen] = '\0';
	return x.found;
}

/* ── one name ────────────────────────────────────────────── */

/* What the record b says of its file, in *e. Caller holds sb->lock. */
static void ent_base(const iso_sb_t *sb, const uint8_t *b, uint64_t rec_at, iso_ent_t *e)
{
	const iso_opts_t *o = &sb->opt;
	int dir = b[REC_FLAGS] & REC_DIR;
	e->len   = 0;
	e->moved = 0;
	e->child = 0;
	e->rdev  = 0;
	e->nlink = 1;
	e->uid   = o->uid;
	e->gid   = o->gid;
	/* no modes on the disc: readable and, as nothing says it is not a program,
	 * executable for all */
	e->mode  = dir ? S_IFDIR | (o->dmode_set ? o->dmode : 0555) : S_IFREG | (o->mode_set ? o->mode : 0555);
	e->at    = rec_data(sb, b);
	e->size  = rd32le(b + REC_SIZE);
	e->atime = e->mtime = e->ctime = date7(b + REC_DATE);
	/* a directory goes by its own first record, which it is known by from
	 * inside too; a file by the record that names it */
	e->ino   = (dir ? e->at : rec_at) >> 5;
}

/* the mount's options that go over what the disc says */
static void ent_forced(const iso_sb_t *sb, iso_ent_t *e)
{
	const iso_opts_t *o = &sb->opt;
	if (o->uid_set) e->uid = o->uid;
	if (o->gid_set) e->gid = o->gid;
	if (!o->override) return;
	if (S_ISREG(e->mode) && o->mode_set) e->mode = S_IFREG | o->mode;
	if (S_ISDIR(e->mode) && o->dmode_set) e->mode = S_IFDIR | o->dmode;
}

/* A directory moved up out of a tree too deep for the format: its place in the
 * tree holds a plain file that leads to it. It is what its own first record
 * says. 0, or -EIO. */
static int ent_follow(iso_sb_t *sb, iso_ent_t *e)
{
	iso_rec_t r;
	iso_run_t d = { (uint64_t)e->child << sb->blk_shift, ISO_SECTOR };
	if (rec_next(sb, &d, 0, &r) != 1 || !rec_is_dot(r.b)) return -EIO;
	char keep[sizeof e->name];
	size_t len = e->len;
	memcpy(keep, e->name, len);
	ent_base(sb, r.b, d.at, e);
	rr_read(sb, r.b, sb->skip, e);
	e->child = 0;
	e->moved = 0;
	memcpy(e->name, keep, len);
	e->len = len;
	return S_ISDIR(e->mode) ? 0 : -EIO;
}

static int name_usable(iso_ent_t *e)
{
	if (!e->len || (e->name[0] == '.' && (e->len == 1 || (e->len == 2 && e->name[1] == '.')))) return 0;
	for (size_t i = 0; i < e->len; i++)
		if (e->name[i] == '/' || !e->name[i]) return 0;
	e->name[e->len] = '\0';
	return 1;
}

/* The first name shown at or after pos of the directory d, in *e and its record
 * in *r: 1, with *next where the one after it begins; 0 at the end; -EIO.
 * Caller holds sb->lock. */
static int ent_next(iso_sb_t *sb, const iso_run_t *d, uint32_t pos, iso_rec_t *r, iso_ent_t *e, uint32_t *next)
{
	int got;
	for (; (got = rec_next(sb, d, pos, r)) == 1; pos = *next) {
		uint8_t fl = r->b[REC_FLAGS];
		*next = r->next;
		for (iso_rec_t more = *r; more.b[REC_FLAGS] & REC_MORE; *next = more.next)   /* the file's other extents */
			if (rec_next(sb, d, more.next, &more) != 1) break;
		if (rec_is_dot(r->b)) continue;
		if ((fl & REC_ASSOC) && !sb->opt.showassoc) continue;
		if ((fl & REC_HIDDEN) && sb->opt.hide) continue;
		ent_base(sb, r->b, d->at + r->pos, e);
		if (sb->joliet) name_joliet(r->b + REC_NAME, r->b[REC_NAMELEN], e);
		else name_plain(sb, r->b + REC_NAME, r->b[REC_NAMELEN], e);
		if (sb->rock) {
			rr_read(sb, r->b, sb->skip, e);
			if (e->moved) continue;
			if (e->child && ent_follow(sb, e)) continue;
		}
		if (!name_usable(e)) continue;
		ent_forced(sb, e);
		return 1;
	}
	return got;
}

/* ── inodes ──────────────────────────────────────────────── */

/* where a file's data lies: one run, or for a file over 4 GB one per record from
 * r on. Caller holds sb->lock. */
static iso_node_t *node_new(iso_sb_t *sb, const iso_run_t *d, const iso_rec_t *r, const iso_ent_t *e, uint64_t *size)
{
	uint32_t n = 1;
	iso_rec_t more;
	if (r) {
		more = *r;
		while ((more.b[REC_FLAGS] & REC_MORE) && rec_next(sb, d, more.next, &more) == 1) n++;
	}
	iso_node_t *node = kmalloc(sizeof *node + n * sizeof node->run[0]);
	if (!node) return NULL;
	node->hint = 0;
	node->nrun = n;
	node->run[0] = (iso_run_t){ e->at, e->size };
	*size = e->size;
	if (n > 1) more = *r;
	for (uint32_t i = 1; i < n && rec_next(sb, d, more.next, &more) == 1; i++) {
		node->run[i] = (iso_run_t){ rec_data(sb, more.b), rd32le(more.b + REC_SIZE) };
		*size += node->run[i].size;
	}
	return node;
}

/* a FIFO, a device or a socket's name: priv belongs to the pipe or the driver */
static void special_inode(vfs_inode_t *in, dev_t rdev)
{
	if (S_ISFIFO(in->mode)) {
		fifo_init_inode(in);
		in->iops = &iso_file_iops;
		return;
	}
	in->priv_static = 1;
	in->rdev = rdev;
	if (!S_ISSOCK(in->mode)) in->fops = devfs_fops_for_rdev(rdev, &in->priv);
}

static vfs_inode_t *iso_inode(iso_sb_t *sb, const iso_run_t *d, const iso_rec_t *r, const iso_ent_t *e)
{
	vfs_inode_t *in = kmalloc(sizeof *in);
	if (!in) return NULL;
	memset(in, 0, sizeof *in);
	in->ino   = e->ino;
	in->mode  = e->mode;
	in->nlink = e->nlink ? e->nlink : 1;
	in->uid   = e->uid;
	in->gid   = e->gid;
	in->i_sb  = sb;
	in->atime = e->atime;
	in->mtime = e->mtime;
	in->ctime = e->ctime;
	in->refcount = 1;
	in->lookup_copy = 1;
	in->iops  = &iso_file_iops;
	atomic_fetch_add32(&sb->refs, 1);   /* iso_release lets go */
	if (S_ISLNK(e->mode)) {   /* no fops: the walk takes a link with some for a magic one */
		size_t n = e->target ? strlen(e->target) : 0;
		char *t = kmalloc(n + 1);
		if (!t) { vfs_inode_free(in); return NULL; }
		if (n) memcpy(t, e->target, n);
		t[n] = '\0';
		in->size = n;
		in->priv = t;
		in->iops = &iso_link_iops;
		return in;
	}
	if (!S_ISREG(e->mode) && !S_ISDIR(e->mode)) {
		special_inode(in, e->rdev);
		return in;
	}
	uint64_t size = 0;
	iso_node_t *node = node_new(sb, d, S_ISREG(e->mode) ? r : NULL, e, &size);
	if (!node) { vfs_inode_free(in); return NULL; }
	in->size = size;
	in->priv = node;
	if (S_ISDIR(e->mode)) {
		if (node->run[0].size > ISO_DIR_MAX) node->run[0].size = ISO_DIR_MAX;
		in->iops = &iso_dir_iops;
	} else {
		in->fops = &iso_file_fops;
	}
	return in;
}

static char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 'a' - 'A') : c; }

/* Is e the file asked for as name? Joliet's names keep the case they were
 * written in and are found in any, as on Windows, and without the dots at their
 * end; the others only as they are shown (check= says otherwise). */
static int name_is(const iso_sb_t *sb, const iso_ent_t *e, const char *name, size_t n)
{
	if (sb->joliet) while (n > 1 && name[n - 1] == '.') n--;
	if (n != e->len) return 0;
	if (!sb->opt.relaxed) return memcmp(e->name, name, n) == 0;
	for (size_t i = 0; i < n; i++)
		if (lower(e->name[i]) != lower(name[i])) return 0;
	return 1;
}

static vfs_inode_t *iso_lookup(vfs_inode_t *dir, const char *name)
{
	iso_sb_t *sb = dir->i_sb;
	iso_node_t *node = dir->priv;
	const iso_run_t *d = &node->run[0];
	struct { iso_ent_t e; iso_rec_t r; } *w = kmalloc(sizeof *w);
	char *target = sb->rock ? kmalloc_buf(PATH_MAX) : NULL;
	vfs_inode_t *in = NULL;
	size_t n = strlen(name);
	if (!w || (sb->rock && !target)) goto out;
	w->e.target = target;
	mutex_lock(&sb->lock);
	/* from where the last name was found, then from the start up to there: names
	 * are mostly asked for in the order they are listed */
	uint32_t from = node->hint, next = 0;
	for (int part = from ? 0 : 1; part < 2 && !in; part++) {
		uint32_t pos = part ? 0 : from;
		while (ent_next(sb, d, pos, &w->r, &w->e, &next) == 1) {
			if (name_is(sb, &w->e, name, n)) {
				in = iso_inode(sb, d, &w->r, &w->e);
				node->hint = next;
				break;
			}
			pos = next;
			if (part && from && pos >= from) break;
		}
	}
	mutex_unlock(&sb->lock);
out:
	kfree(target);
	kfree(w);
	return in;
}

/* idx: a byte in the directory, 0 its start */
static int iso_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	iso_sb_t *sb = dir->i_sb;
	iso_node_t *node = dir->priv;
	struct { iso_ent_t e; iso_rec_t r; } *w = kmalloc(sizeof *w);
	if (!w) return -ENOMEM;
	w->e.target = NULL;
	uint32_t next = 0;
	mutex_lock(&sb->lock);
	int got = ent_next(sb, &node->run[0], idx, &w->r, &w->e, &next);
	mutex_unlock(&sb->lock);
	if (got == 1) {
		memcpy(out->name, w->e.name, w->e.len + 1);
		out->ino      = w->e.ino;
		out->mode     = w->e.mode;
		out->next_off = next;
	}
	kfree(w);
	return got == 1 ? 0 : got == 0 ? -1 : got;
}

static int iso_stat(vfs_inode_t *in, vfs_stat_t *out)
{
	out->ino     = in->ino;
	out->mode    = in->mode;
	out->nlink   = in->nlink;
	out->uid     = in->uid;
	out->gid     = in->gid;
	out->size    = in->size;
	out->rdev    = in->rdev;
	out->atime   = in->atime;
	out->mtime   = in->mtime;
	out->ctime   = in->ctime;
	out->blksize = ISO_SECTOR;
	return 0;
}

static int iso_readlink(vfs_inode_t *in, char *buf, size_t cap)
{
	size_t n = (size_t)in->size;
	if (n >= cap) return -1;
	memcpy(buf, in->priv, n + 1);
	return 0;
}

static int iso_statfs(vfs_inode_t *in, vfs_statfs_t *out)
{
	const iso_sb_t *sb = in->i_sb;
	memset(out, 0, sizeof *out);
	out->bsize   = 1u << sb->blk_shift;
	out->blocks  = sb->blocks;
	out->namelen = 255;
	return 0;
}

/* ── file data ───────────────────────────────────────────── */

/* where byte pos of the file lies on the disc, and in *left how much from there
 * on is in one piece (0: nowhere) */
static uint64_t run_at(const iso_node_t *node, uint64_t pos, uint64_t *left)
{
	for (uint32_t i = 0; i < node->nrun; i++) {
		const iso_run_t *r = &node->run[i];
		if (pos < r->size) { *left = r->size - pos; return r->at + pos; }
		pos -= r->size;
	}
	*left = 0;
	return 0;
}

static ssize_t iso_read(vfs_file_t *f, void *buf, size_t len)
{
	vfs_inode_t *in = f->inode;
	iso_sb_t *sb = in->i_sb;
	if (f->pos < 0) return -EINVAL;
	if (!len || (uint64_t)f->pos >= in->size) return 0;
	if (len > in->size - (uint64_t)f->pos) len = (size_t)(in->size - (uint64_t)f->pos);
	size_t cap = len + 2 * ISO_SECTOR < ISO_BOUNCE ? len + 2 * ISO_SECTOR : ISO_BOUNCE, done = 0;
	uint8_t *b = kmalloc_buf(cap);
	ssize_t r = 0;
	if (!b) return -ENOMEM;
	while (done < len) {
		uint64_t left, at = run_at(in->priv, (uint64_t)f->pos + done, &left);
		uint64_t lba = (at >> ISO_SHIFT) * DISK_PER_ISO;
		size_t skip = (size_t)(at & (ISO_SECTOR - 1)), n = len - done;
		if (n > left) n = (size_t)left;
		if (n > (cap & ~(size_t)(ISO_SECTOR - 1)) - skip) n = (cap & ~(size_t)(ISO_SECTOR - 1)) - skip;
		uint64_t count = ((skip + n + ISO_SECTOR - 1) >> ISO_SHIFT) * DISK_PER_ISO;
		/* an image may end inside its last sector */
		if (lba < sb->bd->size_blocks && lba + count > sb->bd->size_blocks) count = sb->bd->size_blocks - lba;
		if (!n || count * BLOCK_SIZE < skip + n || block_read(sb->bd, lba, b, count) != 0) { r = -EIO; break; }
		if (fop_copy_to((uint8_t *)buf + done, b + skip, n) != 0) { r = -EFAULT; break; }
		done += n;
	}
	kfree(b);
	f->pos += (off_t)done;
	return done ? (ssize_t)done : r;
}

/* ── mount ───────────────────────────────────────────────── */

static void sb_put(iso_sb_t *sb)
{
	if (atomic_sub_fetch32(&sb->refs, 1) != 0) return;
	for (int i = 0; i < ISO_CACHE; i++) kfree(sb->cache[i].data);
	kfree(sb);
}

static void iso_get_sb(void *priv)
{
	iso_sb_t *sb = priv;
	atomic_fetch_add32(&sb->refs, 1);
	atomic_fetch_add32(&sb->mounts, 1);
}

static void iso_kill_sb(void *priv)
{
	iso_sb_t *sb = priv;
	if (atomic_sub_fetch32(&sb->mounts, 1) == 0) vfs_dentry_free_tree(sb->root, 1);
	sb_put(sb);
}

static void iso_release(vfs_inode_t *in)
{
	sb_put(in->i_sb);
}

static vfs_iops_t iso_dir_iops = {
	.lookup = iso_lookup, .readdir = iso_readdir, .stat = iso_stat, .statfs = iso_statfs, .release = iso_release,
};
static vfs_iops_t iso_file_iops = { .stat = iso_stat, .statfs = iso_statfs, .release = iso_release };
static vfs_iops_t iso_link_iops = {
	.stat = iso_stat, .readlink = iso_readlink, .statfs = iso_statfs, .release = iso_release,
};
static vfs_fops_t iso_file_fops = { .read = iso_read };

/* one option, as Linux's isofs has them; -EINVAL: not one of them */
static int opt_take(iso_opts_t *o, const fsopt_t *a)
{
	static const char *const nothing[] = { "cruft", "utf8", "nocompress", "unhide" };
	uint32_t v;
	if (fsopt_flag(a, "norock")) o->norock = 1;
	else if (fsopt_flag(a, "nojoliet")) o->nojoliet = 1;
	else if (fsopt_flag(a, "hide")) o->hide = 1;
	else if (fsopt_flag(a, "showassoc")) o->showassoc = 1;
	else if (fsopt_flag(a, "overriderockperm")) o->override = 1;
	else if (fsopt_is(a, "uid")) { o->uid_set = 1; return fsopt_num(a, 0, 0xFFFFFFFEu, &o->uid); }
	else if (fsopt_is(a, "gid")) { o->gid_set = 1; return fsopt_num(a, 0, 0xFFFFFFFEu, &o->gid); }
	else if (fsopt_is(a, "mode")) { o->mode_set = 1; return fsopt_num(a, 0, 07777, &o->mode); }
	else if (fsopt_is(a, "dmode")) { o->dmode_set = 1; return fsopt_num(a, 0, 07777, &o->dmode); }
	else if (fsopt_is(a, "sbsector")) { o->sbsector_set = 1; return fsopt_num(a, 0, 0xFFFFFFFFu, &o->sbsector); }
	else if (fsopt_is(a, "session")) { o->session_set = 1; return fsopt_num(a, 0, 99, &o->session); }
	else if (fsopt_is(a, "block")) return fsopt_num(a, 0, 2048, &v) || (v != 512 && v != 1024 && v != 2048) ? -EINVAL : 0;
	else if (fsopt_is(a, "iocharset")) return a->vlen ? 0 : -EINVAL;   /* names are UTF-8 here, whatever is asked */
	else if (fsopt_is(a, "map") && a->vlen) {
		int off = fsopt_val_is(a, "off"), acorn = fsopt_val_is(a, "acorn");
		if (!off && !acorn && !fsopt_val_is(a, "normal")) return -EINVAL;
		o->map = off ? 'o' : acorn ? 'a' : 'n';
		o->rawnames = off;
	} else if (fsopt_is(a, "check") && a->vlen) {
		o->relaxed = a->val[0] == 'r';
		if (!o->relaxed && a->val[0] != 's') return -EINVAL;
		o->check_set = 1;
	} else {
		for (unsigned i = 0; i < sizeof nothing / sizeof nothing[0]; i++)
			if (fsopt_flag(a, nothing[i])) return 0;
		return -EINVAL;
	}
	return 0;
}

static void put_id(kout_t *o, const char *key, int set, uint32_t v)
{
	if (set) { kout_s(o, key); kout_u(o, v); }
}

static void put_mode(kout_t *o, const char *key, int set, uint32_t v)
{
	if (!set) return;
	kout_s(o, key);
	for (int s = 9; s >= 0; s -= 3)
		if (v >> s || !s) kout_c(o, (char)('0' + (v >> s & 7)));
}

/* as /proc/mounts shows them on Linux */
static size_t iso_show(void *priv, char *buf, size_t sz)
{
	const iso_sb_t *sb = priv;
	const iso_opts_t *o = &sb->opt;
	kout_t line, *out = &line;
	kout_init(out, buf, sz);
	kout_s(out, o->norock || sb->joliet ? ",norock" : ",nojoliet");
	if (o->hide) kout_s(out, ",hide");
	if (o->override) kout_s(out, ",overriderockperm");
	if (o->showassoc) kout_s(out, ",showassoc");
	kout_s(out, o->relaxed ? ",check=r" : ",check=s");
	kout_s(out, ",map=");
	kout_c(out, o->map);
	put_id(out, ",session=", o->session_set, o->session);
	put_id(out, ",sbsector=", o->sbsector_set, o->sbsector);
	kout_s(out, ",blocksize=");
	kout_u(out, 1u << sb->blk_shift);
	put_id(out, ",uid=", o->uid_set, o->uid);
	put_id(out, ",gid=", o->gid_set, o->gid);
	put_mode(out, ",dmode=", o->dmode_set, o->dmode);
	put_mode(out, ",fmode=", o->mode_set, o->mode);
	kout_s(out, ",iocharset=utf8");
	return out->len;
}

static const vfs_sb_ops_t iso_sb_ops = { .show = iso_show };

/* The volume descriptors: the first primary one's root record in pri, and in jol
 * that of the first with a Joliet escape sequence (*has_jol). 0 or -errno. */
static int read_descriptors(iso_sb_t *sb, uint8_t pri[34], uint8_t jol[34], int *has_jol)
{
	int found = 0, r = 0;
	uint8_t *d = kmalloc(ISO_SECTOR);
	*has_jol = 0;
	if (!d) return -ENOMEM;
	for (uint32_t i = 0; i < ISO_DESC_MAX; i++) {
		r = disc_read(sb, (uint64_t)sb->opt.sbsector + ISO_DESC_FIRST + i, d);
		if (r || memcmp(d + VD_ID, "CD001", 5) != 0 || d[VD_TYPE] == VD_END) break;
		if (d[VD_TYPE] == VD_PRIMARY && !found) {
			uint32_t bs = rd16le(d + VD_BLKSIZE);
			if (bs != 512 && bs != 1024 && bs != 2048) {
				kprintf(KERN_ERR "iso9660: %s: logical blocks of %u bytes\n", sb->bd->name, bs);
				break;
			}
			sb->blk_shift = bs == 512 ? 9 : bs == 1024 ? 10 : 11;
			sb->blocks = rd32le(d + VD_BLOCKS);
			memcpy(pri, d + VD_ROOT, 34);
			found = 1;
		} else if (d[VD_TYPE] == VD_SUPPLEMENTARY && !*has_jol && d[VD_ESCAPE] == '%' && d[VD_ESCAPE + 1] == '/' &&
		           (d[VD_ESCAPE + 2] == '@' || d[VD_ESCAPE + 2] == 'C' || d[VD_ESCAPE + 2] == 'E')) {
			memcpy(jol, d + VD_ROOT, 34);
			*has_jol = 1;
		}
	}
	kfree(d);
	return found ? 0 : r ? r : -EINVAL;
}

/* What the root directory at top says of itself in its first record, read into *r:
 * its times, and with rock its Rock Ridge entries (RR_*, returned). Where they begin
 * in every other record is said there too (SP), so here they are tried at both
 * places they can be. Caller holds sb->lock. */
static int root_self(iso_sb_t *sb, const iso_run_t *top, int rock, iso_ent_t *e, iso_rec_t *r)
{
	if (rec_next(sb, top, 0, r) != 1 || !rec_is_dot(r->b)) return 0;
	ent_base(sb, r->b, top->at, e);
	int got = rock ? rr_read(sb, r->b, 0, e) : 0;
	return got || !rock ? got : rr_read(sb, r->b, XA_LEN, e);
}

/* The root directory, by the names that will be used. Rock Ridge goes first where
 * the disc says it has it. One that does not say may have its entries all the same:
 * they are looked for unless there is a Joliet tree, as on Linux. */
static vfs_inode_t *root_inode(iso_sb_t *sb, const uint8_t *pri, const uint8_t *jol)
{
	struct { iso_ent_t e; iso_rec_t r; } *w = kmalloc(sizeof *w);
	if (!w) return NULL;
	w->e.target = NULL;
	mutex_lock(&sb->lock);
	iso_run_t top = { rec_data(sb, pri), rd32le(pri + REC_SIZE) };
	ent_base(sb, pri, 0, &w->e);
	sb->rock = !sb->opt.norock;
	int said = root_self(sb, &top, sb->rock, &w->e, &w->r) & RR_SAID;
	if (jol && !sb->opt.nojoliet && !said) {
		sb->joliet = 1;
		sb->rock   = 0;
		top = (iso_run_t){ rec_data(sb, jol), rd32le(jol + REC_SIZE) };
		ent_base(sb, jol, 0, &w->e);
		root_self(sb, &top, 0, &w->e, &w->r);
	}
	w->e.at   = top.at;
	w->e.size = top.size;
	w->e.mode = S_IFDIR | (w->e.mode & 07777);
	w->e.ino  = top.at >> 5;
	ent_forced(sb, &w->e);
	vfs_inode_t *in = iso_inode(sb, NULL, NULL, &w->e);
	mutex_unlock(&sb->lock);
	kfree(w);
	return in;
}

int iso9660_mount(vfs_mount_t *mnt, void *data)
{
	block_device_t *bd = data;
	uint8_t pri[34], jol[34];
	int has_jol, r = -EINVAL;
	if (!bd) return -EINVAL;
	iso_sb_t *sb = kmalloc(sizeof *sb);
	if (!sb) return -ENOMEM;
	memset(sb, 0, sizeof *sb);
	sb->bd   = bd;
	sb->refs = sb->mounts = 1;
	sb->lock = (mutex_t)MUTEX_INIT;
	sb->opt.map = 'n';
	fsopt_t a;
	for (const char *s = mnt->fs_opts; fsopt_next(&s, &a);)
		if (opt_take(&sb->opt, &a)) goto fail;
	r = read_descriptors(sb, pri, jol, &has_jol);
	if (r) goto fail;
	/* as Linux: asked for writable it is EACCES, and mount(8) asks again */
	r = -EACCES;
	if (!(mnt->flags & MS_RDONLY)) goto fail;
	r = -EIO;
	vfs_inode_t *root = root_inode(sb, pri, has_jol ? jol : NULL);
	if (!root) goto fail;
	if (!sb->opt.check_set) sb->opt.relaxed = sb->joliet;
	sb->root = vfs_dentry_create(NULL, "/", root);
	if (!sb->root) { vfs_inode_free(root); r = -ENOMEM; goto fail; }
	mnt->priv      = sb;
	mnt->kill_sb   = iso_kill_sb;
	mnt->get_sb    = iso_get_sb;
	mnt->sb_ops    = &iso_sb_ops;
	mnt->root      = sb->root;
	mnt->ro_lock   = MNT_RO_FS;
	kprintf(KERN_DEBUG "iso9660: %s: %u blocks, %s names\n", bd->name, sb->blocks,
	        sb->rock ? "Rock Ridge" : sb->joliet ? "Joliet" : "plain");
	return 0;
fail:
	sb_put(sb);
	return r;
}

void iso9660_register(void)
{
	static vfs_fstype_t types[] = {
		{ .name = "iso9660", .props = FS_ON_DISK, .fill = iso9660_mount },
		{ .name = "iso", .props = FS_ON_DISK, .fill = iso9660_mount },
	};
	for (size_t i = 0; i < sizeof types / sizeof types[0]; i++) vfs_register_fstype(&types[i]);
}
