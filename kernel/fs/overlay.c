/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/fs/overlay.h>
#include <kernel/vfs.h>
#include <kernel/vfs_acl.h>
#include <kernel/proc.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/sync.h>
#include <kernel/errno.h>
#include <kernel/fs_struct.h>
#include <kernel/pathbuf.h>

/*
 * overlayfs — read-through union of a read-only lower and a writable upper.
 *
 * Lookups check upper first, then lower; the merged view shadows lower with
 * upper. The first write to a lower-only file copies it up to upper (copy-up),
 * after which all writes hit the upper copy. Deleting a lower file leaves a
 * whiteout (a 0/0 char-dev node) in upper so it vanishes from the merged view.
 *
 * Single lower dir, the common container-image case. Each overlay inode wraps
 * the matching upper and/or lower real inode and remembers the upper directory
 * it lives in, so copy-up can recreate it there.
 */

typedef struct {
	vfs_inode_t *upper_root;   /* held */
	vfs_inode_t *lower_root;
	vfs_dentry_t *lower_dent, *upper_dent;   /* pinned while it is mounted */
	vfs_dentry_t *root;
	uint32_t     mounts;
	uint32_t     refs;         /* its mounts and its inodes: one open after the last umount still looks here */
} ovl_sb_t;

/* The three layer inodes are held (vfs_layer_hold): a layer may lose the name
 * any time, and frees what no one holds. */
typedef struct {
	ovl_sb_t    *sb;
	vfs_inode_t *upper;        /* real inode in upper layer, or NULL */
	vfs_inode_t *lower;        /* real inode in lower layer, or NULL */
	vfs_inode_t *upper_parent; /* upper dir this entry lives in (for copy-up) */
	char         name[256];    /* entry name within the parent dir */
} ovl_inode_t;

static vfs_iops_t ovl_iops;
static vfs_fops_t ovl_fops;
static vfs_fops_t ovl_dir_fops;

static vfs_inode_t *active_inode(ovl_inode_t *oi) { return oi->upper ? oi->upper : oi->lower; }

/* a whiteout is a char device with rdev 0 (overlayfs convention) */
static int is_whiteout(vfs_inode_t *in)
{
	return in && S_ISCHR(in->mode) && in->rdev == 0;
}

static void ovl_sb_put(ovl_sb_t *sb)
{
	if (atomic_sub_fetch32(&sb->refs, 1) != 0) return;
	vfs_layer_put(sb->upper_root);
	vfs_layer_put(sb->lower_root);
	kfree(sb);
}

/* takes over the caller's holds on upper and lower, on failure too */
static vfs_inode_t *ovl_make_inode(ovl_sb_t *sb, vfs_inode_t *upper, vfs_inode_t *lower,
                                   vfs_inode_t *upper_parent, const char *name)
{
	vfs_inode_t *real = upper ? upper : lower;
	if (!real) return NULL;

	vfs_inode_t *vi = kmalloc(sizeof(*vi));
	ovl_inode_t *oi = kmalloc(sizeof(*oi));
	if (!vi || !oi) {
		kfree(vi); kfree(oi);
		vfs_layer_put(upper); vfs_layer_put(lower);
		return NULL;
	}
	memset(vi, 0, sizeof(*vi));
	memset(oi, 0, sizeof(*oi));
	atomic_fetch_add32(&sb->refs, 1);
	oi->sb = sb; oi->upper = upper; oi->lower = lower;
	oi->upper_parent = upper_parent ? vfs_layer_hold(upper_parent) : NULL;
	int n = 0; while (name && name[n] && n < 255) { oi->name[n] = name[n]; n++; }
	oi->name[n] = '\0';

	vi->ino      = real->ino;
	vi->mode     = real->mode;
	vi->uid      = real->uid;
	vi->gid      = real->gid;
	vi->size     = real->size;
	vi->nlink    = real->nlink ? real->nlink : 1;
	vi->rdev     = real->rdev;
	vi->atime = real->atime; vi->mtime = real->mtime; vi->ctime = real->ctime;
	vi->priv     = oi;
	vi->i_sb     = sb;
	vi->iops     = &ovl_iops;
	vi->fops     = S_ISDIR(real->mode) ? &ovl_dir_fops : &ovl_fops;
	vi->no_cache = 1;   /* merged view is computed per lookup, never cached */
	/* what is made here is made in the upper layer, by its rules (the umask) */
	vfs_inode_t *top = sb->upper_root ? sb->upper_root : real;
	vi->posixacl = top->posixacl;
	vfs_inode_copy_acl(vi, real);
	return vi;
}

