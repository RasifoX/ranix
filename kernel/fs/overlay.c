/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/fs/overlay.h>
#include <kernel/mm/vm.h>
#include <kernel/vfs.h>
#include <kernel/vfs_acl.h>
#include <kernel/proc.h>
#include <kernel/csprng.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>
#include <kernel/lib/kfmt.h>
#include <kernel/kprintf.h>
#include <kernel/sync.h>
#include <kernel/errno.h>
#include <kernel/fs_struct.h>
#include <kernel/pathbuf.h>

/*
 * overlayfs: one tree out of lower directories that are only read and an upper one.
 *
 * A lookup asks the upper layer, then the lower ones in the order they were given;
 * directories of one name are shown as one. What is changed is copied to the upper layer
 * first, and before it every directory above it that is not there yet, the outermost
 * first. A copy is made in the workdir and moved to its name whole. A removed name leaves
 * a whiteout (a character device 0/0) where a lower layer has it, and a directory made in
 * the place of one is opaque (trusted.overlay.opaque): nothing of the layers below shows
 * in it. A lower layer may have both, from the time it was an upper one.
 *
 * Without an upper directory all of it can only be read.
 */

#define OVL_LISTS 256
#define OVL_LOWERS_MAX 500   /* as Linux */
#define OVL_DEPTH_MAX 2      /* an overlay may be a layer of one that is no layer itself */

typedef struct ovl_inode ovl_inode_t;

/* What the lower layers show under one name, the topmost first, held: one thing, or the
 * directories that are shown as one */
typedef struct {
	uint32_t     n;
	vfs_inode_t *in[];
} ovl_stack_t;

typedef struct {
	vfs_dentry_t *dent;        /* pinned while it is mounted, and the mount it is on held */
	vfs_mount_t  *on;
	const void   *fs;          /* i_sb of what is in it */
	uint64_t      numbers;     /* added to the numbers of that filesystem, see lower_ino */
} ovl_layer_t;

/* An inode a lookup made. What the VFS reads in it is the layer's file's, and that may have
 * more of them: made again after the cache dropped one, or by another name of the file. */
typedef struct ovl_view {
	vfs_inode_t      vi;       /* the first: the VFS frees it */
	struct ovl_view *next;     /* the node's next */
} ovl_view_t;

typedef struct {
	vfs_inode_t *upper_root;   /* held */
	vfs_inode_t *lower_root;   /* the topmost lower layer's */
	vfs_inode_t *work;         /* where copies are made; NULL: in their own place */
	vfs_dentry_t *upper_dent, *work_dent;   /* the same */
	vfs_mount_t  *upper_on, *work_on;
	vfs_dentry_t *root;
	uint64_t     id;           /* this mount's, see copied_t */
	uint32_t     mounts;
	uint32_t     refs;         /* its mounts and its nodes: one open after the last umount still looks here */
	uint32_t     copies;       /* names given in work so far */
	uint32_t     steps;        /* odd while a change of more than one step is under way */
	uint32_t     parts;        /* of the numbers: one for every filesystem in it */
	int          depth;        /* overlays one on the other, this one too */
	mutex_t      change;       /* one change of the upper layer's names at a time */
	spinlock_t   lock;         /* the lists, and every node's refs, parent, name, upper and views */
	ovl_inode_t *nodes[OVL_LISTS];
	ovl_inode_t *uppers[OVL_LISTS];   /* nodes with an upper inode, by its number: all names of a file in one list */
	uint32_t     nlower;
	ovl_layer_t  lower[];      /* the topmost first */
} ovl_sb_t;

/* One name of the merged tree, for every inode a lookup makes of it: copied up for one, it
 * is copied up for all. The layer inodes are held (vfs_layer_hold): a layer may lose
 * the name any time, and frees what no one holds. */
struct ovl_inode {
	ovl_sb_t    *sb;
	ovl_inode_t *parent;       /* held; NULL: the root */
	ovl_inode_t *next;         /* in sb->nodes */
	ovl_inode_t *unext;        /* in sb->uppers, in the list for upper_no */
	ovl_view_t  *views;
	uint64_t     upper_no;
	uint64_t     ino;          /* its st_ino, see ovl_ino */
	uint32_t     refs;
	int          listed;       /* found in sb->nodes by parent and name */
	int          gone;         /* the name is no longer this one's */
	int          opaque;       /* made so since it was looked up: nothing of lower shows in it */
	vfs_inode_t *upper;        /* real inode in upper layer, or NULL; set once */
	ovl_stack_t *low;          /* what the lower layers have, or NULL; it stays the same */
	char         name[256];    /* entry name within the parent dir */
};

static vfs_iops_t ovl_iops;
static vfs_fops_t ovl_fops;
static vfs_fops_t ovl_dir_fops;

static vfs_inode_t *upper_of(const ovl_inode_t *oi) { return __atomic_load_n(&oi->upper, __ATOMIC_ACQUIRE); }

/* What it is copied up from, or NULL */
static vfs_inode_t *lower_of(const ovl_inode_t *oi) { return oi->low ? oi->low->in[0] : NULL; }

static vfs_inode_t *active_inode(const ovl_inode_t *oi)
{
	vfs_inode_t *up = upper_of(oi);
	return up ? up : lower_of(oi);
}

/* The lower directories that show through d, or NULL */
static const ovl_stack_t *below(const ovl_inode_t *d)
{
	return __atomic_load_n(&d->gone, __ATOMIC_ACQUIRE) || __atomic_load_n(&d->opaque, __ATOMIC_ACQUIRE) ? NULL : d->low;
}

static void stack_put(ovl_stack_t *s)
{
	for (uint32_t i = 0; s && i < s->n; i++) vfs_layer_put(s->in[i]);
	kfree(s);
}

/* a whiteout is a char device with rdev 0 (overlayfs convention) */
static int is_whiteout(vfs_inode_t *in)
{
	return in && S_ISCHR(in->mode) && in->rdev == 0;
}

static int same_real(const vfs_inode_t *a, const vfs_inode_t *b)
{
	return a == b || (a->ino == b->ino && a->i_sb == b->i_sb);
}

/* Filesystems number their files each from the start: each has its part here, told from the
 * others by bits no filesystem uses. The number of what is ino in the lower layer in is of. */
static uint64_t lower_ino(const ovl_sb_t *sb, const vfs_inode_t *in, uint64_t ino)
{
	const ovl_layer_t *l = sb->lower;
	while (l->fs != in->i_sb && l < &sb->lower[sb->nlower - 1]) l++;
	return ino + l->numbers;
}

/* On a copy: the number it is shown with while the overlay that made it is mounted. The
 * next one may have another lower layer, where that number is another file's. */
#define XATTR_INO "trusted.overlay.ino"
typedef struct { uint64_t mount, ino; } copied_t;

/* The number of what the layers have under a name. It is the same before and after a
 * copy-up: rm -r, find and tar know by it what they walk. A directory of several layers has
 * the topmost lower one's, a copy of a file that of what it was made from. */
static uint64_t ovl_ino(const ovl_sb_t *sb, vfs_inode_t *u, const ovl_stack_t *low)
{
	copied_t c;
	if (!u || (low && S_ISDIR(u->mode))) return lower_ino(sb, low->in[0], low->in[0]->ino);
	if (!S_ISDIR(u->mode) && vfs_inode_getxattr(u, XATTR_INO, &c, sizeof c) == sizeof c && c.mount == sb->id) return c.ino;
	return u->ino;
}

static void ovl_sb_put(ovl_sb_t *sb)
{
	if (atomic_sub_fetch32(&sb->refs, 1) != 0) return;
	vfs_layer_put(sb->upper_root);
	vfs_layer_put(sb->lower_root);
	vfs_layer_put(sb->work);
	kfree(sb);
}

/* ── nodes ───────────────────────────────────────────────── */

static ovl_inode_t **node_list(ovl_sb_t *sb, const ovl_inode_t *parent, const char *name)
{
	uint32_t h = (uint32_t)((uintptr_t)parent >> 4);
	while (*name) h = h * 31 + (uint8_t)*name++;
	return &sb->nodes[h % OVL_LISTS];
}

/* The next five with sb->lock held */
static ovl_inode_t *node_find(ovl_sb_t *sb, const ovl_inode_t *parent, const char *name)
{
	ovl_inode_t *n = *node_list(sb, parent, name);
	while (n && (n->parent != parent || strcmp(n->name, name))) n = n->next;
	return n;
}

