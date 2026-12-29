/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/fs/tmpfs.h>
#include <kernel/fscred.h>
#include <kernel/fs/pagefile.h>
#include <kernel/vfs.h>
#include <kernel/vfs_acl.h>
#include <kernel/hal.h>
#include <kernel/proc.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/mmu.h>
#include <kernel/mm/pmm.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/sync.h>
#include <kernel/cgroup.h>
#include <asm/mmu.h>
#include <kernel/fs/devfs.h>
#include <kernel/errno.h>
#include <kernel/lib/namedir.h>

/*
 * tmpfs — in-memory filesystem with size accounting and mount options.
 *
 * Like ramfs (inodes/dirs in the heap, file data in single pages, see
 * pagefile.c) but every mount carries a tmpfs_sb_t tracking byte and inode
 * limits, so writes past size= fail with ENOSPC and statfs reports real
 * free/used. size= accepts a byte count with optional K/M/G suffix; absent it
 * defaults to half of RAM, matching Linux.
 */

typedef struct {
	uint64_t    max_bytes;
	uint64_t    used_bytes;
	uint64_t    max_inodes;
	uint64_t    used_inodes;
	spinlock_t  lock;
	uint32_t    refcount;   /* mounts sharing this sb across cloned namespaces */
	int         noswap;     /* mounted with it: a remount may not turn it on (as Linux) */
	int         dead;       /* last mount gone: the last inode frees the sb */
	vfs_dentry_t *root;
} tmpfs_sb_t;

typedef struct tmpfs_entry {
	namedir_node_t       node;    /* first: a node is its entry */
	char                 name[256];
	vfs_inode_t         *inode;
} tmpfs_entry_t;

/* a directory's names: list in readdir order, hashed once large (namedir) */
typedef struct {
	namedir_t nd;
} tmpfs_dir_t;

#define TENT(n) ((tmpfs_entry_t *)(n))

static uint64_t   next_ino = 1;
static spinlock_t ino_lock = SPINLOCK_INIT;
static spinlock_t dir_lock = SPINLOCK_INIT;
static vfs_iops_t tmpfs_iops;

/* every tmpfs together: /proc/meminfo's Shmem */
static volatile uint64_t tmpfs_all_bytes;

uint64_t tmpfs_used_total(void) { return __atomic_load_n(&tmpfs_all_bytes, __ATOMIC_RELAXED); }

/* charge n bytes against the sb limit; 0 ok, -1 over limit */
static int sb_charge(tmpfs_sb_t *sb, uint64_t n)
{
	uint64_t f = spin_lock_irq(&sb->lock);
	if (sb->used_bytes + n > sb->max_bytes) { spin_unlock_irq(&sb->lock, f); return -1; }
	sb->used_bytes += n;
	__atomic_fetch_add(&tmpfs_all_bytes, n, __ATOMIC_RELAXED);
	spin_unlock_irq(&sb->lock, f);
	return 0;
}

static void sb_uncharge(tmpfs_sb_t *sb, uint64_t n)
{
	uint64_t f = spin_lock_irq(&sb->lock);
	uint64_t give = sb->used_bytes >= n ? n : sb->used_bytes;
	sb->used_bytes -= give;
	__atomic_fetch_sub(&tmpfs_all_bytes, give, __ATOMIC_RELAXED);
	spin_unlock_irq(&sb->lock, f);
}

static int sb_charge_cb(void *sb, uint64_t n) { return sb_charge(sb, n); }
static void sb_uncharge_cb(void *sb, uint64_t n) { sb_uncharge(sb, n); }

static const pagefile_limit_t sb_limit = { sb_charge_cb, sb_uncharge_cb };

static int sb_charge_inode(tmpfs_sb_t *sb)
{
	uint64_t f = spin_lock_irq(&sb->lock);
	if (sb->used_inodes >= sb->max_inodes) { spin_unlock_irq(&sb->lock, f); return -1; }
	sb->used_inodes++;
	spin_unlock_irq(&sb->lock, f);
	return 0;
}

static void sb_uncharge_inode(tmpfs_sb_t *sb)
{
	uint64_t f = spin_lock_irq(&sb->lock);
	if (sb->used_inodes) sb->used_inodes--;
	spin_unlock_irq(&sb->lock, f);
}

/* an inode that got no name */
static void tmpfs_inode_drop(vfs_inode_t *in)
{
	sb_uncharge_inode(in->i_sb);
	vfs_inode_free_xattrs(in);
	kfree(in);
}