/* ── extended attributes ─────────────────────────────────────
 * The layers have them; trusted.overlay.* is an overlay's own and not shown. */
static int ovl_private(const char *name) { return !strncmp(name, "trusted.overlay.", 16); }

static ssize_t ovl_getxattr(vfs_inode_t *in, const char *name, void *val, size_t size)
{
	return ovl_private(name) ? -EOPNOTSUPP : vfs_inode_getxattr(active_inode(in->priv), name, val, size);
}

/* All of in's names in memory of its own, *n their length or the error */
static char *names_dup(vfs_inode_t *in, ssize_t *n)
{
	char *l = NULL;
	do {   /* again when one was added between the two calls */
		if (l) kfree(l);
		l = NULL;
		if ((*n = vfs_inode_listxattr(in, NULL, 0)) <= 0) return NULL;
		if (!(l = kmalloc((size_t)*n))) { *n = -ENOMEM; return NULL; }
		*n = vfs_inode_listxattr(in, l, (size_t)*n);
	} while (*n == -ERANGE);
	return l;
}

static ssize_t ovl_listxattr(vfs_inode_t *in, char *list, size_t size)
{
	ssize_t n, out = 0;
	char *all = names_dup(active_inode(in->priv), &n);
	for (ssize_t i = 0, l; i < n; i += l) {
		l = (ssize_t)strlen(all + i) + 1;
		if (ovl_private(all + i)) continue;
		if (size && (size_t)(out + l) > size) { n = -ERANGE; break; }
		if (size) memcpy(list + out, all + i, (size_t)l);
		out += l;
	}
	if (all) kfree(all);
	return n < 0 ? n : out;
}

/* A copy has the attributes and ACLs of what it is a copy of, and not those its
 * new directory's default ACL gave it. */
static int copy_up_xattrs(vfs_inode_t *nu, vfs_inode_t *lo)
{
	static const char *const acls[] = { XATTR_ACL_ACCESS, XATTR_ACL_DEFAULT };
	int r = 0;
	for (int i = 0; i < 2; i++) {
		vfs_iattr_t a = { .valid = ATTR_XATTR_REMOVE, .xname = acls[i] };
		if (vfs_inode_getxattr(nu, acls[i], NULL, 0) > 0) vfs_inode_setattr(nu, &a);
	}
	ssize_t n;
	char *all = names_dup(lo, &n);
	for (ssize_t i = 0; i < n && !r; i += (ssize_t)strlen(all + i) + 1) {
		ssize_t vl = ovl_private(all + i) ? -ENODATA : vfs_inode_getxattr(lo, all + i, NULL, 0);
		if (vl < 0) continue;
		char *v = kmalloc((size_t)vl + 1);
		if (!v) { r = -ENOMEM; break; }
		if (vl) vl = vfs_inode_getxattr(lo, all + i, v, (size_t)vl);
		vfs_iattr_t a = { .valid = ATTR_XATTR_SET, .xname = all + i, .xval = v, .xlen = vl > 0 ? (size_t)vl : 0 };
		if (vl >= 0) r = vfs_inode_setattr(nu, &a);
		if (r == -EOPNOTSUPP) r = 0;   /* the upper filesystem has no place for it */
		kfree(v);
	}
	if (all) kfree(all);
	return r ? r : n < 0 ? (int)n : 0;
}

/* ── copy-up ─────────────────────────────────────────────── */

/* A copy-up is made with the caller's identity, so the copy is the caller's
 * until this gives it what the lower inode has, as Linux's ovl_set_attr: owner,
 * group, every permission bit (set-id ones too) and times. One rule for every
 * kind that is copied up. It runs after the data, so nothing the copy writes
 * can take a set-id bit away. */