static void node_enlist(ovl_inode_t *n)
{
	ovl_inode_t **l = node_list(n->sb, n->parent, n->name);
	n->next = *l;
	*l = n;
	n->listed = 1;
}

static void node_unlist(ovl_inode_t *n)
{
	if (!n->listed) return;
	ovl_inode_t **l = node_list(n->sb, n->parent, n->name);
	while (*l != n) l = &(*l)->next;
	*l = n->next;
	n->listed = 0;
}

static ovl_inode_t **upper_list(ovl_inode_t *n) { return &n->sb->uppers[n->upper_no % OVL_LISTS]; }

static void upper_enlist(ovl_inode_t *n, vfs_inode_t *up)
{
	n->upper_no = up->ino;
	ovl_inode_t **l = upper_list(n);
	n->unext = *l;
	*l = n;
	__atomic_store_n(&n->upper, up, __ATOMIC_RELEASE);
}

static void upper_unlist(ovl_inode_t *n)
{
	if (!n->upper) return;
	ovl_inode_t **l = upper_list(n);
	while (*l != n) l = &(*l)->unext;
	*l = n->unext;
}

static void node_put(ovl_inode_t *n)
{
	while (n) {
		ovl_sb_t *sb = n->sb;
		uint64_t f = spin_lock_irq(&sb->lock);
		ovl_inode_t *parent = n->parent;   /* a rename gives it another */
		int last = --n->refs == 0;
		if (last) {
			node_unlist(n);
			upper_unlist(n);
		}
		spin_unlock_irq(&sb->lock, f);
		if (!last) return;
		vfs_layer_put(n->upper);
		stack_put(n->low);
		kfree(n);
		ovl_sb_put(sb);
		n = parent;
	}
}

/* ── the inodes of a node ────────────────────────────────── */

/* With sb->lock held */
static void view_fill(vfs_inode_t *vi)
{
	const ovl_inode_t *n = vi->priv;
	vfs_inode_t *real = active_inode(n);
	vi->ino   = n->ino;
	vi->mode  = real->mode;
	vi->uid   = real->uid;
	vi->gid   = real->gid;
	vi->size  = real->size;
	vi->nlink = real->nlink ? real->nlink : 1;
	vi->i_flags = real->i_flags;
	vi->atime = real->atime; vi->atime_nsec = real->atime_nsec;
	vi->mtime = real->mtime; vi->mtime_nsec = real->mtime_nsec;
	vi->ctime = real->ctime; vi->ctime_nsec = real->ctime_nsec;
	if (vi->acl != real->acl) vfs_inode_copy_acl(vi, real);
	if (n->upper) __atomic_store_n(&vi->turn, real->turn, __ATOMIC_RELEASE);
}

/* nu, held, is n's upper inode from now on, unless another task was first */
static void ovl_set_upper(ovl_inode_t *n, vfs_inode_t *nu)
{
	uint64_t ino = ovl_ino(n->sb, nu, n->low), f = spin_lock_irq(&n->sb->lock);
	int late = n->upper != NULL;
	if (!late) {
		n->ino = ino;
		upper_enlist(n, nu);
		for (ovl_view_t *v = n->views; v; v = v->next) view_fill(&v->vi);
	}
	spin_unlock_irq(&n->sb->lock, f);
	if (late) vfs_layer_put(nu);
}

/* n's upper file has changed: every inode made of it shows that, by its other names too */
static void ovl_show(ovl_inode_t *n)
{
	uint64_t f = spin_lock_irq(&n->sb->lock);
	for (ovl_inode_t *m = n->upper ? *upper_list(n) : NULL; m; m = m->unext) {
		if (!same_real(m->upper, n->upper)) continue;
		for (ovl_view_t *v = m->views; v; v = v->next) view_fill(&v->vi);
	}
	spin_unlock_irq(&n->sb->lock, f);
}

/* The node of name in parent, held: u and low are what the layers have there, found while
 * steps was at. NULL when it no longer is, too: a change may have come between. Takes
 * over the holds on both, on failure too. */
static ovl_inode_t *node_get(ovl_sb_t *sb, ovl_inode_t *parent, const char *name, vfs_inode_t *u, ovl_stack_t *low, uint32_t at)
{
	ovl_inode_t *n = kmalloc(sizeof(*n)), *old = NULL;
	if (!n) { vfs_layer_put(u); stack_put(low); return NULL; }
	memset(n, 0, sizeof(*n));
	n->sb = sb;
	n->refs = 1;
	n->low = low;
	n->parent = parent;
	n->ino = ovl_ino(sb, u, low);
	ksnprintf(n->name, sizeof n->name, "%s", name);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	uint64_t f = spin_lock_irq(&sb->lock);
	int late = __atomic_load_n(&sb->steps, __ATOMIC_ACQUIRE) != at;
	if (!late && parent) old = node_find(sb, parent, name);
	if (old && ((u && old->upper && !same_real(old->upper, u)) || ((!u || S_ISDIR(u->mode)) && !below(old) != !low))) {
		node_unlist(old);   /* the layers were changed behind the overlay's back */
		__atomic_store_n(&old->gone, 1, __ATOMIC_RELEASE);
		old = NULL;
	}
	if (old) {
		old->refs++;
	} else if (!late) {
		if (parent) { parent->refs++; node_enlist(n); }
		if (u) upper_enlist(n, u);
		atomic_fetch_add32(&sb->refs, 1);
	}
	spin_unlock_irq(&sb->lock, f);
	if (!old && !late) return n;
	kfree(n);
	stack_put(low);
	if (!old) vfs_layer_put(u);
	else if (u) ovl_set_upper(old, u);
	return old;
}

/* What had name in parent has it no longer: whoever holds it keeps it all the same */
static void name_gone(ovl_inode_t *parent, const char *name)
{
	uint64_t f = spin_lock_irq(&parent->sb->lock);
	ovl_inode_t *n = node_find(parent->sb, parent, name);
	if (n) {
		node_unlist(n);
		__atomic_store_n(&n->gone, 1, __ATOMIC_RELEASE);
	}
	spin_unlock_irq(&parent->sb->lock, f);
}

/* d is called name in parent from now on */
static void node_move(ovl_inode_t *d, ovl_inode_t *parent, const char *name)
{
	ovl_inode_t *was = d->parent;
	uint64_t f = spin_lock_irq(&d->sb->lock);
	node_unlist(d);
	parent->refs++;
	d->parent = parent;
	ksnprintf(d->name, sizeof d->name, "%s", name);
	node_enlist(d);
	spin_unlock_irq(&d->sb->lock, f);
	node_put(was);
}

/* An inode for n, whose hold it takes over, on failure too */
static vfs_inode_t *ovl_make_inode(ovl_inode_t *n)
{
	ovl_view_t *v = n ? kmalloc(sizeof(*v)) : NULL;
	if (!v) { node_put(n); return NULL; }
	memset(v, 0, sizeof(*v));
	ovl_sb_t *sb = n->sb;
	vfs_inode_t *vi = &v->vi;
	vi->priv     = n;
	vi->priv_static = 1;   /* shared: ovl_release lets go of it, not kfree */
	vi->i_sb     = sb;
	vi->iops     = &ovl_iops;
	vi->lookup_copy = 1;   /* the layers keep the file: the cache may drop it and look again */
	uint64_t f = spin_lock_irq(&sb->lock);
	vfs_inode_t *real = active_inode(n);
	vi->rdev     = real->rdev;
	vi->fops     = S_ISDIR(real->mode) ? &ovl_dir_fops : S_ISLNK(real->mode) ? NULL : &ovl_fops;
	/* what is made here is made in the upper layer, by its rules (the umask) */
	vi->posixacl = (sb->upper_root ? sb->upper_root : real)->posixacl;
	view_fill(vi);
	v->next = n->views;
	n->views = v;
	spin_unlock_irq(&sb->lock, f);
	return vi;
}

/* the view inode goes, and its hold on the node with it */
static void ovl_release(vfs_inode_t *in)
{
	ovl_inode_t *n = in->priv;
	uint64_t f = spin_lock_irq(&n->sb->lock);
	ovl_view_t **l = &n->views;
	while (&(*l)->vi != in) l = &(*l)->next;
	*l = (*l)->next;
	spin_unlock_irq(&n->sb->lock, f);
	node_put(n);
	in->priv = NULL;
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
	return r ? r : n < 0 && n != -EOPNOTSUPP ? (int)n : 0;   /* a layer without attributes has none to copy */
}

