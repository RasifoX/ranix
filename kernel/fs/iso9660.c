/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * ISO 9660 (ECM-119) — the CD/DVD filesystem, read-only. Linux mounts this for
 * every optical medium and many install images; Ranix reads it so a data CD or
 * an ISO attached as a disk is browsable.
 *
 * Layout: 2048-byte logical sectors; the Primary Volume Descriptor sits at
 * sector 16 and points at the root directory record. Each directory is a packed
 * run of variable-length records; a file's data is one contiguous extent. We
 * decode plain 8.3 names (strip the ";1" version, lowercase) — enough to read a
 * standard image.
 */
#include <kernel/vfs.h>
#include <kernel/block.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/hal.h>
#include <kernel/errno.h>

#ifndef S_IFDIR
#define S_IFDIR 0040000
#define S_IFREG 0100000
#endif

#define ISO_SECTOR 2048

/* One mounted disc. Each of its inodes holds it, so it is there for a file still
 * open after the last mount that showed it is gone. */
typedef struct {
	block_device_t *bdev;
	uint32_t        blocks;   /* the volume's size, in sectors */
	uint32_t        refs;     /* mounts and inodes */
	uint32_t        mounts;   /* the mounts showing it (binds, namespace copies) */
	vfs_dentry_t   *root;
} iso_fs_t;

#define ISO_REC_HDR 33   /* a directory record before its name */
typedef struct { iso_fs_t *fs; uint32_t extent; uint32_t size; int is_dir; } iso_priv_t;

static vfs_iops_t iso_dir_iops, iso_file_iops;
static vfs_fops_t iso_file_fops;

static void iso_put(iso_fs_t *fs)
{
	if (atomic_sub_fetch32(&fs->refs, 1) == 0) kfree(fs);
}

static void iso_get_sb(void *priv)
{
	iso_fs_t *fs = priv;
	atomic_fetch_add32(&fs->refs, 1);
	atomic_fetch_add32(&fs->mounts, 1);
}

static void iso_kill_sb(void *priv)
{
	iso_fs_t *fs = priv;
	if (atomic_sub_fetch32(&fs->mounts, 1) == 0) vfs_dentry_free_tree(fs->root, 1);
	iso_put(fs);
}