static vfs_inode_t *tmpfs_inode_alloc(tmpfs_sb_t *sb, vfs_inode_t *dir, mode_t mode)
{
	gid_t gid = vfs_new_inode_gid(dir ? dir->mode : 0, dir ? dir->gid : 0, &mode);   /* a setgid dir's group */
	if (sb_charge_inode(sb) != 0) return NULL;
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) { sb_uncharge_inode(sb); return NULL; }
	memset(in, 0, sizeof(*in));
	uint64_t f = spin_lock_irq(&ino_lock);
	in->ino = next_ino++;
	spin_unlock_irq(&ino_lock, f);
	in->mode     = mode;
	in->nlink    = 1;
	in->refcount = 1;
	in->cached   = 1;   /* fs-owned: freed via unlink/evict, never by the VFS transient-free path */
	in->i_sb     = sb;
	if (dir) {   /* Linux SHMEM_FL_INHERITED: nodump and noatime pass down */
		in->fsflags = dir->fsflags & (FS_NODUMP_FL | FS_NOATIME_FL);
		in->i_flags = vfs_iflags_from_fl(in->fsflags);
	}
	process_t *p = task_current();
	in->uid = task_fsuid(p);
	in->gid = gid;
	int64_t s, ns; ranix_walltime(&s, &ns);
	in->atime = in->mtime = in->ctime = s;
	in->atime_nsec = in->mtime_nsec = in->ctime_nsec = (uint32_t)ns;
	in->posixacl = 1;
	if (dir && vfs_acl_init(dir, in) != 0) {   /* a default ACL's share, or the umask */
		tmpfs_inode_drop(in);
		return NULL;
	}
	return in;
}

/* ── file ops ────────────────────────────────────────────── */

static vfs_fops_t tmpfs_fops = {
	.open  = pagefile_open,
	.read  = pagefile_read,
	.write = pagefile_write,
	.mmap  = pagefile_mmap,
	.mmap_page = pagefile_mmap_page,   /* mappings fault pages in, holding the file */
	.mmap_pages = pagefile_mmap_pages,
	.punch_hole = pagefile_punch,
	.fallocate = pagefile_fallocate,
	.seek_data = pagefile_seek_data,
	.alloc_bytes = pagefile_alloc_bytes,
	.mmap_cacheable = 1,
};

static vfs_fops_t tmpfs_dir_fops = { 0 };

/* ── inode ops ───────────────────────────────────────────── */

static vfs_inode_t *tmpfs_lookup(vfs_inode_t *dir, const char *name)
{
	if (!S_ISDIR(dir->mode)) return NULL;   /* priv is a file struct, not an entry list */
	tmpfs_dir_t *rd = dir->priv;
	if (!rd) return NULL;
	vfs_inode_t *in = NULL;
	uint64_t f = spin_lock_irq(&dir_lock);
	tmpfs_entry_t *e = TENT(namedir_find(&rd->nd, name));
	if (e) in = e->inode;
	spin_unlock_irq(&dir_lock, f);
	return in;
}

static tmpfs_entry_t *tmpfs_lookup_locked(tmpfs_dir_t *rd, const char *name)
{
	return TENT(namedir_find(&rd->nd, name));
}

/* a name longer than NAME_MAX (255) is refused, as on Linux; it used to be
 * cut to 255 and stored under the cut name */
static int name_too_long(const char *name)
{
	int n = 0;
	while (name[n]) if (++n > 255) return 1;
	return 0;
}

static tmpfs_entry_t *dir_new_entry(tmpfs_dir_t *rd, const char *name, vfs_inode_t *in)
{
	tmpfs_entry_t *ent = kmalloc(sizeof(*ent));
	if (!ent) return NULL;
	int nlen = 0; while (name[nlen] && nlen < 255) nlen++;
	memcpy(ent->name, name, nlen); ent->name[nlen] = '\0';
	ent->inode  = in;
	namedir_insert(&rd->nd, &ent->node, ent->name);
	return ent;
}

/* An open that makes its file is given it here, in *out and counted as open: from
 * the moment dir_lock is dropped another task may remove the name, or have made a
 * file of its own under it */
static int tmpfs_create_open_locked(vfs_inode_t *dir, const char *name, mode_t mode, vfs_inode_t **out)
{
	if (name_too_long(name)) return -ENAMETOOLONG;
	tmpfs_dir_t *rd = dir->priv;
	if (!rd) return -1;
	if (tmpfs_lookup_locked(rd, name)) return -EEXIST;

	vfs_inode_t *in = tmpfs_inode_alloc(dir->i_sb, dir, mode | S_IFREG);
	if (!in) return -ENOSPC;   /* out of inodes */
	pagefile_t *pf = pagefile_new(&sb_limit, dir->i_sb);
	if (!pf) { tmpfs_inode_drop(in); return -ENOMEM; }
	in->priv = pf;
	in->turn = pagefile_turn(pf);
	in->fops = &tmpfs_fops;
	in->iops = &tmpfs_iops;

	if (!dir_new_entry(rd, name, in)) { pagefile_evict(pf); tmpfs_inode_drop(in); return -ENOMEM; }
	if (out) { in->open_refs = 1; *out = in; }
	return 0;
}