/* ── the upper layer ─────────────────────────────────────── */

/* Every change of its names is made under change. One of more than one step says so
 * before the first: a lookup beside it looks again when it is over. */
static void ovl_lock(ovl_sb_t *sb) { mutex_lock(&sb->change); }

static void ovl_steps(ovl_sb_t *sb)
{
	if (!(sb->steps & 1)) atomic_fetch_add32(&sb->steps, 1);
}

static void ovl_unlock(ovl_sb_t *sb)
{
	if (sb->steps & 1) atomic_fetch_add32(&sb->steps, 1);
	mutex_unlock(&sb->change);
}

/* What a new name is to be: another name of file, a symbolic link to target, or a new
 * thing of this kind */
typedef struct {
	mode_t       kind, mode;
	dev_t        dev;
	const char  *target;
	vfs_inode_t *file;
} ovl_new_t;

static int layer_make(vfs_inode_t *dir, const char *name, const ovl_new_t *w)
{
	const vfs_iops_t *o = dir->iops;
	if (w->file)          return o->link ? o->link(dir, name, w->file) : -EPERM;
	if (S_ISLNK(w->kind)) return o->symlink ? o->symlink(dir, name, w->target) : -EPERM;
	if (S_ISDIR(w->kind)) return o->mkdir ? o->mkdir(dir, name, w->mode) : -EPERM;
	if (S_ISREG(w->kind)) return o->create ? o->create(dir, name, w->mode) : -EPERM;
	return o->mknod ? o->mknod(dir, name, w->mode, w->dev) : -EPERM;
}

static int layer_remove(vfs_inode_t *dir, const char *name, int isdir)
{
	if (dir->iops->remove) return dir->iops->remove(dir, name, isdir);
	return dir->iops->unlink ? dir->iops->unlink(dir, name) : -EPERM;
}

static int layer_move(vfs_inode_t *from, const char *name, vfs_inode_t *to, const char *as, unsigned flags)
{
	if (flags) return from->iops->rename2 ? from->iops->rename2(from, name, to, as, flags) : -EINVAL;
	return from->iops->rename ? from->iops->rename(from, name, to, as) : -EPERM;
}

/* create a whiteout (char dev 0/0) hiding what the layers below have as `name` */
static int make_whiteout(vfs_inode_t *dir, const char *name)
{
	const ovl_new_t w = { .kind = S_IFCHR, .mode = S_IFCHR };
	return layer_make(dir, name, &w);
}

/* The next name of a layer's directory after *at, "." and ".." left out; -1: none, or why
 * it cannot be read */
static int layer_next(vfs_inode_t *dir, uint32_t *at, vfs_dirent_t *out)
{
	int r = -1;
	while (dir->iops->readdir && !(r = dir->iops->readdir(dir, *at, out))) {
		*at = out->next_off;
		if (strcmp(out->name, ".") && strcmp(out->name, "..")) break;
	}
	return r;
}

/* Take every name out of a layer's directory: the whiteouts of one that is to go, or
 * what a machine that stopped in the middle left in the workdir */
static int layer_clear(vfs_inode_t *dir)
{
	vfs_dirent_t d;
	int r = 0, end = 0;
	for (uint32_t at = 0; !r && !(end = layer_next(dir, &at, &d)); at = 0)
		r = layer_remove(dir, d.name, S_ISDIR(d.mode));
	return r ? r : end == -1 ? 0 : end;
}

/* 1 if name is in the layer directory dir, 2 if it is a whiteout there. What a layer's
 * lookup returns is held, and a probe that keeps nothing gives it back at once. */
static int layer_has(vfs_inode_t *dir, const char *name)
{
	vfs_inode_t *in = dir ? vfs_layer_lookup(dir, name) : NULL;
	int r = !in ? 0 : is_whiteout(in) ? 2 : 1;
	vfs_layer_put(in);
	return r;
}

#define XATTR_OPAQUE "trusted.overlay.opaque"

static int is_opaque(vfs_inode_t *dir)
{
	char v = 0;
	return vfs_inode_getxattr(dir, XATTR_OPAQUE, &v, 1) == 1 && v == 'y';
}

/* An attribute of the overlay's own on what is in the upper layer */
static int layer_mark(vfs_inode_t *in, const char *name, const void *val, size_t len)
{
	vfs_iattr_t a = { .valid = ATTR_XATTR_SET, .xname = name, .xval = val, .xlen = len };
	return vfs_inode_setattr(in, &a);
}

static int make_opaque(vfs_inode_t *dir) { return layer_mark(dir, XATTR_OPAQUE, "y", 1); }

/* ── copy-up ─────────────────────────────────────────────── */

static void attr_times(vfs_iattr_t *a, const vfs_inode_t *in)
{
	a->valid |= ATTR_ATIME | ATTR_MTIME;
	a->atime = in->atime; a->atime_nsec = in->atime_nsec;
	a->mtime = in->mtime; a->mtime_nsec = in->mtime_nsec;
}

/* A copy-up is made with the caller's identity, so the copy is the caller's
 * until this gives it what the lower inode has, as Linux's ovl_set_attr: owner,
 * group, every permission bit (set-id ones too) and times. One rule for every
 * kind that is copied up. It runs after the data, so nothing the copy writes
 * can take a set-id bit away. */
static int copy_up_attr(vfs_inode_t *nu, vfs_inode_t *lo)
{
	int link = S_ISLNK(lo->mode);   /* it has neither mode nor attributes of its own */
	int r = link ? 0 : copy_up_xattrs(nu, lo);
	if (r) return r;
	vfs_iattr_t a;
	memset(&a, 0, sizeof a);
	a.valid = ATTR_UID | ATTR_GID | (link ? 0 : ATTR_MODE);
	a.mode  = lo->mode & 07777;
	a.uid   = lo->uid;
	a.gid   = lo->gid;
	attr_times(&a, lo);
	return vfs_inode_setattr(nu, &a);
}

#define COPY_STEP 16384

/* The copy reads and writes files that are open, as every reader's are: what a layer's
 * file reads from may be made by its open (/proc, cgroupfs, FUSE). */
static int layer_open(vfs_file_t *f, vfs_inode_t *in, int flags)
{
	*f = (vfs_file_t){ .inode = in, .flags = flags };
	return in->fops->open ? in->fops->open(in, f, flags) : 0;
}

static int layer_close(vfs_file_t *f)
{
	return f->inode->fops->close ? f->inode->fops->close(f) : 0;
}

/* The first upto bytes of lo's data, or all of it; a step of zeros stays a hole. They are
 * on the disk before the copy gets its name: a crash must not leave a part of the file
 * where all of it was. */
static int copy_up_data(vfs_inode_t *nu, vfs_inode_t *lo, uint64_t upto)
{
	if (!lo->fops || !lo->fops->read || !nu->fops || !nu->fops->write || !upto) return 0;
	uint64_t *buf = kmalloc(COPY_STEP);
	if (!buf) return -ENOMEM;
	vfs_file_t rf, wf;
	uint64_t at = 0;
	int hole = 0, r = layer_open(&rf, lo, O_RDONLY);
	if (r) { kfree(buf); return r; }
	if ((r = layer_open(&wf, nu, O_WRONLY))) { layer_close(&rf); kfree(buf); return r; }
	while (!r && at < upto) {
		ssize_t n = vfs_kread(&rf, buf, upto - at < COPY_STEP ? (size_t)(upto - at) : COPY_STEP);
		/* a read error is not the end of the file: what is left would pass for all of it */
		if (n <= 0) { r = (int)n; break; }
		hole = n == COPY_STEP && nu->iops->truncate != NULL;
		for (size_t i = 0; hole && i < COPY_STEP / sizeof *buf; i++) hole = !buf[i];
		wf.pos = (off_t)at;
		ssize_t put = hole ? n : vfs_kwrite(&wf, buf, (size_t)n);
		if (put != n) r = put < 0 ? (int)put : -ENOSPC;
		at += (uint64_t)n;
		if (fatal_signal_pending(task_current())) r = -EINTR;
	}
	kfree(buf);
	layer_close(&rf);
	if (!r && hole) r = nu->iops->truncate(nu, (off_t)at);
	if (!r && at) r = vfs_fsync_inode(nu);   /* a FUSE program is asked by its open file */
	int cr = layer_close(&wf);   /* some learn only now that they could not write */
	return r ? r : cr;
}