static uint32_t rd32le(const uint8_t *p) { return p[0] | (p[1]<<8) | (p[2]<<16) | ((uint32_t)p[3]<<24); }
static uint16_t rd16le(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

/* read one 2048-byte ISO sector (= 4 of the 512-byte block-device sectors) */
static int iso_rd(iso_fs_t *fs, uint64_t iso_sec, uint8_t *buf)
{
	return block_read(fs->bdev, iso_sec * 4, buf, 4);
}

static vfs_inode_t *iso_make_inode(iso_fs_t *fs, uint32_t extent, uint32_t size, int is_dir)
{
	vfs_inode_t *vi = kmalloc(sizeof(*vi));
	if (!vi) return NULL;
	iso_priv_t *pv = kmalloc(sizeof(*pv));
	if (!pv) { kfree(vi); return NULL; }
	memset(vi, 0, sizeof(*vi));
	pv->fs = fs; pv->extent = extent; pv->size = size; pv->is_dir = is_dir;
	vi->ino = extent; vi->size = size; vi->nlink = 1; vi->refcount = 1; vi->priv = pv;
	vi->mode = is_dir ? (S_IFDIR | 0555) : (S_IFREG | 0444);
	vi->i_sb = fs;
	vi->iops = is_dir ? &iso_dir_iops : &iso_file_iops;
	vi->fops = is_dir ? NULL : &iso_file_fops;
	atomic_fetch_add32(&fs->refs, 1);   /* iso_release lets go */
	return vi;
}

static void iso_release(vfs_inode_t *in)
{
	iso_put(in->i_sb);
}

static int iso_statfs(vfs_inode_t *in, vfs_statfs_t *out)
{
	const iso_fs_t *fs = in->i_sb;
	memset(out, 0, sizeof(*out));
	out->bsize   = ISO_SECTOR;
	out->blocks  = fs->blocks;
	out->namelen = 255;
	return 0;
}

/* Normalise an ISO directory-record name into out: strip ";version", drop a
 * trailing '.', lowercase; a '/', which no name may hold, reads as '.'. Returns 0
 * for what the caller skips: the "." (0x00) and ".." (0x01) self entries, and a
 * name that comes to nothing or to one of those two. */
static int iso_name(const uint8_t *rec, char *out)
{
	uint8_t nl = rec[32];
	const uint8_t *nm = rec + 33;
	if (nl == 1 && (nm[0] == 0x00 || nm[0] == 0x01)) return 0;   /* . / .. */
	int n = 0;
	for (int i = 0; i < nl && n < 64; i++) {
		char c = nm[i];
		if (c == ';') break;
		if (c >= 'A' && c <= 'Z') c += 32;
		if (c == '/') c = '.';
		out[n++] = c;
	}
	while (n > 0 && out[n-1] == '.') n--;   /* trailing dot */
	out[n] = '\0';
	return n;
}

/* Walk a directory extent, calling cb(name, record, arg) per real entry.
 * 1 when cb stopped it, 0 at the end, -EIO for a directory that cannot be
 * read or holds a record too short for its own name (as Linux's isofs). */
static int iso_walk(iso_fs_t *fs, uint32_t extent, uint32_t size,
                    int (*cb)(const char *, const uint8_t *, void *), void *arg)
{
	uint8_t sec[ISO_SECTOR];
	for (uint64_t s = 0; s * ISO_SECTOR < size; s++) {
		if (iso_rd(fs, extent + s, sec) != 0) return -EIO;
		uint32_t off = 0;
		while (off < ISO_SECTOR) {
			const uint8_t *rec = sec + off;
			uint8_t len = rec[0];
			if (len == 0) break;                 /* rest of sector is padding */
			if (off + len > ISO_SECTOR) break;
			if (len < ISO_REC_HDR || ISO_REC_HDR + rec[32] > len) return -EIO;
			char name[72];
			if (iso_name(rec, name)) {
				if (cb(name, rec, arg)) return 1;
			}
			off += len;
		}
	}
	return 0;
}

struct iso_lookup_ctx { iso_fs_t *fs; const char *want; vfs_inode_t *res; };
static int iso_lookup_cb(const char *name, const uint8_t *rec, void *arg)
{
	struct iso_lookup_ctx *c = arg;
	if (strcmp(name, c->want) != 0) return 0;
	c->res = iso_make_inode(c->fs, rd32le(rec + 2), rd32le(rec + 10), (rec[25] & 0x02) != 0);
	return 1;
}
static vfs_inode_t *iso_lookup(vfs_inode_t *dir, const char *name)
{
	iso_priv_t *pv = dir->priv;
	struct iso_lookup_ctx c = { pv->fs, name, NULL };
	iso_walk(pv->fs, pv->extent, pv->size, iso_lookup_cb, &c);
	return c.res;
}

struct iso_rd_ctx { uint32_t want, cur; vfs_dirent_t *out; int found; };
static int iso_readdir_cb(const char *name, const uint8_t *rec, void *arg)
{
	struct iso_rd_ctx *c = arg;
	if (c->cur == c->want) {
		c->out->ino      = rd32le(rec + 2);
		c->out->mode     = (rec[25] & 0x02) ? (S_IFDIR | 0555) : (S_IFREG | 0444);
		c->out->next_off = c->want + 1;
		size_t l = strlen(name); if (l > 255) l = 255;
		memcpy(c->out->name, name, l); c->out->name[l] = '\0';
		c->found = 1; return 1;
	}
	c->cur++; return 0;
}
static int iso_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	iso_priv_t *pv = dir->priv;
	struct iso_rd_ctx c = { idx, 0, out, 0 };
	int r = iso_walk(pv->fs, pv->extent, pv->size, iso_readdir_cb, &c);
	return c.found ? 0 : r < 0 ? r : -1;
}