/* O_TMPFILE: the file without a directory entry, held as create_open's; the VFS
 * orphans it once it is open (it goes at the last close) unless linkat gives it a
 * name */
static int tmpfs_tmpfile_locked(vfs_inode_t *dir, mode_t mode, vfs_inode_t **out)
{
	vfs_inode_t *in = tmpfs_inode_alloc(dir->i_sb, dir, mode | S_IFREG);
	if (!in) return -ENOSPC;
	pagefile_t *pf = pagefile_new(&sb_limit, dir->i_sb);
	if (!pf) { tmpfs_inode_drop(in); return -ENOMEM; }
	in->priv = pf;
	in->turn = pagefile_turn(pf);
	in->fops = &tmpfs_fops;
	in->iops = &tmpfs_iops;
	in->nlink = 0;
	in->open_refs = 1;
	*out = in;
	return 0;
}

static int tmpfs_mknod_locked(vfs_inode_t *dir, const char *name, mode_t mode, dev_t dev)
{
	if (name_too_long(name)) return -ENAMETOOLONG;
	tmpfs_dir_t *rd = dir->priv;
	if (!rd) return -1;
	int type = mode & 0xF000;
	/* S_IFSOCK: the name an AF_UNIX bind leaves, so stat and its mode work */
	if (type != S_IFIFO && type != S_IFCHR && type != S_IFBLK && type != 0140000) return -1;
	if (tmpfs_lookup_locked(rd, name)) return -EEXIST;
	vfs_inode_t *in = tmpfs_inode_alloc(dir->i_sb, dir, mode);
	if (!in) return -ENOSPC;
	in->iops = &tmpfs_iops;
	if (type == S_IFIFO) {
		fifo_init_inode(in);
	} else if (type != 0140000) {   /* a socket node has no fops: open fails */
		void *dpriv = NULL;
		in->rdev = dev;
		in->fops = devfs_fops_for_rdev(dev, &dpriv);
		in->priv = dpriv;
	}
	if (!dir_new_entry(rd, name, in)) { tmpfs_inode_drop(in); return -ENOMEM; }
	return 0;
}

static int tmpfs_mkdir_locked(vfs_inode_t *dir, const char *name, mode_t mode)
{
	if (name_too_long(name)) return -ENAMETOOLONG;
	tmpfs_dir_t *rd = dir->priv;
	if (!rd) return -1;
	if (tmpfs_lookup_locked(rd, name)) return -EEXIST;

	vfs_inode_t *in = tmpfs_inode_alloc(dir->i_sb, dir, mode | S_IFDIR);
	if (!in) return -ENOSPC;
	tmpfs_dir_t *nrd = kmalloc(sizeof(*nrd));
	if (!nrd) { tmpfs_inode_drop(in); return -ENOMEM; }
	memset(nrd, 0, sizeof(*nrd));
	in->priv = nrd;
	in->iops = &tmpfs_iops;
	in->fops = &tmpfs_dir_fops;

	if (!dir_new_entry(rd, name, in)) { kfree(nrd); tmpfs_inode_drop(in); return -ENOMEM; }
	dir->nlink++;
	return 0;
}

/* free an inode's data and charge after its last name and fd are gone */
static void tmpfs_evict(vfs_inode_t *in)
{
	tmpfs_sb_t *sb = in->i_sb;
	if (S_ISREG(in->mode) && in->priv) {
		pagefile_evict(in->priv);
	} else if (S_ISLNK(in->mode) || S_ISDIR(in->mode)) {
		if (S_ISDIR(in->mode) && in->priv) namedir_free(&((tmpfs_dir_t *)in->priv)->nd);
		kfree(in->priv);   /* symlink target string, or the directory's list head */
	}
	in->priv = NULL;
	vfs_inode_free_xattrs(in);
	kfree(in);
	/* the count and the verdict in one lock: two evicts racing to zero would
	 * otherwise both see it and both free sb */
	uint64_t f = spin_lock_irq(&sb->lock);
	if (sb->used_inodes) sb->used_inodes--;
	int last = sb->dead && !sb->used_inodes;
	spin_unlock_irq(&sb->lock, f);
	if (last) kfree(sb);
}

/* Drop one name of in. */
static void tmpfs_drop_name(vfs_inode_t *in)
{
	if (!S_ISDIR(in->mode) && in->nlink > 0) in->nlink--;
	if (S_ISDIR(in->mode) || !in->nlink) vfs_inode_orphan(in);
}

/* Linux may_delete's victim checks, under dir_lock so the inode cannot be freed
 * by a racing unlink while its flags are read */