/* A copy of n's lower inode in dir under name; its inode, held, in *out. One that could not
 * be finished goes again: a half copy with the caller as owner must not stay. */
static int copy_make(vfs_inode_t *dir, const char *name, const ovl_inode_t *n, uint64_t upto, vfs_inode_t **out)
{
	vfs_inode_t *lo = lower_of(n);
	ovl_new_t w = { .kind = lo->mode & 0170000, .mode = S_ISDIR(lo->mode) ? 0700 : 0600, .dev = lo->rdev };
	char *target = NULL;
	int r = 0;
	if (S_ISLNK(lo->mode)) {
		w.target = target = kmalloc(PATH_MAX);
		r = !target ? -ENOMEM : lo->iops->readlink ? lo->iops->readlink(lo, target, PATH_MAX) : -EINVAL;
	} else if (!S_ISREG(lo->mode) && !S_ISDIR(lo->mode)) {
		w.mode |= w.kind;
	}
	if (r >= 0) r = layer_make(dir, name, &w);
	if (target) kfree(target);
	if (r) return r;
	vfs_inode_t *nu = vfs_layer_lookup(dir, name);
	if (!nu) return -EIO;
	if (S_ISREG(lo->mode)) r = copy_up_data(nu, lo, upto);
	if (!r) r = copy_up_attr(nu, lo);
	if (r) {
		vfs_layer_put(nu);
		layer_remove(dir, name, S_ISDIR(lo->mode));
		return r;
	}
	if (!S_ISDIR(lo->mode) && lo->nlink <= 1) {   /* with more names below, those are another file from now on */
		const copied_t c = { n->sb->id, lower_ino(n->sb, lo, lo->ino) };
		layer_mark(nu, XATTR_INO, &c, sizeof c);   /* where that cannot be kept, the copy shows its own number */
	}
	*out = nu;
	return 0;
}

/* Copy n to the upper layer, where its directory is already. The data is read beside
 * every other change: of two tasks that copy one file the second takes the first's. */
static int copy_up_one(ovl_inode_t *n, uint64_t upto)
{
	ovl_sb_t *sb = n->sb;
	vfs_inode_t *nu = NULL, *work = sb->work;
	char tmp[16];
	int r = 0, isdir = S_ISDIR(lower_of(n)->mode), named = 0;
	if (!sb->upper_root) return -EROFS;
	if (work) {
		ksnprintf(tmp, sizeof tmp, "#%x", atomic_fetch_add32(&sb->copies, 1));
		r = copy_make(work, tmp, n, upto, &nu);
		named = !r;
	}
	ovl_lock(sb);
	vfs_inode_t *dir = n->gone ? NULL : upper_of(n->parent), *ex;
	if (upper_of(n)) {
		r = 0;
	} else if (r) {
	} else if (!dir) {   /* it has no name any more to be copied to */
		r = -ENOENT;
	} else if ((ex = vfs_layer_lookup(dir, n->name))) {
		r = (ex->mode ^ lower_of(n)->mode) & 0170000 ? -EIO : 0;
		if (r) vfs_layer_put(ex); else ovl_set_upper(n, ex);
	} else {
		vfs_iattr_t was = { 0 };
		attr_times(&was, dir);
		ovl_steps(sb);
		if (!work) r = copy_make(dir, n->name, n, upto, &nu);
		else if (!(r = layer_move(work, tmp, dir, n->name, 0))) named = 0;
		vfs_inode_setattr(dir, &was);   /* no one made anything in it */
	}
	if (named) layer_remove(work, tmp, isdir);
	if (nu && (r || upper_of(n))) vfs_layer_put(nu);
	else if (nu) ovl_set_upper(n, nu);
	ovl_unlock(sb);
	return r;
}

/* d, or the outermost directory above it that is not in the upper layer; held: once it
 * is there a rename may take it from its parent, which goes with its last hold */
static ovl_inode_t *lowest_missing(ovl_inode_t *d)
{
	uint64_t f = spin_lock_irq(&d->sb->lock);
	while (d->parent && !upper_of(d->parent)) d = d->parent;
	d->refs++;
	spin_unlock_irq(&d->sb->lock, f);
	return d;
}

/* ensure dir has an upper counterpart: what is missing above it comes first, the
 * outermost of all before the rest */
static int dir_copy_up(ovl_inode_t *d)
{
	int r = 0;
	while (!r && !upper_of(d)) {
		ovl_inode_t *n = lowest_missing(d);
		r = copy_up_one(n, 0);
		node_put(n);
	}
	return r;
}

/* n is in the upper layer from now on, a file with the first upto bytes of its data */
static int node_copy_up(ovl_inode_t *n, uint64_t upto)
{
	if (upper_of(n)) return 0;
	if (S_ISDIR(lower_of(n)->mode)) return dir_copy_up(n);
	uint64_t f = spin_lock_irq(&n->sb->lock);
	ovl_inode_t *dir = n->parent;
	dir->refs++;
	spin_unlock_irq(&n->sb->lock, f);
	int r = dir_copy_up(dir);
	node_put(dir);
	return r ? r : copy_up_one(n, upto);
}

#define ALL_DATA (~0ull)

/* ── file ops (delegate to the active layer) ─────────────── */

/* An open overlay file: the layer it reads from, and what that layer's own
 * open left in its file (ext2 counts open files there, and its close uncounts
 * them: without that close the layer stays busy for good). */
typedef struct ovl_file {
	vfs_inode_t     *real;
	void            *real_priv;
	int              opened;   /* the real open ran, so its close must too */
	struct ovl_file *copy;     /* the copy of real, opened here once the file was copied up */
} ovl_file_t;

