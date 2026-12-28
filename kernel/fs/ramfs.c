/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/fs/ramfs.h>
#include <kernel/fscred.h>
#include <kernel/fs/pagefile.h>
#include <kernel/vfs.h>
#include <kernel/vfs_acl.h>
#include <kernel/hal.h>
#include <kernel/proc.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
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
 * ramfs — volatile in-memory filesystem.
 *
 * File data:  priv = pagefile_t*
 * Dir data:   priv = ramfs_dir_t*   (linked list of entries)
 *
 * Inode numbers are assigned sequentially.
 */

/* File data stops at a reserve of free memory (ENOSPC), as a full tmpfs does.
 * ramfs is the live root, so a size cap like Linux's half-of-RAM tmpfs rootfs
 * could be smaller than the system it holds; but with no bound at all, one
 * writer (test_fuzz: 1 GB by sendfile) left the OOM killer to take bystanders.
 * The reserve is what the rest of the system keeps: a sixteenth of RAM, and
 * never less than the high watermark, below which reclaim runs. It scales with
 * the machine: a fixed 16 MB was a quarter of a 64 MB one, where systemd could
 * not write the memfd it hands each service. The clean disk cache is not in
 * use: it is taken back before a write is refused. Nothing is held, so
 * uncharging has nothing to give back. */
uint64_t vm_wmark_high(void);   /* kernel/mm/reclaim.c */

static int ramfs_room(uint64_t n, uint64_t reserve)
{
	uint64_t need = reserve + (n + PAGE_SIZE - 1) / PAGE_SIZE;
	uint64_t free = buddy_free_pages();
	if (free >= need) return 0;
	/* 1 MB at least, as a failed allocation asks: a page or two would only
	 * fill this CPU's magazine, which buddy_free_pages does not count */
	mm_reclaim_cache(need - free < 256 ? 256 : need - free);
	return buddy_free_pages() < need ? -1 : 0;
}

static int ramfs_charge(void *ctx, uint64_t n)
{
	(void)ctx;
	uint64_t reserve = buddy_total_pages() / 16, high = vm_wmark_high();
	return ramfs_room(n, reserve < high ? high : reserve);
}

/* A file without a name (memfd, shared anonymous memory, SysV shm) is program
 * memory, not part of the live root: it may use what a program's own pages may,
 * down to the high watermark. Past that a write is told ENOSPC, where Linux,
 * whose internal shmem mount has no size, would let the OOM killer end it. */
static int ramfs_anon_charge(void *ctx, uint64_t n)
{
	(void)ctx;
	return ramfs_room(n, vm_wmark_high());
}

static void ramfs_uncharge(void *ctx, uint64_t n) { (void)ctx; (void)n; }

/* A mapping's first touch is not asked for the reserve: it cannot be told
 * ENOSPC, only killed. Shared anonymous memory, SysV segments and memfds are
 * such files and program memory at once, and Linux gives them pages while it
 * has any (its internal shmem mount has no size). With the disk cache full and
 * busy a program got SIGBUS with 92 of 1477 MB free: Wine, at the first drawing
 * into the segment it shares with the X server. */
static const pagefile_limit_t ramfs_limit = { ramfs_charge, ramfs_uncharge, .reserve = 1 };
static const pagefile_limit_t ramfs_anon_limit = { ramfs_anon_charge, ramfs_uncharge, .reserve = 1 };

typedef struct ramfs_entry {
	namedir_node_t      node;    /* first: a node is its entry */
	char                name[256];
	vfs_inode_t        *inode;
} ramfs_entry_t;

/* a directory's names: list in readdir order, hashed once large (namedir) */
typedef struct {
	namedir_t nd;
} ramfs_dir_t;

#define RENT(n) ((ramfs_entry_t *)(n))

static ramfs_entry_t *rd_find(ramfs_dir_t *rd, const char *name) { return RENT(namedir_find(&rd->nd, name)); }

/* a new entry name -> in, at the head of rd's list; NULL without memory */
static ramfs_entry_t *rd_add(ramfs_dir_t *rd, const char *name, vfs_inode_t *in)
{
	ramfs_entry_t *ent = kmalloc(sizeof(*ent));
	if (!ent) return NULL;
	int nlen = 0;
	while (name[nlen] && nlen < 255) nlen++;
	memcpy(ent->name, name, nlen);
	ent->name[nlen] = '\0';
	ent->inode = in;
	namedir_insert(&rd->nd, &ent->node, ent->name);
	return ent;
}