static int tmpfs_may_delete(vfs_inode_t *dir, const char *name)
{
	if (!S_ISDIR(dir->mode) || !dir->priv) return 0;
	int r = 0;
	uint64_t f = spin_lock_irq(&dir_lock);
	tmpfs_entry_t *e = TENT(namedir_find(&((tmpfs_dir_t *)dir->priv)->nd, name));
	if (e && (IS_APPEND(e->inode) || IS_IMMUTABLE(e->inode) || e->inode->swapfile)) r = -EPERM;
	spin_unlock_irq(&dir_lock, f);
	return r;
}

static int tmpfs_unlink_locked(vfs_inode_t *dir, const char *name)
{
	tmpfs_dir_t *rd = dir->priv;
	if (!rd) return -ENOENT;
	tmpfs_entry_t *e = tmpfs_lookup_locked(rd, name);
	if (!e) return -ENOENT;
	vfs_inode_t *in = e->inode;
	if (S_ISDIR(in->mode) && ((tmpfs_dir_t *)in->priv)->nd.count) return -ENOTEMPTY;
	namedir_remove(&rd->nd, &e->node);
	if (S_ISDIR(in->mode)) dir->nlink--;
	tmpfs_drop_name(in);
	kfree(e);
	return 0;
}

/* rmdir (want_dir 1) or unlink (0): the kind the caller saw is checked again
 * under dir_lock, where it cannot change */
static int tmpfs_remove_locked(vfs_inode_t *dir, const char *name, int want_dir)
{
	tmpfs_dir_t *rd = dir->priv;
	if (!rd) return -ENOENT;
	tmpfs_entry_t *e = tmpfs_lookup_locked(rd, name);
	if (!e) return -ENOENT;
	if (want_dir == 1 && !S_ISDIR(e->inode->mode)) return -ENOTDIR;
	if (want_dir == 0 && S_ISDIR(e->inode->mode)) return -EISDIR;
	return tmpfs_unlink_locked(dir, name);
}


static int tmpfs_readdir_locked(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	tmpfs_dir_t *rd = dir->priv;
	if (!rd) return -1;
	if (idx == 0 || idx == 1) {
		out->ino      = dir->ino;
		out->mode     = dir->mode;
		out->next_off = idx + 1;
		out->name[0]  = '.';
		out->name[1]  = (idx == 1) ? '.' : '\0';
		out->name[2]  = '\0';
		return 0;
	}
	tmpfs_entry_t *e = TENT(namedir_at(&rd->nd, idx - 2));   /* the first name at that position or after */
	if (!e) return -1;
	out->ino      = e->inode->ino;
	out->mode     = e->inode->mode;
	out->next_off = e->node.pos + 3;   /* stable: removals and creates do not move it */
	int nlen = 0; while (e->name[nlen] && nlen < 255) nlen++;
	memcpy(out->name, e->name, nlen); out->name[nlen] = '\0';
	return 0;
}

static int tmpfs_rename_locked(vfs_inode_t *old_dir, const char *old_name,
                        vfs_inode_t *new_dir, const char *new_name)
{
	tmpfs_dir_t *rd = old_dir->priv, *nrd = new_dir->priv;
	if (!rd || !nrd) return -ENOENT;
	if (name_too_long(new_name)) return -ENAMETOOLONG;
	tmpfs_entry_t *src = tmpfs_lookup_locked(rd, old_name), *dst = tmpfs_lookup_locked(nrd, new_name);
	if (!src) return -ENOENT;
	/* the target may have been made since the caller looked */
	if (dst && !S_ISDIR(dst->inode->mode) != !S_ISDIR(src->inode->mode)) return S_ISDIR(src->inode->mode) ? -ENOTDIR : -EISDIR;
	if (tmpfs_unlink_locked(new_dir, new_name) == -39) return -ENOTEMPTY;

	/* found again: the unlink may have changed this very list */
	tmpfs_entry_t *e = tmpfs_lookup_locked(rd, old_name);
	if (!e) return 0;   /* the same name: the unlink took it */
	if (old_dir != new_dir) namedir_remove(&rd->nd, &e->node);
	int nlen = 0; while (new_name[nlen] && nlen < 255) nlen++;
	memcpy(e->name, new_name, nlen); e->name[nlen] = '\0';
	if (old_dir == new_dir) { namedir_renamed(&rd->nd, &e->node); return 0; }   /* keeps its place */
	namedir_insert(&nrd->nd, &e->node, e->name);
	if (S_ISDIR(e->inode->mode)) { old_dir->nlink--; new_dir->nlink++; }
	return 0;
}