/* Open the real inode for an overlay file; the file position it starts at in *pos. */
static int ovl_real_open(ovl_file_t *of, vfs_inode_t *real, const vfs_file_t *file, int flags, off_t *pos)
{
	memset(of, 0, sizeof *of);
	of->real = real;
	if (!real->fops || !real->fops->open) return 0;
	vfs_file_t tmp = *file; tmp.inode = real; tmp.priv = NULL;
	int r = real->fops->open(real, &tmp, flags);
	if (pos) *pos = tmp.pos;
	if (r) return r;
	of->real_priv = tmp.priv;
	of->opened = 1;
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

/* The layer's file f reads and writes: a file copied up since it was opened is read
 * from its copy, as on Linux. NULL: the copy could not be opened. */
static ovl_file_t *ovl_real_file(vfs_file_t *f)
{
	ovl_file_t *of = f->priv, *nu, *c;
	vfs_inode_t *up = upper_of(f->inode->priv);
	if (!of || !up || of->real == up || !S_ISREG(up->mode)) return of;
	if ((c = __atomic_load_n(&of->copy, __ATOMIC_ACQUIRE))) return c;
	if (!(nu = kmalloc(sizeof(*nu)))) return NULL;
	if (ovl_real_open(nu, up, f, f->flags & ~(O_TRUNC | O_CREAT), NULL)) { kfree(nu); return NULL; }
	if (__atomic_compare_exchange_n(&of->copy, &c, nu, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return nu;
	ovl_real_close(nu, f);
	kfree(nu);
	return c;
}

static int ovl_open(vfs_inode_t *inode, vfs_file_t *file, int flags)
{
	ovl_inode_t *oi = inode->priv;
	/* a write-intent open of a lower-only file copies up first */
	int wr = S_ISREG(inode->mode) && (flags & (O_WRONLY | O_RDWR | O_TRUNC));
	int r = wr ? node_copy_up(oi, flags & O_TRUNC ? 0 : ALL_DATA) : 0;
	if (r) return r;
	ovl_file_t *of = kmalloc(sizeof(*of));
	if (!of) return -ENOMEM;
	vfs_inode_t *real = active_inode(oi);
	VFS_TURN(turn);
	if (flags & O_TRUNC) r = vfs_turn_take(real, &turn);
	if (!r) r = ovl_real_open(of, real, file, flags, &file->pos);
	if (r) { kfree(of); return r; }
	if (flags & O_TRUNC) ovl_show(oi);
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
	memset(of, 0, sizeof *of);
	of->real = real;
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
	if (of->copy) { ovl_real_close(of->copy, f); kfree(of->copy); }
	ovl_real_close(of, f);
	kfree(of);
	f->priv = NULL;
	return 0;
}

static ssize_t ovl_read(vfs_file_t *f, void *buf, size_t len)
{
	if (!f->priv) return -EINVAL;
	ovl_file_t *of = ovl_real_file(f);
	if (!of) return -EIO;
	vfs_inode_t *real = of->real;
	if (!real->fops || !real->fops->read) return -EINVAL;
	vfs_file_t tmp = *f; tmp.inode = real; tmp.priv = of->real_priv;
	ssize_t r = real->fops->read(&tmp, buf, len);
	f->pos = tmp.pos;
	return r;
}

static ssize_t ovl_write(vfs_file_t *f, const void *buf, size_t len)
{
	if (!f->priv) return -EINVAL;
	int r = S_ISREG(f->inode->mode) ? node_copy_up(f->inode->priv, ALL_DATA) : 0;
	if (r) return r;
	ovl_file_t *of = ovl_real_file(f);
	if (!of) return -EIO;
	vfs_inode_t *real = of->real;
	if (!real->fops || !real->fops->write) return -EINVAL;
	vfs_file_t tmp = *f; tmp.inode = real; tmp.priv = of->real_priv;
	/* the end is the layer's file's, which another name may have moved */
	VFS_TURN(turn);
	if ((r = vfs_write_turn(&tmp, tmp.pos, len, &turn))) return r;
	if ((f->flags & O_APPEND) && S_ISREG(real->mode)) tmp.pos = (off_t)real->size;
	ssize_t n = real->fops->write(&tmp, buf, len);
	f->pos = tmp.pos;
	if (f->inode->size != real->size) ovl_show(f->inode->priv);
	return n;
}

/* as Linux's ovl_fallocate: the file is copied up and the layer below it does
 * the allocating (or says it cannot) */
static int ovl_fallocate(vfs_inode_t *inode, int mode, uint64_t off, uint64_t len)
{
	int r = node_copy_up(inode->priv, ALL_DATA);
	if (r) return r;
	vfs_inode_t *real = active_inode(inode->priv);
	if (!real->fops || !real->fops->fallocate) return -EOPNOTSUPP;
	VFS_TURN(turn);
	r = vfs_turn_take(real, &turn);
	if (!r) r = real->fops->fallocate(real, mode, off, len);
	if (r == 0) ovl_show(inode->priv);
	return r;
}

/* readahead and posix_fadvise: the pages are the layer's file's */
static void ovl_cache_advise(vfs_file_t *f, uint64_t off, uint64_t end, int drop)
{
	ovl_file_t *of = f->priv ? ovl_real_file(f) : NULL;
	if (!of || !of->real->fops || !of->real->fops->cache_advise) return;
	vfs_file_t tmp = *f; tmp.inode = of->real; tmp.priv = of->real_priv;
	of->real->fops->cache_advise(&tmp, off, end, drop);
}

/* The file's data is the upper layer's; one still only below has nothing new. */
static int ovl_fsync(vfs_inode_t *inode, int how)
{
	vfs_inode_t *up = upper_of(inode->priv);
	return up ? vfs_sync_inode(up, how) : 0;
}

/* What is mapped is the layer's file: one set of pages for every mapping, read and write */
static vfs_file_t *ovl_mmap_file(vfs_file_t *f, uint64_t off, int *err)
{
	(void)off;
	const char *name = f->lpath ? f->lpath : f->path;
	char *p = kmalloc(strlen(name) + 1);
	vfs_file_t *own = p ? vfs_file_on(f, active_inode(f->inode->priv), f->flags & ~(O_TRUNC | O_CREAT)) : NULL;
	if (!own) { kfree(p); *err = -ENOMEM; return NULL; }
	/* lpath: the name for /proc/PID/maps; path would say it was opened by it, and closed */
	strcpy(p, name);
	own->path[0] = '\0';
	own->lpath = p;
	return own;
}

static vfs_fops_t ovl_fops = { .mmap_file = ovl_mmap_file, .open = ovl_open, .close = ovl_close,
	.path_hold = ovl_path_hold, .path_release = ovl_path_release, .read = ovl_read, .write = ovl_write,
                               .fallocate = ovl_fallocate, .cache_advise = ovl_cache_advise };
static vfs_fops_t ovl_dir_fops = { 0 };

/* ── inode ops ───────────────────────────────────────────── */

/* What the first of the directories s from the *at-th on that has name has there, held, and
 * *at is that directory's place. NULL: none has it, or a whiteout hides it. */
static vfs_inode_t *lower_look(const ovl_stack_t *s, const char *name, uint32_t *at)
{
	for (; s && *at < s->n; ++*at) {
		vfs_inode_t *in = vfs_layer_lookup(s->in[*at], name);
		if (!in) continue;
		if (!is_whiteout(in)) return in;
		vfs_layer_put(in);
		break;
	}
	return NULL;
}

/* 1 if a lower layer shows name in od where the upper one has nothing */
static int is_below(const ovl_inode_t *od, const char *name)
{
	uint32_t at = 0;
	vfs_inode_t *in = lower_look(below(od), name, &at);
	vfs_layer_put(in);
	return in != NULL;
}

/* What the layers have under name now, held: 1, 0 for nothing, 2, a whiteout in the upper
 * one hides it, or -ENOMEM. Directories one over the other show all, down to an opaque one
 * or to what is no directory; anything else hides what is below it. */
static int layers_look(const ovl_inode_t *od, const char *name, vfs_inode_t **u, ovl_stack_t **low)
{
	vfs_inode_t *up = upper_of(od), *in;
	const ovl_stack_t *s = below(od);
	*low = NULL;
	*u = up ? vfs_layer_lookup(up, name) : NULL;
	if (is_whiteout(*u)) { vfs_layer_put(*u); *u = NULL; return 2; }
	if (*u && (!s || !S_ISDIR((*u)->mode) || is_opaque(*u))) return 1;
	for (uint32_t at = 0; (in = lower_look(s, name, &at)); at++) {
		int dir = S_ISDIR(in->mode);
		if (!dir && (*u || *low)) { vfs_layer_put(in); break; }
		if (!*low) {
			*low = kmalloc(sizeof **low + (dir ? s->n - at : 1) * sizeof in);
			if (!*low) { vfs_layer_put(in); vfs_layer_put(*u); *u = NULL; return -ENOMEM; }
			(*low)->n = 0;
		}
		(*low)->in[(*low)->n++] = in;
		if (!dir || at + 1 == s->n || is_opaque(in)) break;
	}
	return *u || *low;
}

/* The node of that, held, or NULL */
static ovl_inode_t *ovl_look(ovl_inode_t *od, const char *name, uint32_t at)
{
	vfs_inode_t *u;
	ovl_stack_t *low;
	return layers_look(od, name, &u, &low) == 1 ? node_get(od->sb, od, name, u, low, at) : NULL;
}

/* The same with change held */
static ovl_inode_t *ovl_now(ovl_inode_t *od, const char *name) { return ovl_look(od, name, od->sb->steps); }

static vfs_inode_t *ovl_lookup(vfs_inode_t *dir, const char *name)
{
	ovl_inode_t *od = dir->priv;
	ovl_sb_t *sb = od->sb;
	uint32_t at = __atomic_load_n(&sb->steps, __ATOMIC_ACQUIRE);
	ovl_inode_t *n = at & 1 ? NULL : ovl_look(od, name, at);
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (!n && ((at & 1) || __atomic_load_n(&sb->steps, __ATOMIC_ACQUIRE) != at)) {   /* half a change seen, maybe */
		ovl_lock(sb);
		n = ovl_now(od, name);
		ovl_unlock(sb);
	}
	return ovl_make_inode(n);
}

/* Does the name in out, listed by one of od's layers, show in od: 1 and its number in out, 0
 * when a layer above that one has the name or it is a whiteout, or an error. Layer 0 is the
 * upper one, then come the directories s. */
static int name_shows(const ovl_inode_t *od, const ovl_stack_t *s, uint32_t layer, vfs_dirent_t *out)
{
	if (!layer) {
		vfs_inode_t *u;
		ovl_stack_t *low;
		int r = layers_look(od, out->name, &u, &low);
		if (r == 1) out->ino = ovl_ino(od->sb, u, low);
		vfs_layer_put(u);
		stack_put(low);
		return r < 0 ? r : r != 2;
	}
	if (layer_has(upper_of(od), out->name) || layer_has(s->in[layer - 1], out->name) == 2) return 0;
	for (uint32_t i = 0; i < layer - 1; i++)
		if (layer_has(s->in[i], out->name)) return 0;
	out->ino = lower_ino(od->sb, s->in[layer - 1], out->ino);
	return 1;
}

/* A name's place in the listing of a directory is its place in its layer, and which one of
 * the directory's layers that is: names that come and go between two calls move no other.
 * The layer is the small part of the number, so that such a place can be one in a layer
 * that is an overlay itself. in is the place in the layer: 0, or it is too far. */
static int set_place(uint32_t *at, uint32_t in, uint32_t layer, uint32_t layers)
{
	if (in > (0x7ffffffdu - layer) / layers) return -EOVERFLOW;   /* 31 bits, "." and ".." come before */
	*at = in * layers + layer;
	return 0;
}

/* The next name of the merged directory after *at; -1: none, or why a layer cannot be read */
static int merged_next(ovl_inode_t *od, uint32_t *at, vfs_dirent_t *out)
{
	const ovl_stack_t *s = below(od);
	const uint32_t layers = od->low ? od->low->n + 1 : 1;
	uint32_t layer = *at % layers, in = *at / layers;
	int r = -1, is;
	for (; r == -1 && layer <= (s ? s->n : 0); layer++, in = 0) {
		vfs_inode_t *dir = layer ? s->in[layer - 1] : upper_of(od);
		while (dir && !(r = layer_next(dir, &in, out)))
			if ((is = name_shows(od, s, layer, out))) return is < 0 ? is : set_place(at, in, layer, layers);
	}
	return r;
}

static int ovl_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	ovl_inode_t *od = dir->priv;
	if (__atomic_load_n(&od->gone, __ATOMIC_ACQUIRE)) return -ENOENT;   /* as Linux's of a removed directory */
	if (idx == 0 || idx == 1) {
		uint64_t f = spin_lock_irq(&od->sb->lock);
		out->ino = idx && od->parent ? od->parent->ino : od->ino;
		spin_unlock_irq(&od->sb->lock, f);
		out->mode = dir->mode; out->next_off = idx + 1;
		out->name[0] = '.'; out->name[1] = (idx == 1) ? '.' : '\0'; out->name[2] = '\0';
		return 0;
	}
	uint32_t at = idx - 2;
	int r = merged_next(od, &at, out);
	out->next_off = at + 2;
	return r;
}

/* 0, or why d cannot go: a name in it, or a layer that cannot be read */
static int not_empty(ovl_inode_t *d)
{
	vfs_dirent_t e;
	uint32_t at = 0;
	int r = merged_next(d, &at, &e);
	return !r ? -ENOTEMPTY : r == -1 ? 0 : r;
}

/* Something new in dir: made in the upper layer, by its rules */
static int ovl_make(vfs_inode_t *dir, const char *name, const ovl_new_t *w)
{
	ovl_inode_t *od = dir->priv;
	int r = dir_copy_up(od);
	if (r) return r;
	vfs_inode_t *up = upper_of(od), *nu;
	ovl_lock(od->sb);
	int there = layer_has(up, name), under = is_below(od, name);
	if (od->gone || vfs_dir_dead(up)) {
		r = -ENOENT;
	} else if (there == 1 || (!there && under)) {
		r = -EEXIST;
	} else {
		if (there) {   /* the whiteout makes room */
			ovl_steps(od->sb);
			r = layer_remove(up, name, 0);
		}
		if (!r) r = layer_make(up, name, w);
		if (!r && under && S_ISDIR(w->kind)) {
			nu = vfs_layer_lookup(up, name);
			r = nu ? make_opaque(nu) : -EIO;
			vfs_layer_put(nu);
			if (r) layer_remove(up, name, 1);
		}
		if (r && there) make_whiteout(up, name);
	}
	ovl_unlock(od->sb);
	return r;
}

static int ovl_create(vfs_inode_t *dir, const char *name, mode_t mode)
{
	const ovl_new_t w = { .kind = S_IFREG, .mode = mode };
	return ovl_make(dir, name, &w);
}

static int ovl_mkdir(vfs_inode_t *dir, const char *name, mode_t mode)
{
	const ovl_new_t w = { .kind = S_IFDIR, .mode = mode };
	return ovl_make(dir, name, &w);
}

static int ovl_mknod(vfs_inode_t *dir, const char *name, mode_t mode, dev_t dev)
{
	if (S_ISCHR(mode) && !dev) return -EPERM;   /* it would be a whiteout */
	const ovl_new_t w = { .kind = mode & 0170000, .mode = mode, .dev = dev };
	return ovl_make(dir, name, &w);
}

static int ovl_symlink(vfs_inode_t *dir, const char *name, const char *target)
{
	const ovl_new_t w = { .kind = S_IFLNK, .target = target };
	return ovl_make(dir, name, &w);
}

static int ovl_link(vfs_inode_t *dir, const char *name, vfs_inode_t *target)
{
	int r = node_copy_up(target->priv, ALL_DATA);
	const ovl_new_t w = { .file = upper_of(target->priv) };
	if (!r) r = ovl_make(dir, name, &w);
	if (!r) ovl_show(target->priv);   /* it has a link more */
	return r;
}

/* A whiteout is made before anything goes, so that a full disk is met first: in the
 * workdir, under the name tmp. Without a workdir it is made in its place at the end. */
static int whiteout_ready(ovl_sb_t *sb, char *tmp, size_t size)
{
	ksnprintf(tmp, size, "#%x", atomic_fetch_add32(&sb->copies, 1));
	return sb->work ? make_whiteout(sb->work, tmp) : 0;
}

/* To its name in dir, over a file that has it; r: what came before it failed */
static int whiteout_put(ovl_sb_t *sb, const char *tmp, vfs_inode_t *dir, const char *name, int r)
{
	if (!sb->work) {
		if (!r && layer_has(dir, name)) r = layer_remove(dir, name, 0);
		return r ? r : make_whiteout(dir, name);
	}
	if (!r) r = layer_move(sb->work, tmp, dir, name, 0);
	if (r) layer_remove(sb->work, tmp, 0);
	return r;
}

/* An empty directory loses its whiteouts: opaque first, so that it stays empty. Nothing
 * else goes: what is no whiteout came past the overlay. */
static int ovl_strip(ovl_inode_t *d)
{
	vfs_inode_t *up = upper_of(d);
	if (!up) return 0;
	int r = d->low ? make_opaque(up) : 0, end = 0;
	if (r && r != -EOPNOTSUPP) return r;
	__atomic_store_n(&d->opaque, 1, __ATOMIC_RELEASE);
	vfs_dirent_t e;
	r = 0;
	for (uint32_t at = 0; !r && !(end = layer_next(up, &at, &e)); at = 0)
		r = layer_has(up, e.name) == 2 ? layer_remove(up, e.name, 0) : -ENOTEMPTY;
	return r ? r : end == -1 ? 0 : end;
}

/* want_dir as vfs_remove's */
static int ovl_remove(vfs_inode_t *dir, const char *name, int want_dir)
{
	ovl_inode_t *od = dir->priv;
	int under = is_below(od, name);
	int r = under ? dir_copy_up(od) : 0;   /* where the whiteout goes */
	if (r) return r;
	ovl_lock(od->sb);
	ovl_inode_t *n = ovl_now(od, name);
	vfs_inode_t *nu = n ? upper_of(n) : NULL;
	int isdir = n && S_ISDIR(active_inode(n)->mode);
	char tmp[16];
	if (!n) r = -ENOENT;
	else if (isdir ? want_dir == 0 : want_dir == 1) r = isdir ? -EISDIR : -ENOTDIR;
	else if (isdir) r = not_empty(n);
	if (!r && under) r = whiteout_ready(od->sb, tmp, sizeof tmp);
	if (!r) {
		ovl_steps(od->sb);
		if (isdir) r = ovl_strip(n);
		if (!r && nu && (isdir || !under)) r = layer_remove(upper_of(od), name, isdir);
		if (under) r = whiteout_put(od->sb, tmp, upper_of(od), name, r);
		if (!r) {
			name_gone(od, name);
			if (!isdir) ovl_show(n);   /* it has a link less */
		}
	}
	node_put(n);
	ovl_unlock(od->sb);
	return r;
}

static int ovl_unlink(vfs_inode_t *dir, const char *name) { return ovl_remove(dir, name, -1); }

/* What moves is in the upper layer when this returns 0. A directory a lower layer
 * has a part of stays where it is: EXDEV, as Linux without redirect_dir. */
static int ovl_movable(ovl_inode_t *n)
{
	if (!n) return -ENOENT;
	return S_ISDIR(active_inode(n)->mode) ? below(n) ? -EXDEV : 0 : node_copy_up(n, ALL_DATA);
}

static int ovl_under(const ovl_inode_t *d, const ovl_inode_t *top)
{
	while (d && d != top) d = d->parent;
	return d != NULL;
}

/* The upper directory n comes to a name a lower layer has: nothing of that shows in it */
static int ovl_cover(ovl_inode_t *n, ovl_inode_t *dir, const char *name)
{
	return S_ISDIR(active_inode(n)->mode) && is_below(dir, name) ? make_opaque(upper_of(n)) : 0;
}

static int ovl_rename2(vfs_inode_t *old_dir, const char *old_name, vfs_inode_t *new_dir, const char *new_name, unsigned flags)
{
	ovl_inode_t *od = old_dir->priv, *nd = new_dir->priv, *n, *t;
	ovl_sb_t *sb = od->sb;
	int swap = (flags & VFS_RENAME_EXCHANGE) != 0;
	char tmp[16];
	int r = dir_copy_up(od);
	if (!r) r = dir_copy_up(nd);
	if (r) return r;
	ovl_lock(sb);
	/* a copy-up takes the lock itself: until what is to move is up and still there */
	for (;;) {
		n = ovl_now(od, old_name);
		t = ovl_now(nd, new_name);
		int up = n && upper_of(n) && (!swap || !t || upper_of(t));
		if (!n || up) break;
		ovl_unlock(sb);
		r = ovl_movable(n);
		if (!r && swap) r = ovl_movable(t);
		node_put(n);
		node_put(t);
		if (r) return r;
		ovl_lock(sb);
	}
	vfs_inode_t *from = upper_of(od), *to = upper_of(nd), *tu = t ? upper_of(t) : NULL;
	int isdir = n && S_ISDIR(active_inode(n)->mode), tdir = t && S_ISDIR(active_inode(t)->mode);
	int under = is_below(od, old_name), white = layer_has(to, new_name) == 2;
	if (!n || (swap && !t) || od->gone || nd->gone || vfs_dir_dead(to)) r = -ENOENT;
	else if (t && (flags & VFS_RENAME_NOREPLACE)) r = -EEXIST;
	else if ((isdir && below(n)) || (swap && tdir && below(t))) r = -EXDEV;
	else if ((isdir && ovl_under(nd, n)) || (swap && tdir && ovl_under(od, t))) r = -EINVAL;
	else if (t && !swap && isdir != tdir) r = isdir ? -ENOTDIR : -EISDIR;
	else if (tdir && !swap) r = not_empty(t);
	if (r || (tu && same_real(tu, upper_of(n)))) goto out;   /* two names of one file: nothing to do */
	r = ovl_cover(n, nd, new_name);
	if (!r && swap) r = ovl_cover(t, od, old_name);
	if (swap) under = 0;
	if (!r && under) r = whiteout_ready(sb, tmp, sizeof tmp);
	if (r) goto out;
	ovl_steps(sb);
	if (swap) {
		r = layer_move(from, old_name, to, new_name, flags);
	} else {
		int room = white && isdir;   /* only a file's rename replaces the whiteout */
		if (tdir) r = ovl_strip(t);
		if (!r && room) r = layer_remove(to, new_name, 0);
		if (!r && (r = layer_move(from, old_name, to, new_name, 0)) && room) make_whiteout(to, new_name);
		if (under) r = whiteout_put(sb, tmp, from, old_name, r);
	}
	if (r) goto out;
	if (!swap) name_gone(nd, new_name);
	if (!swap && t) ovl_show(t);
	node_move(n, nd, new_name);
	if (swap) node_move(t, od, old_name);
out:
	node_put(n);
	node_put(t);
	ovl_unlock(sb);
	return r;
}

static int ovl_rename(vfs_inode_t *old_dir, const char *old_name, vfs_inode_t *new_dir, const char *new_name)
{
	return ovl_rename2(old_dir, old_name, new_dir, new_name, 0);
}

static int ovl_stat(vfs_inode_t *inode, vfs_stat_t *out)
{
	const ovl_inode_t *oi = inode->priv;
	vfs_inode_t *real = active_inode(oi);
	int r = vfs_inode_getattr(real, out);
	out->ino = oi->ino;
	if (oi->gone && real == lower_of(oi) && real->nlink <= 1) out->unlinked = 1;
	return r;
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
	int r = node_copy_up(inode->priv, (uint64_t)len);
	if (r) return r;
	vfs_inode_t *real = active_inode(inode->priv);
	if (!real->iops || !real->iops->truncate) return -EINVAL;
	VFS_TURN(turn);
	r = vfs_turn_take(real, &turn);
	uint64_t was = real->size;
	if (!r) r = real->iops->truncate(real, len);
	if (!r && (uint64_t)len < was) vm_unmap_file_beyond(real, (uint64_t)len);   /* what is mapped is the layer's file */
	if (r == 0) ovl_show(inode->priv);
	return r;
}

static int ovl_setattr(vfs_inode_t *in, const vfs_iattr_t *a)
{
	ovl_inode_t *oi = in->priv;
	const uint32_t ea = ATTR_XATTR_SET | ATTR_XATTR_REMOVE;
	if ((a->valid & ea) && ovl_private(a->xname)) return -EOPNOTSUPP;
	/* a read's atime does not copy up, as Linux's ovl_update_time */
	int r = a->valid != ATTR_ATIME ? node_copy_up(oi, ALL_DATA) : 0;
	vfs_inode_t *up = upper_of(oi);
	if (!r && up) r = vfs_inode_setattr(up, a);
	if (r) return r;
	if (up) ovl_show(oi);
	else vfs_iattr_apply(in, a);
	return 0;
}

/* The room is that of the layer written to, else of the one below, as Linux's ovl_statfs */
static int ovl_statfs(vfs_inode_t *in, vfs_statfs_t *out)
{
	const ovl_sb_t *sb = in->i_sb;
	return vfs_statfs_inode(sb->upper_root ? sb->upper_root : sb->lower_root, out);
}

/* One file by all its inodes, and by its other names in the upper layer */
static int ovl_same(vfs_inode_t *a, vfs_inode_t *b)
{
	vfs_inode_t *x = upper_of(a->priv), *y = upper_of(b->priv);
	return a->priv == b->priv || (x && y && same_real(x, y));
}

static vfs_iops_t ovl_iops = {
	.fsync    = ovl_fsync,
	.statfs   = ovl_statfs,
	.release  = ovl_release,
	.setattr  = ovl_setattr,
	.getxattr = ovl_getxattr,
	.listxattr = ovl_listxattr,
	.lookup   = ovl_lookup,
	.create   = ovl_create,
	.mkdir    = ovl_mkdir,
	.mknod    = ovl_mknod,
	.symlink  = ovl_symlink,
	.link     = ovl_link,
	.unlink   = ovl_unlink,
	.remove   = ovl_remove,
	.rename   = ovl_rename,
	.rename2  = ovl_rename2,
	.readdir  = ovl_readdir,
	.stat     = ovl_stat,
	.readlink = ovl_readlink,
	.truncate = ovl_truncate,
	.same     = ovl_same,
};

/* ── mount ───────────────────────────────────────────────── */

/* The first c in s that has no '\\' before it, or the end */
static const char *upto(const char *s, char c)
{
	while (*s && *s != c) s += *s == '\\' && s[1] ? 2 : 1;
	return s;
}

static void unescape(char *s)
{
	char *d = s;
	for (; *s; *d++ = *s++)
		if (*s == '\\' && s[1]) s++;
	*d = '\0';
}

/* The value of option key, up to its ',' or the end, in out: 1, 0 when it is
 * not given, or -ENAMETOOLONG when out has no room for all of it */
static int get_opt(const char *opts, const char *key, char *out, size_t sz)
{
	size_t klen = strlen(key);
	for (const char *p = opts, *e; p && *p; p = *e ? e + 1 : e) {
		e = upto(p, ',');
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

static void layer_leave(vfs_dentry_t *d, vfs_mount_t *on)
{
	if (d) vfs_dentry_unpin(d);
	if (on) vfs_mount_put(on);
}

static void layers_unpin(ovl_sb_t *sb)
{
	for (uint32_t i = 0; i < sb->nlower; i++)
		layer_leave(sb->lower[i].dent, sb->lower[i].on);
	layer_leave(sb->upper_dent, sb->upper_on);
	layer_leave(sb->work_dent, sb->work_on);
}

static void ovl_kill_sb(void *priv)
{
	ovl_sb_t *sb = priv;
	if (atomic_sub_fetch32(&sb->mounts, 1) == 0) {
		vfs_dentry_free_tree(sb->root, 1);
		layers_unpin(sb);
	}
	ovl_sb_put(sb);
}

/* The directory path, as the option has it, and its dentry in *d, pinned,
 * with the mount it is on held in *on (its filesystem stays, umount says EBUSY): 0, or why there is
 * none (-ENOENT, -EINVAL for a file, ...). path has room for PATH_MAX. */
static int layer_at(char *path, vfs_dentry_t **d, vfs_mount_t **on)
{
	unescape(path);
	int r = vfs_path_given(path);   /* relative to the mounter's cwd, as Linux's kern_path on the option */
	if (r) return r;
	const vfs_place_t place = vfs_place_kept(path, 0);
	vfs_dentry_t *at = place.d;
	if (at && at->inode && S_ISDIR(at->inode->mode) && vfs_mount_hold(place.m)) {
		*d = at;
		*on = place.m;
		return 0;
	}
	r = at && at->inode && !S_ISDIR(at->inode->mode) ? -EINVAL : -ENOENT;
	if (at) vfs_dentry_unpin(at);
	return r;
}

static int ovl_below(const vfs_dentry_t *d, const vfs_dentry_t *top)
{
	while (d && d != top) d = d->parent;
	return d != NULL;
}

/* The directory "work" in the workdir, held: emptied if it is there. NULL: it cannot be had. */
static vfs_inode_t *ovl_work(vfs_inode_t *dir)
{
	const ovl_new_t w = { .kind = S_IFDIR };
	vfs_inode_t *in = vfs_layer_lookup(dir, "work");
	if (!in && !layer_make(dir, "work", &w)) in = vfs_layer_lookup(dir, "work");
	if (in && S_ISDIR(in->mode) && !layer_clear(in)) return in;
	vfs_layer_put(in);
	return NULL;
}

/* Every layer's directory. A lower one that is another layer or inside one is ELOOP, a workdir
 * inside the upper directory, around it or on another filesystem EINVAL, as on Linux. */
static int layers_find(ovl_sb_t *sb, const char *lowers, const char *opts, char *path)
{
	const char *p = lowers, *e;
	int r = 0;
	for (uint32_t i = 0; !r && i < sb->nlower; i++, p = e + 1) {
		e = upto(p, ':');
		memcpy(path, p, (size_t)(e - p));
		path[e - p] = '\0';
		r = e == p ? -EINVAL : layer_at(path, &sb->lower[i].dent, &sb->lower[i].on);
	}
	if (!r && (r = get_opt(opts, "upperdir", path, PATH_MAX)) > 0) r = layer_at(path, &sb->upper_dent, &sb->upper_on);
	if (!r && sb->upper_dent && (r = get_opt(opts, "workdir", path, PATH_MAX)) > 0) r = layer_at(path, &sb->work_dent, &sb->work_on);
	if (r) return r;
	const vfs_dentry_t *ud = sb->upper_dent, *wd = sb->work_dent;
	if (wd && (ovl_below(wd, ud) || ovl_below(ud, wd) || wd->inode->i_sb != ud->inode->i_sb)) return -EINVAL;
	for (uint32_t i = 0; i < sb->nlower; i++) {
		const vfs_dentry_t *d = sb->lower[i].dent;
		if ((ud && ovl_below(d, ud)) || (wd && ovl_below(d, wd))) return -ELOOP;
		for (uint32_t j = 0; j < sb->nlower; j++)
			if (j != i && ovl_below(d, sb->lower[j].dent)) return -ELOOP;
	}
	return 0;
}

/* The overlay in is of, or NULL */
static const ovl_sb_t *overlay_of(const vfs_inode_t *in) { return in->iops == &ovl_iops ? in->i_sb : NULL; }

/* Each filesystem its part of the numbers, as many as it has itself; the first keeps its own */
static void layers_number(ovl_sb_t *sb, const vfs_inode_t *first)
{
	const ovl_sb_t *o = overlay_of(first);
	sb->parts = o ? o->parts : 1;
	sb->depth = o ? o->depth : 0;
	for (uint32_t i = 0, j; i < sb->nlower; i++) {
		const vfs_inode_t *in = sb->lower[i].dent->inode;
		sb->lower[i].fs = in->i_sb;
		if (in->i_sb == first->i_sb) continue;
		for (j = 0; sb->lower[j].fs != in->i_sb; j++) ;
		if (j < i) { sb->lower[i].numbers = sb->lower[j].numbers; continue; }
		o = overlay_of(in);
		sb->lower[i].numbers = (uint64_t)sb->parts << 48;
		sb->parts += o ? o->parts : 1;
		if (o && o->depth > sb->depth) sb->depth = o->depth;
	}
	sb->depth++;
}

/* lowerdir=, directories with ':' between them, the topmost first, and upperdir= with
 * workdir= for one that can be written. A '\\' takes ':' and ',' as they are. */
int overlay_mount(vfs_mount_t *mnt, void *data)
{
	PATHBUF(lowers);
	PATHBUF(path);
	if (!lowers || !path) return -ENOMEM;
	int r = get_opt(data, "lowerdir", lowers, PATH_MAX);
	if (r <= 0) return r ? r : -EINVAL;
	uint32_t n = 1;
	for (const char *p = upto(lowers, ':'); *p; p = upto(p + 1, ':')) n++;
	if (n > OVL_LOWERS_MAX) return -EINVAL;
	ovl_sb_t *sb = kmalloc(sizeof(*sb) + n * sizeof sb->lower[0]);
	if (!sb) return -ENOMEM;
	memset(sb, 0, sizeof(*sb) + n * sizeof sb->lower[0]);
	sb->mounts = sb->refs = 1;
	sb->nlower = n;
	csprng_bytes(&sb->id, sizeof sb->id);
	sb->change = (mutex_t)MUTEX_INIT;
	sb->lock = (spinlock_t)SPINLOCK_INIT;
	if ((r = layers_find(sb, lowers, data, path))) goto fail;
	vfs_dentry_t *ud = sb->upper_dent, *wd = sb->work_dent;
	layers_number(sb, ud ? ud->inode : sb->lower[0].dent->inode);
	r = -EINVAL;
	if (sb->depth > OVL_DEPTH_MAX) goto fail;
	if (ud) vfs_dentry_share(ud);   /* names go from it through the overlay, past its own dentries */
	if (wd) vfs_dentry_share(wd);
	sb->lower_root = vfs_layer_hold(sb->lower[0].dent->inode);
	sb->upper_root = ud ? vfs_layer_hold(ud->inode) : NULL;
	sb->work = wd ? ovl_work(wd->inode) : NULL;
	r = -ENOMEM;
	ovl_stack_t *low = kmalloc(sizeof *low + n * sizeof low->in[0]);
	if (!low) goto fail;
	for (low->n = 0; low->n < n; low->n++) low->in[low->n] = vfs_layer_hold(sb->lower[low->n].dent->inode);
	vfs_inode_t *root = ovl_make_inode(node_get(sb, NULL, "", ud ? vfs_layer_hold(ud->inode) : NULL, low, 0));
	if (root && !(sb->root = vfs_dentry_create(NULL, "/", root))) vfs_inode_free(root);
	if (!sb->root) goto fail;
	if (!ud) {
		mnt->flags |= MS_RDONLY;
		mnt->ro_lock = MNT_RO_FS;
	}
	mnt->root    = sb->root;
	mnt->priv    = sb;
	mnt->kill_sb = ovl_kill_sb;
	mnt->get_sb  = ovl_get_sb;
	return 0;
fail:
	layers_unpin(sb);
	ovl_sb_put(sb);
	return r;
}

void overlay_register(void)
{
	vfs_register_fs("overlay", overlay_mount);
}