static void rd_set_name(ramfs_entry_t *e, const char *name)
{
	int nlen = 0;
	while (name[nlen] && nlen < 255) nlen++;
	memcpy(e->name, name, nlen);
	e->name[nlen] = '\0';
}

static uint64_t    next_ino   = 1;
static spinlock_t  ino_lock   = SPINLOCK_INIT;
static spinlock_t  dir_lock   = SPINLOCK_INIT;
static vfs_iops_t  ramfs_iops;   /* forward declaration */

/* an inode that got no name */
static void ramfs_inode_drop(vfs_inode_t *in)
{
	vfs_inode_free_xattrs(in);
	kfree(in);
}

static vfs_inode_t *ramfs_inode_alloc(vfs_inode_t *dir, mode_t mode)
{
	gid_t gid = vfs_new_inode_gid(dir ? dir->mode : 0, dir ? dir->gid : 0, &mode);   /* a setgid dir's group */
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	uint64_t f = spin_lock_irq(&ino_lock);
	in->ino = next_ino++;
	spin_unlock_irq(&ino_lock, f);
	in->mode     = mode;
	in->nlink    = 1;
	in->refcount = 1;
	in->cached   = 1;   /* fs-owned: freed via unlink/evict, never by the VFS transient-free path */
	process_t *p = task_current();
	in->uid = task_fsuid(p);
	in->gid = gid;
	int64_t s, ns; ranix_walltime(&s, &ns);
	in->atime = in->mtime = in->ctime = s;
	in->atime_nsec = in->mtime_nsec = in->ctime_nsec = (uint32_t)ns;
	in->posixacl = 1;
	in->i_sb = dir ? dir->i_sb : in;   /* one tree, one mark: its root */
	if (dir && vfs_acl_init(dir, in) != 0) {   /* a default ACL's share, or the umask */
		ramfs_inode_drop(in);
		return NULL;
	}
	return in;
}

/* ── file ops ────────────────────────────────────────────── */