static int tmpfs_stat(vfs_inode_t *inode, vfs_stat_t *out)
{
	out->ino   = inode->ino;
	out->mode  = inode->mode;
	out->nlink = inode->nlink ? inode->nlink : 1;
	out->uid   = inode->uid;
	out->gid   = inode->gid;
	out->size  = inode->size;
	out->rdev  = inode->rdev;
	out->atime = inode->atime; out->atime_nsec = inode->atime_nsec;
	out->mtime = inode->mtime; out->mtime_nsec = inode->mtime_nsec;
	out->ctime = inode->ctime; out->ctime_nsec = inode->ctime_nsec;
	return 0;
}

static int tmpfs_readlink(vfs_inode_t *inode, char *buf, size_t bufsize)
{
	if (!S_ISLNK(inode->mode)) return -EINVAL;
	const char *target = (const char *)inode->priv;
	if (!target) return -1;
	int len = 0;
	while (target[len] && len < (int)bufsize - 1) { buf[len] = target[len]; len++; }
	buf[len] = '\0';
	return 0;
}

static int tmpfs_symlink_locked(vfs_inode_t *dir, const char *name, const char *target)
{
	if (name_too_long(name)) return -ENAMETOOLONG;
	tmpfs_dir_t *rd = dir->priv;
	if (!rd) return -1;
	if (tmpfs_lookup_locked(rd, name)) return -EEXIST;

	vfs_inode_t *in = tmpfs_inode_alloc(dir->i_sb, dir, S_IFLNK | 0777);
	if (!in) return -ENOSPC;
	int tlen = 0; while (target[tlen]) tlen++;
	char *t = kmalloc(tlen + 1);
	if (!t) { tmpfs_inode_drop(in); return -ENOMEM; }
	for (int i = 0; i <= tlen; i++) t[i] = target[i];
	in->priv = t;
	in->size = tlen;
	in->iops = &tmpfs_iops;

	if (!dir_new_entry(rd, name, in)) { kfree(t); tmpfs_inode_drop(in); return -ENOMEM; }
	return 0;
}

static int tmpfs_link_locked(vfs_inode_t *dir, const char *name, vfs_inode_t *target)
{
	if (name_too_long(name)) return -ENAMETOOLONG;
	if (S_ISDIR(target->mode)) return -EISDIR;
	/* no name left to add to, unless it is an O_TMPFILE file made to be named */
	if ((!target->nlink || target->deferred_unlink) && !target->linkable) return -ENOENT;
	tmpfs_dir_t *rd = dir->priv;
	if (!rd) return -1;
	if (tmpfs_lookup_locked(rd, name)) return -EEXIST;
	if (!dir_new_entry(rd, name, target)) return -ENOMEM;
	if (target->linkable && !target->nlink) vfs_inode_unorphan(target);   /* named now: it stays */
	target->nlink++;
	return 0;
}

static int tmpfs_truncate(vfs_inode_t *inode, off_t len)
{
	if (!S_ISREG(inode->mode)) return -EINVAL;
	return pagefile_truncate(inode, len);
}

static int tmpfs_statfs(vfs_inode_t *inode, vfs_statfs_t *out)
{
	tmpfs_sb_t *sb = inode->i_sb;
	if (!sb) return -ENOSYS;
	uint64_t f = spin_lock_irq(&sb->lock);
	uint64_t used = sb->used_bytes, maxb = sb->max_bytes;
	uint64_t uino = sb->used_inodes, maxino = sb->max_inodes;
	spin_unlock_irq(&sb->lock, f);
	out->bsize   = PAGE_SIZE;
	out->blocks  = maxb / PAGE_SIZE;
	out->bfree   = (maxb > used) ? (maxb - used) / PAGE_SIZE : 0;
	out->bavail  = out->bfree;
	out->files   = maxino;
	out->ffree   = (maxino > uino) ? maxino - uino : 0;
	out->namelen = 255;
	return 0;
}

/* Directory lists change under two tasks at once, a lookup among them. */
#define DIR_LOCKED(name, params, args) \
static int name params \
{ \
	uint64_t f = spin_lock_irq(&dir_lock); \
	int r = name##_locked args; \
	spin_unlock_irq(&dir_lock, f); \
	return r; \
}

DIR_LOCKED(tmpfs_create_open, (vfs_inode_t *d, const char *n, mode_t m, vfs_inode_t **o), (d, n, m, o))
DIR_LOCKED(tmpfs_mknod, (vfs_inode_t *d, const char *n, mode_t m, dev_t v), (d, n, m, v))
DIR_LOCKED(tmpfs_mkdir, (vfs_inode_t *d, const char *n, mode_t m), (d, n, m))
DIR_LOCKED(tmpfs_unlink, (vfs_inode_t *d, const char *n), (d, n))
DIR_LOCKED(tmpfs_remove, (vfs_inode_t *d, const char *n, int w), (d, n, w))
DIR_LOCKED(tmpfs_readdir, (vfs_inode_t *d, uint32_t i, vfs_dirent_t *o), (d, i, o))
/* renameat2's flags under dir_lock: NOREPLACE finds no target before it moves;
 * EXCHANGE trades the two entries' inodes, a directory that changes parent
 * moving one link from parent to parent (the parent counts its subdirs). */