static ssize_t iso_read(vfs_file_t *f, void *buf, size_t len)
{
	iso_priv_t *pv = f->inode->priv;
	if ((uint64_t)f->pos >= pv->size) return 0;
	if (f->pos + len > pv->size) len = pv->size - f->pos;
	uint8_t sec[ISO_SECTOR];
	size_t done = 0;
	while (done < len) {
		uint64_t pos = f->pos + done;
		uint32_t s   = (uint32_t)(pos / ISO_SECTOR);
		uint32_t soff = (uint32_t)(pos % ISO_SECTOR);
		if (iso_rd(pv->fs, (uint64_t)pv->extent + s, sec) != 0) {
			if (!done) return -EIO;
			break;
		}
		uint32_t n = ISO_SECTOR - soff;
		if (n > len - done) n = (uint32_t)(len - done);
		if (fop_copy_to((uint8_t *)buf + done, sec + soff, n) != 0) {
			if (!done) return -EFAULT;
			break;
		}
		done += n;
	}
	f->pos += (off_t)done;
	return (ssize_t)done;
}

static vfs_iops_t iso_dir_iops  = { .lookup = iso_lookup, .readdir = iso_readdir, .statfs = iso_statfs, .release = iso_release };
static vfs_iops_t iso_file_iops = { .statfs = iso_statfs, .release = iso_release };
static vfs_fops_t iso_file_fops = { .read = iso_read };

int iso9660_mount(vfs_mount_t *mnt, void *data)
{
	block_device_t *bdev = data;
	if (!bdev) return -1;
	uint8_t pvd[ISO_SECTOR];
	iso_fs_t probe = { .bdev = bdev };
	if (iso_rd(&probe, 16, pvd) != 0) return -1;        /* PVD at sector 16 */
	if (pvd[0] != 1 || memcmp(pvd + 1, "CD001", 5) != 0) return -1;
	/* the sector size this driver reads in, and a root record that holds
	 * its own one-byte name */
	if (rd16le(pvd + 128) != ISO_SECTOR || pvd[156] < ISO_REC_HDR + 1) {
		kprintf(KERN_ERR "iso9660: volume descriptor makes no sense\n");
		return -1;
	}
	/* mount(8) asks for a writable one first and takes the hint, as from Linux */
	if (!(mnt->flags & MS_RDONLY)) return -EACCES;
	iso_fs_t *fs = kmalloc(sizeof(*fs));
	if (!fs) return -ENOMEM;
	*fs = (iso_fs_t){ .bdev = bdev, .blocks = rd32le(pvd + 80), .refs = 1, .mounts = 1 };

	const uint8_t *root = pvd + 156;                    /* root directory record */
	uint32_t extent = rd32le(root + 2), size = rd32le(root + 10);
	vfs_inode_t *root_vi = iso_make_inode(fs, extent, size, 1);
	if (!root_vi) { iso_put(fs); return -ENOMEM; }
	fs->root = vfs_dentry_create(NULL, "/", root_vi);
	if (!fs->root) { vfs_inode_free(root_vi); iso_put(fs); return -ENOMEM; }
	mnt->root    = fs->root;
	mnt->priv    = fs;
	mnt->get_sb  = iso_get_sb;
	mnt->kill_sb = iso_kill_sb;
	mnt->ro_lock = MNT_RO_FS;
	kprintf(KERN_DEBUG "iso9660: mounted (root extent=%u size=%u)\n", extent, size);
	return 0;
}

void iso9660_register(void)
{
	static vfs_fstype_t types[] = {
		{ .name = "iso9660", .props = FS_ON_DISK, .fill = iso9660_mount },
		{ .name = "iso", .props = FS_ON_DISK, .fill = iso9660_mount },
	};
	for (size_t i = 0; i < sizeof types / sizeof types[0]; i++) vfs_register_fstype(&types[i]);
}