static vfs_fops_t ramfs_fops = {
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

static vfs_fops_t ramfs_dir_fops = { 0 };

/* ── inode ops ───────────────────────────────────────────── */

static vfs_inode_t *ramfs_lookup(vfs_inode_t *dir, const char *name)
{
	if (!S_ISDIR(dir->mode)) return NULL;   /* priv is a file struct, not an entry list */
	ramfs_dir_t *rd = dir->priv;
	if (!rd) return NULL;
	vfs_inode_t *in = NULL;
	uint64_t f = spin_lock_irq(&dir_lock);
	ramfs_entry_t *e = rd_find(rd, name);
	if (e) in = e->inode;
	spin_unlock_irq(&dir_lock, f);
	return in;
}

static vfs_inode_t *ramfs_file_new(vfs_inode_t *dir, mode_t mode)
{
	vfs_inode_t *in = ramfs_inode_alloc(dir, mode | S_IFREG);
	if (!in) return NULL;
	pagefile_t *pf = pagefile_new(&ramfs_limit, NULL);
	if (!pf) { ramfs_inode_drop(in); return NULL; }
	in->priv = pf;
	in->turn = pagefile_turn(pf);
	in->fops = &ramfs_fops;
	in->iops = &ramfs_iops;
	return in;
}

/* out: as tmpfs_create_open's, the new file counted as open for the open that makes it */
static int ramfs_create_open_locked(vfs_inode_t *dir, const char *name, mode_t mode, vfs_inode_t **out)
{
	ramfs_dir_t *rd = dir->priv;
	if (!rd) return -1;

	if (rd_find(rd, name)) return -EEXIST;

	vfs_inode_t *in = ramfs_file_new(dir, mode);
	if (!in) return -1;
	if (!rd_add(rd, name, in)) { pagefile_evict(in->priv); ramfs_inode_drop(in); return -1; }
	if (out) { in->open_refs = 1; *out = in; }
	return 0;
}

/* O_TMPFILE, as tmpfs has it: in no directory until linkat names it */
static int ramfs_tmpfile_locked(vfs_inode_t *dir, mode_t mode, vfs_inode_t **out)
{
	vfs_inode_t *in = ramfs_file_new(dir, mode);
	if (!in) return -ENOMEM;
	in->nlink = 0;
	in->open_refs = 1;
	*out = in;
	return 0;
}

static int ramfs_mknod_locked(vfs_inode_t *dir, const char *name, mode_t mode, dev_t dev)
{
	ramfs_dir_t *rd = dir->priv;
	if (!rd) return -1;
	int type = mode & 0xF000;
	if (type != S_IFIFO && type != S_IFCHR && type != S_IFBLK && type != 0140000 /* S_IFSOCK */)
		return -1; /* unsupported node type */
	if (rd_find(rd, name)) return -EEXIST;
	vfs_inode_t *in = ramfs_inode_alloc(dir, mode);
	if (!in) return -1;
	in->iops = &ramfs_iops;
	if (type == S_IFIFO) {
		fifo_init_inode(in);                     /* fops + lazy pipe */
	} else if (type != 0140000) {                /* char/block: route by major:minor */
		void *dpriv = NULL;
		in->rdev = dev;
		in->fops = devfs_fops_for_rdev(dev, &dpriv);  /* NULL → open fails (no driver) */
		in->priv = dpriv;
	}
	if (!rd_add(rd, name, in)) { ramfs_inode_drop(in); return -1; }
	return 0;
}

static int ramfs_mkdir_locked(vfs_inode_t *dir, const char *name, mode_t mode)
{
	ramfs_dir_t *rd = dir->priv;
	if (!rd) return -1;

	if (rd_find(rd, name)) return -EEXIST;

	vfs_inode_t *in = ramfs_inode_alloc(dir, mode | S_IFDIR);
	if (!in) return -1;

	ramfs_dir_t *nrd = kmalloc(sizeof(*nrd));
	if (!nrd) { ramfs_inode_drop(in); return -1; }
	memset(nrd, 0, sizeof(*nrd));
	in->priv = nrd;
	in->iops = &ramfs_iops;
	in->fops = &ramfs_dir_fops;

	if (!rd_add(rd, name, in)) { kfree(nrd); ramfs_inode_drop(in); return -1; }
	dir->nlink++;
	return 0;
}

/* free an inode's data after its last name and fd are gone */
static void ramfs_evict(vfs_inode_t *in)
{
	if (S_ISREG(in->mode) && in->priv) {
		pagefile_evict(in->priv);
	} else if (S_ISLNK(in->mode) || S_ISDIR(in->mode)) {
		if (S_ISDIR(in->mode) && in->priv) namedir_free(&((ramfs_dir_t *)in->priv)->nd);
		kfree(in->priv);
	}
	in->priv = NULL;
	vfs_inode_free_xattrs(in);
	kfree(in);
}

/* Drop one name of in. */
static void ramfs_drop_name(vfs_inode_t *in)
{
	if (!S_ISDIR(in->mode) && in->nlink > 0) in->nlink--;
	if (S_ISDIR(in->mode) || !in->nlink) vfs_inode_orphan(in);
}

static int ramfs_unlink_locked(vfs_inode_t *dir, const char *name)
{
	ramfs_dir_t   *rd   = dir->priv;
	if (!rd) return -ENOENT;
	ramfs_entry_t *e = rd_find(rd, name);
	if (!e) return -ENOENT;
	vfs_inode_t *in = e->inode;
	if (S_ISDIR(in->mode) && ((ramfs_dir_t *)in->priv)->nd.count) return -ENOTEMPTY;
	namedir_remove(&rd->nd, &e->node);
	/* Removing a subdirectory drops the parent's '..' backlink; removing
	 * a file drops one of that file's hard links. */
	if (S_ISDIR(in->mode)) dir->nlink--;
	ramfs_drop_name(in);
	kfree(e);
	return 0;
}

/* rmdir (want_dir 1) or unlink (0): the kind the caller saw is checked again
 * under dir_lock, where it cannot change */
static int ramfs_remove_locked(vfs_inode_t *dir, const char *name, int want_dir)
{
	ramfs_dir_t *rd = dir->priv;
	if (!rd) return -ENOENT;
	ramfs_entry_t *e = rd_find(rd, name);
	if (!e) return -ENOENT;
	if (want_dir == 1 && !S_ISDIR(e->inode->mode)) return -ENOTDIR;
	if (want_dir == 0 && S_ISDIR(e->inode->mode)) return -EISDIR;
	return ramfs_unlink_locked(dir, name);
}


static int ramfs_readdir_locked(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	if (!S_ISDIR(dir->mode)) return -ENOTDIR;   /* a file's priv is its pages */
	ramfs_dir_t *rd = dir->priv;
	if (!rd) return -1;
	/* Synthesize "." and ".." — POSIX directories must list them, and readdir
	 * consumers (find, rm -r, du) expect them. (".." ino approximated by self;
	 * ramfs doesn't track the parent, and the name+type are what matters.) */
	if (idx == 0 || idx == 1) {
		out->ino      = dir->ino;
		out->mode     = dir->mode;
		out->next_off = idx + 1;
		out->name[0]  = '.';
		out->name[1]  = (idx == 1) ? '.' : '\0';
		out->name[2]  = '\0';
		return 0;
	}
	ramfs_entry_t *e = RENT(namedir_at(&rd->nd, idx - 2));   /* the first name at that position or after */
	if (!e) return -1;
	out->ino      = e->inode->ino;
	out->mode     = e->inode->mode;
	out->next_off = e->node.pos + 3;   /* stable: removals and creates do not move it */
	int nlen = 0;
	while (e->name[nlen] && nlen < 255) nlen++;
	memcpy(out->name, e->name, nlen); out->name[nlen] = '\0';
	return 0;
}

static int ramfs_rename_locked(vfs_inode_t *old_dir, const char *old_name,
                        vfs_inode_t *new_dir, const char *new_name)
{
	/* both ends ramfs directories: devfs keeps its root's own names apart */
	if (old_dir->iops != &ramfs_iops || new_dir->iops != &ramfs_iops) return -EXDEV;
	ramfs_dir_t *od = old_dir->priv;
	ramfs_dir_t *nd = new_dir->priv;
	if (!od || !nd) return -ENOENT;

	ramfs_entry_t *e = rd_find(od, old_name);
	if (!e) return -ENOENT;
	/* the target may have been made since the caller looked */
	ramfs_entry_t *dst = rd_find(nd, new_name);
	if (dst && !S_ISDIR(dst->inode->mode) != !S_ISDIR(e->inode->mode)) return S_ISDIR(e->inode->mode) ? -ENOTDIR : -EISDIR;

	if (old_dir == new_dir) {
		if (ramfs_unlink_locked(new_dir, new_name) == -39) return -ENOTEMPTY;
		/* unlink may have unlinked the source if old_name==new_name; re-find */
		e = rd_find(od, old_name);
		if (!e) return 0;
		rd_set_name(e, new_name);
		namedir_renamed(&od->nd, &e->node);
		return 0;
	}

	/* cross-directory: unlink any existing target, then move the entry from
	 * the old list to the new one, fixing parent dir link counts. */
	if (ramfs_unlink_locked(new_dir, new_name) == -39) return -ENOTEMPTY;
	if (!e->node.pprev) return -ENOENT;
	namedir_remove(&od->nd, &e->node);
	if (S_ISDIR(e->inode->mode)) old_dir->nlink--;
	rd_set_name(e, new_name);
	namedir_insert(&nd->nd, &e->node, e->name);
	if (S_ISDIR(e->inode->mode)) new_dir->nlink++;
	return 0;
}

static int ramfs_stat(vfs_inode_t *inode, vfs_stat_t *out)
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

static int ramfs_readlink(vfs_inode_t *inode, char *buf, size_t bufsize)
{
	if (!S_ISLNK(inode->mode)) return -EINVAL;   /* priv is dir/file data, not a target */
	const char *target = (const char *)inode->priv;
	if (!target) return -1;
	int len = 0;
	while (target[len] && len < (int)bufsize - 1) { buf[len] = target[len]; len++; }
	buf[len] = '\0';
	return 0;
}

static int ramfs_symlink_locked(vfs_inode_t *dir, const char *name, const char *target)
{
	ramfs_dir_t *rd = dir->priv;
	if (!rd) return -1;

	if (rd_find(rd, name)) return -EEXIST;

	vfs_inode_t *in = ramfs_inode_alloc(dir, S_IFLNK | 0777);
	if (!in) return -1;

	int tlen = 0; while (target[tlen]) tlen++;
	char *t = kmalloc(tlen + 1);
	if (!t) { ramfs_inode_drop(in); return -1; }
	for (int i = 0; i <= tlen; i++) t[i] = target[i];
	in->priv = t;
	in->size = tlen;
	in->iops = &ramfs_iops;

	if (!rd_add(rd, name, in)) { kfree(t); ramfs_inode_drop(in); return -1; }
	return 0;
}

static int ramfs_link_locked(vfs_inode_t *dir, const char *name, vfs_inode_t *target)
{
	if (S_ISDIR(target->mode)) return -EISDIR;
	/* no name left to add to, unless it is an O_TMPFILE file made to be named */
	if ((!target->nlink || target->deferred_unlink) && !target->linkable) return -ENOENT;
	ramfs_dir_t *rd = dir->priv;
	if (!rd) return -1;
	if (rd_find(rd, name)) return -EEXIST;
	if (!rd_add(rd, name, target)) return -ENOMEM;
	if (target->linkable && !target->nlink) vfs_inode_unorphan(target);   /* named now: it stays */
	target->nlink++;
	return 0;
}

static int ramfs_truncate(vfs_inode_t *inode, off_t len)
{
	if (!S_ISREG(inode->mode)) return -EINVAL;
	return pagefile_truncate(inode, len);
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

DIR_LOCKED(ramfs_create_open, (vfs_inode_t *d, const char *n, mode_t m, vfs_inode_t **o), (d, n, m, o))
DIR_LOCKED(ramfs_tmpfile, (vfs_inode_t *d, mode_t m, vfs_inode_t **o), (d, m, o))
DIR_LOCKED(ramfs_mknod, (vfs_inode_t *d, const char *n, mode_t m, dev_t v), (d, n, m, v))
DIR_LOCKED(ramfs_mkdir, (vfs_inode_t *d, const char *n, mode_t m), (d, n, m))
DIR_LOCKED(ramfs_unlink, (vfs_inode_t *d, const char *n), (d, n))
DIR_LOCKED(ramfs_remove, (vfs_inode_t *d, const char *n, int w), (d, n, w))
DIR_LOCKED(ramfs_readdir, (vfs_inode_t *d, uint32_t i, vfs_dirent_t *o), (d, i, o))
/* renameat2's flags under dir_lock: NOREPLACE finds no target before it moves;
 * EXCHANGE trades the two entries' inodes, a directory that changes parent
 * moving one link from parent to parent (the parent counts its subdirs). */
static int ramfs_rename2_locked(vfs_inode_t *od, const char *on, vfs_inode_t *nd, const char *nn, unsigned flags)
{
	if (od->iops != &ramfs_iops || nd->iops != &ramfs_iops) return -EXDEV;
	ramfs_dir_t *a = od->priv, *b = nd->priv;
	if (!a || !b) return -ENOENT;
	ramfs_entry_t *e1 = NULL, *e2 = NULL;
	e1 = rd_find(a, on);
	e2 = rd_find(b, nn);
	if (!e1) return -ENOENT;
	if (!(flags & VFS_RENAME_EXCHANGE)) return e2 ? -EEXIST : ramfs_rename_locked(od, on, nd, nn);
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

DIR_LOCKED(ramfs_rename, (vfs_inode_t *od, const char *on, vfs_inode_t *nd, const char *nn), (od, on, nd, nn))
DIR_LOCKED(ramfs_rename2, (vfs_inode_t *od, const char *on, vfs_inode_t *nd, const char *nn, unsigned fl), (od, on, nd, nn, fl))
DIR_LOCKED(ramfs_symlink, (vfs_inode_t *d, const char *n, const char *t), (d, n, t))
DIR_LOCKED(ramfs_link, (vfs_inode_t *d, const char *n, vfs_inode_t *t), (d, n, t))

static int ramfs_create(vfs_inode_t *dir, const char *name, mode_t mode)
{
	return ramfs_create_open(dir, name, mode, NULL);
}

static vfs_iops_t ramfs_iops = {
	.lookup   = ramfs_lookup,
	.create   = ramfs_create,
	.create_open = ramfs_create_open,
	.tmpfile  = ramfs_tmpfile,
	.mkdir    = ramfs_mkdir,
	.mknod    = ramfs_mknod,
	.unlink   = ramfs_unlink,
	.remove   = ramfs_remove,
	.readdir  = ramfs_readdir,
	.rename   = ramfs_rename,
	.rename2  = ramfs_rename2,
	.stat     = ramfs_stat,
	.readlink = ramfs_readlink,
	.symlink  = ramfs_symlink,
	.truncate = ramfs_truncate,
	.link     = ramfs_link,
	.evict    = ramfs_evict,
};

/* ── mount ───────────────────────────────────────────────── */

/* One step of a dead mount's end: the first name in root goes, or, when that is a
 * directory with names left, one of those moves to root's list (depth is
 * user-chosen, so none is recursed into). A directory still open is searched and
 * listed meanwhile, so each step holds dir_lock. 0: root itself went. */
static int ramfs_drop_next(vfs_inode_t *root)
{
	namedir_t *top = &((ramfs_dir_t *)root->priv)->nd;
	uint64_t f = spin_lock_irq(&dir_lock);
	ramfs_entry_t *e = top->head ? RENT(top->head) : NULL;
	vfs_inode_t *in = e ? e->inode : root;
	namedir_t *sub = S_ISDIR(in->mode) ? &((ramfs_dir_t *)in->priv)->nd : NULL;
	namedir_node_t *x = e && sub ? sub->head : NULL;
	if (x) {
		namedir_remove(sub, x);
		namedir_insert(top, x, RENT(x)->name);
	} else {
		if (e) namedir_remove(top, &e->node);
		if (sub) namedir_free(sub);
		ramfs_drop_name(in);
	}
	spin_unlock_irq(&dir_lock, f);
	if (!x) kfree(e);
	return e != NULL;
}

/* The last mount is gone, so no path leads to these names any more; a file still
 * open keeps its inode. */
static void ramfs_release(vfs_inode_t *root)
{
	while (ramfs_drop_next(root)) ;
}

int ramfs_mount(vfs_mount_t *mnt, void *data)
{
	(void)data;

	vfs_inode_t *root_inode = ramfs_inode_alloc(NULL, S_IFDIR | 0755);
	if (!root_inode) return -1;

	ramfs_dir_t *rd = kmalloc(sizeof(*rd));
	if (!rd) { kfree(root_inode); return -1; }
	memset(rd, 0, sizeof(*rd));
	root_inode->priv  = rd;
	root_inode->iops  = &ramfs_iops;
	root_inode->fops  = &ramfs_dir_fops;

	vfs_dentry_t *root_dentry = vfs_dentry_create(NULL, "/", root_inode);
	if (!root_dentry) return -1;

	mnt->root = root_dentry;
	return vfs_simple_sb(mnt, ramfs_release);
}

void ramfs_register(void)
{
	vfs_register_fs("ramfs", ramfs_mount);
}

/* ── a directory with no mount of its own ────────────────── */

/* An empty root-owned directory with ramfs's operations, for a filesystem that
 * keeps the names userspace makes in it (devfs: /dev/disk, /dev/block, ...) */
vfs_inode_t *ramfs_dir_new(void)
{
	vfs_inode_t *in = ramfs_inode_alloc(NULL, S_IFDIR | 0755);
	if (!in) return NULL;
	ramfs_dir_t *rd = kmalloc(sizeof(*rd));
	if (!rd) { ramfs_inode_drop(in); return NULL; }
	memset(rd, 0, sizeof(*rd));
	in->uid  = 0;
	in->gid  = 0;
	in->nlink = 2;
	in->priv = rd;
	in->iops = &ramfs_iops;
	in->fops = &ramfs_dir_fops;
	return in;
}

/* ── anonymous file for memfd_create ─────────────────────── */

vfs_inode_t *ramfs_create_anon(void)
{
	vfs_inode_t *in = ramfs_inode_alloc(NULL, S_IFREG | 0600);
	if (!in) return NULL;
	pagefile_t *pf = pagefile_new(&ramfs_anon_limit, NULL);
	if (!pf) { ramfs_inode_drop(in); return NULL; }
	pagefile_set_shmem(pf);   /* memfd, shared anonymous memory, SysV shm: Linux's shmem */
	in->priv = pf;
	in->turn = pagefile_turn(pf);
	in->fops = &ramfs_fops;
	in->iops = &ramfs_iops;
	/* no name to lose: it goes with the last close */
	in->nlink = 0;
	in->deferred_unlink = 1;
	return in;
}

/* memfd_secret's file: its pages are reached only through a shared mapping, as
 * Linux's secretmem_fops has only mmap. read and write find no op (EINVAL);
 * fallocate and hole punching none either (EOPNOTSUPP). The pages stay in the
 * file's own memory, which is never swapped. */
static vfs_fops_t ramfs_secret_fops = {
	.no_poll = 1,
	.open  = pagefile_open,
	.mmap  = pagefile_mmap,
	.mmap_page = pagefile_mmap_page,
	.mmap_pages = pagefile_mmap_pages,
	.alloc_bytes = pagefile_alloc_bytes,
	.mmap_cacheable = 1,
};

vfs_inode_t *ramfs_create_secret(void)
{
	vfs_inode_t *in = ramfs_create_anon();
	if (!in) return NULL;
	in->fops = &ramfs_secret_fops;
	in->secretmem = 1;
	return in;
}