static int tmpfs_rename2_locked(vfs_inode_t *od, const char *on, vfs_inode_t *nd, const char *nn, unsigned flags)
{
	tmpfs_dir_t *a = od->priv, *b = nd->priv;
	if (!a || !b) return -ENOENT;
	tmpfs_entry_t *e1 = NULL, *e2 = NULL;
	e1 = tmpfs_lookup_locked(a, on);
	e2 = tmpfs_lookup_locked(b, nn);
	if (!e1) return -ENOENT;
	if (!(flags & VFS_RENAME_EXCHANGE)) return e2 ? -EEXIST : tmpfs_rename_locked(od, on, nd, nn);
	if (!e2) return -ENOENT;
	if (e1 == e2) return 0;
	vfs_inode_t *i1 = e1->inode, *i2 = e2->inode;
	e1->inode = i2;
	e2->inode = i1;
	if (od != nd) {
		int d1 = S_ISDIR(i1->mode), d2 = S_ISDIR(i2->mode);
		od->nlink = (uint32_t)((int)od->nlink + d2 - d1);
		nd->nlink = (uint32_t)((int)nd->nlink + d1 - d2);
	}
	return 0;
}

DIR_LOCKED(tmpfs_rename, (vfs_inode_t *od, const char *on, vfs_inode_t *nd, const char *nn), (od, on, nd, nn))
DIR_LOCKED(tmpfs_rename2, (vfs_inode_t *od, const char *on, vfs_inode_t *nd, const char *nn, unsigned fl), (od, on, nd, nn, fl))
DIR_LOCKED(tmpfs_symlink, (vfs_inode_t *d, const char *n, const char *t), (d, n, t))
DIR_LOCKED(tmpfs_link, (vfs_inode_t *d, const char *n, vfs_inode_t *t), (d, n, t))
DIR_LOCKED(tmpfs_tmpfile, (vfs_inode_t *d, mode_t m, vfs_inode_t **o), (d, m, o))

static int tmpfs_create(vfs_inode_t *dir, const char *name, mode_t mode)
{
	return tmpfs_create_open(dir, name, mode, NULL);
}

/* chattr bits tmpfs keeps, in memory only (Linux shmem_fileattr_set, 6.0+) */
#define TMPFS_FL_USER_MODIFIABLE (FS_IMMUTABLE_FL | FS_APPEND_FL | FS_NODUMP_FL | FS_NOATIME_FL)

static int tmpfs_fileattr_get(vfs_inode_t *in, vfs_fileattr_t *fa)
{
	fa->flags = in->fsflags;
	fa->mask = TMPFS_FL_USER_MODIFIABLE;
	return 0;
}

static int tmpfs_fileattr_set(vfs_inode_t *in, const vfs_fileattr_t *fa)
{
	int64_t s, ns;
	in->fsflags = fa->flags & TMPFS_FL_USER_MODIFIABLE;
	in->i_flags = vfs_iflags_from_fl(in->fsflags);
	ranix_walltime(&s, &ns);   /* inode_set_ctime_current */
	in->ctime = s;
	in->ctime_nsec = (uint32_t)ns;
	return 0;
}

static vfs_iops_t tmpfs_iops = {
	.fileattr_get = tmpfs_fileattr_get,
	.may_delete   = tmpfs_may_delete,
	.fileattr_set = tmpfs_fileattr_set,
	.lookup   = tmpfs_lookup,
	.create   = tmpfs_create,
	.create_open = tmpfs_create_open,
	.mkdir    = tmpfs_mkdir,
	.mknod    = tmpfs_mknod,
	.unlink   = tmpfs_unlink,
	.remove   = tmpfs_remove,
	.readdir  = tmpfs_readdir,
	.rename   = tmpfs_rename,
	.rename2  = tmpfs_rename2,
	.stat     = tmpfs_stat,
	.readlink = tmpfs_readlink,
	.symlink  = tmpfs_symlink,
	.truncate = tmpfs_truncate,
	.link     = tmpfs_link,
	.tmpfile  = tmpfs_tmpfile,
	.statfs   = tmpfs_statfs,
	.evict    = tmpfs_evict,
};

/* ── mount ───────────────────────────────────────────────── */