static int copy_up_attr(vfs_inode_t *nu, vfs_inode_t *lo)
{
	int r = copy_up_xattrs(nu, lo);
	if (r) return r;
	vfs_iattr_t a;
	memset(&a, 0, sizeof a);
	a.valid = ATTR_MODE | ATTR_UID | ATTR_GID | ATTR_ATIME | ATTR_MTIME;
	a.mode  = lo->mode & 07777;
	a.uid   = lo->uid;
	a.gid   = lo->gid;
	a.atime = lo->atime; a.atime_nsec = lo->atime_nsec;
	a.mtime = lo->mtime; a.mtime_nsec = lo->mtime_nsec;
	return vfs_inode_setattr(nu, &a);
}

/* A copied-up entry that could not be finished goes again: a half copy with
 * the caller as owner must not stay in the upper layer. */
static void copy_up_undo(vfs_inode_t *up, const char *name, vfs_inode_t *nu, int dir)
{
	vfs_layer_put(nu);
	if (up->iops->remove) up->iops->remove(up, name, dir);
	else if (!dir && up->iops->unlink) up->iops->unlink(up, name);
}

/* nu, held, is oi's upper inode from now on, unless another task was first */
static void ovl_set_upper(ovl_inode_t *oi, vfs_inode_t *nu)
{
	vfs_inode_t *none = NULL;
	if (!__atomic_compare_exchange_n(&oi->upper, &none, nu, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
		vfs_layer_put(nu);
}

/* Create dir `name` in upper_parent as a copy of lower and return its inode, held.
 * Made 0700 and given lower's attributes once it is there. */
static vfs_inode_t *upper_copy_dir(vfs_inode_t *upper_parent, const char *name, vfs_inode_t *lower)
{
	if (!upper_parent || !upper_parent->iops || !upper_parent->iops->lookup) return NULL;
	vfs_inode_t *ex = vfs_layer_lookup(upper_parent, name);
	if (ex) return ex;
	if (!upper_parent->iops->mkdir) return NULL;
	if (upper_parent->iops->mkdir(upper_parent, name, lower ? 0700 : 0755) != 0) return NULL;
	vfs_inode_t *nu = vfs_layer_lookup(upper_parent, name);
	if (nu && lower && copy_up_attr(nu, lower) != 0) { copy_up_undo(upper_parent, name, nu, 1); return NULL; }
	return nu;
}

/* Materialize a lower-only file in the upper layer: create it under
 * upper_parent and copy the bytes. Sets oi->upper on success. */
static int copy_up_file(ovl_inode_t *oi)
{
	if (oi->upper) return 0;                 /* already in upper */
	if (!oi->lower || !oi->upper_parent) return -1;
	vfs_inode_t *up = oi->upper_parent;
	if (!up->iops || !up->iops->create || !up->iops->lookup) return -1;

	if (up->iops->create(up, oi->name, 0600) != 0) return -1;   /* the caller's until copy_up_attr */
	vfs_inode_t *nu = vfs_layer_lookup(up, oi->name);
	if (!nu) return -1;

	/* copy lower → upper through their file ops */
	if (oi->lower->fops && oi->lower->fops->read && nu->fops && nu->fops->write) {
		vfs_file_t rf = {0}, wf = {0};
		rf.inode = oi->lower; wf.inode = nu;
		char buf[1024];
		ssize_t n;
		while ((n = vfs_kread(&rf, buf, sizeof(buf))) > 0)
			if (vfs_kwrite(&wf, buf, (size_t)n) != n) { copy_up_undo(up, oi->name, nu, 0); return -1; }
		/* a read error is not the end of the file: what is left would pass for all of it */
		if (n < 0) { copy_up_undo(up, oi->name, nu, 0); return -1; }
	}
	if (copy_up_attr(nu, oi->lower) != 0) { copy_up_undo(up, oi->name, nu, 0); return -1; }
	ovl_set_upper(oi, nu);
	return 0;
}

/* ── file ops (delegate to the active layer) ─────────────── */

/* An open overlay file: the layer it reads from, and what that layer's own
 * open left in its file (ext2 counts open files there, and its close uncounts
 * them: without that close the layer stays busy for good). */
typedef struct {
	vfs_inode_t *real;
	void        *real_priv;
	int          opened;       /* the real open ran, so its close must too */
} ovl_file_t;

/* Open the real inode for an overlay file; its file position comes back too. */
static int ovl_real_open(ovl_file_t *of, vfs_inode_t *real, vfs_file_t *file, int flags)
{
	of->real = real; of->real_priv = NULL; of->opened = 0;
	if (real->fops && real->fops->open) {
		vfs_file_t tmp = *file; tmp.inode = real; tmp.priv = NULL;
		int r = real->fops->open(real, &tmp, flags);
		file->pos = tmp.pos;
		if (r) return r;
		of->real_priv = tmp.priv;
		of->opened = 1;
		return 0;
	}
	return 0;
}

static void ovl_real_close(ovl_file_t *of, vfs_file_t *file)
{
	if (!of->opened) return;
	of->opened = 0;
	if (!of->real->fops || !of->real->fops->close) return;
	vfs_file_t tmp = *file; tmp.inode = of->real; tmp.priv = of->real_priv;
	of->real->fops->close(&tmp);
}

static int ovl_open(vfs_inode_t *inode, vfs_file_t *file, int flags)
{
	ovl_inode_t *oi = inode->priv;
	/* a write-intent open of a lower-only file copies up first */
	int wr = (flags & (O_WRONLY | O_RDWR)) || (flags & O_TRUNC);
	if (wr && !oi->upper) { if (copy_up_file(oi) != 0) return -1; }
	vfs_inode_t *real = active_inode(oi);
	if (!real) return -1;
	ovl_file_t *of = kmalloc(sizeof(*of));
	if (!of) return -ENOMEM;
	int r = ovl_real_open(of, real, file, flags);
	if (r) { kfree(of); return r; }
	file->priv = of;
	return 0;
}

/* O_PATH: the real file's own hold (ext2's keeps a removed file), so the
 * overlay file outlives its name as on Linux (LTP execveat03) */
static int ovl_path_hold(vfs_inode_t *inode, vfs_file_t *file, int flags)
{
	ovl_inode_t *oi = inode->priv;
	vfs_inode_t *real = active_inode(oi);
	if (!real || !real->fops || !real->fops->path_hold) return 0;
	ovl_file_t *of = kmalloc(sizeof(*of));
	if (!of) return -ENOMEM;
	of->real = real; of->real_priv = NULL; of->opened = 0;
	vfs_file_t tmp = *file; tmp.inode = real; tmp.priv = NULL;
	int r = real->fops->path_hold(real, &tmp, flags);
	if (r) { kfree(of); return r; }
	of->real_priv = tmp.priv;
	of->opened = 1;
	file->priv = of;
	return 0;
}

static int ovl_path_release(vfs_file_t *f)
{
	ovl_file_t *of = f->priv;
	if (!of) return 0;
	if (of->opened && of->real->fops && of->real->fops->path_release) {
		vfs_file_t tmp = *f; tmp.inode = of->real; tmp.priv = of->real_priv;
		of->real->fops->path_release(&tmp);
	}
	kfree(of);
	f->priv = NULL;
	return 0;
}

static int ovl_close(vfs_file_t *f)
{
	ovl_file_t *of = f->priv;
	if (!of) return 0;
	ovl_real_close(of, f);
	kfree(of);
	f->priv = NULL;
	return 0;
}

static ssize_t ovl_read(vfs_file_t *f, void *buf, size_t len)
{
	ovl_file_t *of = f->priv;
	vfs_inode_t *real = of ? of->real : NULL;
	if (!real || !real->fops || !real->fops->read) return -EINVAL;
	vfs_file_t tmp = *f; tmp.inode = real; tmp.priv = of->real_priv;
	ssize_t r = real->fops->read(&tmp, buf, len);
	f->pos = tmp.pos;
	return r;
}

static ssize_t ovl_write(vfs_file_t *f, const void *buf, size_t len)
{
	ovl_inode_t *oi = f->inode->priv;
	ovl_file_t *of = f->priv;
	if (!of) return -EINVAL;
	if (!oi->upper && copy_up_file(oi) != 0) return -ENOSPC;
	if (of->real != oi->upper) {   /* opened on the lower layer: move this file up */
		ovl_real_close(of, f);
		if (ovl_real_open(of, oi->upper, f, f->flags & ~(O_TRUNC | O_CREAT)) != 0) return -EIO;
	}
	vfs_inode_t *real = oi->upper;
	if (!real || !real->fops || !real->fops->write) return -EINVAL;
	vfs_file_t tmp = *f; tmp.inode = real; tmp.priv = of->real_priv;
	ssize_t r = real->fops->write(&tmp, buf, len);
	f->pos = tmp.pos;
	if (r > 0) { f->inode->size = real->size; }
	return r;
}

/* as Linux's ovl_fallocate: the file is copied up and the layer below it does
 * the allocating (or says it cannot) */
static int ovl_fallocate(vfs_inode_t *inode, int mode, uint64_t off, uint64_t len)
{
	ovl_inode_t *oi = inode->priv;
	if (!oi->upper && copy_up_file(oi) != 0) return -ENOSPC;
	vfs_inode_t *real = oi->upper;
	if (!real || !real->fops || !real->fops->fallocate) return -EOPNOTSUPP;
	int r = real->fops->fallocate(real, mode, off, len);
	if (r == 0) inode->size = real->size;
	return r;
}

/* The file's data is the upper layer's; one still only below has nothing new. */
static int ovl_fsync(vfs_inode_t *inode, int how)
{
	ovl_inode_t *oi = inode->priv;
	return oi->upper ? vfs_sync_inode(oi->upper, how) : 0;
}

static vfs_fops_t ovl_fops = { .open = ovl_open, .close = ovl_close,
	.path_hold = ovl_path_hold, .path_release = ovl_path_release, .read = ovl_read, .write = ovl_write,
                               .fallocate = ovl_fallocate };
static vfs_fops_t ovl_dir_fops = { 0 };

/* ── inode ops ───────────────────────────────────────────── */

/* What a layer's lookup returns is held: an overlay inode keeps its upper and
 * lower ones until it goes (ovl_release), and every probe that keeps nothing
 * gives back at once. */

/* 1 if name is in the layer directory dir, 2 if it is a whiteout there */
static int layer_has(vfs_inode_t *dir, const char *name)
{
	vfs_inode_t *in = dir ? vfs_layer_lookup(dir, name) : NULL;
	int r = !in ? 0 : is_whiteout(in) ? 2 : 1;
	vfs_layer_put(in);
	return r;
}

static vfs_inode_t *ovl_lookup(vfs_inode_t *dir, const char *name)
{
	ovl_inode_t *od = dir->priv;
	vfs_inode_t *u = od->upper ? vfs_layer_lookup(od->upper, name) : NULL;
	if (is_whiteout(u)) { vfs_layer_put(u); return NULL; }   /* deleted in upper: hide lower */
	vfs_inode_t *l = od->lower ? vfs_layer_lookup(od->lower, name) : NULL;
	if (!u && !l) return NULL;
	return ovl_make_inode(od->sb, u, l, od->upper, name);
}

/* the view inode goes: the layer inodes it held go with it (oi itself is the
 * VFS's to free, as any priv) */
static void ovl_release(vfs_inode_t *in)
{
	ovl_inode_t *oi = in->priv;
	if (!oi) return;
	vfs_layer_put(oi->upper);
	vfs_layer_put(oi->lower);
	vfs_layer_put(oi->upper_parent);
	oi->upper = oi->lower = oi->upper_parent = NULL;
	ovl_sb_put(oi->sb);
}

static int ovl_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	ovl_inode_t *od = dir->priv;
	if (idx == 0 || idx == 1) {
		out->ino = dir->ino; out->mode = dir->mode; out->next_off = idx + 1;
		out->name[0] = '.'; out->name[1] = (idx == 1) ? '.' : '\0'; out->name[2] = '\0';
		return 0;
	}
	uint32_t want = idx - 2;
	uint32_t seen = 0;

	/* upper entries first (skip "." ".." and whiteouts) */
	if (od->upper && od->upper->iops && od->upper->iops->readdir) {
		for (uint32_t i = 0; ; i++) {
			vfs_dirent_t d;
			if (od->upper->iops->readdir(od->upper, i, &d) != 0) break;
			if (d.name[0] == '.' && (d.name[1] == '\0' || (d.name[1] == '.' && d.name[2] == '\0'))) continue;
			if (layer_has(od->upper, d.name) == 2) continue;
			if (seen == want) { *out = d; out->next_off = idx + 1; return 0; }
			seen++;
		}
	}
	/* lower entries not shadowed/whited-out by upper */
	if (od->lower && od->lower->iops && od->lower->iops->readdir) {
		for (uint32_t i = 0; ; i++) {
			vfs_dirent_t d;
			if (od->lower->iops->readdir(od->lower, i, &d) != 0) break;
			if (d.name[0] == '.' && (d.name[1] == '\0' || (d.name[1] == '.' && d.name[2] == '\0'))) continue;
			if (od->upper && layer_has(od->upper, d.name)) continue;  /* upper (or whiteout) wins */
			if (seen == want) { *out = d; out->next_off = idx + 1; return 0; }
			seen++;
		}
	}
	return -1;
}

/* ensure dir has an upper counterpart, copying it up if it only exists in lower */
static int dir_copy_up(ovl_inode_t *od)
{
	if (od->upper) return 0;
	if (!od->upper_parent) return -1;
	vfs_inode_t *nu = upper_copy_dir(od->upper_parent, od->name, od->lower);
	if (!nu) return -1;
	ovl_set_upper(od, nu);
	return 0;
}

static int ovl_create(vfs_inode_t *dir, const char *name, mode_t mode)
{
	ovl_inode_t *od = dir->priv;
	if (dir_copy_up(od) != 0) return -1;
	if (!od->upper->iops || !od->upper->iops->create) return -1;
	return od->upper->iops->create(od->upper, name, mode);
}

static int ovl_mkdir(vfs_inode_t *dir, const char *name, mode_t mode)
{
	ovl_inode_t *od = dir->priv;
	if (dir_copy_up(od) != 0) return -1;
	if (!od->upper->iops || !od->upper->iops->mkdir) return -1;
	return od->upper->iops->mkdir(od->upper, name, mode);
}

/* create a whiteout (char dev 0/0) hiding `name` from the lower layer */
static int make_whiteout(vfs_inode_t *upper_dir, const char *name)
{
	if (!upper_dir->iops || !upper_dir->iops->mknod) return -1;
	return upper_dir->iops->mknod(upper_dir, name, S_IFCHR | 0000, 0);
}

static int ovl_unlink(vfs_inode_t *dir, const char *name)
{
	ovl_inode_t *od = dir->priv;
	int in_lower = od->lower && layer_has(od->lower, name);

	if (od->upper && layer_has(od->upper, name)) {
		if (od->upper->iops && od->upper->iops->unlink)
			od->upper->iops->unlink(od->upper, name);
	}
	/* a lower copy still shows through unless we lay down a whiteout */
	if (in_lower) {
		if (!od->upper && dir_copy_up(od) != 0) return -1;
		return make_whiteout(od->upper, name);
	}
	return 0;
}

static int ovl_stat(vfs_inode_t *inode, vfs_stat_t *out)
{
	ovl_inode_t *oi = inode->priv;
	vfs_inode_t *real = active_inode(oi);
	if (real && real->iops && real->iops->stat) return real->iops->stat(real, out);
	out->ino = inode->ino; out->mode = inode->mode; out->nlink = inode->nlink;
	out->uid = inode->uid; out->gid = inode->gid; out->size = inode->size; out->rdev = inode->rdev;
	return 0;
}

static int ovl_readlink(vfs_inode_t *inode, char *buf, size_t sz)
{
	ovl_inode_t *oi = inode->priv;
	vfs_inode_t *real = active_inode(oi);
	if (real && real->iops && real->iops->readlink) return real->iops->readlink(real, buf, sz);
	return -EINVAL;
}

static int ovl_truncate(vfs_inode_t *inode, off_t len)
{
	ovl_inode_t *oi = inode->priv;
	if (!oi->upper) { if (copy_up_file(oi) != 0) return -ENOSPC; }
	vfs_inode_t *real = oi->upper;
	if (real && real->iops && real->iops->truncate) {
		int r = real->iops->truncate(real, len);
		if (r == 0) inode->size = real->size;
		return r;
	}
	return -EINVAL;
}

/* The view inode dies with the lookup: the change has to reach the upper layer. */
static int ovl_setattr(vfs_inode_t *in, const vfs_iattr_t *a)
{
	ovl_inode_t *oi = in->priv;
	const uint32_t ea = ATTR_XATTR_SET | ATTR_XATTR_REMOVE;
	if ((a->valid & ea) && ovl_private(a->xname)) return -EOPNOTSUPP;
	/* a read's atime does not copy up, as Linux's ovl_update_time */
	if (!oi->upper && a->valid != ATTR_ATIME &&
	    (S_ISDIR(in->mode) ? dir_copy_up(oi) : S_ISREG(in->mode) ? copy_up_file(oi) : 0))
		return -ENOSPC;
	int r = oi->upper ? vfs_inode_setattr(oi->upper, a) : 0;
	if (r) return r;
	vfs_iattr_t rest = *a;
	rest.valid &= ~ea;
	vfs_iattr_apply(in, &rest);
	vfs_inode_copy_acl(in, active_inode(oi));
	return 0;
}

static vfs_iops_t ovl_iops = {
	.fsync    = ovl_fsync,
	.release  = ovl_release,
	.setattr  = ovl_setattr,
	.getxattr = ovl_getxattr,
	.listxattr = ovl_listxattr,
	.lookup   = ovl_lookup,
	.create   = ovl_create,
	.mkdir    = ovl_mkdir,
	.unlink   = ovl_unlink,
	.readdir  = ovl_readdir,
	.stat     = ovl_stat,
	.readlink = ovl_readlink,
	.truncate = ovl_truncate,
};

/* ── mount ───────────────────────────────────────────────── */

/* The value of option key, up to its ',' or the end, in out: 1, 0 when it is
 * not given, or -ENAMETOOLONG when out has no room for all of it */
static int get_opt(const char *opts, const char *key, char *out, size_t sz)
{
	size_t klen = strlen(key);
	for (const char *p = opts, *e; p && *p; p = *e ? e + 1 : e) {
		for (e = p; *e && *e != ','; e++) ;
		if (strncmp(p, key, klen) != 0 || p[klen] != '=') continue;
		p += klen + 1;
		if ((size_t)(e - p) >= sz) return -ENAMETOOLONG;
		memcpy(out, p, (size_t)(e - p));
		out[e - p] = '\0';
		return 1;
	}
	return 0;
}

static void ovl_get_sb(void *priv)
{
	ovl_sb_t *sb = priv;
	atomic_fetch_add32(&sb->refs, 1);
	atomic_fetch_add32(&sb->mounts, 1);
}

static void ovl_kill_sb(void *priv)
{
	ovl_sb_t *sb = priv;
	if (atomic_sub_fetch32(&sb->mounts, 1) == 0) {
		vfs_dentry_free_tree(sb->root, 1);
		vfs_dentry_unpin(sb->lower_dent);
		if (sb->upper_dent) vfs_dentry_unpin(sb->upper_dent);
	}
	ovl_sb_put(sb);
}

/* A layer named relative to the mounter's cwd, as Linux's kern_path on the
 * option: made absolute here (LTP gives "lowerdir=mntpoint/lower" and every
 * overlay test it has broke with EINVAL). 0, or -ENAMETOOLONG. */
static int ovl_abs(char *path, size_t sz)
{
	if (path[0] == '/') return 0;
	fs_path_t *cwd = fs_cwd_get(task_current()->fs);
	size_t cl = strlen(cwd->s), pl = strlen(path);
	int r = -ENAMETOOLONG;
	if (cl + 1 + pl < sz) {
		memmove(path + cl + 1, path, pl + 1);
		memcpy(path, cwd->s, cl);
		path[cl] = '/';
		if (cl == 1) memmove(path + 1, path + 2, pl + 1);   /* the cwd is "/" */
		r = 0;
	}
	fs_path_put(cwd);
	return r;
}

/* The directory option key names: 1 and its dentry in *d, pinned, 0 when it is
 * not given, or why there is none (-ENOENT, -EINVAL for a file, ...) */
static int ovl_layer(const char *opts, const char *key, vfs_dentry_t **d)
{
	PATHBUF(path);
	*d = NULL;
	if (!path) return -ENOMEM;
	int r = get_opt(opts, key, path, PATH_MAX);
	if (r > 0 && ovl_abs(path, PATH_MAX)) r = -ENAMETOOLONG;
	if (r <= 0) return r;
	vfs_dentry_t *at = vfs_dentry_resolve_kept(path);
	if (at && at->inode && S_ISDIR(at->inode->mode)) { *d = at; return 1; }
	r = at && at->inode ? -EINVAL : -ENOENT;
	if (at) vfs_dentry_unpin(at);
	return r;
}

static int ovl_below(const vfs_dentry_t *d, const vfs_dentry_t *top)
{
	while (d && d != top) d = d->parent;
	return d != NULL;
}

/* lowerdir=, and upperdir= for one that can be written. workdir= is not used, as
 * no rename needs a second directory yet; one inside the upper directory, or
 * around it, is EINVAL as on Linux (ovl_workdir_ok). */
int overlay_mount(vfs_mount_t *mnt, void *data)
{
	vfs_dentry_t *ld, *ud;
	int r = ovl_layer(data, "lowerdir", &ld);
	if (r <= 0) return r ? r : -EINVAL;
	if ((r = ovl_layer(data, "upperdir", &ud)) < 0) { vfs_dentry_unpin(ld); return r; }
	if (ud) {
		vfs_dentry_t *wd;
		r = ovl_layer(data, "workdir", &wd);
		int inside = r > 0 && (ovl_below(wd, ud) || ovl_below(ud, wd));
		if (r > 0) vfs_dentry_unpin(wd);
		if (r < 0 || inside) {
			vfs_dentry_unpin(ld);
			vfs_dentry_unpin(ud);
			return r < 0 ? r : -EINVAL;
		}
		vfs_dentry_share(ud);   /* names go from it through the overlay, past its own dentries */
	}

	ovl_sb_t *sb = kmalloc(sizeof(*sb));
	vfs_inode_t *root = NULL;
	if (sb) {
		memset(sb, 0, sizeof(*sb));
		sb->mounts = sb->refs = 1;
		sb->lower_dent = ld;
		sb->upper_dent = ud;
		sb->lower_root = vfs_layer_hold(ld->inode);
		sb->upper_root = ud ? vfs_layer_hold(ud->inode) : NULL;
		root = ovl_make_inode(sb, ud ? vfs_layer_hold(ud->inode) : NULL, vfs_layer_hold(ld->inode), sb->upper_root, "");
		if (root && !(sb->root = vfs_dentry_create(NULL, "/", root))) vfs_inode_free(root);
	}
	if (!sb || !sb->root) {
		if (sb) ovl_sb_put(sb);
		vfs_dentry_unpin(ld);
		if (ud) vfs_dentry_unpin(ud);
		return -ENOMEM;
	}

	mnt->root    = sb->root;
	mnt->priv    = sb;
	mnt->kill_sb = ovl_kill_sb;
	mnt->get_sb  = ovl_get_sb;
	return 0;
}

void overlay_register(void)
{
	vfs_register_fs("overlay", overlay_mount);
}