/* parse "size=" from a comma-separated option string, as Linux's tmpfs: a
 * byte count with an optional K/M/G/T suffix, or a percentage of RAM
 * ("size=20%", how systemd mounts /run and Debian /tmp). Returns bytes, or 0
 * if absent/unparseable (caller substitutes the default). A percentage was
 * read as that many bytes: /run held 20 bytes and journald stopped at
 * "Failed to map main seqnum file: No space left on device". */
static uint64_t parse_size_opt(const char *opts, uint64_t ram)
{
	if (!opts) return 0;
	const char *p = strstr(opts, "size=");
	if (!p || (p != opts && p[-1] != ',')) return 0;
	p += 5;
	uint64_t v = 0;
	int digits = 0;
	while (*p >= '0' && *p <= '9' && digits < 19) { v = v * 10 + (uint64_t)(*p - '0'); p++; digits++; }
	if (!digits) return 0;
	switch (*p) {
	case 'k': case 'K': v *= 1024ULL; break;
	case 'm': case 'M': v *= 1024ULL * 1024; break;
	case 'g': case 'G': v *= 1024ULL * 1024 * 1024; break;
	case 't': case 'T': v *= 1024ULL * 1024 * 1024 * 1024; break;
	case '%':           v = v > 100 ? ram : ram / 100 * v; break;
	default: break;
	}
	return v;
}

/* "mode=0755": the root directory's permission bits, octal (rootsw mounts /run
 * 0755). Without it the root is 1777, as Linux's tmpfs (shmem_parse_options:
 * S_IRWXUGO | S_ISVTX): a plain "mount -t tmpfs tmpfs /tmp" is a /tmp every user
 * writes to and nobody's files are removed by another; it was 0755, and a user
 * could not write the /tmp a test (or a container script) had just mounted. */
#define TMPFS_ROOT_MODE 01777
static mode_t parse_mode_opt(const char *opts)
{
	if (!opts) return TMPFS_ROOT_MODE;
	const char *p = strstr(opts, "mode=");
	if (!p || (p != opts && p[-1] != ',')) return TMPFS_ROOT_MODE;
	p += 5;
	mode_t v = 0;
	int digits = 0;
	while (*p >= '0' && *p <= '7' && digits < 5) { v = (mode_t)(v * 8 + (mode_t)(*p - '0')); p++; digits++; }
	return digits ? (v & 07777) : TMPFS_ROOT_MODE;
}

/* "uid=1000" / "gid=1000": the root directory's owner, decimal, as Linux's
 * shmem_parse_one. systemd-logind mounts each /run/user/UID with
 * "mode=0700,uid=UID,gid=GID": owned by root it was the user's runtime
 * directory nobody but root could use, and the user's systemd, D-Bus and
 * PipeWire failed to start (Casper KDE, 12-15). -1: not given. */
static long parse_id_opt(const char *opts, const char *key)
{
	if (!opts) return -1;
	size_t kl = strlen(key);
	for (const char *p = opts; (p = strstr(p, key)); p += kl) {
		if (p != opts && p[-1] != ',') continue;
		const char *q = p + kl;
		long v = 0;
		int digits = 0;
		while (*q >= '0' && *q <= '9' && digits < 10) { v = v * 10 + (*q - '0'); q++; digits++; }
		if (digits && (*q == ',' || !*q) && v <= 0xFFFFFFFEL) return v;
		return -1;
	}
	return -1;
}

static void tmpfs_get_sb(void *priv)
{
	tmpfs_sb_t *sb = priv;
	if (!sb) return;
	uint64_t f = spin_lock_irq(&sb->lock);
	sb->refcount++;
	spin_unlock_irq(&sb->lock, f);
}

/* One step of a dead mount's end: the first name in root goes, or, when that is a
 * directory with names left, one of those moves to root's list (depth is
 * user-chosen, so none is recursed into). A directory still open is searched and
 * listed meanwhile, so each step holds dir_lock. 0: root itself went. */
static int tmpfs_drop_next(vfs_inode_t *root)
{
	namedir_t *top = &((tmpfs_dir_t *)root->priv)->nd;
	uint64_t f = spin_lock_irq(&dir_lock);
	tmpfs_entry_t *e = top->head ? TENT(top->head) : NULL;
	vfs_inode_t *in = e ? e->inode : root;
	namedir_t *sub = S_ISDIR(in->mode) ? &((tmpfs_dir_t *)in->priv)->nd : NULL;
	namedir_node_t *x = e && sub ? sub->head : NULL;
	if (x) {
		namedir_remove(sub, x);
		namedir_insert(top, x, TENT(x)->name);
	} else {
		if (e) namedir_remove(top, &e->node);
		if (sub) namedir_free(sub);
		tmpfs_drop_name(in);
	}
	spin_unlock_irq(&dir_lock, f);
	if (!x) kfree(e);
	return e != NULL;
}

/* The last mount is gone, so no path leads to these names any more. A file still
 * open keeps its inode, which holds sb alive through used_inodes. */
static void tmpfs_kill_sb(void *priv)
{
	tmpfs_sb_t *sb = priv;
	if (!sb) return;
	uint64_t f = spin_lock_irq(&sb->lock);
	int last = (--sb->refcount == 0);
	spin_unlock_irq(&sb->lock, f);
	if (!last) return;

	vfs_inode_t *root = sb->root->inode;
	vfs_dentry_free_tree(sb->root, 0);
	f = spin_lock_irq(&sb->lock);
	sb->dead = 1;
	spin_unlock_irq(&sb->lock, f);
	while (tmpfs_drop_next(root)) ;
}

/* the data limit, and with it one inode per data page plus headroom */
static void sb_set_limits(tmpfs_sb_t *sb, uint64_t want, uint64_t ram)
{
	sb->max_bytes  = want ? want : (ram / 2);
	if (sb->max_bytes > ram) sb->max_bytes = ram;          /* never promise more than RAM */
	sb->max_inodes = sb->max_bytes / PAGE_SIZE + 16;
	if (sb->max_inodes < 64) sb->max_inodes = 64;
}

static int has_opt(const char *opts, const char *name)
{
	size_t n = strlen(name);
	for (const char *p = opts; p && (p = strstr(p, name)); p += n)
		if ((p == opts || p[-1] == ',') && (!p[n] || p[n] == ',')) return 1;
	return 0;
}

/* remount (mount -o remount,size=, fsconfig CMD_RECONFIGURE): a new size=, not
 * below what is in use; noswap only where it was mounted with it. mode=, uid=
 * and gid= are the root directory's from the mount on, as on Linux. */
static int tmpfs_remount(void *priv, const char *opts)
{
	tmpfs_sb_t *sb = priv;
	if (has_opt(opts, "noswap") && !sb->noswap) return -EINVAL;
	uint64_t ram = buddy_total_pages() * (uint64_t)PAGE_SIZE;
	uint64_t want = parse_size_opt(opts, ram);
	if (!want) return 0;
	int r = 0;
	uint64_t f = spin_lock_irq(&sb->lock);
	if (want < sb->used_bytes) r = -EINVAL;
	else sb_set_limits(sb, want, ram);
	spin_unlock_irq(&sb->lock, f);
	return r;
}

int tmpfs_mount(vfs_mount_t *mnt, void *data)
{
	tmpfs_sb_t *sb = kmalloc(sizeof(*sb));
	if (!sb) return -1;
	memset(sb, 0, sizeof(*sb));
	sb->lock = (spinlock_t)SPINLOCK_INIT;
	sb->refcount = 1;

	uint64_t ram = buddy_total_pages() * (uint64_t)PAGE_SIZE;
	uint64_t want = parse_size_opt((const char *)data, ram);
	sb_set_limits(sb, want, ram);
	sb->noswap = has_opt((const char *)data, "noswap");

	vfs_inode_t *root_inode = tmpfs_inode_alloc(sb, NULL, S_IFDIR | parse_mode_opt((const char *)data));
	if (!root_inode) { kfree(sb); return -1; }
	long ou = parse_id_opt((const char *)data, "uid="), og = parse_id_opt((const char *)data, "gid=");
	/* the mounter's ids, as its user namespace has them */
	uint32_t ku = ou >= 0 ? make_kuid(current_user_ns(), (uint32_t)ou) : 0, kg = og >= 0 ? make_kgid(current_user_ns(), (uint32_t)og) : 0;
	if (ku == (uint32_t)-1 || kg == (uint32_t)-1) { kfree(root_inode); kfree(sb); return -EINVAL; }
	if (ou >= 0) root_inode->uid = (uid_t)ku;
	if (og >= 0) root_inode->gid = (gid_t)kg;
	tmpfs_dir_t *rd = kmalloc(sizeof(*rd));
	if (!rd) { kfree(root_inode); kfree(sb); return -1; }
	memset(rd, 0, sizeof(*rd));
	root_inode->priv = rd;
	root_inode->iops = &tmpfs_iops;
	root_inode->fops = &tmpfs_dir_fops;

	vfs_dentry_t *root_dentry = vfs_dentry_create(NULL, "/", root_inode);
	if (!root_dentry) { kfree(rd); kfree(root_inode); kfree(sb); return -1; }

	sb->root     = root_dentry;
	mnt->root    = root_dentry;
	mnt->priv    = sb;
	mnt->kill_sb = tmpfs_kill_sb;
	mnt->get_sb  = tmpfs_get_sb;
	mnt->remount_sb = tmpfs_remount;
	return 0;
}

void tmpfs_register(void)
{
	vfs_register_fs("tmpfs", tmpfs_mount);
}
