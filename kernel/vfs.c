/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/pathbuf.h>
#include <kernel/hal.h>
#include <kernel/vfs.h>
#include <kernel/proc.h>
#include <kernel/config.h>
#include <kernel/cmdline.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/landlock.h>
#include <kernel/sync.h>
#include <kernel/poll.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/nsproxy.h>
#include <kernel/block.h>
#include <kernel/fs/ramfs.h>
#include <kernel/fs/procfs.h>
#include <kernel/fs/devfs.h>
#include <kernel/fs/tmpfs.h>
#include <kernel/fs/overlay.h>
#include <kernel/fs/ext2.h>
#include <kernel/cgroup.h>
#include <kernel/errno.h>
#include <kernel/fscred.h>
#include <kernel/vfs_acl.h>
#include <kernel/capabilities.h>
#include <kernel/time.h>
#include <kernel/rlimit.h>
#include <kernel/mm/filecopy.h>
#include <kernel/mnt_prop.h>
#include <kernel/user_namespace.h>

static vfs_dentry_t *root_dentry = NULL;
static vfs_mount_t *boot_mounts;   /* the boot ramfs's table, kept after vfs_mount_root */
static vfs_dentry_t *follow_mounts(vfs_dentry_t *d);
static vfs_mount_t *mount_on(mnt_namespace_t *ns, vfs_dentry_t *d);
static vfs_mount_t *mount_rooted_at(vfs_dentry_t *d);
static vfs_dentry_t *my_root(void);

vfs_inotify_fn_t vfs_inotify_hook = NULL;
volatile int vfs_inotify_users;
uint32_t vfs_inotify_cookie;
#define IN_ACCESS        0x00000001u
#define IN_MODIFY        0x00000002u
#define IN_ATTRIB        0x00000004u
#define IN_CLOSE_WRITE   0x00000008u
#define IN_CLOSE_NOWRITE 0x00000010u
#define IN_OPEN          0x00000020u
#define IN_MOVE_SELF     0x00000800u
#define IN_DELETE_SELF   0x00000400u
#define IN_ISDIR         0x40000000u

static spinlock_t vfs_lock = SPINLOCK_INIT;
static int dentry_count = 0;
static int dentry_max_val = DENTRY_MAX;

int vfs_dentry_count(void) { return dentry_count; }

/* The dentry cache's share of the heap, /proc/meminfo SReclaimable: each
 * cached dentry with the inode it names, as Linux counts its dentry and inode
 * slabs (a reclaimable cache whether or not an entry is in use). An estimate
 * in that a hard link shares an inode and a negative dentry has none; what
 * drop_caches=2 gives back is this, less the entries still held. */
uint64_t vfs_dcache_bytes(void)
{
	return (uint64_t)dentry_count * (kmalloc_footprint(sizeof(vfs_dentry_t)) + kmalloc_footprint(sizeof(vfs_inode_t)));
}

/* ── extended attributes (generic per-inode key/value list) ── */

typedef struct vfs_xattr {
	struct vfs_xattr *next;
	char             *name;
	void             *value;
	size_t            len;
} vfs_xattr_t;

static spinlock_t xattr_lock = SPINLOCK_INIT;

void vfs_inode_free_xattrs(vfs_inode_t *in)
{
	if (!in) return;
	if (in->acl) vfs_inode_set_acl(in, NULL);
	vfs_xattr_t *x = in->xattrs;
	in->xattrs = NULL;
	while (x) {
		vfs_xattr_t *n = x->next;
		kfree(x->name);
		if (x->value) kfree(x->value);
		kfree(x);
		x = n;
	}
}

static int xattr_list_set(vfs_inode_t *in, const char *name, const void *val, size_t len, int flags)
{
	uint64_t f = spin_lock_irq(&xattr_lock);
	vfs_xattr_t *x = in->xattrs, *prev = NULL;
	while (x) { if (strcmp(x->name, name) == 0) break; prev = x; x = x->next; }
	(void)prev;
	if (x) {
		if (flags & XATTR_CREATE) { spin_unlock_irq(&xattr_lock, f); return -EEXIST; }
		void *nv = len ? kmalloc(len) : NULL;
		if (len && !nv) { spin_unlock_irq(&xattr_lock, f); return -ENOMEM; }
		if (len) memcpy(nv, val, len);
		if (x->value) kfree(x->value);
		x->value = nv; x->len = len;
		spin_unlock_irq(&xattr_lock, f);
		return 0;
	}
	if (flags & XATTR_REPLACE) { spin_unlock_irq(&xattr_lock, f); return -ENODATA; }
	vfs_xattr_t *nx = kmalloc(sizeof(*nx));
	if (!nx) { spin_unlock_irq(&xattr_lock, f); return -ENOMEM; }
	size_t nlen = strlen(name);
	nx->name = kmalloc(nlen + 1);
	nx->value = len ? kmalloc(len) : NULL;
	if (!nx->name || (len && !nx->value)) {
		if (nx->name) kfree(nx->name);
		if (nx->value) kfree(nx->value);
		kfree(nx);
		spin_unlock_irq(&xattr_lock, f);
		return -ENOMEM;
	}
	memcpy(nx->name, name, nlen + 1);
	if (len) memcpy(nx->value, val, len);
	nx->len = len;
	nx->next = in->xattrs;
	in->xattrs = nx;
	spin_unlock_irq(&xattr_lock, f);
	return 0;
}

int vfs_inode_setxattr(vfs_inode_t *in, const char *name, const void *val, size_t len, int flags)
{
	if (!in || !name || !name[0]) return -EINVAL;
	if (strcmp(name, XATTR_ACL_ACCESS)) return xattr_list_set(in, name, val, len, flags);
	vfs_acl_t *a = vfs_acl_new(val, len);   /* what the permission checks read */
	int r = a ? xattr_list_set(in, name, val, len, flags) : -ENOMEM;
	if (!r) vfs_inode_set_acl(in, a);
	vfs_acl_put(a);
	return r;
}

ssize_t vfs_inode_getxattr(vfs_inode_t *in, const char *name, void *val, size_t size)
{
	if (!in || !name) return -EINVAL;
	if (in->iops && in->iops->getxattr) return in->iops->getxattr(in, name, val, size);
	uint64_t f = spin_lock_irq(&xattr_lock);
	for (vfs_xattr_t *x = in->xattrs; x; x = x->next) {
		if (strcmp(x->name, name) != 0) continue;
		ssize_t r = (ssize_t)x->len;
		if (size == 0) { spin_unlock_irq(&xattr_lock, f); return r; }
		if (size < x->len) { spin_unlock_irq(&xattr_lock, f); return -ERANGE; }
		if (x->len) memcpy(val, x->value, x->len);
		spin_unlock_irq(&xattr_lock, f);
		return r;
	}
	spin_unlock_irq(&xattr_lock, f);
	return -ENODATA;
}

/* The names a filesystem lists itself, without trusted.* unless asked for */
static ssize_t fs_listxattr(vfs_inode_t *in, char *list, size_t size, int trusted)
{
	char *all = NULL;
	ssize_t n;
	do {   /* again when a name was added between the two calls */
		kfree(all);
		all = NULL;
		if ((n = in->iops->listxattr(in, NULL, 0)) <= 0) return n;
		if (!(all = kmalloc((size_t)n))) return -ENOMEM;
		n = in->iops->listxattr(in, all, (size_t)n);
	} while (n == -ERANGE);
	size_t out = 0, l;
	for (ssize_t i = 0; i < n; i += (ssize_t)l) {
		l = strlen(all + i) + 1;
		if (!trusted && !strncmp(all + i, "trusted.", 8)) continue;
		if (size && out + l > size) { n = -ERANGE; break; }
		if (size) memcpy(list + out, all + i, l);
		out += l;
	}
	kfree(all);
	return n < 0 ? n : (ssize_t)out;
}

/* trusted.* names are listed only to CAP_SYS_ADMIN, as Linux simple_xattr_list */
ssize_t vfs_inode_listxattr(vfs_inode_t *in, char *list, size_t size)
{
	if (!in) return -EINVAL;
	process_t *p = task_current();
	int trusted = !p || capable_task(p, CAP_SYS_ADMIN);
	if (in->iops && in->iops->listxattr) return fs_listxattr(in, list, size, trusted);
#define XATTR_HIDDEN(x) (!trusted && !strncmp((x)->name, "trusted.", 8))
	if (in->iops && in->iops->listxattr) return in->iops->listxattr(in, list, size);
	uint64_t f = spin_lock_irq(&xattr_lock);
	size_t total = 0;
	for (vfs_xattr_t *x = in->xattrs; x; x = x->next) if (!XATTR_HIDDEN(x)) total += strlen(x->name) + 1;
	if (size == 0) { spin_unlock_irq(&xattr_lock, f); return (ssize_t)total; }
	if (size < total) { spin_unlock_irq(&xattr_lock, f); return -ERANGE; }
	size_t off = 0;
	for (vfs_xattr_t *x = in->xattrs; x; x = x->next) {
		if (XATTR_HIDDEN(x)) continue;
		size_t l = strlen(x->name) + 1;
		memcpy(list + off, x->name, l);
		off += l;
	}
	spin_unlock_irq(&xattr_lock, f);
	return (ssize_t)total;
#undef XATTR_HIDDEN
}

int vfs_inode_removexattr(vfs_inode_t *in, const char *name)
{
	if (!in || !name) return -EINVAL;
	uint64_t f = spin_lock_irq(&xattr_lock);
	vfs_xattr_t *x = in->xattrs, *prev = NULL;
	while (x) {
		if (strcmp(x->name, name) == 0) {
			if (prev) prev->next = x->next; else in->xattrs = x->next;
			kfree(x->name);
			if (x->value) kfree(x->value);
			kfree(x);
			spin_unlock_irq(&xattr_lock, f);
			if (!strcmp(name, XATTR_ACL_ACCESS)) vfs_inode_set_acl(in, NULL);
			return 0;
		}
		prev = x; x = x->next;
	}
	spin_unlock_irq(&xattr_lock, f);
	return -ENODATA;
}

/* Free an inode the caller has claimed (inode_claim), or has to itself. A
 * filesystem that tracks its copies hears of it through iops->release, so this
 * is the one way to free a lookup's result. */
static void inode_free_claimed(vfs_inode_t *in)
{
	if (in->static_inode) return;
	/* An inode whose own private pointer is no heap block, though it says it
	 * owns it: in is not an inode any more (freed, its memory someone else's).
	 * Report who freed it and leave it alone rather than free foreign memory. */
	if (in->priv && !in->priv_static && !kmem_is_block(in->priv)) {
		void *by[3] = { 0, 0, 0 };
		int known = kmem_last_free(in, by);
		kprintf(KERN_ERR "vfs: inode %p freed again from %p %p; its priv %p is no heap block. "
		        "Freed before%s by %p %p %p\n", in, ARCH_RETURN_ADDRESS(0), ARCH_RETURN_ADDRESS(1),
		        in->priv, known ? "" : " (not in the ring)", by[0], by[1], by[2]);
		return;
	}
	if (in->iops && in->iops->release) in->iops->release(in);
	vfs_inode_free_xattrs(in);
	if (in->priv && !in->priv_static) kfree(in->priv);
	kfree(in);
}

/* ── deferred frees ──────────────────────────────────────────
 * A walk returns dentry and inode pointers it holds no reference on, and its
 * caller goes on using them while unlink on another CPU can drop the last name.
 * So a dentry or a nameless inode leaves only when every syscall that had walked a
 * path by then has finished. Each of those registers in the current generation.
 * What is retired waits in new, moves to old when the previous generation has
 * drained, and goes when the one after it has: two tasks taking turns in a walk
 * cannot hold it up, as they could with a single count. */
typedef struct { vfs_inode_t *in; vfs_dentry_t *de; vfs_deferred_t *call; vfs_inode_t *fr; } grave_t;

static spinlock_t grave_lock = SPINLOCK_INIT;

/* ── an inode is freed by one owner ──────────────────────────
 * What can keep an inode: the dentry cache or its filesystem (cached), open
 * files (open_refs), the grave (in_grave), and the syscall whose walk found it
 * uncached (vol_task: on that task's list, freed at the syscall's end if nothing
 * else has it by then). Each lets go under grave_lock, and in that same section
 * finds out whether it was the last. If it was, it claims the inode there: off
 * the task's list it goes, so nobody else reaches it, and only then, with the
 * lock dropped, is it freed. Dropping a hold in one section and judging in
 * another leaves a gap in which a second one can judge the same.
 *
 * Taking an open (open_refs + 1) needs no lock: whoever does it has the inode
 * by one of the holds above, or by a walk the grave waits for.
 *
 * Lock order: vfs_lock, a filesystem's directory lock, then grave_lock. No
 * other lock is taken inside grave_lock, and nothing is allocated or freed. */

/* in goes off the list of the syscall that found it. Caller holds grave_lock. */
static void vol_remove_locked(process_t *p, vfs_inode_t *in)
{
	in->vol_task = NULL;
	for (int i = 0, n = p->nvol; i < n; i++)
		if (p->vol_pending[i] == in) {
			p->vol_pending[i] = p->vol_pending[n - 1];
			/* last: p, seeing none left, may be gone at once (vfs_volatile_release) */
			__atomic_store_n(&p->nvol, (uint8_t)(n - 1), __ATOMIC_RELEASE);
			break;
		}
}

/* The caller has let go of in: 1 when nothing else keeps it, and then it is the
 * caller's alone, to free once the lock is dropped. Caller holds grave_lock. */
static int inode_claim(vfs_inode_t *in)
{
	if (in->open_refs || in->cached || in->in_grave) return 0;
	if (in->vol_task) vol_remove_locked(in->vol_task, in);
	return 1;
}

/* Free an inode the caller has to itself: a lookup's answer it did not pass on.
 * One an open file has (a walk can end on it by a /proc link) is not: its last
 * close frees it. */
void vfs_inode_free(vfs_inode_t *in)
{
	if (!in || in->cached || in->static_inode) return; /* cached=1: owned by dentry tree, pipe, or static */
	uint64_t f = spin_lock_irq(&grave_lock);
	int mine = inode_claim(in);
	spin_unlock_irq(&grave_lock, f);
	if (mine) inode_free_claimed(in);
}

/* Where an open directory stands: its dentry (held, see dentry_hold) and the
 * mounts the walk that opened it came in through, innermost last, so that ".."
 * and its path leave a bind the way they entered (walk_t.mnt). A directory the
 * cache does not keep (procfs /proc/PID) has no dentry: it keeps instead the
 * dentry its f->path starts from (held too), the root it was opened under. */
#define WALK_MNT_MAX 16
#define WALK_VSTACK  16   /* volatile directories a walk keeps above it */
/* id: the mount's mnt_id. ctx: a bind of a tree into another place (not onto
 * itself): mounts made through it belong to it (vfs_mount_t.under_id). */
typedef struct { vfs_dentry_t *root, *mp; uint32_t id; int ctx; } walk_mnt_t;
/* at: the mnt_id of the mount the walk ended on (walk_at); home: it ended where
 * it began, at the root of what is mounted there */
/* link: the walk failed behind a link that was the path's last name. Its target's
 * last name is missing (rp says where), ends in a slash, or is out of reach. */
enum { WALK_LINK_NAME = 1, WALK_LINK_SLASH, WALK_LINK_LOST };
/* how to walk: for a bind (walk_t.keep), and ending on a last name that is a link
 * instead of following it ("link/" is followed all the same) */
enum { WALK_KEEP = 1, WALK_NOFOLLOW = 2 };
typedef struct { int n, home, link; vfs_dentry_t *start; uint32_t at; walk_mnt_t mnt[WALK_MNT_MAX]; } walk_mnts_t;
struct vfs_dirpos {
	vfs_dentry_t *d;         /* NULL: not cached, see start */
	vfs_dentry_t *start;     /* where f->path starts, when d is NULL */
	int           nmnt;
	walk_mnt_t    mnt[];
};
static uint32_t   walk_gen, walkers[2];
static grave_t    grave_new, grave_old;

/* Something still names d: a mount (pins), an open directory (holds), or a
 * dentry whose parent it is (ups). Caller holds grave_lock. */
static int dentry_used(const vfs_dentry_t *d)
{
	return d->pins || d->holds || d->ups;
}

/* A retired dentry nothing names waits out the walks of the moment, then its
 * memory goes. Asked at every step that may be the last. Caller holds
 * grave_lock. */
static void dentry_to_grave(vfs_dentry_t *d)
{
	if (!d->retired || d->graved || dentry_used(d)) return;
	d->graved = 1;
	d->grave_next = grave_new.de;
	grave_new.de = d;
}

/* The cache, or a lookup's caller, lets go of in: it is freed once no walk can
 * have it, or with its last close. Caller holds grave_lock. */
static void inode_to_grave(vfs_inode_t *in)
{
	if (in->in_grave) return;
	in->in_grave = 2;
	in->grave_next = grave_new.fr;
	grave_new.fr = in;
}

/* a dentry whose parent up was no longer names it. Caller holds grave_lock. */
static void dentry_let_go_up(vfs_dentry_t *up)
{
	up->ups--;
	dentry_to_grave(up);
}

/* d's parent becomes up (NULL: none). A dentry holds the one it names as its
 * parent for as long as it does, as Linux's d_parent: a removed directory that a
 * task stands in, or that a mount lies on, keeps pointing out to the directory it
 * was in, and that one may be removed and leave the cache meanwhile. The way up
 * then read freed memory. Caller holds vfs_lock. */
static void dentry_set_parent(vfs_dentry_t *d, vfs_dentry_t *up)
{
	uint64_t f = spin_lock_irq(&grave_lock);
	vfs_dentry_t *was = d->parent;
	if (up) up->ups++;
	d->parent = up;
	if (was) dentry_let_go_up(was);
	spin_unlock_irq(&grave_lock, f);
}

static void inode_retire_if_idle(vfs_inode_t *in);

static void grave_free(grave_t g)
{
	while (g.in) {
		vfs_inode_t *in = g.in;
		g.in = in->grave_next;
		if (in->in_grave == 7) {
			kprintf(KERN_ERR "vfs: inode %p ino %lu mode 0x%x in the grave after eviction, retired by %p\n",
			        in, (unsigned long)in->ino, in->mode, in->retired_by);
			continue;
		}
		/* a walk that got this far opened it: the last close comes back here */
		uint64_t f = spin_lock_irq(&grave_lock);
		int opened = in->open_refs != 0;
		in->in_grave = 0;
		/* the filesystem frees it, not vfs_inode_free, and has it cached until
		 * then: the grave was what kept it, so the claim looks past cached */
		if (!opened) {
			if (in->vol_task) vol_remove_locked(in->vol_task, in);
			in->in_grave = 7;        /* poison: a later retire of freed memory shows */
		}
		spin_unlock_irq(&grave_lock, f);
		if (!opened) in->iops->evict(in);
	}
	while (g.de) {
		vfs_dentry_t *d = g.de;
		g.de = d->grave_next;
		uint64_t f = spin_lock_irq(&grave_lock);
		d->graved = 0;
		int used = dentry_used(d);   /* taken up since: the last to let go brings it back */
		if (!used && d->parent) dentry_let_go_up(d->parent);
		if (!used && d->keeps && --d->inode->shown == 0 && d->inode->deferred_unlink) inode_retire_if_idle(d->inode);
		spin_unlock_irq(&grave_lock, f);
		if (!used) kfree(d);
	}
	/* inodes of dentries the cache dropped (in_grave 2): a walk that got this far
	 * may have opened one, and then its last close frees it */
	while (g.fr) {
		vfs_inode_t *in = g.fr;
		g.fr = in->grave_next;
		uint64_t f = spin_lock_irq(&grave_lock);
		in->in_grave = 0;
		in->cached = 0;
		int mine = inode_claim(in);
		spin_unlock_irq(&grave_lock, f);
		if (mine) inode_free_claimed(in);
	}
}

/* A deferred call frees a whole filesystem, and the inodes and dentries of a
 * batch look into theirs until they are gone: two batches freed at once, by two
 * tasks, had one free the filesystem under an inode the other still held. So the
 * calls wait until no batch is being freed, and none is taken until they have
 * run; what is retired meanwhile stays for the turn after. grave_lock. */
static vfs_deferred_t *grave_calls;
static int             grave_freeing, grave_shut;

static void grave_calls_add(vfs_deferred_t *c)
{
	while (c) {
		vfs_deferred_t *next = c->next;
		c->next = grave_calls;
		grave_calls = c;
		grave_shut = 1;
		c = next;
	}
}

static void grave_advance(void)
{
	for (;;) {
		grave_t a = { 0 }, b = { 0 };
		uint64_t f = spin_lock_irq(&grave_lock);
		if (grave_shut) { spin_unlock_irq(&grave_lock, f); return; }   /* who shut it comes back here */
		if (!walkers[0] && !walkers[1]) {
			a = grave_old; b = grave_new;
			grave_old = grave_new = (grave_t){ 0 };
		} else if (!walkers[(walk_gen & 1) ^ 1]) {
			a = grave_old;
			grave_old = grave_new;
			grave_new = (grave_t){ 0 };
			walk_gen++;
		}
		grave_calls_add(a.call);
		grave_calls_add(b.call);
		grave_freeing++;
		spin_unlock_irq(&grave_lock, f);
		grave_free(a);
		grave_free(b);

		f = spin_lock_irq(&grave_lock);
		vfs_deferred_t *c = NULL;
		if (!--grave_freeing) { c = grave_calls; grave_calls = NULL; }
		spin_unlock_irq(&grave_lock, f);
		if (!c) return;
		while (c) {
			vfs_deferred_t *next = c->next;
			c->fn(c);
			c = next;
		}
		f = spin_lock_irq(&grave_lock);
		grave_shut = 0;
		spin_unlock_irq(&grave_lock, f);
	}
}

static void walk_begin(void)
{
	process_t *p = task_current();
	if (!p || !(p->in_syscall || p->walk_to_exit) || p->walking) return;
	uint64_t f = spin_lock_irq(&grave_lock);
	p->walking = 1;
	p->walk_gen = walk_gen;
	walkers[walk_gen & 1]++;
	spin_unlock_irq(&grave_lock, f);
}

void vfs_defer(vfs_deferred_t *d)
{
	walk_begin();   /* the caller, too, may use what fn frees until its syscall ends */
	uint64_t f = spin_lock_irq(&grave_lock);
	d->next = grave_new.call;
	grave_new.call = d;
	spin_unlock_irq(&grave_lock, f);
	grave_advance();
}

/* Paths are walked as strings from the root, but a task reaches its cwd and an
 * open directory by what it already holds: permission was checked when it got
 * them, and dropping privileges does not take them away. So a step that only
 * follows the path to one of those is not checked again; the anchor's own search
 * bit, and any step away from it, still are. An absolute path spelled through the
 * anchor gains nothing the relative one does not already have. */
static int on_anchor(const char *anchor, const char *start, size_t n)
{
	if (!anchor || strncmp(anchor, start, n) != 0) return 0;
	return anchor[n] == '/' || anchor[n] == '\0';
}

static int walk_anchored(const char *start, const char *end, int outside)
{
	process_t *p = task_current();
	size_t n = (size_t)(end - start);
	if (!p) return 0;
	if (outside == 2) return 0;   /* back at the root by a symlink: the anchors lie above */
	if (on_anchor(p->walk_anchor[0], start, n) || on_anchor(p->walk_anchor[1], start, n))
		return 1;
	if (outside) return 0;   /* the cwd is a path from the root, not from above it */
	fs_path_t *cwd = fs_cwd_get(p->fs);   /* held: a CLONE_FS sibling may chdir */
	int r = on_anchor(cwd->s, start, n);
	fs_path_put(cwd);
	return r;
}

/* for the rest of this syscall; without memory the walk just stays strict */
void vfs_walk_anchor(process_t *p, const char *path)
{
	int i = p->walk_anchor[0] ? 1 : 0;
	if (p->walk_anchor[i]) return;
	size_t n = strlen(path) + 1;
	char *c = kmalloc(n);
	if (c) memcpy(c, path, n);
	p->walk_anchor[i] = c;
}

/* Where this syscall's next path starts: at the task's root (top NULL), or, for
 * a directory held from before a chroot, at the top of the tree above it
 * (vfs_file_dirpath). A path walks from the top only when it lies on that
 * directory's anchor. One syscall's paths start at one of the two: mixing them
 * (renameat from such a directory to a path of the root) is -18 (EXDEV). */
int vfs_walk_from(process_t *p, vfs_dentry_t *top)
{
	int kind = top ? 2 : 1;
	if (top && p->walk_top && p->walk_top != top) return -EXDEV;
	if ((p->walk_kinds | kind) == 3) return -EXDEV;
	p->walk_kinds |= kind;
	if (top) p->walk_top = top;
	return 0;
}

/* The held directory's top, if path is on one of this syscall's anchors */
static vfs_dentry_t *walk_top_for(process_t *p, const char *path)
{
	if (!p || !p->walk_top) return NULL;
	for (int i = 0; i < 2; i++) {
		const char *a = p->walk_anchor[i];
		size_t n = a ? strlen(a) : 0;
		if (a && strncmp(path, a, n) == 0 && (n == 1 || path[n] == '/' || path[n] == '\0'))
			return p->walk_top;
	}
	return NULL;
}

/* At syscall exit and task exit, and before anything that may block for long. */
void vfs_walk_done(process_t *p)
{
	for (int i = 0; i < 2; i++) {
		kfree(p->walk_anchor[i]);
		p->walk_anchor[i] = NULL;
	}
	p->walk_top = NULL;
	p->walk_kinds = 0;
	if (!p->walking) return;
	uint64_t f = spin_lock_irq(&grave_lock);
	p->walking = 0;
	walkers[p->walk_gen & 1]--;
	spin_unlock_irq(&grave_lock, f);
	grave_advance();
}

/* Caller holds grave_lock. */
static void inode_retire_if_idle(vfs_inode_t *in)
{
	if (in->in_grave == 7) {
		kprintf(KERN_ERR "vfs: retire of an evicted inode %p from %p %p %p\n", in,
		        ARCH_RETURN_ADDRESS(0), ARCH_RETURN_ADDRESS(1), ARCH_RETURN_ADDRESS(2));
		return;
	}
	if (in->open_refs || in->shown || in->in_grave) return;
	in->in_grave = 1;
	in->retired_by = ARCH_RETURN_ADDRESS(0);
	in->grave_next = grave_new.in;
	grave_new.in = in;
}

/* in has lost its last name: it goes once it is also out of every file and walk. */
void vfs_inode_orphan(vfs_inode_t *in)
{
	uint64_t f = spin_lock_irq(&grave_lock);
	if (in->deferred_unlink)
		kprintf(KERN_ERR "vfs: inode %lu orphaned twice, from %p grave=%d refs=%u\n",
		        (unsigned long)in->ino, ARCH_RETURN_ADDRESS(0), in->in_grave, in->open_refs);
	in->deferred_unlink = 1;
	inode_retire_if_idle(in);
	spin_unlock_irq(&grave_lock, f);
	grave_advance();
}

/* An O_TMPFILE file got its first name (linkat): it is no orphan any more and
 * stays when its last file closes. Only while a file holds it, so it is not in
 * the grave yet. Called with the filesystem's directory lock held, as orphan is. */
void vfs_inode_unorphan(vfs_inode_t *in)
{
	uint64_t f = spin_lock_irq(&grave_lock);
	if (!in->in_grave) in->deferred_unlink = 0;
	in->linkable = 0;
	spin_unlock_irq(&grave_lock, f);
}

static void dentry_retire(vfs_dentry_t *d)
{
	uint64_t f = spin_lock_irq(&grave_lock);
	if (d->retired) {               /* twice would free it twice */
		spin_unlock_irq(&grave_lock, f);
		kprintf(KERN_ERR "vfs: dentry %s retired twice, from %p\n", d->name,
		        ARCH_RETURN_ADDRESS(0));
		return;
	}
	d->retired = 1;
	dentry_to_grave(d);
	spin_unlock_irq(&grave_lock, f);
}

/* An open directory holds its dentry: the cache keeps it, and if its name goes
 * (rmdir, a rename over it, umount) it stays readable, marked retired, until
 * the hold is dropped. 0: d is retired already, and nothing is held. */
static int dentry_hold(vfs_dentry_t *d)
{
	uint64_t f = spin_lock_irq(&grave_lock);
	int ok = !d->retired;
	if (ok) d->holds++;
	spin_unlock_irq(&grave_lock, f);
	return ok;
}

static void dentry_unhold(vfs_dentry_t *d)
{
	uint64_t f = spin_lock_irq(&grave_lock);
	d->holds--;
	dentry_to_grave(d);
	spin_unlock_irq(&grave_lock, f);
}

/* A mount lets go of d, its root or its mountpoint. Caller holds vfs_lock. */
void vfs_dentry_unpin_locked(vfs_dentry_t *d)
{
	uint64_t f = spin_lock_irq(&grave_lock);
	d->pins--;
	dentry_to_grave(d);
	spin_unlock_irq(&grave_lock, f);
}

/* Drop one open file description's hold on an inode. Filesystems supporting
 * open-unlinked semantics (evict hook) defer freeing a name-less inode until
 * its last fd closes here. Returns 1 if the caller must not free the inode:
 * the filesystem frees it, or another open still uses it (/proc/self/fd/N
 * opened a second description of a /proc or /sys file); 0 otherwise. */
/* A directory whose name is gone (rmdir, a rename over it) takes no new names:
 * a task standing in it, or rooted there, gets ENOENT (Linux IS_DEADDIR). */
static int dir_dead(const vfs_inode_t *dir)
{
	return dir && S_ISDIR(dir->mode) && dir->deferred_unlink;
}

int vfs_dir_dead(const vfs_inode_t *dir) { return dir_dead(dir); }

/* An open lets go of its inode (a file's last close, an open that failed), and
 * frees it if that was the last hold (see inode_claim); a nameless one goes to
 * the grave. */
void vfs_inode_put(vfs_inode_t *in)
{
	if (!in) return;
	uint64_t f = spin_lock_irq(&grave_lock);
	if (in->open_refs == 0) {                   /* a file that never counted as an open */
		int mine = inode_claim(in);
		spin_unlock_irq(&grave_lock, f);
		if (mine) inode_free_claimed(in);
		return;
	}
	int last = atomic_sub_fetch32((volatile uint32_t *)&in->open_refs, 1) == 0;
	int orphan = in->iops && in->iops->evict && in->deferred_unlink;
	if (last && orphan) inode_retire_if_idle(in);
	int mine = last && !orphan && inode_claim(in);
	spin_unlock_irq(&grave_lock, f);
	if (orphan) grave_advance();
	if (mine) inode_free_claimed(in);
}

vfs_inode_t *vfs_layer_hold(vfs_inode_t *in)
{
	atomic_fetch_add32((volatile uint32_t *)&in->open_refs, 1);
	return in;
}

/* May run under vfs_lock: what the last hold frees is left to the grave. */
void vfs_layer_put(vfs_inode_t *in)
{
	if (!in) return;
	uint64_t f = spin_lock_irq(&grave_lock);
	if (atomic_sub_fetch32((volatile uint32_t *)&in->open_refs, 1) == 0) {
		if (in->iops && in->iops->evict && in->deferred_unlink) inode_retire_if_idle(in);
		else if (inode_claim(in)) inode_to_grave(in);   /* a copy its lookup made */
	}
	spin_unlock_irq(&grave_lock, f);
}

vfs_inode_t *vfs_layer_lookup(vfs_inode_t *dir, const char *name)
{
	walk_begin();   /* a remove may let go of what lookup gave before it is held */
	vfs_inode_t *in = dir->iops && dir->iops->lookup ? dir->iops->lookup(dir, name) : NULL;
	return in ? vfs_layer_hold(in) : NULL;
}

/* ── permission check ────────────────────────────────────── */
/* accmode: bitmask of MAY_READ=4, MAY_WRITE=2, MAY_EXEC=1   */
#define MAY_READ  4
#define MAY_WRITE 2
#define MAY_EXEC  1

/* uid/gid: the filesystem ids to check for (task_fsuid/task_fsgid); the
 * capabilities that may override the mode are the current task's. */
static int vfs_check_perm(vfs_inode_t *inode, int accmode, uid_t uid, gid_t gid)
{
	if (!inode) return -EACCES;
	/* Linux inode_permission: nobody, root included, gets write access to an
	 * immutable inode; it comes before the mode bits and is EPERM, not EACCES */
	if ((accmode & MAY_WRITE) && IS_IMMUTABLE(inode)) return -EPERM;
	fs_cred_t c;
	fs_cred_task(task_current(), &c);
	c.uid = uid;
	c.gid = gid;
	return vfs_inode_permission(&c, inode, accmode);
}

/* May the current task open in with access acc (O_RDONLY/O_WRONLY/O_RDWR)?
 * For an open that did not come through a walk (a /proc/self/fd reopen). */
int vfs_may_open(vfs_inode_t *in, int acc)
{
	process_t *p = task_current();
	int mode = (acc == O_WRONLY ? 0 : MAY_READ) | (acc == O_RDONLY ? 0 : MAY_WRITE);
	if (!p) return 0;
	int r = vfs_check_perm(in, mode, task_fsuid(p), task_fsgid(p));
	return r == -EPERM ? r : r ? -EACCES : 0;
}

/* May the current task look names up in dir? A task's first walks run before it
 * has an identity to check; kernel threads run as root. */
int vfs_may_search(vfs_inode_t *dir)
{
	process_t *p = task_current();
	if (!p || !dir || !vfs_check_perm(dir, MAY_EXEC, task_fsuid(p), task_fsgid(p))) return 1;
	p->walk_denied = 1;
	return 0;
}

/* Why a walk stopped, when not at a missing name: the syscall says so (ENOTDIR,
 * ELOOP, ENAMETOOLONG) instead of the ENOENT every caller reports. The first wins. */
static void walk_fail(int err)
{
	process_t *p = task_current();
	if (p && !p->walk_err) p->walk_err = err;
}

/* A filesystem's lookup or readlink that refuses a name it has (procfs: an
 * fd of a task the caller may not trace) says why: EACCES, not ENOENT. */
void vfs_walk_refuse(int err)
{
	walk_fail(err);
}

/* A new name longer than NAME_MAX: ENAMETOOLONG, as Linux, before any other
 * check. The walk refuses such a name on the way (walk_fail), but the calls
 * below make the last name themselves from the parent: a 4 KB name went to
 * ramfs as a file (test_uaccess longpath). */
static int new_name_too_long(const char *fname)
{
	return strlen(fname) > 255;
}

/* A name is made, found or removed only in a directory. A filesystem's
 * directory ops read the inode's private data as an entry list, so on a
 * regular file they would write into its data index. */
static int not_dir(vfs_dentry_t *parent)
{
	return parent && parent->inode && !S_ISDIR(parent->inode->mode);
}

/* A call about a name itself (mkdir, unlink, link, lstat...) and not about what it
 * leads to walks to the directory the name is in and asks that filesystem for the
 * name. dir_refused: 0, or why the walk ends before the name: dir (NULL when it is
 * not there) is no directory, whose filesystem's ops would read a file's private
 * data as an entry list, or the caller may not search it. As Linux's
 * link_path_walk, before anything the call itself has to say. */
static int dir_refused(vfs_dentry_t *dir)
{
	if (!dir || !dir->inode || !dir->inode->iops) return -ENOENT;
	if (!S_ISDIR(dir->inode->mode)) { walk_fail(ENOTDIR); return -ENOTDIR; }
	return vfs_may_search(dir->inode) ? 0 : -ENOENT;   /* EACCES, once the syscall sees walk_denied */
}

/* And what the lookup of name there says on Linux: a name over NAME_MAX is
 * refused, whoever's directory it is. A filesystem's ops take what they are given:
 * ramfs made files of longer names. */
static int name_refused(vfs_dentry_t *dir, const char *name)
{
	int r = dir_refused(dir);
	if (r || strlen(name) <= NAME_MAX) return r;
	walk_fail(ENAMETOOLONG);
	return -ENAMETOOLONG;
}

/* Linux may_delete, past the directory's own write permission: a name goes
 * neither from an append-only directory nor when its file is immutable,
 * append-only or a swap file (EPERM), and in a sticky directory only by its
 * file's owner, the directory's, or a holder of CAP_FOWNER over the file
 * (check_sticky). A name that is not there is no refusal: the operation says
 * ENOENT. */
static int delete_denied(vfs_inode_t *dir, const char *name)
{
	process_t *p = task_current();
	if (IS_APPEND(dir)) return -EPERM;
	if (!dir->iops) return 0;
	if (dir->iops->may_delete) {
		int r = dir->iops->may_delete(dir, name);
		if (r) return r;
	}
	/* Look the victim up only when something depends on it: its flags on a
	 * filesystem that keeps them without may_delete (ext2: lookup gives a copy),
	 * or a sticky directory the caller does not own. Every unlink used to look
	 * up, and a tmpfs inode freed by a racing unlink was read (rmdirrace crash). */
	int sticky = (dir->mode & S_ISVTX) && p && dir->uid != task_fsuid(p);
	int flags = !dir->iops->may_delete && dir->iops->fileattr_get;
	if ((!sticky && !flags) || !dir->iops->lookup) return 0;
	vfs_inode_t *in = dir->iops->lookup(dir, name);
	if (!in) return 0;
	int denied = flags && (IS_APPEND(in) || IS_IMMUTABLE(in) || in->swapfile);
	if (!denied && sticky) denied = !fs_owner_or_capable(in->uid, in->gid);
	if (!in->cached) vfs_inode_free(in);
	return denied ? -EPERM : 0;
}

/* May the current task add or drop names in dir? */
static int may_change(vfs_inode_t *dir)
{
	process_t *p = task_current();
	return vfs_check_perm(dir, MAY_WRITE | MAY_EXEC, task_fsuid(p), task_fsgid(p));
}

int vfs_may_write(vfs_inode_t *in)
{
	process_t *p = task_current();
	return vfs_check_perm(in, MAY_WRITE, task_fsuid(p), task_fsgid(p));
}

/* fchdir: entering an already open directory still needs search permission */
int vfs_may_enter(vfs_inode_t *dir)
{
	process_t *p = task_current();
	return vfs_check_perm(dir, MAY_EXEC, task_fsuid(p), task_fsgid(p));
}

/* ── dentry pool ─────────────────────────────────────────── */

/* A cached dentry whose inode lookup can make again (lookup_copy: a disk
 * filesystem's) is also on the cache order list, newest first. When the cache
 * passes its limit the oldest unheld leaves are dropped, and their inodes once no
 * walk can still hold them. tmpfs and the like keep their files in their inodes:
 * they are never on the list. Caller holds vfs_lock for all of this. */
static vfs_dentry_t *lru_head, *lru_tail;

static void lru_remove(vfs_dentry_t *d)
{
	if (d->lru_prev) d->lru_prev->lru_next = d->lru_next; else if (lru_head == d) lru_head = d->lru_next;
	if (d->lru_next) d->lru_next->lru_prev = d->lru_prev; else if (lru_tail == d) lru_tail = d->lru_prev;
	d->lru_prev = d->lru_next = NULL;
}

static void lru_push(vfs_dentry_t *d)
{
	d->lru_prev = NULL;
	d->lru_next = lru_head;
	if (lru_head) lru_head->lru_prev = d; else lru_tail = d;
	lru_head = d;
}

/* a cache hit: d moves to the young end (if it is on the list at all) */
static void lru_touch(vfs_dentry_t *d)
{
	if (!d->lru_prev) return;   /* at the head, or not on the list */
	lru_remove(d);
	lru_push(d);
}

/* Every cached child by (parent, name), beside the child lists: a lookup walked
 * its parent's list comparing names, so in a directory of 16000 cached names
 * each stat compared 16000 strings with interrupts off (250 us; Linux's dcache
 * hashes them the same way). A dentry is in the hash exactly while it is in a
 * child list; dentry_link and dentry_unlink keep both, and a rename that keeps
 * the parent rehashes the new name. Under vfs_lock. */
#if DENTRY_MAX >= 131072
#define DHASH_BITS 15
#elif DENTRY_MAX >= 16384
#define DHASH_BITS 12
#elif DENTRY_MAX >= 2048
#define DHASH_BITS 9
#else
#define DHASH_BITS 7
#endif
static vfs_dentry_t *dhash[1u << DHASH_BITS];

static uint32_t dname_hash(const vfs_dentry_t *parent, const char *name)
{
	uint64_t h = 1469598103934665603ULL ^ (uint64_t)(uintptr_t)parent;   /* FNV-1a, seeded by the parent */
	for (int i = 0; name[i] && i < 255; i++) { h ^= (uint8_t)name[i]; h *= 1099511628211ULL; }
	return (uint32_t)(h ^ (h >> 32));
}

static void dhash_insert(vfs_dentry_t *d)
{
	d->hval = dname_hash(d->parent, d->name);
	vfs_dentry_t **b = &dhash[d->hval & ((1u << DHASH_BITS) - 1)];
	d->hnext = *b;
	if (*b) (*b)->hpprev = &d->hnext;
	*b = d;
	d->hpprev = b;
}

static void dhash_remove(vfs_dentry_t *d)
{
	if (!d->hpprev) return;
	*d->hpprev = d->hnext;
	if (d->hnext) d->hnext->hpprev = d->hpprev;
	d->hpprev = NULL;
	d->hnext = NULL;
}

/* parent's cached child called name (the newest, should there be two), or NULL */
static vfs_dentry_t *dentry_child_find(vfs_dentry_t *parent, const char *name)
{
	uint32_t h = dname_hash(parent, name);
	for (vfs_dentry_t *d = dhash[h & ((1u << DHASH_BITS) - 1)]; d; d = d->hnext)
		if (d->hval == h && d->parent == parent && strcmp(d->name, name) == 0) return d;
	return NULL;
}

static void dentry_link(vfs_dentry_t *parent, vfs_dentry_t *d)
{
	dentry_set_parent(d, parent);
	d->next   = parent->child;
	if (d->next) d->next->pprev = &d->next;
	parent->child = d;
	d->pprev  = &parent->child;
	dhash_insert(d);
	if (d->inode && d->inode->lookup_copy) lru_push(d);
}

/* Out of its parent's child list and the cache order. next is left as it was:
 * the dentry goes to the grave, and nothing follows it from here. It goes on
 * naming its parent (and holding it): a task may stand in it. */
static void dentry_unlink(vfs_dentry_t *d)
{
	if (!d->pprev) return;
	*d->pprev = d->next;
	if (d->next) d->next->pprev = d->pprev;
	d->pprev = NULL;
	dhash_remove(d);
	lru_remove(d);
}

/* A leaf no one holds: not a mountpoint or bind root (pins), not a task's root,
 * not open, no dentry's parent (a removed one still open counts: ".." leads
 * here), no name of its being asked for or changed, and its inode a copy lookup
 * can make again. A mount's own root is in no child list (pprev NULL). */
static int dentry_evictable(vfs_dentry_t *d)
{
	vfs_inode_t *in = d->inode;
	return d->pprev && !d->child && !d->ups && !d->pins && !d->retired && !d->holds && !d->asked &&
	       in && in->lookup_copy && !in->open_refs && !in->in_grave && d != root_dentry;
}

/* A copy lookup made for d alone goes with d, to the grave: freed once no walk
 * can hold it, or by its last close if a file has it open. */
static void dentry_copy_to_grave(vfs_dentry_t *d)
{
	vfs_inode_t *in = d->inode;
	if (!in || !in->lookup_copy) return;
	uint64_t f = spin_lock_irq(&grave_lock);
	inode_to_grave(in);
	spin_unlock_irq(&grave_lock, f);
}

/* d is leaving the cache: what is cached below it goes first, or a child
 * would keep pointing at d once d is freed (the cache's eviction unlinks it
 * through that pointer). Only a directory that caches nothing holds names
 * below a removed directory: a cgroup's files kept for a bind (walk_kept),
 * gone with its rmdir. One a mount still holds stays with the mount, out of
 * the tree. Caller holds vfs_lock. */
static void dentry_drop_below(vfs_dentry_t *d)
{
	for (;;) {
		vfs_dentry_t *c = d;
		while (c->child) c = c->child;
		if (c == d) return;
		dentry_unlink(c);
		if (c->pins) { dentry_set_parent(c, NULL); continue; }
		dentry_copy_to_grave(c);
		dentry_retire(c);
		dentry_count--;
	}
}

static void dentry_evict(vfs_dentry_t *d)
{
	dentry_unlink(d);
	dentry_copy_to_grave(d);
	dentry_retire(d);
	dentry_count--;
}

/* d's name is gone: out of the cache, with all below it. Caller holds vfs_lock. */
static void dentry_let_go(vfs_dentry_t *d)
{
	dentry_drop_below(d);
	dentry_evict(d);
}

/* Drop up to want of the oldest evictable dentries, looking at no more than eight
 * times as many: one held for long goes to the young end and is not met again
 * soon. except is the directory a caller is about to cache into. */
static void dcache_evict(int want, vfs_dentry_t *except)
{
	int got = 0;
	for (int seen = 0; lru_tail && got < want && seen < want * 8; seen++) {
		vfs_dentry_t *d = lru_tail;
		if (d != except && dentry_evictable(d)) {
			dentry_evict(d);
			got++;
		} else {
			lru_remove(d);
			lru_push(d);
		}
	}
}

#define DCACHE_EVICT_BATCH 64

/* The dentry cache's shrinker (Linux prune_dcache_sb under memory pressure):
 * drop up to want of the oldest dentries nothing holds, with the inode copies
 * they cache. The cache is capped by count (vfs_dentry_max), and on ext2 a
 * dentry with its inode is several KB: a 1.7 GB machine had 1.1 GB in it and
 * nothing could take it back, so sessions were refused ENOMEM. Returns how
 * many went; their memory follows once the walks of the moment have ended. */
int vfs_dcache_shrink(int want)
{
	/* tried, never waited for: an allocation made under vfs_lock (a dentry's
	 * own) can come here through OOM, and would wait on itself */
	uint64_t f;
	if (!spin_trylock_irq(&vfs_lock, &f)) return 0;
	int before = dentry_count;
	dcache_evict(want, NULL);
	int got = before - dentry_count;
	spin_unlock_irq(&vfs_lock, f);
	if (got) grave_advance();
	return got;
}

static int dentry_tree_pinned(vfs_dentry_t *root);

/* dentry_child_find for a walk: in a tree whose filesystem has others, the name may
 * have gone through one of those, and its dentry here goes now that it is asked
 * for. One a mount holds stays with the mount. Caller holds vfs_lock. */
static vfs_dentry_t *dentry_child_live(vfs_dentry_t *parent, const char *name)
{
	vfs_dentry_t *d = dentry_child_find(parent, name);
	if (!d || !d->keeps || !d->inode->deferred_unlink || dentry_tree_pinned(d)) return d;
	dentry_let_go(d);
	return NULL;
}

/* d, new in a tree its filesystem has more of, keeps in: the name can go through
 * another tree, and that tree can go, and in is still what d names. Only what the
 * filesystem frees itself: a copy lookup made is d's own. 0: in has no name left. */
static int dentry_keep(vfs_dentry_t *d, vfs_inode_t *in)
{
	if (!d->shared || !in || in->lookup_copy || !in->iops || !in->iops->evict) return 1;
	uint64_t f = spin_lock_irq(&grave_lock);
	if (!in->deferred_unlink) { in->shown++; d->keeps = 1; }
	spin_unlock_irq(&grave_lock, f);
	return d->keeps;
}

static vfs_dentry_t *_dentry_create(vfs_dentry_t *parent, const char *name, vfs_inode_t *inode)
{
	/* The lookup that returned inode ran unlocked, so unlink may have overtaken
	 * it. Its dentry sweep has run or waits for vfs_lock, so nothing would remove
	 * this one, and it would outlive the inode. */
	if (inode && inode->deferred_unlink) return NULL;

	vfs_dentry_t *d = kmalloc(sizeof(*d));
	if (!d) return NULL;

	int nlen = 0;
	while (name[nlen] && nlen < 255) nlen++;
	memcpy(d->name, name, nlen);
	d->name[nlen] = '\0';

	if (vfs_dentry_is_volatile(parent)) parent = NULL;   /* holds no child list */
	if (parent && parent->retired) parent = NULL;        /* dropped meanwhile: nothing would find it */

	d->inode  = inode;
	d->parent = NULL;
	d->child  = NULL;
	d->next   = NULL;
	d->pins   = 0;
	d->retired = 0;
	d->grave_next = NULL;
	d->pprev  = NULL;
	d->lru_prev = d->lru_next = NULL;
	d->holds  = 0;
	d->asked  = 0;
	d->ups    = 0;
	d->graved = 0;
	d->hnext  = NULL;
	d->hpprev = NULL;
	d->keeps  = 0;
	d->shared = parent && parent->shared;
	if (!dentry_keep(d, inode)) { kfree(d); return NULL; }

	if (parent) {
		/* full: make room among the oldest first, never under the new name */
		if (dentry_count >= dentry_max_val) dcache_evict(DCACHE_EVICT_BATCH, parent);
		static int warned;
		if (dentry_count >= dentry_max_val && !warned) {   /* everything left is held */
			warned = 1;
			kprintf(KERN_WARN "vfs: %d dentries cached, past the limit (vfs_dentry_max)\n", dentry_count);
		}
		dentry_link(parent, d);
		/* Caching a dentry is not a hard link: nlink is the directory-entry
		 * count, managed by the filesystem (create/link/unlink), not bumped on
		 * every path lookup. */
	}

	if (inode) inode->cached = 1;
	dentry_count++;

	return d;
}

vfs_dentry_t *vfs_dentry_create(vfs_dentry_t *parent, const char *name, vfs_inode_t *inode)
{
	uint64_t f = spin_lock_irq(&vfs_lock);
	/* One dentry per name: a concurrent walk may have cached the name already,
	 * with its own copy of the inode (a disk filesystem's lookup makes a new one
	 * each time). A second dentry under the same name would outlive the unlink
	 * that drops the first, and later name a file that is gone or another file
	 * that got its inode number. The one there wins; inode is then not taken
	 * (the caller still owns it: dentry_adopt frees an uncached one). */
	vfs_dentry_t *d = parent && !vfs_dentry_is_volatile(parent) ? dentry_child_live(parent, name) : NULL;
	if (!d) d = _dentry_create(parent, name, inode);
	spin_unlock_irq(&vfs_lock, f);
	return d;
}

/* top and all cached below it keep their files from now on (see dentry_keep). A
 * name whose file is gone already leaves the cache; 0: top is one, the caller
 * lets it go. Caller holds vfs_lock. */
static int dentry_share(vfs_dentry_t *top)
{
	for (vfs_dentry_t *d = top; d; ) {
		int live = 1;
		if (!d->shared) {
			d->shared = 1;
			live = dentry_keep(d, d->inode);
		}
		if (!live && d == top) return 0;
		if (live && d->child) { d = d->child; continue; }
		vfs_dentry_t *was = d;
		while (d != top && !d->next) d = d->parent;
		d = d == top ? NULL : d->next;
		if (!live) dentry_let_go(was);
	}
	return 1;
}

void vfs_dentry_share(vfs_dentry_t *top)
{
	uint64_t f = spin_lock_irq(&vfs_lock);
	dentry_share(top);
	spin_unlock_irq(&vfs_lock, f);
}

/* d, out of the cache for a rename or a remove, is a name in dir (again): what
 * comes into a shared tree is shared from there on. Caller holds vfs_lock. */
static void dentry_put_in(vfs_dentry_t *dir, vfs_dentry_t *d)
{
	if (dir->shared && !dentry_share(d)) dentry_let_go(d);
	else dentry_link(dir, d);
}

/* Test kernels only (PR_RANIX_TEST_HOOK bit 8): 200 ms between a create's
 * filesystem answer and caching the new name, so a remove lands there for certain. */
static void hook_pause(uint32_t bit)
{
	process_t *c = task_current();
	if (!c || !c->vm || !(c->vm->test_hook & bit)) return;
	uint64_t end = mono_ns() + 200000000ULL;
	while (mono_ns() < end) task_sleep_until_ns(end);
}

static void create_test_pause(void)
{
	hook_pause(8);
}

/* ── names that change ───────────────────────────────────────
 * A lookup asks its filesystem without vfs_lock, and so does a remove or a
 * rename; what the filesystem said or did reaches the dentry cache afterwards.
 * For the two to agree a name has turns. Whoever takes a name away, or gives it to
 * another file, holds its turn from before the filesystem is asked until the
 * cache says the same, and the next one waits. A lookup takes no turn as long as
 * nobody else does: it notes how many have ended, asks, and only when one is held
 * by then, or has ended since, waits for a turn of its own and asks again. So no
 * dentry outlives its name (and the inode, once the file has lost its last name:
 * a file evicted under a cached name, then thousands of frees of its memory),
 * and a lookup is not hindered by names that change elsewhere. (Linux keeps the
 * whole directory locked across each of these.)
 *
 * A directory is its filesystem and inode number here: one walk has it by its
 * dentry, another by a copy of its inode. A task that holds one turn waits for a
 * second only in a rename, and renames go one at a time. A filesystem is asked
 * with a turn held, and vfs_lock is taken under one, never the other way round. */
typedef struct name_turn {
	const void       *fs;        /* the directory: i_sb and ino */
	uint64_t          ino;
	const char       *name;      /* "": all in it (iops->spellings) */
	process_t        *task;
	int               held;
	int               waited;    /* it has slept: those that came later let it go first */
	volatile int      asleep;
	struct name_turn *next;      /* in its bucket, oldest first */
	/* a change's, not a lookup's */
	vfs_dentry_t     *dir;       /* the directory in the cache, if it is there */
	vfs_dentry_t     *out;       /* the name's dentries, out of the cache meanwhile */
} name_turn_t;

#define NAME_BITS  (DHASH_BITS < 10 ? DHASH_BITS : 10)
#define NAME_SPINS 64            /* looks before a waiter sleeps: most changes take microseconds */
typedef struct {
	name_turn_t *turns;      /* held and waited for */
	uint32_t     ended;      /* changes that ended, of any name that falls here */
} name_bucket_t;
static name_bucket_t name_buckets[1u << NAME_BITS];   /* under vfs_lock */

static const char *name_key(const vfs_inode_t *dir, const char *name)
{
	return dir->iops && dir->iops->spellings ? "" : name;
}

static name_bucket_t *name_bucket(const void *fs, uint64_t ino, const char *key)
{
	uint64_t h = (1469598103934665603ULL ^ (uint64_t)(uintptr_t)fs) + ino * 0x9e3779b97f4a7c15ULL;
	for (; *key; key++) { h ^= (uint8_t)*key; h *= 1099511628211ULL; }   /* FNV-1a */
	return &name_buckets[(h ^ (h >> 32)) & ((1u << NAME_BITS) - 1)];
}

static int name_turn_same(const name_turn_t *a, const name_turn_t *b)
{
	return a->ino == b->ino && a->fs == b->fs && strcmp(a->name, b->name) == 0;
}

/* Is the turn t asks for held by another task, or due to one before it? Caller
 * holds vfs_lock. */
static int name_turn_taken(const name_bucket_t *b, const name_turn_t *t)
{
	int older = 1;
	for (const name_turn_t *o = b->turns; o; o = o->next) {
		if (o == t) older = 0;
		else if ((o->held ? o->task != t->task : older && o->waited) && name_turn_same(o, t)) return 1;
	}
	return 0;
}

static void name_turn_leave(name_bucket_t *b, name_turn_t *t)
{
	name_turn_t **pp = &b->turns;
	while (*pp != t) pp = &(*pp)->next;
	*pp = t->next;
	for (name_turn_t *o = b->turns; o; o = o->next) {   /* those asleep look again */
		if (!o->asleep || !name_turn_same(o, t)) continue;
		o->asleep = 0;
		task_wake(o->task);
	}
}

/* Wait for the turn on name in dir and hold it. Caller holds vfs_lock (*f its
 * flags), let go while it waits. name stays readable while the turn is held.
 * 0, or -EINTR: the task is being killed, and holds nothing. */
static int name_turn_take(name_turn_t *t, const vfs_inode_t *dir, const char *name, uint64_t *f)
{
	*t = (name_turn_t){ .fs = dir->i_sb, .ino = dir->ino, .name = name_key(dir, name), .task = task_current() };
	name_bucket_t *b = name_bucket(t->fs, t->ino, t->name);
	name_turn_t **tail = &b->turns;
	while (*tail) tail = &(*tail)->next;
	*tail = t;
	for (int looks = 0; name_turn_taken(b, t); looks++) {
		if (looks >= NAME_SPINS) t->waited = t->asleep = 1;
		spin_unlock_irq(&vfs_lock, *f);
		if (t->asleep) task_sleep_if(t->asleep && !fatal_signal_pending(t->task));
		else yield();
		*f = spin_lock_irq(&vfs_lock);
		if (fatal_signal_pending(t->task)) { name_turn_leave(b, t); return -EINTR; }
	}
	t->held = 1;
	t->asleep = 0;
	return 0;
}

/* The holder is done. changed: the name may not be what it was. Caller holds vfs_lock. */
static void name_turn_end(name_turn_t *t, int changed)
{
	name_bucket_t *b = name_bucket(t->fs, t->ino, t->name);
	if (changed) __atomic_store_n(&b->ended, b->ended + 1, __ATOMIC_RELEASE);
	name_turn_leave(b, t);
}

/* How many changes have ended: read before the filesystem is asked to make name in
 * dir, for dentry_cache_new */
static uint32_t name_ended(const vfs_inode_t *dir, const char *name)
{
	return __atomic_load_n(&name_bucket(dir->i_sb, dir->ino, name_key(dir, name))->ended, __ATOMIC_ACQUIRE);
}

/* Is a change of key, in directory dir and bucket b, under way? Caller holds vfs_lock. */
static int name_changing(const name_bucket_t *b, const vfs_inode_t *dir, const char *key)
{
	const name_turn_t t = { .fs = dir->i_sb, .ino = dir->ino, .name = key };
	for (const name_turn_t *o = b->turns; o; o = o->next)
		if (o->held && name_turn_same(o, &t)) return 1;
	return 0;
}

/* name in d, a directory that caches names and has this one not: its filesystem is
 * asked, and what it has is cached and returned. Caller holds vfs_lock (*f its
 * flags), let go while the filesystem is asked; d stays in the cache meanwhile,
 * unless it loses its own name: nothing would find a dentry made under it then, and
 * the answer is *bare, for the caller alone. NULL without one: no such name, or the
 * task is being killed. */
static vfs_dentry_t *name_ask(vfs_dentry_t *d, const char *name, uint64_t *f, vfs_inode_t **bare)
{
	vfs_inode_t *dir = d->inode, *in = NULL;
	vfs_dentry_t *child = NULL;
	const char *key = name_key(dir, name);
	name_bucket_t *b = name_bucket(dir->i_sb, dir->ino, key);
	name_turn_t t;
	int turn = 0;
	*bare = NULL;
	d->asked++;
	for (;;) {
		uint32_t ended = b->ended;
		if (turn || !name_changing(b, dir, key)) {
			spin_unlock_irq(&vfs_lock, *f);
			in = dir->iops->lookup(dir, name);
			*f = spin_lock_irq(&vfs_lock);
			if (!in || turn || (b->ended == ended && !name_changing(b, dir, key))) break;
			spin_unlock_irq(&vfs_lock, *f);
			vfs_inode_free(in);   /* it may name a file that has left this name */
			in = NULL;
			*f = spin_lock_irq(&vfs_lock);
		}
		if (name_turn_take(&t, dir, name, f) != 0) { walk_fail(EINTR); break; }
		turn = 1;
		if ((child = dentry_child_live(d, name))) break;   /* one that waited before this did it */
	}
	if (in && d->retired) {
		*bare = in;
	} else if (in) {
		child = dentry_child_live(d, name);   /* another walk may have been quicker */
		if (!child) child = _dentry_create(d, name, in);
		if (!child || child->inode != in) vfs_inode_free(in);
	}
	if (turn) name_turn_end(&t, 0);
	d->asked--;
	return child;
}

/* Cache a name a create just made, as name_ask caches one it found: only if no
 * change of it has ended since ended was read before the create (name_ended), and
 * none is under way. Otherwise the name may be gone already (an unlink or rmdir of
 * the same name, racing between the create and here: rmdir takes whatever the
 * name holds by then). NULL: not cached; the next lookup asks the filesystem. */
static vfs_dentry_t *dentry_cache_new(vfs_dentry_t *parent, const char *name, vfs_inode_t *in, uint32_t ended)
{
	create_test_pause();
	if (!parent || vfs_dentry_is_volatile(parent)) return NULL;
	uint64_t f = spin_lock_irq(&vfs_lock);
	vfs_dentry_t *d = NULL;
	const char *key = name_key(parent->inode, name);
	const name_bucket_t *b = name_bucket(parent->inode->i_sb, parent->inode->ino, key);
	if (!parent->retired && b->ended == ended && !name_changing(b, parent->inode, key)) {
		d = dentry_child_live(parent, name);   /* one dentry per name, as vfs_dentry_create */
		if (!d) d = _dentry_create(parent, name, in);
	}
	spin_unlock_irq(&vfs_lock, f);
	return d;
}

/* A name left the directory: every dentry under it goes (vfs_dentry_create
 * keeps one per name; were there two, one left would name a gone file).
 * Caller holds vfs_lock. */
static void dentry_drop_name(vfs_dentry_t *parent, const char *name)
{
	for (vfs_dentry_t *d; (d = dentry_child_find(parent, name)); ) dentry_let_go(d);
}

/* Test kernels only (PR_RANIX_TEST_HOOK bit 4): 200 ms between a rename's
 * filesystem answer and its dentry update, so a walk lands there for certain. */
static void rename_test_pause(void)
{
	hook_pause(4);
}

/* The cached dentry of the directory p stands for: p itself, unless a walk served
 * it uncached (a volatile slot) or the cache has dropped it since the walk. Then
 * another walk may have cached the directory again, names under it too: among
 * the children of the directory above, the one with the same inode number. NULL:
 * none. Caller holds vfs_lock. */
static vfs_dentry_t *names_real(vfs_dentry_t *p)
{
	int vol = vfs_dentry_is_volatile(p);
	if (!vol && !p->retired) return p;
	vfs_dentry_t *up = p->parent;
	if (!up || vfs_dentry_is_volatile(up) || up->retired) return NULL;
	if (!vol) {
		vfs_dentry_t *c = dentry_child_find(up, p->name);
		return c && c->inode && c->inode->ino == p->inode->ino && c->inode->i_sb == p->inode->i_sb ? c : NULL;
	}
	for (vfs_dentry_t *c = up->child; c; c = c->next)
		if (c->inode == p->inode && !c->retired) return c;
	return NULL;
}

/* t holds the turn on name in dir (NULL: not in the cache): its dentries leave the
 * cache until names_settle. A filesystem may free a file's inode inside the remove itself
 * (tmpfs puts a name-less inode in the grave at once). A walk that found the
 * name in the cache after that, and before the cache dropped it, would start too
 * late for the grave to wait on it; now a walk either began before the remove
 * (the grave waits for it) or waits for the turn. Caller holds vfs_lock. */
static void names_out(name_turn_t *t, vfs_dentry_t *dir, const char *name)
{
	t->dir = dir;
	if (!dir) return;
	dir->asked++;
	for (vfs_dentry_t *d; (d = dentry_child_find(dir, name)); ) {
		dentry_unlink(d);
		d->next = t->out;
		t->out = d;
	}
}

/* Caller holds vfs_lock. */
static int dentry_tree_pinned(vfs_dentry_t *root)
{
	vfs_dentry_t *d = root;
	for (;;) {
		if (d->pins) return 1;
		if (d->child) { d = d->child; continue; }
		while (d != root && !d->next) d = d->parent;
		if (d == root) return 0;
		d = d->next;
	}
}

/* Is name in dir a mountpoint? In a directory that caches nothing, a name is kept
 * only for a mount (walk_kept): one on a file below a cgroup holds the cgroup's
 * directory too, which an rmdir would otherwise drop from under the mount. Caller
 * holds vfs_lock. */
static int name_pinned(vfs_dentry_t *dir, const char *name)
{
	vfs_dentry_t *c = dentry_child_find(dir, name);
	return c && (c->pins || (dir->inode && dir->inode->no_cache && dentry_tree_pinned(c)));
}

/* Take the turn on name in directory in and its dentries out of the cache, before the
 * filesystem is asked to take the name away. parent is the dentry a walk found
 * in by, NULL if that is no longer known. -EBUSY: a mount is on the name; -EINTR:
 * the task is being killed. */
static int names_detach(name_turn_t *t, vfs_inode_t *in, vfs_dentry_t *parent, const char *name)
{
	uint64_t f = spin_lock_irq(&vfs_lock);
	int r = name_turn_take(t, in, name, &f);
	vfs_dentry_t *dir = r || !parent ? NULL : names_real(parent);
	if (dir && name_pinned(dir, name)) {
		name_turn_end(t, 0);
		r = -EBUSY;
	}
	if (!r) names_out(t, dir, name);
	spin_unlock_irq(&vfs_lock, f);
	return r;
}

/* The filesystem answered. gone: the name's dentries go to the grave; else they
 * are back where they were. The turn ends. */
static void names_settle_locked(name_turn_t *t, int gone)
{
	vfs_dentry_t *dir = t->dir;
	for (vfs_dentry_t *d; (d = t->out); ) {
		t->out = d->next;
		d->next = NULL;
		/* a removed name's inode copy goes with it: it was kept for ever (an
		 * ext2 vnode and its in-core inode per unlink or rmdir, whose dead list
		 * every later inode allocation walked: 16000 mkdir+rmdir took 0.4 s,
		 * then 14 s, then 29 s on one mount) */
		if (!gone && !dir->retired && d->inode && !d->inode->deferred_unlink) dentry_put_in(dir, d);
		else dentry_let_go(d);
	}
	if (dir) {
		if (gone && *t->name) dentry_drop_name(dir, t->name);   /* one kept for a mount since (walk_kept) */
		dir->asked--;
	}
	name_turn_end(t, 1);
}

static void names_settle(name_turn_t *t, int gone)
{
	uint64_t f = spin_lock_irq(&vfs_lock);
	names_settle_locked(t, gone);
	spin_unlock_irq(&vfs_lock, f);
}

/* Cache a name just made (ended: name_ended's before the create); in is let go
 * unless the cache took it. */
static void dentry_adopt(vfs_dentry_t *parent, const char *name, vfs_inode_t *in, uint32_t ended)
{
	if (!in) return;
	dentry_cache_new(parent, name, in, ended);
	if (!in->cached) vfs_inode_free(in);
}

/* An empty directory nothing can be made in: the root a chroot into a generated
 * directory (procfs) gets. Such a directory has no dentry of its own to hold,
 * and its names belong to a task that may be gone; Linux leaves a dead, empty
 * directory there once the task exits, and Chromium's sandbox chroots into
 * /proc/self/fdinfo/ of a short-lived child for exactly that. One for all:
 * it never changes, is in no list and is never evicted. */
static int empty_create(vfs_inode_t *dir, const char *name, mode_t mode)
{
	(void)dir; (void)name; (void)mode;
	return -EACCES;
}
static int empty_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	(void)dir; (void)idx; (void)out;
	return -1;
}
static vfs_iops_t empty_root_iops = { .create = empty_create, .readdir = empty_readdir };
static vfs_inode_t empty_root_inode = {
	.ino = 1, .mode = S_IFDIR | 0555, .nlink = 2, .refcount = 1, .cached = 1,
	.iops = &empty_root_iops,
};
static vfs_dentry_t empty_root = { .name = "/", .inode = &empty_root_inode, .holds = 1 };   /* never let go */

vfs_dentry_t *vfs_empty_root(void)
{
	return &empty_root;
}

/* d becomes a task's root, or a session's: it is held like an open directory,
 * so an rmdir or a rename over it leaves it readable, retired, until the last
 * task standing in it lets go (Linux: fs->root is a counted path). 0: d is
 * retired already, and nothing is held. */
int vfs_root_get(vfs_dentry_t *d)
{
	if (!dentry_hold(d)) return 0;
	/* and its inode, as an open directory does: a filesystem frees a nameless
	 * one once it is out of every file (an rmdir racing this finds the count
	 * up by the time its grave runs, after this syscall) */
	if (d->inode) atomic_fetch_add32((volatile uint32_t *)&d->inode->open_refs, 1);
	return 1;
}

/* One more task shares a root already held (fork without CLONE_FS) */
void vfs_root_dup(vfs_dentry_t *d)
{
	if (!d) return;
	uint64_t f = spin_lock_irq(&grave_lock);
	d->holds++;
	spin_unlock_irq(&grave_lock, f);
	if (d->inode) atomic_fetch_add32((volatile uint32_t *)&d->inode->open_refs, 1);
}

void vfs_root_put(vfs_dentry_t *d)
{
	if (!d) return;
	vfs_inode_put(d->inode);
	dentry_unhold(d);
}

void vfs_dentry_pin(vfs_dentry_t *d)
{
	uint64_t f = spin_lock_irq(&vfs_lock);
	d->pins++;
	spin_unlock_irq(&vfs_lock, f);
}

void vfs_dentry_unpin(vfs_dentry_t *d)
{
	uint64_t f = spin_lock_irq(&vfs_lock);
	vfs_dentry_unpin_locked(d);
	spin_unlock_irq(&vfs_lock, f);
}

/* Free the dentries of a dead mount, depth first but without recursion: a tree
 * can be as deep as PATH_MAX allows. root is the mount's, so its ->parent lies
 * outside and is never followed. An inode still open stays with its files, one a
 * walk is at stays until that ends. */
void vfs_dentry_free_tree(vfs_dentry_t *root, int free_inodes)
{
	walk_begin();   /* what goes from here on is freed at this syscall's end, with no lock held */
	uint64_t f = spin_lock_irq(&vfs_lock);
	vfs_dentry_t *d = root;
	for (;;) {
		while (d->child) d = d->child;
		vfs_dentry_t *up = d == root ? NULL : d->parent;
		dentry_unlink(d);
		/* a fixed one stays, in other mounts too; one d keeps is its filesystem's to free */
		if (free_inodes && d->inode && !d->inode->static_inode && !d->keeps) {
			uint64_t g = spin_lock_irq(&grave_lock);
			inode_to_grave(d->inode);
			spin_unlock_irq(&grave_lock, g);
		}
		dentry_retire(d);
		dentry_count--;
		if (!up) break;
		d = up;
	}
	spin_unlock_irq(&vfs_lock, f);
	grave_advance();
}

typedef struct {
	uint32_t      refcount;
	vfs_dentry_t *root;
	void        (*release)(vfs_inode_t *root);
} simple_sb_t;

static void simple_get_sb(void *priv)
{
	atomic_fetch_add32(&((simple_sb_t *)priv)->refcount, 1);
}

static void simple_kill_sb(void *priv)
{
	simple_sb_t *sb = priv;
	if (atomic_sub_fetch32(&sb->refcount, 1) != 0) return;
	vfs_inode_t *in = sb->root->inode;
	vfs_dentry_free_tree(sb->root, !sb->release);
	if (sb->release) sb->release(in);
	kfree(sb);
}

int vfs_simple_sb(vfs_mount_t *mnt, void (*release)(vfs_inode_t *root))
{
	simple_sb_t *sb = kmalloc(sizeof(*sb));
	if (!sb) return -1;
	sb->refcount = 1;
	sb->root     = mnt->root;
	sb->release  = release;
	mnt->priv    = sb;
	mnt->get_sb  = simple_get_sb;
	mnt->kill_sb = simple_kill_sb;
	return 0;
}

/* ── path resolution ─────────────────────────────────────── */

/* The detached mounts (fsmount, open_tree), linked by next as a table's
 * are: a walk through one's fd starts at its root, which no table holds, and
 * still answers to its flags (a read-only one refuses writes) and its ID.
 * Under vfs_lock. */
static vfs_mount_t *detached_mounts;

static vfs_mount_t *detached_rooted_at(vfs_dentry_t *d)
{
	for (; d; d = d->parent)
		for (vfs_mount_t *m = detached_mounts; m; m = m->next)
			if (m->root == d) return m;
	return NULL;
}

/* The open file the walk that gave d ended on (walk_jump), else NULL: such a d
 * stands in no tree, and which mount it is on is the file's to say. */
static vfs_file_t *jumped_file(const vfs_dentry_t *d)
{
	process_t *p = task_current();
	return p && d == &p->resolved ? p->resolved_file : NULL;
}

/* The MS_* of the mount f was opened through, as they are now */
static unsigned long file_mnt_flags(const vfs_file_t *f)
{
	return f->mnt ? f->mnt->flags : f->mnt_flags;
}

/* The mount d is on. One tree can show in several places (a bind, a device
 * mounted twice), each an entry with flags of its own and all with the same
 * root: id is the mnt_id of the one a walk reached d through (walk_at). With 0,
 * or an entry that is gone, it is the nearest root above d, and of the entries
 * sharing that one the namespace's own way to it before a bind of it elsewhere,
 * then the newest. What a link to an open file led to is on that file's mount.
 * Caller holds vfs_lock. */
static vfs_mount_t *dentry_mount(vfs_dentry_t *d, uint32_t id)
{
	vfs_file_t *jf = jumped_file(d);
	if (jf) return jf->mnt;
	mnt_namespace_t *ns = current_mnt_ns();
	for (vfs_mount_t *m = id ? ns->mounts : NULL; m; m = m->next) {
		if (m->mnt_id != id) continue;
		for (vfs_dentry_t *c = d; c; c = c->parent)
			if (c == m->root) return m;
		break;
	}
	for (vfs_dentry_t *c = d; c; c = c->parent) {
		vfs_mount_t *hit = NULL;
		for (vfs_mount_t *m = ns->mounts; m; m = m->next) {
			if (m->root != c) continue;
			if (!m->pin_root || m->mnt_id == ns->root_view) return m;
			if (!hit) hit = m;
		}
		if (hit) return hit;
	}
	return detached_rooted_at(d);
}

/* The mnt_id of the mount the task's last walk came to d through; 0 when that
 * walk ended elsewhere */
static uint32_t walked_mnt(const vfs_dentry_t *d)
{
	process_t *p = task_current();
	return p && d && p->walk_end == d ? p->walk_mnt : 0;
}

/* Caller holds vfs_lock */
static unsigned long dentry_mnt_flags(vfs_dentry_t *d, uint32_t id)
{
	vfs_file_t *jf = jumped_file(d);
	if (jf) return file_mnt_flags(jf);
	vfs_mount_t *m = dentry_mount(d, id);
	return m ? m->flags : 0;
}

/* The vfs_path_mnt_flags checks ahead of each write run on an earlier walk than
 * the one the operation uses, and a task can swap a symlink in between. This asks
 * about the dentry actually reached, right after the walk that reached it. */
int vfs_dentry_readonly(vfs_dentry_t *d)
{
	uint32_t id = walked_mnt(d);
	uint64_t f = spin_lock_irq(&vfs_lock);
	unsigned long fl = dentry_mnt_flags(d, id);
	spin_unlock_irq(&vfs_lock, f);
	return !!(fl & MS_RDONLY);
}

/* The mnt_id of the mount the last walk came to d through, 0 for the part of the
 * tree no mount claims: what rename and link compare, as Linux does. Two binds of
 * one tree are two mounts (EXDEV). */
static uint32_t dentry_mnt_id(vfs_dentry_t *d)
{
	uint32_t id = walked_mnt(d);
	uint64_t f = spin_lock_irq(&vfs_lock);
	vfs_mount_t *m = dentry_mount(d, id);
	id = m ? m->mnt_id : 0;
	spin_unlock_irq(&vfs_lock, f);
	return id;
}

/* The block device under d's filesystem, held for the caller; NULL if none. An open
 * file keeps it after a lazy unmount, so the disk's name is not given to other
 * hardware while the old filesystem can still read. */
static void *dentry_bdev_get(vfs_dentry_t *d)
{
	vfs_file_t *jf = jumped_file(d);
	if (jf && jf->bdev) block_fs_get(jf->bdev);
	if (jf) return jf->bdev;
	mnt_namespace_t *ns = current_mnt_ns();
	void *bd = NULL;
	uint64_t f = spin_lock_irq(&vfs_lock);
	for (int found = 0; d && !found; d = d->parent)
		for (vfs_mount_t *m = ns->mounts; m; m = m->next)
			if (m->root == d) {
				found = 1;
				if (m->bdev) { bd = m->bdev; block_fs_get(bd); }
				break;
			}
	spin_unlock_irq(&vfs_lock, f);
	return bd;
}

/* st_dev of what d is on: each mount numbers its own, a bind and a namespace copy
 * keep their source's, so find -xdev, du -x and tools reading /proc/self/mountinfo
 * see mount points. A filesystem with several numbers of its own says which. */
static uint32_t sdev_next = 16;
static uint32_t mnt_id_next = 20;   /* mountinfo IDs, as Linux's mnt_id_ida hands them out */
uint32_t vfs_sdev_new(void) { return __atomic_add_fetch(&sdev_next, 1, __ATOMIC_SEQ_CST); }

/* Every mount there is, in any table, detached or kept by an open file, by the
 * filesystem it shows. When the last one of a filesystem goes, the filesystem
 * is unmounted, whatever paths and namespaces it was seen at. */
#define SB_MOUNTS_N 64
static vfs_mount_t *sb_mounts[SB_MOUNTS_N];
static spinlock_t   sb_mounts_lock = SPINLOCK_INIT;   /* innermost */
void (*vfs_sb_gone_hook)(uint32_t sdev);

/* m, new or copied from another, has its sdev for good */
void vfs_mount_sb_link(vfs_mount_t *m)
{
	vfs_mount_t **b = &sb_mounts[m->sdev % SB_MOUNTS_N];
	uint64_t f = spin_lock_irq(&sb_mounts_lock);
	m->sb_next  = *b;
	m->sb_pprev = b;
	if (*b) (*b)->sb_pprev = &m->sb_next;
	*b = m;
	spin_unlock_irq(&sb_mounts_lock, f);
}

static void mount_sb_unlink(vfs_mount_t *m)
{
	uint64_t f = spin_lock_irq(&sb_mounts_lock);
	*m->sb_pprev = m->sb_next;
	if (m->sb_next) m->sb_next->sb_pprev = m->sb_pprev;
	vfs_mount_t *o = sb_mounts[m->sdev % SB_MOUNTS_N];
	while (o && o->sdev != m->sdev) o = o->sb_next;
	spin_unlock_irq(&sb_mounts_lock, f);
	if (!o && vfs_sb_gone_hook) vfs_sb_gone_hook(m->sdev);
}

static uint32_t dentry_sdev_locked(vfs_dentry_t *d)
{
	vfs_file_t *jf = jumped_file(d);
	if (jf) return jf->sdev;
	if (d && !d->retired && d->inode && d->inode->sdev) return d->inode->sdev;
	mnt_namespace_t *ns = current_mnt_ns();
	for (; d; d = d->parent)
		for (vfs_mount_t *m = ns->mounts; m; m = m->next)
			if (m->root == d) return m->sdev;
	return 0;
}

static uint32_t dentry_sdev(vfs_dentry_t *d)
{
	uint64_t f = spin_lock_irq(&vfs_lock);
	uint32_t dev = dentry_sdev_locked(d);
	spin_unlock_irq(&vfs_lock, f);
	return dev;
}

/* Landlock: d and every directory above it, each as (st_dev, inode number),
 * up to the namespace's root, from a filesystem's root on at the mountpoint it
 * covers (the mountpoint counts too: a rule may be on it). A dentry's st_dev
 * is its mount's, known once the walk reaches that mount's root. */
#define LL_LINEAGE_MAX 64   /* deeper than this finds no rule above: refused, the safe side */
static int dentry_lineage(vfs_dentry_t *d, vfs_objid_t *out, int max)
{
	mnt_namespace_t *ns = current_mnt_ns();
	int n = 0, from = 0;
	uint64_t f = spin_lock_irq(&vfs_lock);
	for (vfs_dentry_t *c = d; c && n < max;) {
		const vfs_inode_t *in = c->retired ? NULL : c->inode;   /* a retired one's may be freed */
		out[n].ino = in ? in->ino : 0;
		out[n].sdev = in ? in->sdev : 0;
		n++;
		vfs_mount_t *m = NULL;
		for (vfs_mount_t *x = ns->mounts; x; x = x->next)
			if (x->root == c) { m = x; break; }
		if (m) {
			for (int i = from; i < n; i++) if (!out[i].sdev) out[i].sdev = m->sdev;
			from = n;
			if (!m->mountpoint || m->mountpoint == c) break;   /* the namespace's root */
			c = m->mountpoint;
			continue;
		}
		if (!c->parent || c->parent == c) break;
		c = c->parent;
	}
	spin_unlock_irq(&vfs_lock, f);
	return n;
}

/* 0, or -EACCES when the task's Landlock domain refuses want on d */
static int ll_check_jumped(process_t *p, uint64_t want);
static __attribute__((noinline)) int ll_check(vfs_dentry_t *d, uint64_t want)
{
	process_t *p = task_current();
	if (!p || !p->landlock || !d) return 0;
	if (jumped_file(d)) return ll_check_jumped(p, want);
	vfs_objid_t lin[LL_LINEAGE_MAX];
	int n = dentry_lineage(d, lin, LL_LINEAGE_MAX);
	return landlock_denied(p->landlock, lin, n, want) ? -EACCES : 0;
}

/* The Landlock rights an open asks for: EXECUTE for exec, READ_DIR for a
 * directory, READ_FILE and WRITE_FILE by the access mode, TRUNCATE for O_TRUNC
 * of a file that was there (a new one is not truncated) */
static uint64_t ll_open_rights(vfs_inode_t *in, int flags, int existed)
{
	int acc = flags & 3;
	if (flags & O_KEXEC) return LANDLOCK_ACCESS_FS_EXECUTE;
	if (S_ISDIR(in->mode)) return LANDLOCK_ACCESS_FS_READ_DIR;
	uint64_t r = 0;
	if (acc == 0 || acc == 2) r |= LANDLOCK_ACCESS_FS_READ_FILE;
	if (acc == 1 || acc == 2) r |= LANDLOCK_ACCESS_FS_WRITE_FILE;
	if ((flags & O_TRUNC) && existed && S_ISREG(in->mode)) r |= LANDLOCK_ACCESS_FS_TRUNCATE;
	return r;
}

/* Landlock on a dentry a caller outside vfs.c resolved (truncate) */
int vfs_ll_check_dentry(vfs_dentry_t *d, uint64_t want)
{
	return ll_check(d, want);
}

/* An open file and Landlock, where no walk came by (/proc/self/fd reopen,
 * ftruncate): the file's own path must still name that file, and the rights
 * are checked there; a file whose path no longer leads to it is refused under
 * a domain (the safe side: Linux checks the name the file still has). */
int vfs_ll_check_file(vfs_file_t *f, uint64_t want)
{
	process_t *p = task_current();
	if (!p || !p->landlock || !want) return 0;
	if (!f || !f->inode || f->path[0] != '/') return -EACCES;
	vfs_dentry_t *d = vfs_dentry_resolve(f->path);
	if (!d || d->inode != f->inode) {
		if (!d || !d->inode || d->inode->ino != f->inode->ino || dentry_sdev(d) != f->sdev) return -EACCES;
	}
	return ll_check(d, want);
}

/* ll_check where the walk ended on an open file by a link: that file's own path
 * is walked, and the result the caller holds put back after it */
static int ll_check_jumped(process_t *p, uint64_t want)
{
	vfs_dentry_t *keep = kmalloc(sizeof(*keep));
	if (!keep) return -ENOMEM;
	vfs_file_t *jf = p->resolved_file;
	memcpy(keep, &p->resolved, sizeof(*keep));
	int r = vfs_ll_check_file(jf, want);
	memcpy(&p->resolved, keep, sizeof(*keep));
	p->resolved_file = jf;
	kfree(keep);
	return r;
}

/* a file moved or linked from directory from into to: 0, or -EXDEV (Landlock REFER) */
static __attribute__((noinline)) int ll_refer(vfs_dentry_t *from, vfs_dentry_t *to)
{
	process_t *p = task_current();
	if (!p || !p->landlock || !from || !to || from == to) return 0;
	vfs_objid_t a[LL_LINEAGE_MAX / 2], b[LL_LINEAGE_MAX / 2];
	int na = dentry_lineage(from, a, LL_LINEAGE_MAX / 2), nb = dentry_lineage(to, b, LL_LINEAGE_MAX / 2);
	return landlock_refer_denied(p->landlock, a, na, b, nb);
}

/* the REMOVE_* right for a file of this type */
static uint64_t ll_remove_right(mode_t mode)
{
	return S_ISDIR(mode) ? LANDLOCK_ACCESS_FS_REMOVE_DIR : LANDLOCK_ACCESS_FS_REMOVE_FILE;
}

/* the MAKE_* right for a new file of this type */
static uint64_t ll_make_right(mode_t mode)
{
	switch (mode & 0xF000) {
	case S_IFDIR:  return LANDLOCK_ACCESS_FS_MAKE_DIR;
	case S_IFLNK:  return LANDLOCK_ACCESS_FS_MAKE_SYM;
	case S_IFIFO:  return LANDLOCK_ACCESS_FS_MAKE_FIFO;
	case S_IFSOCK: return LANDLOCK_ACCESS_FS_MAKE_SOCK;
	case S_IFCHR:  return LANDLOCK_ACCESS_FS_MAKE_CHAR;
	case S_IFBLK:  return LANDLOCK_ACCESS_FS_MAKE_BLOCK;
	default:       return LANDLOCK_ACCESS_FS_MAKE_REG;
	}
}

uint32_t vfs_path_sdev(const char *path)
{
	vfs_dentry_t *d = vfs_dentry_resolve(path);
	return d ? dentry_sdev(d) : 0;
}

/* mountinfo's ID of the mount whose tree holds what path names (statx's
 * STATX_MNT_ID); 0 when it is on none */
uint32_t vfs_path_mnt_id(const char *path)
{
	uint32_t id = 0;
	vfs_path_mount_root(path, &id);
	return id;
}

/* The view a walk ended in (vfs_mount_t.under_id): the innermost bind of a
 * tree into another place it came in through, else the namespace's root view
 * (pivot_view) while that mount is there, else none */
static uint32_t walk_view(const walk_mnts_t *ms)
{
	for (int i = ms ? ms->n - 1 : -1; i >= 0; i--)
		if (ms->mnt[i].ctx) return ms->mnt[i].id;
	mnt_namespace_t *ns = current_mnt_ns();
	uint32_t v = 0;
	uint64_t f = spin_lock_irq(&vfs_lock);
	for (vfs_mount_t *m = ns->root_view ? ns->mounts : NULL; m && !v; m = m->next)
		if (m->mnt_id == ns->root_view) v = m->mnt_id;
	spin_unlock_irq(&vfs_lock, f);
	return v;
}

/* The mount entry d was reached through (id: dentry_mount), counted as one more
 * open file through it (as Linux holds the vfsmount, not the filesystem): umount
 * of that entry is EBUSY until mount_unhold, while another entry showing the same
 * filesystem may go. */
static vfs_mount_t *dentry_mount_hold(vfs_dentry_t *d, uint32_t id)
{
	uint64_t f = spin_lock_irq(&vfs_lock);
	vfs_mount_t *hit = dentry_mount(d, id);
	if (hit) hit->files++;
	spin_unlock_irq(&vfs_lock, f);
	return hit;
}

static void mount_rehold(vfs_mount_t *m)
{
	if (!m) return;
	uint64_t f = spin_lock_irq(&vfs_lock);
	m->files++;
	spin_unlock_irq(&vfs_lock, f);
}

static void mount_release(vfs_mount_t *m);
static void mount_detached_drop(vfs_mount_t *m);

static void mount_unhold(vfs_mount_t *m)
{
	if (!m) return;
	uint64_t f = spin_lock_irq(&vfs_lock);
	int last = --m->files == 0 && m->gone;
	int lost = !last && m->files == 0 && m->detached;   /* never attached: it goes now */
	spin_unlock_irq(&vfs_lock, f);
	if (last) mount_release(m);
	if (lost) mount_detached_drop(m);
}

/* A file open for writing counts in its mount's writers (Linux mnt_want_write
 * held by an open file): sb_prepare_remount_readonly says EBUSY while any is. */
static void mount_writer_take(vfs_file_t *f)
{
	if (!f->mnt || (f->flags & O_PATH) || !(f->flags & 3) || !vfs_ro_applies(f->inode->mode)) return;
	atomic_fetch_add32((volatile uint32_t *)&f->mnt->writers, 1);
	f->mnt_writer = 1;
}

static void mount_writer_drop(vfs_file_t *f)
{
	if (!f->mnt_writer) return;
	atomic_sub_fetch32((volatile uint32_t *)&f->mnt->writers, 1);
	f->mnt_writer = 0;
}

static void file_free(vfs_file_t *f)
{
	if (f->at) { dentry_unhold(f->at->d ? f->at->d : f->at->start); kfree(f->at); }
	if (f->bdev) block_fs_put(f->bdev);
	mount_writer_drop(f);
	mount_unhold(f->mnt);
	kfree(f->lpath);
	kfree(f);
}

/* A walk that ends at a name the cache does not hold answers with the task's one
 * slot, which its next walk takes: what a caller needs after that it reads from
 * the slot before. Boot code resolves before the first task exists. */
static vfs_dentry_t boot_volatile;

static vfs_dentry_t *volatile_slot(void)
{
	process_t *p = task_current();
	return p ? &p->resolved : &boot_volatile;
}

/* Who frees a walk's volatile result. Callers used to: an open keeps it, a few
 * error paths freed it by hand, and every other caller (symlink, readlink,
 * unlink, stat of a /proc path, two walks in one call overwriting the slot)
 * dropped it, so each /proc/PID lookup that did not end in an open leaked its
 * inode (fuzz: ~5000 procfs inodes in 500 batches, found with ranix.kmtrack).
 * Now the walk notes each one here, and the syscall's end frees every one no
 * open took (open_refs) and nobody freed meanwhile (vfs_inode_free takes it
 * off the list), as the grave decides for a dropped dentry's inode. */
/* The lists and each inode's vol_task change only under grave_lock: an inode on
 * one task's list can be freed by another (a walk's inode is the filesystem's,
 * and an unlink elsewhere drops it), which takes it off as it claims it. */
static void volatile_pending(vfs_inode_t *in)
{
	process_t *p = task_current();
	if (!p || !in) return;
	uint64_t f = spin_lock_irq(&grave_lock);
	if (in->vol_task == NULL && p->nvol < (int)(sizeof p->vol_pending / sizeof p->vol_pending[0])) {
		p->vol_pending[p->nvol++] = in;
		in->vol_task = p;
	}
	/* already on a list (this task's, or another's that will free it), or the
	 * list full (a syscall of 32+ walks): the rest stay the caller's, as before */
	spin_unlock_irq(&grave_lock, f);
}

/* At syscall exit and task exit (not at vfs_walk_done's other calls: an open
 * that may block leaves the walk early while its syscall still uses what it
 * resolved). */
static void vfs_volatile_release(process_t *p);
void vfs_task_exit(process_t *p)
{
	/* the list first: while p still counts as walking, the grave frees none
	 * of what is on it */
	vfs_volatile_release(p);
	vfs_walk_done(p);
}

void vfs_kernel_walk(void)
{
	task_current()->walk_to_exit = 1;
}

void vfs_kernel_walked(void)
{
	task_current()->walk_to_exit = 0;
	vfs_task_exit(task_current());
}

static void vfs_volatile_release(process_t *p)
{
	/* only p adds to its list, so one that reads empty is */
	while (__atomic_load_n(&p->nvol, __ATOMIC_ACQUIRE)) {
		/* one still on the list has not been claimed by anyone; once off it,
		 * it is not looked at again unless this claimed it */
		uint64_t f = spin_lock_irq(&grave_lock);
		if (!p->nvol) { spin_unlock_irq(&grave_lock, f); break; }
		vfs_inode_t *in = p->vol_pending[p->nvol - 1];
		vol_remove_locked(p, in);
		int mine = inode_claim(in);
		spin_unlock_irq(&grave_lock, f);
		hook_pause(64);   /* test kernels: whatever is decided above holds however long this takes */
		if (p->resolved.inode == in) p->resolved.inode = NULL;
		if (mine) inode_free_claimed(in);
	}
	if (!p->nwalk_files) return;
	if (p->resolved_file) p->resolved.inode = NULL;
	p->resolved_file = NULL;
	while (p->nwalk_files) fput(p->walk_files[--p->nwalk_files]);
}

int vfs_dentry_is_volatile(const vfs_dentry_t *d)
{
	return d && d == volatile_slot();
}

/* With mflags set, gather the flags of the mount a path ends in. A path that stops
 * at a missing name is charged to the deepest directory reached, which is where it
 * would be created. A final symlink counts both ways: unlink acts on the link's
 * mount, open on the target's. */
/* With rp set (PATH_MAX bytes), also write the path the walk really took: every
 * symlink it followed replaced by its target, "." and ".." applied after that,
 * so a name reached through /proc/self/fd/N or any other link reads back as
 * where it is (Linux d_path). Empty when that path did not fit. */
static vfs_dentry_t *resolve_walk_rp(const char *path, unsigned long *mflags, char *rp);
static vfs_dentry_t *resolve_walk(const char *path, unsigned long *mflags)
{
	return resolve_walk_rp(path, mflags, NULL);
}

/* rp text helpers: rp holds "" for the root, else "/a/b"; *rl is its length, -1 once it overflowed */
static void rp_push(char *rp, int *rl, const char *name, int len)
{
	if (!rp || *rl < 0) return;
	if (*rl + 1 + len >= PATH_MAX) { *rl = -1; return; }
	rp[(*rl)++] = '/';
	memcpy(rp + *rl, name, (size_t)len);
	*rl += len; rp[*rl] = '\0';
}
static void rp_pop(char *rp, int *rl)
{
	if (!rp || *rl <= 0) return;
	while (*rl > 0 && rp[*rl - 1] != '/') (*rl)--;
	if (*rl > 0) (*rl)--;
	rp[*rl] = '\0';
}

/* One path walk. d is where it stands. A name its directory keeps out of the
 * dentry cache stands in volatile_dentry, and the walk owns its inode
 * (prev_volatile) until the next step. f holds the irq flags of vfs_lock while
 * the walk has it. */

typedef struct {
	vfs_dentry_t *d;
	vfs_dentry_t *proc_root;   /* the task's root: ".." stops here */
	vfs_dentry_t *root_top;    /* what is mounted on proc_root, if anything */
	int           d_is_volatile;
	vfs_inode_t  *prev_volatile;
	vfs_dentry_t  volatile_dentry;
	/* The uncached directories above the volatile slot, nearest last, kept
	 * so that ".." and a relative symlink met below them go back the way the
	 * walk came (Linux has a dentry for each); deeper chains forget the
	 * farthest and fall back to dotdot_lookup or the real parent. */
	vfs_inode_t  *vstack[WALK_VSTACK];
	int           nv;
	char         *rp;
	int           rl;
	uint64_t      f;
	/* The mounts the walk came in through, innermost last: ".." at the root of
	 * one of them goes back out at its mountpoint. A bind's root keeps its real
	 * parent, so a walk that reached the same directory by its own path leaves
	 * by that parent instead. Dentries, not mounts: an umount meanwhile cannot
	 * free them under the walk. */
	walk_mnt_t    mnt[WALK_MNT_MAX];
	int           nmnt;
	int           outside;     /* started above proc_root, at the held directory's top */
	vfs_dentry_t *start;       /* where rp starts: that top, or proc_root */
	int           last_link;   /* the last name was a link, and the walk follows it */
	int           link;        /* WALK_LINK_*, once it has failed there */
	vfs_file_t   *lfile;       /* the last name is a link to this open file (held): where the
	                            * walk of its text must end (walk_link_end) */
	int           lfile_err, lfile_denied;   /* the task's walk_err and walk_denied before that text */
	vfs_file_t   *jump;        /* ended on this open file itself, not by a name (walk_jump) */
	int           nomount;     /* ended on a copy of a file no mount has (a pipe, a socket) */
	int           keep;        /* a bind's walk: names in directories that cache nothing get
	                            * a dentry all the same, and the last one a pin (resolve_kept) */
	uint32_t      base[4];     /* mnt_ids of the mounts on the walk's root, which mnt[] does not keep */
	int           nbase;
	vfs_dentry_t *first;       /* start, what is mounted on it followed: where the walk begins */
	uint32_t      start_mnt;   /* the mount on start of which that is the root; 0: none is noted */
} walk_t;

/* The mnt_id of the mount w stands on: the one it entered last. 0: the one that
 * holds its start, which nothing noted (dentry_mount finds it). */
static uint32_t walk_at(const walk_t *w)
{
	return w->nmnt ? w->mnt[w->nmnt - 1].id : w->start_mnt;
}

/* Keep dir, the volatile directory the walk is leaving downwards */
static void walk_vpush(walk_t *w, vfs_inode_t *dir)
{
	if (w->nv == WALK_VSTACK) {
		vfs_inode_free(w->vstack[0]);
		memmove(&w->vstack[0], &w->vstack[1], sizeof(w->vstack[0]) * (WALK_VSTACK - 1));
		w->nv--;
	}
	w->vstack[w->nv++] = dir;
}

/* Put the nearest kept directory back in the volatile slot, letting go of
 * what stood there. 0: none kept. */
static int walk_vpop(walk_t *w)
{
	if (!w->nv) return 0;
	if (w->prev_volatile) vfs_inode_free(w->prev_volatile);
	vfs_inode_t *in = w->vstack[--w->nv];
	w->volatile_dentry.inode = in;
	w->volatile_dentry.child = NULL;
	w->volatile_dentry.next  = NULL;
	w->prev_volatile = in;
	w->d_is_volatile = 1;
	w->d = &w->volatile_dentry;
	return 1;
}

static void walk_vstack_free(walk_t *w)
{
	while (w->nv) vfs_inode_free(w->vstack[--w->nv]);
}

/* A mount made through a bind (under_id) is seen only by walks that came in
 * through that bind: dentries are shared between a tree and its binds, and
 * Linux keys a mount by (parent mount, dentry). systemd mounts a private tmpfs
 * on <bind of />/run/credentials and must still reach /run/credentials. */
static int walk_sees(const walk_t *w, const vfs_mount_t *m)
{
	if (!m->under_id) return 1;
	for (int i = 0; i < w->nmnt; i++)
		if (w->mnt[i].id == m->under_id) return 1;
	for (int i = 0; i < w->nbase; i++)
		if (w->base[i] == m->under_id) return 1;
	return 0;
}

/* The newest mount on d this walk sees. Caller holds vfs_lock. */
static vfs_mount_t *walk_mount_on(const walk_t *w, mnt_namespace_t *ns, vfs_dentry_t *d)
{
	for (vfs_mount_t *m = ns->mounts; m; m = m->next)
		if (m->mountpoint == d && walk_sees(w, m)) return m;
	return NULL;
}

/* A root chrooted into at a bind's root (systemd moves its copy of "/" onto "/"
 * and chroots into it) stands inside that bind: what was mounted through it is
 * seen from there. Caller holds vfs_lock. */
static void walk_root_binds(walk_t *w)
{
	mnt_namespace_t *ns = current_mnt_ns();
	if (ns->root_view) {   /* pivot_root made a bind of a tree "/" (pivot_view) */
		for (vfs_mount_t *m = ns->mounts; m; m = m->next)
			if (m->mnt_id == ns->root_view && m->root == w->proc_root &&
			    w->nbase < (int)(sizeof w->base / sizeof w->base[0]))
				{ w->base[w->nbase++] = m->mnt_id; break; }
	}
	if (w->proc_root == root_dentry) return;
	for (vfs_mount_t *m = ns->mounts; m; m = m->next)
		if (m->pin_root && m->mountpoint && m->root == w->proc_root &&
		    w->nbase < (int)(sizeof w->base / sizeof w->base[0]))
			w->base[w->nbase++] = m->mnt_id;
}

/* follow_mounts for the walk's start (its root, or the held top), noting the
 * mounts it passes in base. Caller holds vfs_lock. */
static vfs_dentry_t *walk_follow_base(walk_t *w, vfs_dentry_t *d)
{
	mnt_namespace_t *ns = current_mnt_ns();
	vfs_mount_t *m;
	for (int guard = 0; guard < 64 && (m = walk_mount_on(w, ns, d)); guard++) {
		if (w->nbase < (int)(sizeof w->base / sizeof w->base[0])) w->base[w->nbase++] = m->mnt_id;
		if (m->root == d) break;
		d = m->root;
	}
	return d;
}

/* Step from d into whatever is mounted on it, as follow_mounts does, and note
 * each mount entered. Deeper than the stack, the oldest entry goes: ".." then
 * goes by the mount table, only a bind so far down would be left the way of its
 * source. Caller holds vfs_lock. */
static vfs_dentry_t *walk_enter_mounts(walk_t *w, vfs_dentry_t *d)
{
	mnt_namespace_t *ns = current_mnt_ns();
	vfs_mount_t *m;
	for (int guard = 0; guard < 64 && (m = walk_mount_on(w, ns, d)); guard++) {
		if (w->nmnt == WALK_MNT_MAX) {
			memmove(&w->mnt[0], &w->mnt[1], sizeof(w->mnt[0]) * (WALK_MNT_MAX - 1));
			w->nmnt--;
		}
		w->mnt[w->nmnt].root = m->root;
		w->mnt[w->nmnt].mp   = d;
		w->mnt[w->nmnt].id   = m->mnt_id;
		w->mnt[w->nmnt].ctx  = m->pin_root && m->root != d;
		w->nmnt++;
		/* a use of the mount clears its MNT_EXPIRE mark, as Linux mntput;
		 * umount's own lookup does not (mntput_no_expire) */
		if (m->expire_mark && !task_current()->walk_keep_expire) m->expire_mark = 0;
		if (m->root == d) break;   /* bound onto itself: entered once */
		d = m->root;
	}
	return d;
}

/* Whether the task's root r is on the mount numbered id, which shows it. A bind of
 * r made somewhere below r shows it as well, but from there the tree goes on up, to
 * where it was bound: inside r, so that is no way out of a chroot. A filesystem's
 * root names no parent: the way up from it is the mount it is on. Caller holds
 * vfs_lock. */
static int root_is_on(mnt_namespace_t *ns, uint32_t id, const vfs_dentry_t *r)
{
	if (id == ns->root_view) return 1;
	for (vfs_mount_t *m = ns->mounts; m; m = m->next) {
		if (m->mnt_id != id) continue;
		vfs_dentry_t *d = m->mountpoint;
		if (d == r) return 1;
		for (int hop = 0; d && d != r;) {
			vfs_mount_t *on = d->parent || hop++ == WALK_MNT_MAX ? NULL : dentry_mount(d, 0);
			d = on ? on->mountpoint : d->parent;
		}
		return !d;
	}
	return 1;
}

/* Is d, entered through the n mounts mnt, the task's root, above which there is
 * nothing? root: that root, top: what is mounted over it. Caller holds vfs_lock. */
static int at_task_root(const vfs_dentry_t *d, const vfs_dentry_t *root, const vfs_dentry_t *top,
                        const walk_mnt_t *mnt, int n)
{
	if (d != root) return d == top;
	return !n || mnt[n - 1].root != d || root_is_on(current_mnt_ns(), mnt[n - 1].id, root);
}

/* Step w to "..". Caller holds vfs_lock; this may drop and retake it. */
static void walk_dotdot(walk_t *w)
{
	if (w->d_is_volatile && walk_vpop(w)) {
		rp_pop(w->rp, &w->rl);
		return;
	}
	if (w->d_is_volatile && w->d->inode && w->d->inode->dotdot_lookup) {
		/* below a no_cache directory the real parent can be many hops up */
		vfs_inode_t *dir = w->d->inode;
		spin_unlock_irq(&vfs_lock, w->f);
		vfs_inode_t *up = dir->iops->lookup(dir, "..");
		w->f = spin_lock_irq(&vfs_lock);
		if (up) {
			if (w->prev_volatile) vfs_inode_free(w->prev_volatile);
			w->prev_volatile = up;
			w->volatile_dentry.inode = up;
			rp_pop(w->rp, &w->rl);
			return;
		}
	}
	if (w->d_is_volatile) {
		/* step back to real parent */
		w->d = w->volatile_dentry.parent;
		w->d_is_volatile = 0;
		if (w->prev_volatile) { vfs_inode_free(w->prev_volatile); w->prev_volatile = NULL; }
		rp_pop(w->rp, &w->rl);
	} else if (!at_task_root(w->d, w->proc_root, w->root_top, w->mnt, w->nmnt)) {
		/* out of each mount whose root this is, the way the walk came in */
		vfs_dentry_t *up = w->d;
		int n = w->nmnt;
		while (n && up == w->mnt[n - 1].root) up = w->mnt[--n].mp;
		/* a filesystem's root the walk did not note entering: by the table */
		vfs_mount_t *m;
		for (int hop = 0; !up->parent && hop < WALK_MNT_MAX && (m = mount_rooted_at(up)); hop++) up = m->mountpoint;
		/* a directory that was removed is no place to go: it is memory only */
		if (up->parent && !up->parent->retired) {
			w->d = up->parent;
			w->nmnt = n;
			rp_pop(w->rp, &w->rl);
		}
	}
}

/* A dentry kept for the same object: as the filesystem's fresh answer in says,
 * the same kind of file with the same inode number (a cgroup's ID, a pid). */
static int kept_same(const vfs_dentry_t *k, const vfs_inode_t *in)
{
	return k->inode && !k->retired && ((k->inode->mode ^ in->mode) & 0xF000) == 0 &&
	       k->inode->ino == in->ino;
}

/* A directory that caches nothing (cgroupfs, /proc, a sysfs list) asks its
 * filesystem at every walk, and the answer stands in the volatile slot. A
 * mount cannot sit there: the next walk has another slot. So a name that a
 * mount sits on, or a mount's root, or a name above one, keeps a dentry in that
 * directory all the same (Linux keeps a dentry for every name; kernfs's stay
 * while a mount holds them): a walk that finds the same object again takes the
 * kept dentry, and the mount is found (systemd binds a unit's memory.pressure
 * over itself, MemoryPressureWatch). A bind's walk (keep) makes them; the
 * filesystem still answers first, so a name that went is gone at once. NULL:
 * none for in, and a keeping walk may cache in afresh (a stale dentry there,
 * which nothing holds, made way). Caller holds vfs_lock. */
static vfs_dentry_t *walk_kept(walk_t *w, vfs_dentry_t *d, const char *name, vfs_inode_t *in)
{
	vfs_dentry_t *k = dentry_child_find(d, name);
	if (!k) {
		/* cached for the bind: the cache may drop it once no mount holds it */
		if (w->keep && !in->static_inode && !in->cached) in->lookup_copy = 1;
		return NULL;
	}
	int held = dentry_tree_pinned(k);
	if (kept_same(k, in) && (held || w->keep)) { lru_touch(k); return k; }
	if (w->keep && !held) {
		dentry_drop_name(d, name);
		if (!in->static_inode && !in->cached) in->lookup_copy = 1;
	}
	return NULL;
}

/* The child called name of the directory w stands in: from the dentry cache, or
 * looked up and cached, or, where the directory allows no caching, in the
 * volatile slot. Caller holds vfs_lock. NULL: no such name, and the lock is
 * dropped. */
static vfs_dentry_t *walk_lookup(walk_t *w, const char *name)
{
	vfs_dentry_t *d = w->d;
	vfs_dentry_t *child = NULL;

	/* look in dentry children first (skip if parent marks children volatile) */
	if (!w->d_is_volatile && (!d->inode || !d->inode->no_cache))
		child = dentry_child_live(d, name);
	if (child) {
		lru_touch(child);
		/* Found in dentry cache; free any prior volatile inode */
		if (w->prev_volatile) { vfs_inode_free(w->prev_volatile); w->prev_volatile = NULL; }
		w->d_is_volatile = 0;
		return child;
	}

	if (!d->inode || !d->inode->iops || !d->inode->iops->lookup) {
		spin_unlock_irq(&vfs_lock, w->f);
		if (w->prev_volatile) { vfs_inode_free(w->prev_volatile); w->prev_volatile = NULL; }
		return NULL;
	}
	vfs_inode_t *dir_inode = d->inode, *in;
	int parent_was_volatile = w->d_is_volatile;
	int cacheable = !parent_was_volatile && !dir_inode->no_cache;
	if (cacheable) {
		child = name_ask(d, name, &w->f, &in);
		if (w->prev_volatile) { vfs_inode_free(w->prev_volatile); w->prev_volatile = NULL; }
		if (child) return child;
		cacheable = 0;
	} else {
		spin_unlock_irq(&vfs_lock, w->f);
		/* dir_inode may equal prev_volatile — do NOT free until after lookup */
		in = dir_inode->iops->lookup(dir_inode, name);
		/* The parent's volatile inode: kept for "..", else let go (lookup is done with it) */
		if (w->prev_volatile) {
			if (parent_was_volatile && w->prev_volatile == dir_inode) walk_vpush(w, dir_inode);
			else vfs_inode_free(w->prev_volatile);
			w->prev_volatile = NULL;
		}
		w->f = spin_lock_irq(&vfs_lock);
	}
	if (!in) {
		spin_unlock_irq(&vfs_lock, w->f);
		return NULL;
	}
	/* A fixed name in a directory that caches nothing else (/proc/sys under
	 * /proc): asked for every walk, as the directory wants, but kept as one
	 * dentry, so a bind mount on it (systemd's ProtectKernelTunables=,
	 * ProtectHostname=) is found again. */
	if (dir_inode->no_cache && !parent_was_volatile && in->dcache_ok) cacheable = 1;
	if (!cacheable && !parent_was_volatile && dir_inode->no_cache) {
		vfs_dentry_t *k = walk_kept(w, d, name, in);
		if (k) {
			vfs_inode_free(in);
			w->d_is_volatile = 0;
			return k;
		}
		cacheable = w->keep && !dentry_child_find(d, name);   /* not over one a mount holds */
	}
	/* Cache only if parent is real (in dentry tree) and caching is allowed */
	/* Cached even past the limit: _dentry_create makes room by eviction, and
	 * the volatile slot (where chroot, bind and a chain of first-time names
	 * do not work) stays for directories that ask for it. */
	if (cacheable) {
		/* Re-check: another task may have added this dentry while unlocked */
		child = dentry_child_find(d, name);
		if (!child) {
			child = _dentry_create(d, name, in);
			if (!child) {
				vfs_inode_free(in);
				spin_unlock_irq(&vfs_lock, w->f);
				return NULL;
			}
		} else {
			vfs_inode_free(in);
		}
		w->d_is_volatile = 0;
		return child;
	}
	/* volatile: reuse the walk's one volatile dentry */
	/* in->cached: keep as-is; dynamic inodes are 0 via memset; static must stay 1 */
	w->volatile_dentry.inode   = in;
	/* a chain of volatile hops reuses this dentry: keep the real parent */
	w->volatile_dentry.parent  = d == &w->volatile_dentry ? w->volatile_dentry.parent : d;
	w->volatile_dentry.child   = NULL;
	w->volatile_dentry.next    = NULL;
	w->volatile_dentry.name[0] = '\0';
	w->prev_volatile = in;
	w->d_is_volatile = 1;
	return &w->volatile_dentry;
}

/* What an fd link of procfs names, as a copy of the open file's attributes for
 * stat. Strictly read-only: open (open_path) and link (vfs_link) refuse
 * it, and every attribute change through it is EPERM. */
static int snapshot_setattr(vfs_inode_t *in, const vfs_iattr_t *a)
{
	(void)in; (void)a;
	return -1;
}
/* the copy answers stat with all the file said, its storage too (st_blocks),
 * not only what fits in the inode's fields */
static int snapshot_stat(vfs_inode_t *in, vfs_stat_t *out)
{
	memcpy(out, in->priv, sizeof(*out));
	return 0;
}
static vfs_iops_t snapshot_iops = { .setattr = snapshot_setattr, .stat = snapshot_stat };

static vfs_inode_t *inode_snapshot(vfs_inode_t *src)
{
	vfs_stat_t st;
	if (vfs_inode_getattr(src, &st)) return NULL;
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	vfs_stat_t *keep = kmalloc(sizeof(*keep));
	if (!keep) { kfree(in); return NULL; }
	memcpy(keep, &st, sizeof(*keep));
	in->priv = keep;   /* freed with the inode (vfs_inode_free) */
	in->ino = st.ino; in->mode = st.mode; in->nlink = st.nlink;
	in->uid = st.uid; in->gid = st.gid; in->size = st.size; in->rdev = st.rdev;
	in->atime = src->atime; in->mtime = src->mtime; in->ctime = src->ctime;
	in->refcount = 1;
	in->iops = &snapshot_iops;
	return in;
}

/* ── links to an open file ───────────────────────────────────
 * /proc/PID/fd/N and /proc/PID/exe lead to the open file itself, not to a name
 * of it: the file may have been removed, renamed or replaced since, been opened
 * under another root or through a mount in no table (open_tree), or never had a
 * name (a memfd). An open directory has a place of its own (vfs_dirpos), and the
 * walk goes on from there. For any other file the walk goes by its path first,
 * which gives the real dentry as long as that is where the file is, and else
 * ends on the file's inode in the volatile slot: p->resolved_file then says
 * whose it is, and what a dentry's mount would answer comes from that file. */

/* f (a reference given) stays until this syscall ends. 0: too many, let go. */
static int walk_hold_file(process_t *p, vfs_file_t *f)
{
	int max = (int)(sizeof p->walk_files / sizeof p->walk_files[0]), i = 0;
	while (i < p->nwalk_files && p->walk_files[i] != f) i++;
	if (i < p->nwalk_files || i == max) {
		fput(f);
		return i < max;
	}
	p->walk_files[p->nwalk_files++] = f;
	return 1;
}

/* End the walk on f itself (a reference given). Not under vfs_lock. */
static void walk_jump(walk_t *w, vfs_file_t *f)
{
	process_t *p = task_current();
	w->d = NULL;
	if (!p) { fput(f); return; }
	if (!walk_hold_file(p, f)) { walk_fail(ENOMEM); return; }
	w->volatile_dentry.inode  = f->inode;
	w->volatile_dentry.parent = NULL;
	w->volatile_dentry.child  = NULL;
	w->volatile_dentry.next   = NULL;
	w->d = &w->volatile_dentry;
	w->jump = f;
	w->nmnt = 0;
	w->rl = -1;
	if (w->rp && f->path[0] == '/') {
		w->rl = (int)strlen(f->path);
		memcpy(w->rp, f->path, (size_t)w->rl + 1);
	}
}

/* Is what the walk stands on the file f? By number where the filesystem makes
 * an inode for every lookup. Caller holds vfs_lock. */
static int walk_at_file(const walk_t *w, const vfs_file_t *f)
{
	const vfs_inode_t *a = w->d->inode, *b = f->inode;
	if (a == b) return 1;
	return a && b && a->ino == b->ino && !((a->mode ^ b->mode) & 0xF000) &&
	       dentry_sdev_locked(w->d) == f->sdev;
}

/* The text of the link to w->lfile is walked, to w->d or nowhere (NULL): if not
 * to that file, the walk ends on it all the same, and what the text met on the
 * way is no error of this path. Not under vfs_lock. */
static void walk_link_end(walk_t *w)
{
	vfs_file_t *f = w->lfile;
	w->lfile = NULL;
	if (w->d) { fput(f); return; }
	w->link = 0;   /* the text named nothing, the link does */
	if (w->prev_volatile) vfs_inode_free(w->prev_volatile);
	w->prev_volatile = NULL;
	process_t *p = task_current();
	if (p) { p->walk_err = w->lfile_err; p->walk_denied = w->lfile_denied; }
	walk_jump(w, f);
}

/* The walk stands on the open directory f (a reference given) from here on, and
 * inside those mounts f was reached through that are still there. The caller
 * holds no lock; this takes vfs_lock. */
static void walk_into_dir(walk_t *w, vfs_file_t *f)
{
	struct vfs_dirpos *at = f->at;
	vfs_dentry_t *top = NULL, *d = at->d;
	int named = w->rp && vfs_file_dirpath(f, w->rp, &top) == 0;
	w->start_mnt = f->mnt ? f->mnt->mnt_id : 0;
	w->nmnt = at->nmnt;
	memcpy(w->mnt, at->mnt, sizeof(w->mnt[0]) * (size_t)at->nmnt);
	fput(f);   /* d stays: this walk began before any close could let go of it */
	if (w->prev_volatile) vfs_inode_free(w->prev_volatile);
	w->prev_volatile = NULL;
	walk_vstack_free(w);
	w->rl = named ? (int)strlen(w->rp) : -1;
	if (w->rl == 1) w->rl = 0;   /* "/" itself */
	w->start = top ? top : w->proc_root;
	w->d = d;
	w->d_is_volatile = 0;
	w->f = spin_lock_irq(&vfs_lock);
	int n = 0;
	for (int i = 0; i < w->nmnt; i++)
		for (vfs_mount_t *m = current_mnt_ns()->mounts; m; m = m->next)
			if (m->mnt_id == w->mnt[i].id && m->root == w->mnt[i].root && m->mountpoint == w->mnt[i].mp) {
				w->mnt[n++] = w->mnt[i];
				break;
			}
	w->nmnt = n;
}

/* child is a link to an open file (iops->link_file), met at the name ending at
 * end. 1: the walk stands on that file. 0: the link's text is to be walked (w->lfile
 * set: and must lead there). -1: the walk fails. Caller holds vfs_lock; this drops
 * it, and takes it again but for -1. */
static int walk_fdlink(walk_t *w, vfs_dentry_t *child, const char *end)
{
	const char *rest = end;
	while (*rest == '/') rest++;
	vfs_inode_t *lin = child->inode, *in = NULL;
	spin_unlock_irq(&vfs_lock, w->f);
	vfs_file_t *f = lin->iops->link_file(lin);
	int last = !*rest && f && f->inode && !w->lfile;
	/* a name below a file: whatever its own name leads to by now, it is no directory */
	if (f && f->inode && *rest && !S_ISDIR(f->inode->mode)) {
		fput(f);
		if (w->prev_volatile) vfs_inode_free(w->prev_volatile);
		w->prev_volatile = NULL;
		walk_fail(ENOTDIR);
		return -1;
	}
	if (f && f->at && f->at->d && !w->lfile) {
		walk_into_dir(w, f);
		return 1;
	}
	if (last && (f->path[0] || S_ISREG(f->inode->mode) || vfs_is_anon_pipe(f->inode))) {
		int named = f->path[0] == '/' && f->opened_root == w->proc_root && !f->inode->linkable;
		if (named) {   /* by its text, and see where that leads */
			process_t *p = task_current();
			w->lfile = f;
			w->lfile_err = p ? p->walk_err : 0;
			w->lfile_denied = p ? p->walk_denied : 0;
			w->f = spin_lock_irq(&vfs_lock);
			return 0;
		}
		if (w->prev_volatile) vfs_inode_free(w->prev_volatile);
		w->prev_volatile = NULL;
		walk_jump(w, f);
		if (!w->d) return -1;
		w->f = spin_lock_irq(&vfs_lock);
		return 1;
	}
	/* a socket, an eventfd: open refuses it (ENXIO), but stat shows what it is */
	if (last && !(in = inode_snapshot(f->inode))) {
		fput(f);
		return -1;
	}
	if (f) fput(f);
	w->f = spin_lock_irq(&vfs_lock);
	if (!in) return 0;
	/* the copy takes the link's place: in the volatile slot, under the link's directory */
	if (child != &w->volatile_dentry) w->volatile_dentry.parent = w->d;
	if (w->prev_volatile) vfs_inode_free(w->prev_volatile);
	w->volatile_dentry.inode = in;
	w->volatile_dentry.child = NULL;
	w->volatile_dentry.next  = NULL;
	w->prev_volatile = in;
	w->d_is_volatile = 1;
	w->d = &w->volatile_dentry;
	w->nomount = 1;
	return 1;
}

/* child is a symlink met at the name ending at end, in work. Put its target in
 * place of the names walked so far and point *pp at where the walk goes on.
 * Caller holds vfs_lock. -1: the walk fails, and the lock is dropped. */
static int walk_symlink(walk_t *w, vfs_dentry_t *child, char *work, const char *end,
                        const char **pp, unsigned long *mflags, int *depth)
{
	const char *rest = end;   /* nothing but slashes after it: the last name */
	while (*rest == '/') rest++;
	if (!*rest) w->last_link = 1;
	if (++*depth > 40) {                    /* Linux's MAXSYMLINKS */
		spin_unlock_irq(&vfs_lock, w->f);
		walk_fail(ELOOP);
		return -1;
	}
	if (dentry_mnt_flags(w->d, walk_at(w)) & MS_NOSYMFOLLOW) {   /* a link on a nosymfollow mount (LTP mount07) */
		spin_unlock_irq(&vfs_lock, w->f);
		walk_fail(ELOOP);
		return -1;
	}
	if (!child->inode->iops || !child->inode->iops->readlink) {
		spin_unlock_irq(&vfs_lock, w->f);
		return -1;
	}
	/* The mount a path is on is the one its walk ends on: the link's own
	 * mount counts only for nosymfollow (above), as on Linux. Its flags were
	 * added here when it was the last name, so a link on a noexec /proc
	 * (/proc/self/fd/N, how systemd runs systemd-executor) made its target
	 * noexec. */
	(void)mflags;
	char target[256];
	/* readlink may read the disk and sleep on its lock: not under vfs_lock.
	 * The inode stays (this walk holds its generation), as for lookup. */
	vfs_inode_t *lin = child->inode;
	spin_unlock_irq(&vfs_lock, w->f);
	int lrc = lin->iops->readlink(lin, target, sizeof(target));
	w->f = spin_lock_irq(&vfs_lock);
	if (lrc != 0) {
		spin_unlock_irq(&vfs_lock, w->f);
		if (lrc == -EACCES) walk_fail(EACCES);   /* a link one may not follow (procfs) */
		return -1;
	}
	/* splice: work = target + remaining(end) */
	int tlen = strlen(target);
	int rlen = strlen(end);
	if (tlen + rlen + 2 >= PATH_MAX) {
		spin_unlock_irq(&vfs_lock, w->f);
		return -1;
	}
	/* end points into work: move the rest before the target lands */
	if (rlen > 0) {
		int gap = end[0] != '/';
		memmove(work + tlen + gap, end, rlen + 1);
		if (gap) work[tlen] = '/';
	} else {
		work[tlen] = '\0';
	}
	memcpy(work, target, tlen);
	if (target[0] == '/') {
		if (w->rp) { w->rl = 0; w->rp[0] = '\0'; }   /* an absolute target starts over at the root */
		w->d = w->proc_root;
		w->nmnt = 0;
		if (w->outside) w->outside = 2;
		w->start = w->proc_root;
		*pp = work + 1;
		w->d_is_volatile = 0;
		/* Absolute symlink restart — free any volatile context */
		if (w->prev_volatile) { vfs_inode_free(w->prev_volatile); w->prev_volatile = NULL; }
		walk_vstack_free(w);
	} else {
		*pp = work;
		/* The walk goes on in the link's directory. A link that was not
		 * cached stood in the volatile slot: its directory is real, or, when
		 * that was volatile too, the one kept last. */
		if (w->d != &w->volatile_dentry) {
			w->d_is_volatile = 0;
			if (w->prev_volatile) { vfs_inode_free(w->prev_volatile); w->prev_volatile = NULL; }
		} else if (!walk_vpop(w)) {
			w->d = w->volatile_dentry.parent;
			w->d_is_volatile = 0;
			if (w->prev_volatile) { vfs_inode_free(w->prev_volatile); w->prev_volatile = NULL; }
		}
	}
	return 0;
}

/* Set w up to walk path from the task's root. *workp gets the walk's own copy of
 * path, which symlinks rewrite. 0: vfs_lock is held (w->f). -1: no walk, and the
 * lock is not held. */
static int walk_init(walk_t *w, const char *path, char *rp, char **workp)
{
	w->rp = rp;
	w->rl = 0;
	w->last_link = w->link = 0;
	w->lfile = w->jump = NULL;
	w->nomount = 0;
	if (rp) rp[0] = '\0';
	walk_begin();
	w->f = spin_lock_irq(&vfs_lock);
	if (!path || path[0] != '/' || !root_dentry) {
		spin_unlock_irq(&vfs_lock, w->f);
		return -1;
	}

	/* mutable work buffer so symlink splicing can rewrite the path. Heap-backed
	 * (PATH_MAX): a stack array this large would blow the kernel stack once
	 * overlayfs lookup re-enters this resolver. */
	char *work = pathbuf_get();   /* the cache: a heap block per walk was a tenth of stat() */
	if (!work) { spin_unlock_irq(&vfs_lock, w->f); return -1; }
	int wi = 0;
	while (wi < PATH_MAX - 1 && path[wi]) { work[wi] = path[wi]; wi++; }
	if (path[wi]) { pathbuf_release(work); spin_unlock_irq(&vfs_lock, w->f); return -1; }
	work[wi] = '\0';

	/* chroot: an absolute path is relative to the process's own root, not the
	 * global one. NULL ->root means it sees "/" as the global root. */
	process_t *_cur = task_current();
	vfs_dentry_t *_root = fs_root_of((struct process *)_cur);
	w->proc_root = _root ? _root : root_dentry;

	/* a process root that is a mountpoint is left through the mount's root, not
	 * through proc_root: ".." stops at either (walk_dotdot) */
	w->nbase = 0;
	w->nmnt = 0;
	walk_root_binds(w);
	int nbind = w->nbase;
	w->root_top = walk_follow_base(w, w->proc_root);
	vfs_dentry_t *top = walk_top_for(_cur, path);
	w->outside = top != NULL;
	w->d = w->first = top ? walk_follow_base(w, top) : w->root_top;
	w->start = top ? top : w->proc_root;
	w->start_mnt = w->nbase > nbind ? w->base[w->nbase - 1] : nbind && !top ? w->base[0] : 0;
	w->d_is_volatile = 0;
	w->prev_volatile = NULL;
	w->nv = 0;
	w->nmnt = 0;
	*workp = work;
	return 0;
}

/* name, which ends at end, is not there. Behind a link that was the path's last
 * name, open(O_CREAT) makes it: rp becomes its path. The lock is dropped. */
static void walk_missing(walk_t *w, const char *name, int len, const char *end)
{
	w->d = NULL;
	if (!w->last_link) return;
	const char *rest = end;
	while (*rest == '/') rest++;
	w->link = *rest ? WALK_LINK_LOST : *end ? WALK_LINK_SLASH : WALK_LINK_NAME;
	if (w->link == WALK_LINK_NAME) rp_push(w->rp, &w->rl, name, len);
}

/* The end of a walk: the mount flags and the path it took, for those who asked,
 * and the volatile dentry moved out of w, which dies with the caller's frame. */
static vfs_dentry_t *walk_finish(walk_t *w, vfs_dentry_t *reached, unsigned long *mflags, char *rp)
{
	process_t *p = task_current();
	if (mflags) {
		uint64_t f = spin_lock_irq(&vfs_lock);
		if (w->jump) *mflags |= file_mnt_flags(w->jump);
		else if (!w->d || !w->nomount) *mflags |= dentry_mnt_flags(w->d ? w->d : reached, walk_at(w));
		spin_unlock_irq(&vfs_lock, f);
	}
	if (rp) {
		if ((!w->d && w->link != WALK_LINK_NAME) || w->rl < 0) rp[0] = '\0';
		else if (w->rl == 0) { rp[0] = '/'; rp[1] = '\0'; }
	}
	/* volatile_dentry dies with this frame; callers keep reading d->inode */
	if (w->d == &w->volatile_dentry) {
		if (!w->jump) volatile_pending(w->volatile_dentry.inode);   /* else its file's */
		if (p) p->resolved_file = w->jump;
		vfs_dentry_t *slot = volatile_slot();
		slot->inode  = w->volatile_dentry.inode;
		slot->parent = w->volatile_dentry.parent;
		slot->child  = NULL;
		slot->next   = NULL;
		w->d = slot;
	}
	if (p) {
		p->walk_end = w->d;
		p->walk_mnt = walk_at(w);
	}
	return w->d;
}

static vfs_dentry_t *resolve_walk_ms(const char *path, unsigned long *mflags, char *rp,
                                     walk_mnts_t *ms, int how);
static vfs_dentry_t *resolve_walk_rp(const char *path, unsigned long *mflags, char *rp)
{
	return resolve_walk_ms(path, mflags, rp, NULL, 0);
}

/* The path with every link resolved (PATH_MAX bytes in out), as the walk took
 * it: 0, or -1 when there is none to give (nothing there, a generated dir). */
int vfs_real_path(const char *path, char *out)
{
	out[0] = '\0';
	vfs_dentry_t *d = resolve_walk_rp(path, NULL, out);
	return d && out[0] == '/' ? 0 : -1;
}

/* With ms set, also the mounts the walk ended inside (for vfs_dirpos). how: the
 * WALK_ flags. */
static vfs_dentry_t *resolve_walk_ms(const char *path, unsigned long *mflags, char *rp,
                                     walk_mnts_t *ms, int how)
{
	walk_t w;
	char *work;
	if (ms) { ms->n = ms->home = ms->link = 0; ms->start = NULL; ms->at = 0; }
	if (walk_init(&w, path, rp, &work)) return NULL;
	w.keep = how & WALK_KEEP;
	const char   *p = work + 1;   /* skip leading '/' */
	int symlink_depth = 0;
	vfs_dentry_t *reached = w.d;

	while (*p) {
		reached = w.d;
		/* skip consecutive slashes */
		while (*p == '/') p++;
		if (!*p) break;

		/* extract next component (null-terminated in tmp) */
		char tmp[256];
		int i = 0;
		while (i < 255 && p[i] && p[i] != '/') { tmp[i] = p[i]; i++; }
		tmp[i] = '\0';
		const char *end = p + i;
		if (*end && *end != '/') {              /* a name over NAME_MAX */
			spin_unlock_irq(&vfs_lock, w.f);
			walk_fail(ENAMETOOLONG);
			w.d = NULL; goto out;
		}

		size_t len = (size_t)i;
		if (len == 0) break;

		/* A path component can only be resolved against a directory, "." and ".."
		 * too ("file/." was the file). Descending into a non-directory (e.g.
		 * "/file/x") is ENOTDIR — and crucially, a filesystem's lookup op may
		 * reinterpret the inode's private data by type (ramfs reads it as a dir
		 * entry list), so calling it on a regular file walks file bytes as a
		 * pointer chain and faults. Reject here. */
		int notdir = w.d->inode && !S_ISDIR(w.d->inode->mode);
		if (notdir || (!walk_anchored(work, end, w.outside) && !vfs_may_search(w.d->inode))) {
			spin_unlock_irq(&vfs_lock, w.f);
			if (notdir) walk_fail(ENOTDIR);
			w.d = NULL; goto out;
		}

		/* handle . and .. */
		if (len == 1 && tmp[0] == '.') { p = end; continue; }
		if (len == 2 && tmp[0] == '.' && tmp[1] == '.') {
			walk_dotdot(&w);
			p = end; continue;
		}

		vfs_dentry_t *child = walk_lookup(&w, tmp);
		if (!child) { walk_missing(&w, tmp, (int)len, end); goto out; }

		/* follow symlinks — except magic links that are also openable
		 * objects (nsfs-style, e.g. /proc/<pid>/ns/uts): those carry fops,
		 * so resolve to the link itself and let open() act on the object
		 * rather than following its text. */
		if (S_ISLNK(child->inode->mode) && !child->inode->fops && (*end || !(how & WALK_NOFOLLOW))) {
			int fr = child->inode->iops && child->inode->iops->link_file ?
			         walk_fdlink(&w, child, end) : 0;
			if (fr < 0) { w.d = NULL; goto out; }
			if (fr > 0) { p = end; continue; }
			if (walk_symlink(&w, child, work, end, &p, mflags, &symlink_depth) != 0) {
				w.d = NULL; goto out;
			}
			continue;
		}

		w.d = walk_enter_mounts(&w, child);
		rp_push(rp, &w.rl, tmp, (int)len);
		p = end;
	}

	/* prev_volatile (if set) is the FINAL component's inode, which walk_finish hands on */
	if (w.lfile && !walk_at_file(&w, w.lfile)) w.d = NULL;   /* the name is another file's now */
	if (w.keep && w.d && w.d != &w.volatile_dentry) w.d->pins++;   /* the caller's, until its mount pins it */
	spin_unlock_irq(&vfs_lock, w.f);
out:
	if (w.lfile) walk_link_end(&w);
	walk_vstack_free(&w);   /* the final inode is prev_volatile's, kept apart */
	if (w.prev_volatile && w.d != &w.volatile_dentry)
		vfs_inode_free(w.prev_volatile);   /* the walk failed on it: nobody has it */
	pathbuf_release(work);
	if (ms) {
		ms->n = w.d ? w.nmnt : 0;
		ms->at = walk_at(&w);
		ms->link = w.link;
		ms->home = w.d && !w.nmnt && (w.d == w.first || w.d == w.start);
		ms->start = w.start;
		memcpy(ms->mnt, w.mnt, sizeof(w.mnt[0]) * (size_t)ms->n);
	}
	return walk_finish(&w, reached, mflags, rp);
}

/* The cached dentry of name in dir, following neither symlinks nor mounts. NULL
 * if dir cannot hold cached children or the name is absent. */
vfs_dentry_t *vfs_dentry_child(vfs_dentry_t *dir, const char *name)
{
	vfs_inode_t *di = dir->inode;
	if (!di || di->no_cache || !di->iops || !di->iops->lookup) return NULL;
	uint64_t f = spin_lock_irq(&vfs_lock);
	vfs_dentry_t *c = dentry_child_live(dir, name);
	vfs_inode_t *in = NULL;
	if (!c) c = name_ask(dir, name, &f, &in);
	spin_unlock_irq(&vfs_lock, f);
	if (in) vfs_inode_free(in);
	return c;
}

vfs_dentry_t *vfs_dentry_resolve(const char *path)
{
	return resolve_walk(path, NULL);
}

static vfs_dentry_t *resolve_ctx(const char *path, uint32_t *ctx);

int vfs_path_mount_root(const char *path, uint32_t *mnt_id)
{
	*mnt_id = 0;
	vfs_dentry_t *d = vfs_dentry_resolve(path);
	if (!d) return -1;
	uint32_t id = walked_mnt(d);
	uint64_t f = spin_lock_irq(&vfs_lock);
	vfs_mount_t *m = dentry_mount(d, id);   /* the one an open of it is counted in */
	if (m) *mnt_id = m->mnt_id;
	int root = m && m->root == d;
	spin_unlock_irq(&vfs_lock, f);
	return root;
}

/* The root of m, which the caller holds: it and its inode are good until this system
 * call ends, as what a walk is at. NULL: m left its table, and the hold on m keeps
 * neither, so whoever wants the root of a held mount asks here. */
static vfs_dentry_t *mount_root_of(vfs_mount_t *m)
{
	walk_begin();   /* first: what goes from here on waits for us */
	uint64_t f = spin_lock_irq(&vfs_lock);
	vfs_dentry_t *d = m->left ? NULL : m->root;
	spin_unlock_irq(&vfs_lock, f);
	return d;
}

/* The mount f was opened through, if f is its root; held, with hold. */
static vfs_mount_t *file_mount_rooted(vfs_file_t *f, int hold)
{
	vfs_mount_t *m = f->mnt;
	if (!m) return NULL;
	uint64_t fl = spin_lock_irq(&vfs_lock);
	int root = !m->left && m->root && m->root->inode == f->inode;
	if (root && hold) m->files++;
	spin_unlock_irq(&vfs_lock, fl);
	return root ? m : NULL;
}

vfs_mount_t *vfs_file_mount_hold(vfs_file_t *f) { return file_mount_rooted(f, 1); }

int vfs_file_mount_root(vfs_file_t *f, uint32_t *mnt_id)
{
	*mnt_id = f->mnt ? f->mnt->mnt_id : 0;
	return file_mount_rooted(f, 0) != NULL;
}

/* Split an absolute path into its parent directory and final component. Returns
 * a kmalloc'd copy of the parent dir (caller frees) and points *name at the last
 * component within the original path. NULL on OOM. The parent can be up to
 * PATH_MAX, so it cannot live in a fixed stack buffer (kernel-stack overflow). */
static char *vfs_parent_alloc(const char *path, const char **name)
{
	int len = (int)strlen(path);
	const char *slash = path + (len > 0 ? len - 1 : 0);
	while (slash > path && *slash != '/') slash--;
	int dlen = (int)(slash - path);
	char *dir = kmalloc_buf(PATH_MAX);
	if (!dir) return NULL;
	if (dlen == 0) { dir[0] = '/'; dir[1] = '\0'; }
	else           { memcpy(dir, path, (size_t)dlen); dir[dlen] = '\0'; }
	if (name) *name = slash + 1;
	return dir;
}

/* inotify works by path: a watch on path hears its events unnamed, a watch on
 * its directory hears them with the name (kernel/sys/syscall_event.c). */
static void vfs_canon_path(const char *in, char *out, size_t outsz);
static void vfs_notify(const char *path, uint32_t mask, int isdir)
{
	if (!vfs_inotify_hook || !vfs_inotify_users || !path || path[0] != '/') return;
	if (isdir) mask |= IN_ISDIR;
	char *canon = kmalloc_buf(PATH_MAX);   /* "dir/." names dir, not "." in it */
	if (!canon) return;
	vfs_canon_path(path, canon, PATH_MAX);
	vfs_inotify_hook(canon, mask, NULL);
	const char *name;
	char *dir = vfs_parent_alloc(canon, &name);
	if (dir && *name) vfs_inotify_hook(dir, mask, name);
	kfree(dir);
	kfree(canon);
}

static void notify_file(vfs_file_t *f, uint32_t mask)
{
	if (vfs_inotify_users && f && f->inode && f->path[0] == '/')
		vfs_notify(f->path, mask, S_ISDIR(f->inode->mode));
}

/* ── filesystem type registry ────────────────────────────── */

static vfs_fstype_t *fstype_list = NULL;

/* The type named name, or NULL. A type once registered stays. */
static const vfs_fstype_t *fstype_find(const char *name)
{
	uint64_t f = spin_lock_irq(&vfs_lock);
	const vfs_fstype_t *ft = fstype_list;
	while (ft && strcmp(ft->name, name) != 0) ft = ft->next;
	spin_unlock_irq(&vfs_lock, f);
	return ft;
}

int vfs_fstype_props(const char *name)
{
	const vfs_fstype_t *ft = fstype_find(name);
	return ft ? (int)ft->props : -ENODEV;
}

void vfs_register_fstype(vfs_fstype_t *ft)
{
	uint64_t f = spin_lock_irq(&vfs_lock);
	ft->next    = fstype_list;
	fstype_list = ft;
	spin_unlock_irq(&vfs_lock, f);
}

void vfs_register_fs(const char *name, int (*fill)(vfs_mount_t *, void *))
{
	vfs_fstype_t *ft = kmalloc(sizeof(*ft));
	if (!ft) return;
	*ft = (vfs_fstype_t){ .name = name, .fill = fill };
	vfs_register_fstype(ft);
}

const char *vfs_fstype_name(int idx)
{
	vfs_fstype_t *ft = fstype_list;
	for (int i = 0; ft && i < idx; i++) ft = ft->next;
	return ft ? ft->name : NULL;
}

/* Position of name in the list vfs_fstype_name walks (what /proc/filesystems
 * shows, in the same order), or -1. For sysfs(2). */
int vfs_fstype_index(const char *name)
{
	uint64_t f = spin_lock_irq(&vfs_lock);
	int idx = -1, i = 0;
	for (vfs_fstype_t *ft = fstype_list; ft; ft = ft->next, i++)
		if (strcmp(ft->name, name) == 0) { idx = i; break; }
	spin_unlock_irq(&vfs_lock, f);
	return idx;
}

int vfs_fstype_count(void)
{
	uint64_t f = spin_lock_irq(&vfs_lock);
	int n = 0;
	for (vfs_fstype_t *ft = fstype_list; ft; ft = ft->next) n++;
	spin_unlock_irq(&vfs_lock, f);
	return n;
}

/* ── mount namespaces ──────────────────────────────────────── */

/* MNT_NS_INIT_INO (Linux 6.18 nsfs.h): systemd 262 tells the initial mount
 * namespace by it, and machine-id-commit's switch back failed with EUCLEAN */
mnt_namespace_t init_mnt_ns = { .refcount = 1, .inum = 0xEFFFFFF8UL, .mounts = NULL, .changed = WAIT_QUEUE_INIT };

/* Where a filesystem type is mounted, in every mount namespace: the paths, each
 * once, NUL-separated in out (cap bytes); their count. For a filesystem that
 * announces changes to inotify by path (cgroup.events), as Linux's fsnotify
 * reaches a watch whichever mount it was made through. */
int vfs_mount_paths_of(const char *fstype, char *out, int cap)
{
	int used = 0, n = 0;
	uint64_t f = spin_lock_irq(&vfs_lock);
	for (mnt_namespace_t *ns = &init_mnt_ns; ns; ns = ns->ns_next)
		for (vfs_mount_t *m = ns->mounts; m; m = m->next) {
			if (!m->fstype || strcmp(m->fstype, fstype) || !m->mnt_path[0]) continue;
			int dup = 0;
			for (int p = 0; p < used && !dup; p += (int)strlen(out + p) + 1) dup = !strcmp(out + p, m->mnt_path);
			int l = (int)strlen(m->mnt_path);
			if (dup || used + l + 1 > cap) continue;
			memcpy(out + used, m->mnt_path, (size_t)l + 1);
			used += l + 1;
			n++;
		}
	spin_unlock_irq(&vfs_lock, f);
	return n;
}

/* every table, for umount_one: a dentry's pins come from all of them. Caller
 * holds vfs_lock. */
static void mnt_ns_link(mnt_namespace_t *ns)
{
	ns->ns_next = init_mnt_ns.ns_next;
	init_mnt_ns.ns_next = ns;
}

static void mnt_ns_unlink(mnt_namespace_t *ns)
{
	for (mnt_namespace_t **pp = &init_mnt_ns.ns_next; *pp; pp = &(*pp)->ns_next)
		if (*pp == ns) { *pp = ns->ns_next; return; }
}
static spinlock_t mntns_lock = SPINLOCK_INIT;

mnt_namespace_t *current_mnt_ns(void)
{
	process_t *p = task_current();
	return (p && p->mnt_ns) ? p->mnt_ns : &init_mnt_ns;
}

mnt_namespace_t *mnt_ns_get(mnt_namespace_t *ns)
{
	if (!ns) ns = &init_mnt_ns;
	if (ns != &init_mnt_ns) {
		uint64_t f = spin_lock_irq(&mntns_lock);
		ns->refcount++;
		spin_unlock_irq(&mntns_lock, f);
	}
	return ns;
}

/* ns's root, held for a task to stand in (setns) or a copy of the table */
vfs_dentry_t *mnt_ns_root_get(mnt_namespace_t *ns)
{
	uint64_t f = spin_lock_irq(&vfs_lock);
	vfs_dentry_t *r = ns ? ns->root : NULL;
	if (r) vfs_root_dup(r);   /* held by ns already: not retired for good */
	spin_unlock_irq(&vfs_lock, f);
	return r;
}

/* pivot_root made root the "/" of ns (root held by the caller as its own) */
void mnt_ns_set_root(mnt_namespace_t *ns, vfs_dentry_t *root)
{
	if (root) vfs_root_dup(root);
	uint64_t f = spin_lock_irq(&vfs_lock);
	vfs_dentry_t *was = ns->root;
	ns->root = root;
	spin_unlock_irq(&vfs_lock, f);
	vfs_root_put(was);
}

/* A new entry showing what m shows, with holds of its own on the tree and the
 * filesystem. The files open through m stay m's: the copy starts with none, so
 * it may be unmounted or made read-only whoever writes through m (Linux counts
 * each vfsmount). Caller holds vfs_lock. */
static vfs_mount_t *mount_dup_locked(const vfs_mount_t *m)
{
	vfs_mount_t *nm = kmalloc(sizeof(*nm));
	if (!nm) return NULL;
	*nm = *m;
	nm->fstype = nm->fstype_name;   /* this copy's own buffer */
	if (nm->get_sb) nm->get_sb(nm->priv);
	if (nm->bdev) block_fs_get(nm->bdev);
	if (nm->mountpoint) nm->mountpoint->pins++;
	if (nm->pin_root) nm->root->pins++;
	nm->files = nm->writers = nm->ctx_holds = 0;
	nm->gone = nm->left = nm->detached = nm->expire_mark = 0;
	nm->next = NULL;
	return nm;
}

mnt_namespace_t *mnt_ns_clone(mnt_namespace_t *old, struct user_namespace *owner)
{
	if (!old) old = &init_mnt_ns;
	mnt_namespace_t *ns = kmalloc(sizeof(*ns));
	if (!ns) return NULL;
	ns->refcount = 1;
	ns->inum     = ns_inum_alloc();
	ns->mounts   = NULL;
	ns->event    = 0;
	poll_src_init(&ns->changed);
	ns->root     = mnt_ns_root_get(old);
	ns->owner    = user_ns_get(owner);
	ns->root_view = old->root_view;   /* the copies keep their mnt_ids */
	/* for a less trusted owner the shared mounts are copied as slaves: mount
	 * events reach the copy, none go back (Linux CL_SHARED_TO_SLAVE) */
	int to_slave = ns->owner != (old->owner ? old->owner : &init_user_ns);
	/* copy the mount entries; the underlying filesystems stay shared. Order is
	 * kept: stacked mounts resolve newest first, and teardown runs the same way. */
	vfs_mount_t **tail = &ns->mounts;
	uint64_t f = spin_lock_irq(&vfs_lock);
	for (vfs_mount_t *m = old->mounts; m; m = m->next) {
		vfs_mount_t *nm = mount_dup_locked(m);
		if (!nm) continue;
		vfs_mount_sb_link(nm);
		if (to_slave && nm->prop_group) { nm->prop_master = nm->prop_group; nm->prop_group = 0; }
		*tail    = nm;
		tail     = &nm->next;
	}
	mnt_ns_link(ns);
	spin_unlock_irq(&vfs_lock, f);
	return ns;
}

static void mount_release(vfs_mount_t *m)
{
	mount_sb_unlink(m);
	if (m->bdev) block_fs_put(m->bdev);
	kfree(m);
}

/* The entry itself, out of its table; whatever filesystem it showed is the
 * caller's business. A file opened through it (a namespace's last process gone,
 * the boot root after pivot_root) still points here: the last close frees it. */
static void mount_free(vfs_mount_t *m)
{
	uint64_t f = spin_lock_irq(&vfs_lock);
	m->gone = 1;
	int now = !m->files;
	spin_unlock_irq(&vfs_lock, f);
	if (now) mount_release(m);
}

void mnt_ns_put(mnt_namespace_t *ns)
{
	if (!ns || ns == &init_mnt_ns) return;
	uint64_t f = spin_lock_irq(&mntns_lock);
	int last = (--ns->refcount == 0);
	spin_unlock_irq(&mntns_lock, f);
	if (!last) return;
	f = spin_lock_irq(&vfs_lock);
	mnt_ns_unlink(ns);
	for (vfs_mount_t *m = ns->mounts; m; m = m->next) { mnt_prop_leave(m); m->left = 1; }
	spin_unlock_irq(&vfs_lock, f);
	/* Unpin the whole table first: a mount here may sit on a dentry of another. */
	for (vfs_mount_t *m = ns->mounts; m; m = m->next) {
		if (m->mountpoint) vfs_dentry_unpin(m->mountpoint);
		if (m->pin_root)   vfs_dentry_unpin(m->root);
	}
	for (vfs_mount_t *m = ns->mounts, *nx; m; m = nx) {
		nx = m->next;
		/* with no get_sb the superblock is not counted, and other tables may hold it */
		if (m->get_sb && m->kill_sb) m->kill_sb(m->priv);
		mount_free(m);
	}
	vfs_root_put(ns->root);
	user_ns_put(ns->owner);
	kfree(ns);
}

/* The newest mount on d in ns, or NULL. Caller holds vfs_lock. */
static vfs_mount_t *mount_on(mnt_namespace_t *ns, vfs_dentry_t *d)
{
	for (vfs_mount_t *m = ns->mounts; m; m = m->next)
		if (m->mountpoint == d) return m;
	return NULL;
}

/* If d is a mountpoint in ns, return the mount's root (following stacked
 * mounts). Caller holds vfs_lock. */
static vfs_dentry_t *follow_mounts_in(mnt_namespace_t *ns, vfs_dentry_t *d)
{
	vfs_mount_t *m;
	/* a bind of d onto itself (systemd's read-only binds) leads back to d */
	for (int guard = 0; guard < 64 && (m = mount_on(ns, d)) && m->root != d; guard++) d = m->root;
	return d;
}

static vfs_dentry_t *follow_mounts(vfs_dentry_t *d)
{
	return follow_mounts_in(current_mnt_ns(), d);
}

int vfs_mount(const char *path, const char *fstype, void *data)
{
	return vfs_mount_flags(path, fstype, data, 0);
}

/* What /proc/mounts names as the source: what mount(2) was given, else the
 * disk under it as a path, else the type (the kernel's own mounts: "proc") */
static void mount_set_source(vfs_mount_t *m, const char *source, void *data)
{
	const char *pre = "", *name = source;
	if (!name && data && block_is_device(data)) { pre = "/dev/"; name = ((block_device_t *)data)->name; }
	if (!name) name = m->fstype_name;
	size_t a = strlen(pre), b = strlen(name);
	if (a + b >= sizeof(m->source)) b = sizeof(m->source) - 1 - a;
	memcpy(m->source, pre, a);
	memcpy(m->source + a, name, b);
	m->source[a + b] = '\0';
}

/* A filled mount of fstype with no place in any tree yet; NULL on failure, and
 * then *err says why: no such type (ENODEV), the disk is another's (EBUSY), or
 * what the filesystem said. opts: the options of one on a disk, or NULL. */
static vfs_mount_t *mount_alloc(const char *path, const char *fstype, void *data, unsigned long flags,
                                const char *source, const char *opts, int *err)
{
	const vfs_fstype_t *ft = fstype_find(fstype);
	if (!ft) { *err = -ENODEV; return NULL; }

	vfs_mount_t *mnt = kmalloc(sizeof(*mnt));
	if (!mnt) { *err = -ENOMEM; return NULL; }
	/* Own the fstype string: callers may pass a stack buffer (userspace mount(2)
	 * via syscall) as well as static literals (kernel mounts). */
	int _fl = 0; while (fstype && fstype[_fl] && _fl < 31) { mnt->fstype_name[_fl] = fstype[_fl]; _fl++; }
	mnt->fstype_name[_fl] = '\0';
	mnt->fstype     = mnt->fstype_name;
	mnt->flags      = flags;
	{ int _p = 0; while (path && path[_p] && _p < 255) { mnt->mnt_path[_p] = path[_p]; _p++; } mnt->mnt_path[_p] = '\0'; }
	mnt->priv       = data;
	mnt->kill_sb    = NULL;
	mnt->get_sb     = NULL;
	mnt->remount_sb = NULL;
	mnt->busy       = NULL;
	mnt->pin_root   = 0;
	mnt->ro_lock    = 0;
	mnt->path_root  = NULL;
	mnt->mountpoint = NULL;
	mnt->root       = NULL;
	mnt->next       = NULL;
	mnt->bdev       = NULL;
	mnt->expire_mark = 0;
	mnt->files      = 0;
	mnt->ctx_holds  = 0;
	mnt->gone       = mnt->left = 0;
	mnt->mnt_id     = __atomic_add_fetch(&mnt_id_next, 1, __ATOMIC_SEQ_CST);
	mnt->under_id   = 0;
	mnt->prop_group = mnt->prop_master = 0;
	mnt->unbindable = 0;
	/* a disk's filesystem goes by the disk's number, as on Linux (st_dev 8:3),
	 * which lsblk and findmnt match the mount table against; a second mount
	 * of it shares it, the filesystem's fill may say so too (ext2) */
	if (data && block_is_device(data) && ((block_device_t *)data)->devno) {
		uint32_t dn = ((block_device_t *)data)->devno;
		mnt->sdev = SDEV_MKDEV(dn >> 8, dn & 0xff);
	} else {
		mnt->sdev = __atomic_add_fetch(&sdev_next, 1, __ATOMIC_SEQ_CST);
	}
	mount_set_source(mnt, source, data);

	/* The disk is the filesystem's from before it is read: an exclusive opener
	 * (mkfs) has it alone, and a mounted one is not given to such an opener. */
	block_device_t *bd = data && block_is_device(data) ? data : NULL;
	if (bd && block_fs_claim(bd)) { kfree(mnt); *err = -EBUSY; return NULL; }
	mnt->fs_opts = opts;
	int fr = ft->fill(mnt, data);
	mnt->fs_opts = NULL;
	if (fr) {
		if (bd) block_fs_put(bd);
		kfree(mnt);
		*err = fr == -1 ? -EINVAL : fr;
		return NULL;
	}
	mnt->bdev = bd;
	vfs_mount_sb_link(mnt);
	return mnt;
}

/* path's dentry, as vfs_dentry_resolve, and in *ctx the innermost bind the walk
 * came in through (its mnt_id, 0 if none): a mount made there is that bind's
 * (vfs_mount_t.under_id) */
static vfs_dentry_t *resolve_ctx_keep(const char *path, uint32_t *ctx, int keep)
{
	walk_mnts_t *ms = kmalloc(sizeof(*ms));
	*ctx = 0;
	if (!ms) return NULL;
	ms->n = 0;
	vfs_dentry_t *d = resolve_walk_ms(path, NULL, NULL, ms, keep ? WALK_KEEP : 0);
	if (d) *ctx = walk_view(ms);
	kfree(ms);
	if (keep && vfs_dentry_is_volatile(d)) d = NULL;   /* nothing to keep it in (a bare fd link) */
	return d;
}

static vfs_dentry_t *resolve_ctx(const char *path, uint32_t *ctx)
{
	return resolve_ctx_keep(path, ctx, 0);
}

/* Where a path ends, for what is asked of the mount there: its dentry, and the
 * mnt_id of the last mount the walk entered, 0 when it stayed at the caller's
 * own root (home) or entered none */
typedef struct { vfs_dentry_t *top; uint32_t id; int home; } mount_spot_t;

static mount_spot_t resolve_spot(const char *path)
{
	walk_mnts_t ms;
	vfs_dentry_t *top = resolve_walk_ms(path, NULL, NULL, &ms, 0);
	return (mount_spot_t){ top, ms.n ? ms.at : 0, ms.home };
}

/* What a bind mounts or mounts on: path's dentry, made and kept in the cache
 * where its directory caches nothing (walk_kept), and pinned for the caller,
 * who lets go with vfs_dentry_unpin once its mount holds it. NULL: no such
 * name, or one that has no dentry to keep. */
vfs_dentry_t *vfs_dentry_resolve_kept(const char *path)
{
	uint32_t ctx;
	return resolve_ctx_keep(path, &ctx, 1);
}

/* Is mp in a tree the caller's namespace shows? A new mount goes nowhere else
 * (Linux check_mnt): a detached mount's own tree goes with its last fd, and
 * another namespace's is that one's. Caller holds vfs_lock. */
static int mountpoint_ours(mnt_namespace_t *ns, const vfs_dentry_t *mp, uint32_t ctx, const vfs_mount_t *m)
{
	return mnt_prop_holder(ns, mp, ctx, m) != NULL;
}

int vfs_mount_flags(const char *path, const char *fstype, void *data, unsigned long flags)
{
	return vfs_mount_src(path, fstype, data, flags, NULL);
}

/* vfs_mount_flags, naming the source /proc/mounts shows (NULL: the default) */
int vfs_mount_src(const char *path, const char *fstype, void *data, unsigned long flags,
                  const char *source)
{
	return vfs_mount_opts(path, fstype, data, flags, source, NULL);
}

/* The same with the options of a filesystem on a disk, whose data is the disk */
int vfs_mount_opts(const char *path, const char *fstype, void *data, unsigned long flags,
                   const char *source, const char *opts)
{
	int err;
	vfs_mount_t *mnt = mount_alloc(path, fstype, data, flags, source, opts, &err);
	if (!mnt) return err;

	mnt_namespace_t *mns = current_mnt_ns();
	uint64_t f = spin_lock_irq(&vfs_lock);
	if (!root_dentry) {
		root_dentry = mnt->root;   /* the boot's first; a later one on "/" lies on what is there, as anywhere */
	} else {
		spin_unlock_irq(&vfs_lock, f);
		uint32_t ctx;
		vfs_dentry_t *mp = resolve_ctx_keep(path, &ctx, 1);   /* pinned: no remove comes in between */
		f = spin_lock_irq(&vfs_lock);
		mnt->under_id = ctx;
		if (!mp || !mountpoint_ours(mns, mp, ctx, NULL)) {
			if (mp) vfs_dentry_unpin_locked(mp);
			spin_unlock_irq(&vfs_lock, f);
			if (mnt->kill_sb) mnt->kill_sb(mnt->priv);
			mount_free(mnt);
			return mp ? -EINVAL : -ENOENT;
		}
		mnt->mountpoint  = mp;
		mnt->orig_inode  = mp->inode;
		/* No inode splice: path resolution follows mounts per-namespace
		 * (follow_mounts), and ".." crosses back out by the walk's mounts and
		 * the table (walk_dotdot). A filesystem's root has no ->parent: it can
		 * be mounted in several places, be moved, and outlive each of them. */
		mnt->path_root = my_root();   /* path is from the caller's root */
	}
	mnt->next   = mns->mounts;
	mns->mounts = mnt;
	mnt_prop_attach(mns, mnt);
	spin_unlock_irq(&vfs_lock, f);
	return 0;
}

/* The root file system from a disk (root=, kernel/rootfs.c): it becomes "/"
 * for every task walking from the boot root, as Linux's prepare_namespace
 * moves the mount onto / and chroots there. The boot ramfs and what is mounted
 * on it leave the table: nothing walks to them from the new root, and
 * /proc/mounts would list them as hanging from it. Their entries stay
 * allocated, as Linux keeps rootfs underneath. Boot only, before init. */
int vfs_mount_root(const char *fstype, void *data, unsigned long flags, const char *source, const char *opts)
{
	int err;
	vfs_mount_t *mnt = mount_alloc("/", fstype, data, flags, source, opts, &err);
	if (!mnt) return err;
	mnt_namespace_t *mns = current_mnt_ns();
	uint64_t f = spin_lock_irq(&vfs_lock);
	boot_mounts = mns->mounts;
	mnt->next   = NULL;
	mns->mounts = mnt;
	root_dentry = mnt->root;
	spin_unlock_irq(&vfs_lock, f);
	vfs_mounts_changed();
	return 0;
}

/* Mount on the dentry mp in ns, which need not be the caller's namespace. path
 * names mp as ns sees it, for /proc/mounts-style lookups only. */
vfs_mount_t *vfs_mount_at(mnt_namespace_t *ns, vfs_dentry_t *mp, const char *path,
                          const char *fstype, void *data, unsigned long flags)
{
	int err;
	vfs_mount_t *mnt = mount_alloc(path, fstype, data, flags, NULL, NULL, &err);
	if (!mnt) return NULL;
	uint64_t f = spin_lock_irq(&vfs_lock);
	mnt->mountpoint = mp;
	mnt->orig_inode = mp->inode;
	mp->pins++;
	mnt->next  = ns->mounts;
	ns->mounts = mnt;
	spin_unlock_irq(&vfs_lock, f);
	return mnt;
}

static vfs_mount_t *mount_in_list(vfs_mount_t *list, const vfs_dentry_t *root)
{
	while (list && list->root != root) list = list->next;
	return list;
}

/* A mount that shows the tree d is in: the caller's namespace's own if there is one,
 * else another's (a path by /proc/PID/root), one in no table yet, or one of the boot's.
 * Caller holds vfs_lock. */
static vfs_mount_t *mount_showing(const vfs_dentry_t *d)
{
	vfs_mount_t *m = NULL;
	for (const vfs_dentry_t *c = d; c && !m; c = c->parent) m = mount_in_list(current_mnt_ns()->mounts, c);
	for (const vfs_dentry_t *c = d; c && !m; c = c->parent) {
		for (mnt_namespace_t *ns = &init_mnt_ns; ns && !m; ns = ns->ns_next) m = mount_in_list(ns->mounts, c);
		if (!m) m = mount_in_list(detached_mounts, c);
		if (!m) m = mount_in_list(boot_mounts, c);
	}
	return m;
}

/* Point m at dentry d of a tree that is mounted: the dentry stays while m does, and
 * a superblock that counts references stays with it, so the tree outlives its
 * original mount. -EINVAL: nothing mounts it any more, and it is about to go. */
static int mount_hold_tree(vfs_mount_t *m, vfs_dentry_t *d)
{
	uint64_t f = spin_lock_irq(&vfs_lock);
	vfs_mount_t *src = mount_showing(d);
	if (!src) { spin_unlock_irq(&vfs_lock, f); return -EINVAL; }
	m->root = d;
	m->pin_root = 1;
	d->pins++;
	if (src->get_sb) {
		m->priv    = src->priv;
		m->get_sb  = src->get_sb;
		m->kill_sb = src->kill_sb;
		m->busy    = src->busy;
		m->remount_sb = src->remount_sb;
		m->sb_ops  = src->sb_ops;
		m->get_sb(m->priv);
	}
	m->sdev = src->sdev;
	vfs_mount_sb_link(m);
	m->mnt_id = __atomic_add_fetch(&mnt_id_next, 1, __ATOMIC_SEQ_CST);
	memcpy(m->source, src->source, sizeof(m->source));   /* Linux: a bind shows its source's device */
	if (src->bdev) {                /* a bind keeps the disk in use as well */
		m->bdev = src->bdev;
		block_fs_get(m->bdev);
	}
	spin_unlock_irq(&vfs_lock, f);
	return 0;
}

static const char *dentry_fstype_locked(vfs_dentry_t *d);

/* A bind mount is of the filesystem it shows, as Linux's (path->mnt's sb):
 * statfs and mountinfo give that type. It was "bind", read as ramfs: systemd's
 * sandbox binds /sys/fs/cgroup read-only, logind's statfs there saw no cgroup2,
 * and every ReleaseSession failed with ENOMEDIUM, sessions piling up. */
static void bind_type_from(vfs_mount_t *m, vfs_dentry_t *dir)
{
	uint64_t f = spin_lock_irq(&vfs_lock);
	const char *t = dentry_fstype_locked(dir);
	int n = 0;
	if (t) while (t[n] && n < (int)sizeof(m->fstype_name) - 1) { m->fstype_name[n] = t[n]; n++; }
	else { memcpy(m->fstype_name, "bind", 5); n = 4; }
	m->fstype_name[n] = '\0';
	spin_unlock_irq(&vfs_lock, f);
	m->fstype = m->fstype_name;
}

/* Mount the existing directory dir, from the caller's view, in ns. mp is where:
 * NULL when dir is already there, and the entry then only claims the subtree for
 * flags, as mnt_ns_rooted does for the whole view. */
int vfs_bind(mnt_namespace_t *ns, vfs_dentry_t *mp, vfs_dentry_t *dir, const char *path,
             unsigned long flags)
{
	vfs_mount_t *m = kmalloc(sizeof(*m));
	if (!m) return -ENOMEM;
	memset(m, 0, sizeof(*m));
	bind_type_from(m, dir);
	m->flags  = flags;
	int l = 0;
	while (path[l] && l < 255) { m->mnt_path[l] = path[l]; l++; }
	if (mp && ns == current_mnt_ns() && path[0] == '/') resolve_ctx(path, &m->under_id);
	int held = mount_hold_tree(m, dir);
	if (held) { kfree(m); return held; }
	uint64_t f = spin_lock_irq(&vfs_lock);
	if (mp && ns == current_mnt_ns() && !mountpoint_ours(ns, mp, m->under_id, NULL)) {
		vfs_dentry_unpin_locked(m->root);
		spin_unlock_irq(&vfs_lock, f);
		if (m->kill_sb) m->kill_sb(m->priv);   /* what mount_hold_tree took */
		mount_free(m);
		return -EINVAL;
	}
	mnt_prop_bind_from(m, mnt_prop_holder(current_mnt_ns(), dir, 0, m));
	if (mp) {
		m->mountpoint = mp;
		m->orig_inode = mp->inode;
		mp->pins++;
		if (ns == current_mnt_ns()) m->path_root = my_root();   /* path as the caller named it */
	}
	m->next = ns->mounts;
	ns->mounts = m;
	mnt_prop_attach(ns, m);
	spin_unlock_irq(&vfs_lock, f);
	return 0;
}

/* mount(MS_MOVE): the mount whose root src names goes to target, its mounts
 * below with it (their paths renamed). Linux's do_move_mount without peer
 * groups: src must be a mount point, not the root (EINVAL), and target not
 * inside the tree being moved (ELOOP). Ranix took MS_MOVE and did nothing (LTP mount06). */
static int move_mount_to(vfs_dentry_t *root, uint32_t id, const char *target);

int vfs_move_mount(const char *src, const char *target)
{
	mount_spot_t s = resolve_spot(src);
	if (!s.top) return -ENOENT;
	/* no mount's root is in the task's slot, which the next walk takes */
	if (vfs_dentry_is_volatile(s.top)) return vfs_dentry_resolve(target) ? -EINVAL : -ENOENT;
	return move_mount_to(s.top, s.id, target);
}

/* move_mount(2) of an attached mount it found already: m, held by the caller */
int vfs_move_mount_of(vfs_mount_t *m, const char *target)
{
	vfs_dentry_t *root = mount_root_of(m);
	return root ? move_mount_to(root, m->mnt_id, target) : -EINVAL;   /* unmounted meanwhile */
}

/* root's mount to target: the entry with this mnt_id, or with 0 the newest of root */
static int move_mount_to(vfs_dentry_t *root, uint32_t id, const char *target)
{
	uint32_t ctx;
	vfs_dentry_t *mp = resolve_ctx_keep(target, &ctx, 1);   /* pinned, for m to keep */
	if (!mp) return -ENOENT;
	if (!mp->inode || S_ISDIR(mp->inode->mode) != (root->inode && S_ISDIR(root->inode->mode))) {
		int r = mp->inode ? -ENOTDIR : -ENOENT;
		vfs_dentry_unpin(mp);
		return r;
	}
	mnt_namespace_t *ns = current_mnt_ns();
	uint64_t f = spin_lock_irq(&vfs_lock);
	vfs_mount_t *prev = NULL, *m = ns->mounts;
	while (m && !(m->root == root && m->mountpoint && (!id || m->mnt_id == id))) { prev = m; m = m->next; }
	int bad = m && mountpoint_ours(ns, mp, ctx, m) ? 0 : -EINVAL;
	char old[256];
	size_t ol = m ? strlen(m->mnt_path) : 0;
	if (m) memcpy(old, m->mnt_path, ol + 1);
	size_t tl = strlen(target);
	/* into its own tree (ELOOP), judged by the mount tree as Linux does, not
	 * by dentries: a bind of "/" shares "/"'s dentries, and moving it onto
	 * "/" (systemd's mount_move_root up to v253) is no loop */
	if (!bad && strncmp(target, old, ol) == 0 && (target[ol] == '\0' || target[ol] == '/' || (ol == 1 && old[0] == '/')))
		bad = -ELOOP;
	/* one under a shared parent stays: its peers' copies could not follow (Linux do_move_mount) */
	vfs_mount_t *was_under = m ? mnt_prop_holder(ns, m->mountpoint, m->under_id, m) : NULL;
	if (!bad && was_under && was_under->prop_group) bad = -EINVAL;
	if (bad) { vfs_dentry_unpin_locked(mp); spin_unlock_irq(&vfs_lock, f); return bad; }
	for (vfs_mount_t *n = ns->mounts; n; n = n->next) {   /* the mounts below go with it */
		if (n == m || strncmp(n->mnt_path, old, ol) != 0 || n->mnt_path[ol] != '/') continue;
		size_t rest = strlen(n->mnt_path + ol);
		if (tl + rest >= sizeof n->mnt_path) continue;
		memmove(n->mnt_path + tl, n->mnt_path + ol, rest + 1);
		memcpy(n->mnt_path, target, tl);
	}
	size_t i = 0;
	for (; target[i] && i < sizeof m->mnt_path - 1; i++) m->mnt_path[i] = target[i];
	m->mnt_path[i] = 0;
	vfs_dentry_unpin_locked(m->mountpoint);
	m->mountpoint = mp;
	m->orig_inode = mp->inode;
	m->path_root = my_root();
	m->under_id = ctx == m->mnt_id ? 0 : ctx;
	if (prev) {   /* on top of whatever is mounted there already: first in the table */
		prev->next = m->next;
		m->next = ns->mounts;
		ns->mounts = m;
	}
	mnt_prop_attach(ns, m);
	spin_unlock_irq(&vfs_lock, f);
	fs_move_cwds(fs_root_of(task_current()), ns, old, target);   /* the cwds inside go with it */
	vfs_mounts_changed_in(ns);
	return 0;
}

/* ── detached mounts: the new mount API (fsmount, open_tree, move_mount) ──
 * A mount made by fsmount() or cloned by open_tree() belongs to no table: the
 * files that name it (the fd fsmount returns, the fs context that made it)
 * keep it, and a lookup through such an fd starts at its root (the root has no
 * parent, so vfs_file_dirpath makes it the walk's top). move_mount() puts it
 * in the caller's table; if its last holder goes first, the filesystem goes
 * with it, as Linux's dissolve_on_fput. */
static vfs_mount_t *mount_at_spot(const char *path, mount_spot_t s);
static int open_file(vfs_file_t **fp, vfs_dentry_t *d, vfs_inode_t *inode, int flags,
                     unsigned long mflags, int opath, int tmpfile, const char *path,
                     const char *rp, walk_mnts_t *msp, int notrunc, vfs_mount_t *on);
static int fd_install(fd_table_t *t, vfs_file_t *f, int cloexec);

static void detached_link(vfs_mount_t *m)
{
	uint64_t f = spin_lock_irq(&vfs_lock);
	m->detached = 1;
	m->next = detached_mounts;
	detached_mounts = m;
	spin_unlock_irq(&vfs_lock, f);
}

/* off the detached list (vfs_lock held) */
static void detached_unlink(vfs_mount_t *m)
{
	for (vfs_mount_t **pp = &detached_mounts; *pp; pp = &(*pp)->next)
		if (*pp == m) { *pp = m->next; break; }
	m->next = NULL;
	m->detached = 0;
}

vfs_mount_t *vfs_mount_new_detached(const char *fstype, void *data, unsigned long flags,
                                    const char *source, const char *opts, int *err)
{
	vfs_mount_t *m = mount_alloc("", fstype, data, flags, source, opts, err);
	if (!m) return NULL;
	if (!m->root) { mount_release(m); *err = -EINVAL; return NULL; }
	detached_link(m);
	return m;
}

static vfs_mount_t *vfs_mount_clone_detached_at(vfs_dentry_t *d, unsigned long flags);

/* open_tree(OPEN_TREE_CLONE): the tree at path as a detached bind. Mounts are
 * kept per dentry, so those below it show through it, recursive or not (as
 * mount --bind here). */
vfs_mount_t *vfs_mount_clone_detached(const char *path, unsigned long flags)
{
	vfs_dentry_t *d = vfs_dentry_resolve_kept(path);
	if (!d) return NULL;
	vfs_mount_t *m = d->inode ? vfs_mount_clone_detached_at(d, flags) : NULL;
	vfs_dentry_unpin(d);
	return m;
}

static vfs_mount_t *vfs_mount_clone_detached_at(vfs_dentry_t *d, unsigned long flags)
{
	vfs_mount_t *m = kmalloc(sizeof(*m));
	if (!m) return NULL;
	memset(m, 0, sizeof(*m));
	bind_type_from(m, d);
	m->flags = flags;
	if (mount_hold_tree(m, d)) { kfree(m); return NULL; }
	uint64_t f = spin_lock_irq(&vfs_lock);
	mnt_prop_bind_from(m, mnt_prop_holder(current_mnt_ns(), d, 0, m));
	spin_unlock_irq(&vfs_lock, f);
	detached_link(m);
	return m;
}

vfs_mount_t *vfs_mount_clone_detached_of(vfs_mount_t *m, int *err)
{
	vfs_dentry_t *d = mount_root_of(m);
	vfs_mount_t *c = d ? vfs_mount_clone_detached_at(d, m->flags) : NULL;
	*err = c ? 0 : d ? -ENOMEM : -EINVAL;
	return c;
}

void vfs_mount_hold(vfs_mount_t *m)
{
	uint64_t f = spin_lock_irq(&vfs_lock);
	m->files++;
	spin_unlock_irq(&vfs_lock, f);
}

void vfs_mount_put(vfs_mount_t *m)
{
	mount_unhold(m);
}

void vfs_mount_ctx_hold(vfs_mount_t *m)
{
	uint64_t f = spin_lock_irq(&vfs_lock);
	m->ctx_holds++;
	spin_unlock_irq(&vfs_lock, f);
}

void vfs_mount_ctx_put(vfs_mount_t *m)
{
	uint64_t f = spin_lock_irq(&vfs_lock);
	m->ctx_holds--;
	spin_unlock_irq(&vfs_lock, f);
	mount_unhold(m);
}

/* the last holder of a mount never attached: its filesystem goes, as umount */
static void mount_detached_drop(vfs_mount_t *m)
{
	uint64_t f = spin_lock_irq(&vfs_lock);
	if (!m->detached || m->files) { spin_unlock_irq(&vfs_lock, f); return; }   /* attached meanwhile */
	detached_unlink(m);
	m->left = 1;
	if (m->pin_root && m->root) vfs_dentry_unpin_locked(m->root);   /* the clone's hold on its tree */
	void (*kill_sb)(void *) = m->kill_sb;
	void *priv = m->priv;
	spin_unlock_irq(&vfs_lock, f);
	if (kill_sb) kill_sb(priv);
	mount_free(m);
}

/* An O_PATH directory fd on m's root, holding m (fsmount's and open_tree's result) */
int vfs_mount_fd(vfs_mount_t *m, int cloexec)
{
	process_t *p = task_current();
	vfs_dentry_t *top = mount_root_of(m);
	if (!p || !p->fds || !top || !top->inode) return -EINVAL;
	walk_mnts_t ms;
	memset(&ms, 0, sizeof ms);
	int flags = O_PATH | (S_ISDIR(top->inode->mode) ? O_DIRECTORY : 0);
	vfs_file_t *f;
	int r = open_file(&f, top, top->inode, flags, m->flags, 1, 0, "/", NULL, &ms, 0, m);
	return r ? r : fd_install(p->fds, f, cloexec);
}

static int vfs_mount_attach_at(vfs_mount_t *m, vfs_dentry_t *mp, uint32_t ctx, const char *target);

/* move_mount() of a detached mount onto target (an absolute, resolved path):
 * into the caller's table, as mount(2) would have put it. */
int vfs_mount_attach(vfs_mount_t *m, const char *target)
{
	uint32_t ctx;
	vfs_dentry_t *mp = resolve_ctx_keep(target, &ctx, 1);
	if (!mp) return -ENOENT;
	int r = vfs_mount_attach_at(m, mp, ctx, target);
	vfs_dentry_unpin(mp);
	return r;
}

static int vfs_mount_attach_at(vfs_mount_t *m, vfs_dentry_t *mp, uint32_t ctx, const char *target)
{
	if (!mp->inode) return -ENOENT;
	vfs_dentry_t *top = mount_root_of(m);
	if (!top) return -EINVAL;   /* attached and unmounted meanwhile */
	if (S_ISDIR(top->inode->mode) != S_ISDIR(mp->inode->mode)) return -ENOTDIR;
	mnt_namespace_t *ns = current_mnt_ns();
	uint64_t f = spin_lock_irq(&vfs_lock);
	if (!m->detached || !mountpoint_ours(ns, mp, ctx, m)) {   /* attached already, or nowhere to go */
		spin_unlock_irq(&vfs_lock, f);
		return -EINVAL;
	}
	detached_unlink(m);
	m->under_id = ctx;
	m->mountpoint = mp;
	m->orig_inode = mp->inode;
	mp->pins++;
	size_t i = 0;
	for (; target[i] && i < sizeof m->mnt_path - 1; i++) m->mnt_path[i] = target[i];
	m->mnt_path[i] = 0;
	m->path_root = my_root();
	m->next = ns->mounts;
	ns->mounts = m;
	mnt_prop_attach(ns, m);
	spin_unlock_irq(&vfs_lock, f);
	vfs_mounts_changed_in(ns);
	return 0;
}

/* The mount whose root path is in the caller's namespace, held (vfs_mount_put) */
vfs_mount_t *vfs_mount_rooted(const char *path)
{
	mount_spot_t s = resolve_spot(path);
	if (!s.top) return NULL;
	uint64_t f = spin_lock_irq(&vfs_lock);
	vfs_mount_t *m = mount_at_spot(path, s);
	if (m) m->files++;
	spin_unlock_irq(&vfs_lock, f);
	return m;
}

/* mount_setattr / fsconfig(RECONFIGURE): the mount flags set and cleared, as a
 * remount: read-only is EBUSY while a file through it is open for writing,
 * and a mount locked read-only stays so. */
int vfs_mount_remount_opts(vfs_mount_t *m, const char *opts)
{
	uint64_t f = spin_lock_irq(&vfs_lock);
	int r = m->remount_sb && !m->left ? m->remount_sb(m->priv, opts) : 0;   /* unmounted: nothing shows it */
	spin_unlock_irq(&vfs_lock, f);
	return r;
}

int vfs_mount_set_flags(vfs_mount_t *m, unsigned long set, unsigned long clr)
{
	uint64_t f = spin_lock_irq(&vfs_lock);
	if ((set & MS_RDONLY) && !(m->flags & MS_RDONLY) && __atomic_load_n(&m->writers, __ATOMIC_ACQUIRE)) {
		spin_unlock_irq(&vfs_lock, f);
		return -EBUSY;
	}
	m->flags = (m->flags & ~clr) | set | (m->ro_lock ? MS_RDONLY : 0);
	spin_unlock_irq(&vfs_lock, f);
	return 0;
}

/* mount_setattr(AT_RECURSIVE): m and every mount of the caller's namespace
 * below it, all or none (a read-only one with a writer is EBUSY first) */
int vfs_mount_set_flags_below(vfs_mount_t *m, unsigned long set, unsigned long clr)
{
	mnt_namespace_t *ns = current_mnt_ns();
	size_t l = strlen(m->mnt_path);
	uint64_t f = spin_lock_irq(&vfs_lock);
	for (int pass = 0; pass < 2; pass++) {
		for (vfs_mount_t *o = ns->mounts; o; o = o->next) {
			int below = o == m || (l && strncmp(o->mnt_path, m->mnt_path, l) == 0 &&
			                       (o->mnt_path[l] == '/' || (l == 1 && m->mnt_path[0] == '/')));
			if (!below) continue;
			if (pass == 0) {
				if ((set & MS_RDONLY) && !(o->flags & MS_RDONLY) && __atomic_load_n(&o->writers, __ATOMIC_ACQUIRE)) {
					spin_unlock_irq(&vfs_lock, f);
					return -EBUSY;
				}
			} else {
				o->flags = (o->flags & ~clr) | set | (o->ro_lock ? MS_RDONLY : 0);
			}
		}
	}
	spin_unlock_irq(&vfs_lock, f);
	return 0;
}

/* The mount pivot_root makes "/": when it is a bind of a tree (systemd binds
 * "/" at a staging place, builds the service's mounts through it, then
 * pivot_root(".", ".")), the mounts made through it (under_id) must stay seen
 * from the new root, whose dentry may be the boot root's own: it becomes the
 * namespace's root view (walk_root_binds). With put_old the new root itself
 * the old root lies on top of the new one, as Linux stacks it: first in the
 * table, so umount(".") takes it and leaves the new root. Caller holds
 * vfs_lock. */
static void pivot_view(mnt_namespace_t *ns, const void *old_root, const void *new_root,
                       const char *knew, int stacked)
{
	vfs_mount_t *r = mount_at_spot(knew, (mount_spot_t){ (vfs_dentry_t *)new_root, 0, 1 });
	ns->root_view = r && r->pin_root && r->mountpoint && r->root != r->mountpoint ? r->mnt_id : 0;
	if (!stacked || !r) return;
	vfs_mount_t **pp = &ns->mounts;
	while (*pp) {
		vfs_mount_t *m = *pp;
		if (m != r && m->root == old_root && pp != &ns->mounts) {
			*pp = m->next;
			m->next = ns->mounts;
			ns->mounts = m;
			continue;
		}
		pp = &m->next;
	}
}

/* Linux pivot_root: the new root's mount becomes "/" and the old root's tree
 * goes to put_old. The mounts whose paths were written from old_root follow:
 * those at or below knew lose that prefix, the rest gain put_old's place under
 * the new root (none when put_old is new_root itself, as pivot_root(".", ".")
 * leaves the old tree stacked on "/"). */
void vfs_pivot_paths(const void *old_root, const void *new_root, const char *knew, const char *kold)
{
	if (!old_root) old_root = root_dentry;   /* no root of its own: the boot root */
	size_t nl = strlen(knew);
	if (nl == 1) nl = 0;                    /* knew "/": nothing to strip */
	const char *q = kold + nl;              /* put_old as the new root names it */
	size_t ql = strlen(q);
	mnt_namespace_t *ns = current_mnt_ns();
	uint64_t f = spin_lock_irq(&vfs_lock);
	pivot_view(ns, old_root, new_root, knew, !ql);
	for (vfs_mount_t *m = ns->mounts; m; m = m->next) {
		if (m->path_root != old_root || m->mnt_path[0] != '/') continue;
		char *p = m->mnt_path;
		size_t pl = strlen(p);
		if (strncmp(p, knew, nl) == 0 && (p[nl] == '/' || p[nl] == '\0')) {
			if (pl == nl) { p[0] = '/'; p[1] = '\0'; }
			else memmove(p, p + nl, pl - nl + 1);
		} else if (ql && ql + pl < sizeof m->mnt_path) {
			if (pl == 1) p[0] = '\0', pl = 0;    /* "/" under put_old is put_old */
			memmove(p + ql, p, pl + 1);
			memcpy(p, q, ql);
		}
		m->path_root = new_root;
	}
	spin_unlock_irq(&vfs_lock, f);
	vfs_mounts_changed();
}

vfs_dentry_t *vfs_follow_in(mnt_namespace_t *ns, vfs_dentry_t *d)
{
	uint64_t f = spin_lock_irq(&vfs_lock);
	d = follow_mounts_in(ns, d);
	spin_unlock_irq(&vfs_lock, f);
	return d;
}

/* A mount table holding only root. Claiming root as a mount with no mountpoint
 * adds no path, but makes flags reach everything below it through
 * dentry_mnt_flags, and leaving the creator's mounts out hides all of them. */
mnt_namespace_t *mnt_ns_rooted(vfs_dentry_t *root, unsigned long flags)
{
	mnt_namespace_t *ns = kmalloc(sizeof(*ns));
	vfs_mount_t *m = kmalloc(sizeof(*m));
	if (!ns || !m) { kfree(ns); kfree(m); return NULL; }
	memset(m, 0, sizeof(*m));
	memcpy(m->fstype_name, "rootfs", 7);
	m->fstype   = m->fstype_name;
	m->flags    = flags;
	if (mount_hold_tree(m, root)) { kfree(ns); kfree(m); return NULL; }
	m->mnt_path[0] = '/';
	ns->refcount = 1;
	ns->inum     = ns_inum_alloc();
	ns->mounts   = m;
	ns->event    = 0;
	poll_src_init(&ns->changed);
	ns->root     = vfs_root_get(root) ? root : NULL;
	ns->owner    = NULL;
	ns->root_view = 0;
	uint64_t f = spin_lock_irq(&vfs_lock);
	mnt_ns_link(ns);
	spin_unlock_irq(&vfs_lock, f);
	return ns;
}

/* The mount of the caller's namespace whose filesystem root is d, if it hangs
 * on a mountpoint (caller holds vfs_lock) */
static vfs_mount_t *mount_rooted_at(vfs_dentry_t *d)
{
	for (vfs_mount_t *m = current_mnt_ns()->mounts; m; m = m->next)
		if (m->root == d && m->mountpoint && m->mountpoint != d) return m;
	return NULL;
}

/* Reconstruct a dentry's absolute path by walking parents (caller holds
 * vfs_lock), across mounts: a filesystem's root goes on at the mountpoint it
 * covers, as Linux's d_path does. It stopped there: a mount on /tmp/a (inside
 * the tmpfs on /tmp) read as "/a", and /proc/mounts left it out. Root (no
 * parent, or self-parent) yields "/". */
static void dentry_abspath(vfs_dentry_t *d, char *out, size_t sz)
{
	vfs_dentry_t *chain[64];
	int n = 0;
	process_t *cur = task_current();
	vfs_dentry_t *c = d;
	for (int steps = 0; c && n < 64 && steps < 256; steps++) {
		if (cur && c == fs_root_of((struct process *)cur)) break;   /* nothing above it is visible */
		vfs_mount_t *m = mount_rooted_at(c);
		if (m) { c = m->mountpoint; continue; }    /* up into the filesystem it is mounted on */
		if (!c->parent || c->parent == c) break;   /* reached root */
		chain[n++] = c;
		c = c->parent;
	}
	if (n == 0) { if (sz > 1) { out[0] = '/'; out[1] = '\0'; } else if (sz) out[0] = '\0'; return; }
	size_t p = 0;
	for (int i = n - 1; i >= 0 && p + 1 < sz; i--) {
		out[p++] = '/';
		for (const char *nm = chain[i]->name; *nm && p + 1 < sz; nm++) out[p++] = *nm;
	}
	out[p < sz ? p : sz - 1] = '\0';
}

/* /proc/mounts: one line per mount in the caller's namespace —
 * "source mountpoint fstype rw 0 0". Source isn't tracked, so the fstype name
 * stands in (as it does for virtual filesystems on Linux). */
/* The root this task walks from: chroot and pivot_root move it off the boot root. */
static vfs_dentry_t *my_root(void)
{
	process_t *c = task_current();
	vfs_dentry_t *r = fs_root_of((struct process *)c);
	return r ? r : root_dentry;
}

/* Can the caller reach m at all? pivot_root and chroot move a task's root but
 * leave the old tree's mounts in the table, hanging from a root it cannot walk
 * to: after Fjord's rootsw pivoted to the disk, /proc/mounts listed /proc three
 * times and /dev, /sys twice. Up from the mountpoint, across the mounts it
 * hangs on, it must meet the caller's root. Caller holds vfs_lock. */
static int mount_reachable(vfs_mount_t *m)
{
	vfs_dentry_t *root = my_root();
	mnt_namespace_t *ns = current_mnt_ns();
	/* the mount each hangs on is told by its view too: a tree bound below
	 * itself has the root it hangs under for its own, and going by the root
	 * alone it was its own parent, round and round, and not listed */
	for (int steps = 0; m && steps < 512; steps++) {
		if (m->root == root || m->mountpoint == root) return 1;
		if (!m->mountpoint) return root == root_dentry;    /* hangs from the boot root */
		vfs_mount_t *up = mnt_prop_holder(ns, m->mountpoint, m->under_id, m);
		vfs_dentry_t *c = m->mountpoint;
		while (c != root && !(up && c == up->root) && c->parent && c->parent != c) c = c->parent;
		if (c == root) return 1;
		if (!up) return root == root_dentry;
		m = up;
	}
	return 0;
}

/* The position of a directory f just opened, which the walk ended on at d */
static struct vfs_dirpos *dirpos_new(vfs_dentry_t *d, const walk_mnts_t *ms)
{
	if (!d) return NULL;
	if (vfs_dentry_is_volatile(d)) d = NULL;
	if (!d && !ms->start) return NULL;
	struct vfs_dirpos *pos = kmalloc(sizeof(*pos) + sizeof(walk_mnt_t) * (size_t)ms->n);
	if (!pos) return NULL;
	if (!dentry_hold(d ? d : ms->start)) { kfree(pos); return NULL; }
	pos->d = d;
	pos->start = ms->start;
	pos->nmnt = ms->n;
	memcpy(pos->mnt, ms->mnt, sizeof(walk_mnt_t) * (size_t)ms->n);
	return pos;
}

/* c is the root of a mount pos came in through: its mountpoint stands for it
 * (name and parent). Only a mount still there counts; a stale entry is compared,
 * never followed. Caller holds vfs_lock. */
static vfs_dentry_t *dirpos_way_in(struct vfs_dirpos *pos, int *n, mnt_namespace_t *ns, vfs_dentry_t *c)
{
	while (*n && c == pos->mnt[*n - 1].root) {
		vfs_dentry_t *mp = pos->mnt[--*n].mp;
		for (vfs_mount_t *m = ns->mounts; m; m = m->next)
			if (m->mountpoint == mp && m->root == c) return mp;
	}
	return NULL;
}

/* the same, or c the root of any mount in ns */
static vfs_dentry_t *dirpos_mountpoint(struct vfs_dirpos *pos, int *n,
                                       mnt_namespace_t *ns, vfs_dentry_t *c)
{
	vfs_dentry_t *mp = dirpos_way_in(pos, n, ns, c);
	if (mp) return mp;
	if (c->pprev) return NULL;   /* in a child list: no mount's own root */
	for (vfs_mount_t *m = ns->mounts; m; m = m->next)
		if (m->root == c && m->mountpoint) return m->mountpoint;
	return NULL;
}

/* name in front of the path being built backwards at out + *at */
static int path_prepend(char *out, int *at, const char *name)
{
	int len = (int)strlen(name);
	if (*at - len - 1 < 0) return -ENAMETOOLONG;
	*at -= len;
	memcpy(out + *at, name, (size_t)len);
	out[--*at] = '/';
	return 0;
}

/* A directory not cached: its f->path, from the root it was opened under. That
 * is the caller's root as a rule (1: go by f->path); after a chroot it is the
 * start of the walk, above the new root. */
static int dirpos_by_path(vfs_file_t *f, vfs_dentry_t *root, char *out, vfs_dentry_t **top)
{
	vfs_dentry_t *s = f->at->start;
	if (s == root || f->path[0] != '/') return 1;
	if (s->retired) return -ENOENT;
	memcpy(out, f->path, strlen(f->path) + 1);
	*top = s;
	return 0;
}

/* Where the open directory f stands now (Linux: a dirfd lookup starts at the
 * directory, not at its name), written to out (PATH_MAX) as a path for this
 * task's walk: from its root when f lies below it; else (f was opened before a
 * chroot) from the top of the tree above f, which *top then names. 1: f has no
 * position (not a directory, or one the cache does not keep), go by f->path.
 * -2: removed. -36: too long. */
int vfs_file_dirpath(vfs_file_t *f, char *out, vfs_dentry_t **top)
{
	struct vfs_dirpos *pos = f->at;
	if (!pos) return 1;
	vfs_dentry_t *root = my_root();
	if (!pos->d) return dirpos_by_path(f, root, out, top);
	mnt_namespace_t *ns = current_mnt_ns();
	walk_begin();   /* the parents read below stay until this syscall ends */
	uint64_t fl = spin_lock_irq(&vfs_lock);
	vfs_dentry_t *root_top = follow_mounts(root), *c = pos->d, *mp;
	int n = pos->nmnt, at = PATH_MAX - 1, r = 0;
	out[at] = '\0';
	*top = NULL;
	for (int guard = 0; !r; guard++) {
		if (c->retired || guard > PATH_MAX / 2) r = -2;
		else if (at_task_root(c, root, root_top, pos->mnt, n)) break;
		else if ((mp = dirpos_mountpoint(pos, &n, ns, c))) c = mp;
		else if (!c->parent || c->parent == c) { *top = c; break; }
		else if (!(r = path_prepend(out, &at, c->name))) c = c->parent;
	}
	spin_unlock_irq(&vfs_lock, fl);
	if (r) return r;
	if (at == PATH_MAX - 1) out[--at] = '/';
	memmove(out, out + at, (size_t)(PATH_MAX - at));
	return 0;
}

/* ── /proc/mounts and mountinfo ── */

static size_t vfs_proc_mtab(char *buf, size_t sz, int info);

typedef struct { char *buf; size_t sz, pos; } mtab_out_t;

static void mt_put(mtab_out_t *o, const char *s)
{
	for (; *s && o->pos + 1 < o->sz; s++) o->buf[o->pos++] = *s;
}
/* a name as Linux's mangle() writes it: space, tab, newline and backslash
 * as three octal digits, so a field never splits */
static void mt_put_esc(mtab_out_t *o, const char *s)
{
	for (; *s && o->pos + 4 < o->sz; s++) {
		char c = *s;
		if (c == ' ' || c == '\t' || c == '\n' || c == '\\') {
			o->buf[o->pos++] = '\\';
			o->buf[o->pos++] = (char)('0' + ((c >> 6) & 7));
			o->buf[o->pos++] = (char)('0' + ((c >> 3) & 7));
			o->buf[o->pos++] = (char)('0' + (c & 7));
		} else {
			o->buf[o->pos++] = c;
		}
	}
}
static void mt_put_u(mtab_out_t *o, uint64_t v)
{
	char t[24];
	int n = 0;
	do { t[n++] = (char)('0' + v % 10); v /= 10; } while (v);
	while (n && o->pos + 1 < o->sz) o->buf[o->pos++] = t[--n];
}
/* the per-mount options, as Linux's show_mnt_opts with show_type's atime
 * default: ro|rw, then nosuid, nodev, noexec, the atime mode */
static void mt_put_opts(mtab_out_t *o, unsigned long fl)
{
	mt_put(o, fl & MS_RDONLY ? "ro" : "rw");
	if (fl & MS_NOSUID) mt_put(o, ",nosuid");
	if (fl & MS_NODEV)  mt_put(o, ",nodev");
	if (fl & MS_NOEXEC) mt_put(o, ",noexec");
	if (fl & MS_NOSYMFOLLOW) mt_put(o, ",nosymfollow");
	if (fl & MS_NOATIME) mt_put(o, ",noatime");
	if (fl & MS_NODIRATIME) mt_put(o, ",nodiratime");
	if (!(fl & (MS_NOATIME | MS_STRICTATIME))) mt_put(o, ",relatime");
}

/* the filesystem's own options, as Linux's show_options */
static void mt_put_sb(mtab_out_t *o, const vfs_mount_t *m)
{
	if (m->sb_ops && m->sb_ops->show && o->pos + 1 < o->sz)
		o->pos += m->sb_ops->show(m->priv, o->buf + o->pos, o->sz - o->pos);
}

/* mountinfo's optional fields: the peer group, the master, the nearest group
 * up the masters that this namespace has (when not the master itself), and
 * unbindable */
static void mt_put_prop(mtab_out_t *o, mnt_namespace_t *ns, const vfs_mount_t *m)
{
	if (m->prop_group) { mt_put(o, " shared:"); mt_put_u(o, m->prop_group); }
	if (m->prop_master) {
		mt_put(o, " master:"); mt_put_u(o, m->prop_master);
		uint32_t dom = mnt_prop_dominating(ns, m);
		if (dom && dom != m->prop_master) { mt_put(o, " propagate_from:"); mt_put_u(o, dom); }
	}
	if (m->unbindable) mt_put(o, " unbindable");
}

/* Where m appears to this task, in path (256); 0: not shown here. Caller
 * holds vfs_lock. */
static int mount_shown_at(vfs_mount_t *m, char *path)
{
	if (m->root == root_dentry && my_root() != root_dentry) return 0;   /* outside this root */
	if (!mount_reachable(m)) return 0;
	/* where it was mounted, as the task that mounted it named it, for the tasks
	 * that share its root: its dentry is also below every bind of a tree that
	 * holds it (mount --rbind / /stage, then a mount on /stage/proc/sys shows
	 * there, as on Linux, not at /proc/sys) */
	if (m->path_root && m->path_root == my_root() && m->mnt_path[0] == '/') {
		memcpy(path, m->mnt_path, 256);
		path[255] = '\0';
		return 1;
	}
	if (m->root == my_root() || (m->mountpoint && m->mountpoint == my_root())) { path[0] = '/'; path[1] = '\0'; }   /* what pivot_root made the root */
	else if (!m->mountpoint) memcpy(path, m->mnt_path, 256);
	else                dentry_abspath(m->mountpoint, path, 256);
	return !(path[0] == '/' && path[1] == '/');   /* hangs from a root left behind */
}

/* the mount whose tree holds m's mountpoint (its own ID for the root) */
static uint32_t mount_parent_id(mnt_namespace_t *ns, vfs_mount_t *m)
{
	for (vfs_dentry_t *d = m->mountpoint; d; d = d->parent == d ? NULL : d->parent)
		for (vfs_mount_t *i = ns->mounts; i; i = i->next)
			if (i != m && i->root == d) return i->mnt_id;
	return m->mnt_id;
}

/* /proc/mounts: "source mountpoint type options 0 0", oldest first as Linux
 * lists them (the table keeps the newest first) */
size_t vfs_proc_mounts(char *buf, size_t sz)
{
	return vfs_proc_mtab(buf, sz, 0);
}

/* /proc/PID/mountinfo (Documentation/filesystems/proc.rst 3.5): "ID parent
 * MAJ:MIN root mountpoint options - type source superoptions" */
size_t vfs_proc_mountinfo(char *buf, size_t sz)
{
	return vfs_proc_mtab(buf, sz, 1);
}

static size_t vfs_proc_mtab(char *buf, size_t sz, int info)
{
	mnt_namespace_t *mns = current_mnt_ns();
	mtab_out_t o = { buf, sz, 0 };
	uint64_t f = spin_lock_irq(&vfs_lock);
	int n = 0;
	for (vfs_mount_t *m = mns->mounts; m; m = m->next) n++;
	/* oldest first: the n-th from the end each time (tables are short) */
	for (int k = n - 1; k >= 0; k--) {
		vfs_mount_t *m = mns->mounts;
		for (int j = 0; j < k; j++) m = m->next;
		char path[256];
		if (!mount_shown_at(m, path)) continue;
		const char *fs = m->fstype ? m->fstype : "none";
		const char *src = m->source[0] ? m->source : fs;
		if (info) {
			mt_put_u(&o, m->mnt_id); mt_put(&o, " ");
			mt_put_u(&o, mount_parent_id(mns, m)); mt_put(&o, " ");
			mt_put_u(&o, sdev_major(m->sdev)); mt_put(&o, ":");
			mt_put_u(&o, sdev_minor(m->sdev)); mt_put(&o, " / ");
			mt_put_esc(&o, path); mt_put(&o, " ");
			mt_put_opts(&o, m->flags);
			mt_put_prop(&o, mns, m);
			mt_put(&o, " - "); mt_put(&o, fs); mt_put(&o, " ");
			mt_put_esc(&o, src);
			mt_put(&o, m->flags & MS_RDONLY ? " ro" : " rw");
			mt_put_sb(&o, m);
			mt_put(&o, "\n");
		} else {
			mt_put_esc(&o, src); mt_put(&o, " ");
			mt_put_esc(&o, path); mt_put(&o, " ");
			mt_put(&o, fs); mt_put(&o, " ");
			mt_put_opts(&o, m->flags);
			mt_put_sb(&o, m);
			mt_put(&o, " 0 0\n");
		}
	}
	spin_unlock_irq(&vfs_lock, f);
	return o.pos;
}

static vfs_mount_t *mount_by_id_locked(mnt_namespace_t *ns, uint32_t id)
{
	for (vfs_mount_t *m = ns->mounts; m; m = m->next)
		if (m->mnt_id == id) return m;
	return NULL;
}

int vfs_mount_stat(uint32_t id, vfs_mount_stat_t *out)
{
	mnt_namespace_t *ns = current_mnt_ns();
	memset(out, 0, sizeof *out);
	uint64_t f = spin_lock_irq(&vfs_lock);
	vfs_mount_t *m = mount_by_id_locked(ns, id);
	if (m) {
		out->mnt_id = m->mnt_id;
		out->parent_id = mount_parent_id(ns, m);
		out->sdev = m->sdev;
		out->flags = m->flags;
		out->shown = mount_shown_at(m, out->point);
		if (!out->shown) out->point[0] = '\0';
		strncpy(out->fstype, m->fstype ? m->fstype : "none", sizeof out->fstype - 1);
		strncpy(out->source, m->source[0] ? m->source : out->fstype, sizeof out->source - 1);
		out->peer_group     = m->prop_group;
		out->master         = m->prop_master;
		out->propagate_from = mnt_prop_dominating(ns, m);
		out->unbindable     = m->unbindable;
	}
	spin_unlock_irq(&vfs_lock, f);
	return m ? 0 : -ENOENT;
}

/* Is m below the mount with ID top? Its parents are followed up to the root,
 * at most once per mount of the table (a loop cannot hold the walk). */
static int mount_below_locked(mnt_namespace_t *ns, vfs_mount_t *m, uint32_t top, int count)
{
	for (int hops = 0; m && hops < count; hops++) {
		uint32_t up = mount_parent_id(ns, m);
		if (up == m->mnt_id) return 0;   /* the root */
		if (up == top) return 1;
		m = mount_by_id_locked(ns, up);
	}
	return 0;
}

long vfs_mount_list(uint32_t top, uint32_t *ids, size_t cap)
{
	mnt_namespace_t *ns = current_mnt_ns();
	uint64_t f = spin_lock_irq(&vfs_lock);
	if (top && !mount_by_id_locked(ns, top)) { spin_unlock_irq(&vfs_lock, f); return -ENOENT; }
	int count = 0;
	for (vfs_mount_t *m = ns->mounts; m; m = m->next) count++;
	long n = 0;
	for (vfs_mount_t *m = ns->mounts; m; m = m->next) {
		char path[256];
		if (top ? m->mnt_id == top || !mount_below_locked(ns, m, top, count) : !mount_shown_at(m, path))
			continue;
		if ((size_t)n < cap) ids[n] = m->mnt_id;
		n++;
	}
	spin_unlock_irq(&vfs_lock, f);
	return n;
}

/* The mount covering path by its text: the one whose mountpoint is the
 * longest prefix. Only for a path no walk reaches. */
static const char *path_fstype_by_prefix(const char *path)
{
	if (!path || path[0] != '/') return "ramfs";
	mnt_namespace_t *mns = current_mnt_ns();
	uint64_t f = spin_lock_irq(&vfs_lock);
	const char *best = "ramfs";
	size_t bestlen = 0;
	for (vfs_mount_t *m = mns->mounts; m; m = m->next) {
		if (m->root == root_dentry && my_root() != root_dentry) continue;   /* outside this root */
		char mp[256];
		if (!m->mountpoint || m->root == my_root() || m->mountpoint == my_root()) { mp[0] = '/'; mp[1] = '\0'; }
		else                  dentry_abspath(m->mountpoint, mp, sizeof(mp));
		size_t l = strlen(mp);
		if (l == 0) continue;
		if (strncmp(path, mp, l) != 0) continue;
		/* mp must end at a path boundary (or be the root "/") */
		if (l > 1 && path[l] != '/' && path[l] != '\0') continue;
		if (l >= bestlen) { bestlen = l; best = m->fstype ? m->fstype : "ramfs"; }
	}
	spin_unlock_irq(&vfs_lock, f);
	return best;
}

/* The fstype of the mount d's tree belongs to: the mount whose root is d or
 * the nearest ancestor of d, in the caller's namespace. Caller holds vfs_lock. */
static const char *dentry_fstype_locked(vfs_dentry_t *d)
{
	mnt_namespace_t *ns = current_mnt_ns();
	for (; d; d = d->parent)
		for (vfs_mount_t *m = ns->mounts; m; m = m->next)
			if (m->root == d) return m->fstype ? m->fstype : "ramfs";
	return NULL;
}

/* fstype of the mount an absolute path's walk ends in (statfs(2)), as Linux
 * takes it from path->mnt. Matching mountpoints against the path's text broke
 * where those texts no longer match the walk: in systemd's sandbox (a bind of
 * "/" and pivot_root) every /sys path read as the root's ext4, and udev, which
 * checks that a device is on sysfs, refused every input device, so Xorg got no
 * keyboard or mouse. */
const char *vfs_path_fstype(const char *path)
{
	if (!path || path[0] != '/') return "ramfs";
	vfs_dentry_t *d = vfs_dentry_resolve(path);
	const char *fs = NULL;
	if (d) {
		uint64_t f = spin_lock_irq(&vfs_lock);
		fs = dentry_fstype_locked(d);
		spin_unlock_irq(&vfs_lock, f);
	}
	return fs ? fs : path_fstype_by_prefix(path);
}

/* fstype of the mount a file was opened through (fstatfs(2), Linux's
 * file->f_path.mnt); NULL when it was opened through none */
const char *vfs_file_fstype(vfs_file_t *f)
{
	if (!f || !f->mnt) return NULL;
	uint64_t fl = spin_lock_irq(&vfs_lock);
	const char *fs = f->mnt->fstype ? f->mnt->fstype : "ramfs";
	spin_unlock_irq(&vfs_lock, fl);
	return fs;
}

/* The entry of the caller's table that s, where path ends, is the root of. NULL:
 * none, though the same directory may be one's root elsewhere (a bind's source).
 * For the caller's own root, the one mounted at path, else the newest: a bind of
 * "/" at a staging directory shows the same root as "/" itself. Caller holds
 * vfs_lock. */
static vfs_mount_t *mount_at_spot(const char *path, mount_spot_t s)
{
	vfs_mount_t *newest = NULL;
	for (vfs_mount_t *m = s.id || s.home ? current_mnt_ns()->mounts : NULL; m; m = m->next) {
		if (m->root != s.top || (s.id && m->mnt_id != s.id)) continue;
		if (s.id || strcmp(m->mnt_path[0] ? m->mnt_path : "/", path) == 0) return m;
		if (!newest) newest = m;
	}
	return newest;
}

/* MS_* of the mount an absolute path reaches. */
unsigned long vfs_path_mnt_flags(const char *path)
{
	if (!path || path[0] != '/') return 0;
	unsigned long fl = 0;
	vfs_dentry_t *d = resolve_walk(path, &fl);
	if (vfs_dentry_is_volatile(d)) vfs_inode_free(d->inode);
	return fl;
}

/* MS_* of the mount the directory holding path's last name is on: where an
 * unlink, rmdir or a change to a symlink itself lands (not what it names, and
 * not a filesystem mounted on it). */
unsigned long vfs_parent_mnt_flags(const char *path)
{
	const char *name;
	char *dir = vfs_parent_alloc(path, &name);
	if (!dir) return 0;
	unsigned long fl = vfs_path_mnt_flags(dir);
	kfree(dir);
	return fl;
}

int vfs_remount(const char *path, unsigned long flags, const char *opts)
{
	if (!path || path[0] != '/') return -EINVAL;
	mount_spot_t s = resolve_spot(path);
	uint64_t f = spin_lock_irq(&vfs_lock);
	/* Linux do_remount: the path must be a mount's root, not a directory
	 * inside one (LTP mount02 remounted a plain folder) */
	vfs_mount_t *m = mount_at_spot(path, s);
	if (m && m->ro_lock == MNT_RO_FS && !(flags & (MS_RDONLY | MS_BIND))) {
		spin_unlock_irq(&vfs_lock, f);
		return -EROFS;
	}
	/* Linux sb_prepare_remount_readonly: not while a file of that filesystem is
	 * open for writing, through this entry or another showing it (LTP mount02).
	 * MS_BIND changes this entry alone (Linux mnt_make_readonly): only files
	 * opened through it count. systemd makes /proc/sys read-only that way while
	 * other /proc files are open for writing. */
	if (m && (flags & MS_RDONLY) && !(m->flags & MS_RDONLY)) {
		uint32_t w = 0;
		for (vfs_mount_t *o = current_mnt_ns()->mounts; o; o = o->next)
			if (o == m || (!(flags & MS_BIND) && m->sdev && o->sdev == m->sdev))
				w += __atomic_load_n(&o->writers, __ATOMIC_ACQUIRE);
		if (w) { spin_unlock_irq(&vfs_lock, f); return -EBUSY; }
	}
	/* the filesystem's own options, but not for one mount entry alone (MS_BIND) */
	if (m && opts && !(flags & MS_BIND) && m->remount_sb) {
		int r = m->remount_sb(m->priv, opts);
		if (r) { spin_unlock_irq(&vfs_lock, f); return r; }
	}
	/* as Linux do_remount: what the mount keeps of the flags, the atime ones
	 * left as they were when none is given */
	if (m) m->flags = (flags & MS_ATIME_MASK ? mnt_flags_of(flags) : (flags & MS_KEPT & ~MS_ATIME_MASK) | (m->flags & MS_ATIME_MASK))
	                | (m->ro_lock ? MS_RDONLY : 0);
	spin_unlock_irq(&vfs_lock, f);
	return m ? 0 : -22;
}

/* Per-filesystem statfs: filesystems that track real block/inode usage
 * (tmpfs, ext2/4) supply iops->statfs; returns <0 if the fs has no op, so the
 * caller falls back to nominal counts. */
int vfs_statfs_inode(vfs_inode_t *in, vfs_statfs_t *out)
{
	if (!in || !in->iops || !in->iops->statfs) return -ENOSYS;
	return in->iops->statfs(in, out);
}

int vfs_statfs_path(const char *path, vfs_statfs_t *out)
{
	vfs_dentry_t *d = vfs_dentry_resolve(path);
	if (!d || !d->inode) return -ENOENT;
	return vfs_statfs_inode(d->inode, out);
}

/* statfs of the filesystem a mount of this namespace numbers sdev (the st_dev
 * minor). -EINVAL: no mount has it. A filesystem with no statfs op leaves out
 * zeroed and the call still succeeds. */
int vfs_statfs_sdev(uint32_t sdev, vfs_statfs_t *out)
{
	mnt_namespace_t *ns = current_mnt_ns();
	vfs_mount_t *hit = NULL;
	walk_begin();   /* a lazy umount takes it all the same: its root stays until we are done */
	uint64_t f = spin_lock_irq(&vfs_lock);
	for (vfs_mount_t *m = ns->mounts; m; m = m->next)
		if (m->sdev == sdev) { hit = m; m->files++; break; }   /* held: umount is EBUSY meanwhile */
	spin_unlock_irq(&vfs_lock, f);
	if (!hit) return -EINVAL;
	memset(out, 0, sizeof(*out));
	if (hit->root && hit->root->inode) vfs_statfs_inode(hit->root->inode, out);
	mount_unhold(hit);
	return 0;
}

/* The type of the disk-backed filesystem mounted from block device sdev
 * (SDEV_MKDEV), copied to out: 0, or -ENODEV when none is (Linux
 * user_get_super finds no superblock). */
int vfs_sdev_fstype(uint32_t sdev, char *out, size_t n)
{
	mnt_namespace_t *ns = current_mnt_ns();
	int r = -ENODEV;
	uint64_t f = spin_lock_irq(&vfs_lock);
	for (vfs_mount_t *m = ns->mounts; m; m = m->next)
		if (m->bdev && m->sdev == sdev) {
			strncpy(out, m->fstype ? m->fstype : "", n - 1);
			out[n - 1] = 0;
			r = 0;
			break;
		}
	spin_unlock_irq(&vfs_lock, f);
	return r;
}

/* The change count is per mount namespace, as Linux's ns->event: a mount in
 * one namespace is no event for the others. With one count for all, every
 * service systemd started in its own namespace woke PID 1's mountinfo watch,
 * which re-read the table without end and never finished starting units. */
void vfs_mounts_changed_in(mnt_namespace_t *ns)
{
	if (!ns) return;
	__atomic_add_fetch(&ns->event, 1, __ATOMIC_RELAXED);
	poll_src_wake(&ns->changed, POLLPRI | POLLERR);
}
void vfs_mounts_changed(void) { vfs_mounts_changed_in(current_mnt_ns()); }

/* Add d (1 or -1) to the pins that other tables' copies of this table's
 * mounts hold (the same root on the same mountpoint, as unshare and clone
 * copy them), for a moment under vfs_lock. A mount only another table has,
 * such as a sealed session's view (asess) built on a directory here, counts:
 * the host may not pull the tree from under it. */
static void others_hold(mnt_namespace_t *mine, int d)
{
	for (mnt_namespace_t *ns = &init_mnt_ns; ns; ns = ns->ns_next) {
		if (ns == mine) continue;
		for (vfs_mount_t *o = ns->mounts; o; o = o->next) {
			int copy = 0;
			for (vfs_mount_t *m = mine->mounts; m && !copy; m = m->next)
				copy = m->root == o->root && m->mountpoint == o->mountpoint;
			if (!copy) continue;
			if (o->mountpoint) o->mountpoint->pins += (uint32_t)d;
			if (o->pin_root && o->root) o->root->pins += (uint32_t)d;
		}
	}
}

/* detach (umount -l, MNT_DETACH): the entry leaves the table though files are
 * open through it or the filesystem is in use; they keep what they hold and the
 * last close frees the entry (the filesystems already outlive kill_sb while an
 * inode is open). A tree still pinned (a cwd, a mount below) stays EBUSY even so:
 * Linux would detach it whole. */
static int umount_one(const char *path, int detach, int expire)
{
	if (!path || path[0] != '/') return -EINVAL;

	/* resolve follows the mount, so this is the mounted root dentry */
	mount_spot_t spot = resolve_spot(path);
	vfs_dentry_t *root = spot.top;
	if (!root) return -ENOENT;
	mnt_namespace_t *mns = current_mnt_ns();
	/* A chroot sits in this tree: busy, unless the entry to go is one of two
	 * showing it (a bind of the root, as systemd's mount_switch_root leaves
	 * after pivot_root(".", ".") and then detaches): the tree stays mounted
	 * through the other, the roots in it stay reachable. */
	uint64_t f = spin_lock_irq(&vfs_lock);
	int shown = 0;
	for (vfs_mount_t *o = mns->mounts; o && shown < 2; o = o->next)
		if (o->root == root) shown++;
	spin_unlock_irq(&vfs_lock, f);
	if (shown < 2 && proc_root_under(root)) return -EBUSY;

	f = spin_lock_irq(&vfs_lock);
	vfs_mount_t *mnt = mount_at_spot(path, spot), *prev = NULL;
	if (!mnt) { spin_unlock_irq(&vfs_lock, f); return -EINVAL; }
	for (vfs_mount_t *m = mns->mounts; m != mnt; m = m->next) prev = m;
	/* a bind holds its own root pinned, and a directory bound onto itself is
	 * its own mount point too: neither hold is a user of the tree */
	int self = mnt->mountpoint == root;
	if (mnt->pin_root) root->pins--;
	if (self) root->pins--;
	/* the mounts and cwds in a tree another entry shows stay with that entry,
	 * and another namespace's copies are that namespace's own mounts (Linux
	 * counts each vfsmount): its copies of this table's binds and mounts do
	 * not hold this table's entry. systemd-machine-id-commit unmounts the
	 * /etc/machine-id bind in a namespace of its own and got EBUSY. */
	others_hold(mns, -1);
	int busy = shown < 2 && dentry_tree_pinned(root);
	others_hold(mns, 1);
	if (mnt->pin_root) root->pins++;
	if (self) root->pins++;
	/* open files and mapped pages; the boot root's state outlives its entry.
	 * Not for a bind (pin_root): what busy() counts is the whole filesystem's,
	 * open through any entry; a bind is busy only through its own (files and
	 * pins above), as Linux counts the vfsmount. A bind of the root disk could
	 * never be unmounted (LTP mount06, fanotify21 left theirs behind). */
	if (!busy && !detach && mnt->busy && !mnt->pin_root && root != root_dentry) busy = mnt->busy(mnt->priv);
	/* a file opened through this entry (Linux: the vfsmount is held), whichever
	 * other entries show the same filesystem */
	if (!busy && !detach && mnt->files > mnt->ctx_holds && root != root_dentry) busy = 1;
	if (busy) { spin_unlock_irq(&vfs_lock, f); return -EBUSY; } /* EBUSY */
	/* Linux do_umount MNT_EXPIRE: the first call on an unused mount only marks
	 * it (xchg of mnt_expiry_mark) and says EAGAIN; the next one goes through */
	if (expire && !mnt->expire_mark) {
		mnt->expire_mark = 1;
		spin_unlock_irq(&vfs_lock, f);
		return -EAGAIN;
	}

	vfs_mount_t *parent = mnt->mountpoint ? mnt_prop_holder(mns, mnt->mountpoint, mnt->under_id, mnt) : NULL;
	if (prev) prev->next = mnt->next;
	else      mns->mounts = mnt->next;
	void (*kill_sb)(void *) = mnt->kill_sb;
	void *priv = mnt->priv;
	if (mnt->mountpoint) vfs_dentry_unpin_locked(mnt->mountpoint);
	if (mnt->pin_root) vfs_dentry_unpin_locked(root);       /* the bind's hold on its tree */
	/* after pivot_root the boot root leaves the table but stays the walk's default */
	if (root == root_dentry) kill_sb = NULL;
	/* its copies in the parent's peers and slaves go too */
	vfs_mount_t *gone[16];
	int ngone = mnt_prop_umount(mns, mnt, parent, detach, gone, 16);
	mnt_prop_leave(mnt);
	mnt->left = 1;
	for (int i = 0; i < ngone; i++) { mnt_prop_leave(gone[i]); gone[i]->left = 1; }
	spin_unlock_irq(&vfs_lock, f);

	if (kill_sb) kill_sb(priv);
	mount_free(mnt);
	for (int i = 0; i < ngone; i++) {
		if (gone[i]->get_sb && gone[i]->kill_sb) gone[i]->kill_sb(gone[i]->priv);   /* the copy's count */
		mount_free(gone[i]);
	}
	return 0;
}

vfs_mount_t *vfs_mount_copy_locked(const vfs_mount_t *m)
{
	vfs_mount_t *nm = mount_dup_locked(m);
	if (nm) nm->mnt_id = __atomic_add_fetch(&mnt_id_next, 1, __ATOMIC_SEQ_CST);
	return nm;
}

/* The mount path ends on (mount_at_spot), its propagation set as mount(2) asks */
int vfs_mount_set_propagation(const char *path, unsigned long type, int rec)
{
	mount_spot_t s = resolve_spot(path);
	if (!s.top || !s.top->inode || vfs_dentry_is_volatile(s.top)) return -ENOENT;
	mnt_namespace_t *ns = current_mnt_ns();
	uint64_t f = spin_lock_irq(&vfs_lock);
	vfs_mount_t *m = mount_at_spot(path, s);
	if (m) mnt_prop_change_tree(ns, m, type, rec);
	spin_unlock_irq(&vfs_lock, f);
	if (!m) return -EINVAL;   /* not a mount's root (Linux do_change_type) */
	vfs_mounts_changed_in(ns);
	return 0;
}

/* mount_setattr's propagation: of the mount m, and with rec of those below it.
 * A detached one is in no table, so nothing is mounted below it. */
void vfs_mount_set_propagation_of(vfs_mount_t *m, unsigned long type, int rec)
{
	mnt_namespace_t *ns = current_mnt_ns();
	uint64_t f = spin_lock_irq(&vfs_lock);
	mnt_prop_change_tree(ns, m, type, rec && !m->detached);
	spin_unlock_irq(&vfs_lock, f);
	vfs_mounts_changed_in(ns);
}

int vfs_mount_unbindable_at(const char *path)
{
	vfs_dentry_t *d = vfs_dentry_resolve(path);
	if (!d || vfs_dentry_is_volatile(d)) return 0;
	uint64_t f = spin_lock_irq(&vfs_lock);
	vfs_mount_t *m = mnt_prop_holder(current_mnt_ns(), d, 0, NULL);
	int r = m && m->unbindable;
	spin_unlock_irq(&vfs_lock, f);
	return r;
}

int vfs_umount(const char *path, int detach) { return umount_one(path, detach, 0); }
int vfs_umount_expire(const char *path)      { return umount_one(path, 0, 1); }

/* Linux do_add_mount: "Refuse the same filesystem on the same mount point"
 * (EBUSY). A device is one superblock here, so a mount of bdev at path whose
 * root is what path resolves to is that case. */
int vfs_mounted_here(const char *path, void *bdev)
{
	vfs_dentry_t *top = vfs_dentry_resolve(path);   /* follows the mount */
	if (!top || !bdev) return 0;
	mnt_namespace_t *mns = current_mnt_ns();
	int hit = 0;
	uint64_t f = spin_lock_irq(&vfs_lock);
	for (vfs_mount_t *m = mns->mounts; m; m = m->next)
		if (m->root == top && m->bdev == bdev) { hit = 1; break; }
	spin_unlock_irq(&vfs_lock, f);
	return hit;
}

/* ── fd_table ────────────────────────────────────────────── */

/* The open/cloexec bitmaps are sized cap/64 words and growth doubles cap, so
 * the seed must be a multiple of 64 or the bitmaps come up short. */
_Static_assert(FD_INIT_CAP % 64 == 0, "CONFIG_FD_INIT_CAP must be a multiple of 64");

#define BM_SET(bm, fd)  ((bm)[(fd)/64] |=  (1ULL << ((fd)%64)))
#define BM_CLR(bm, fd)  ((bm)[(fd)/64] &= ~(1ULL << ((fd)%64)))
#define BM_TST(bm, fd)  (!!((bm)[(fd)/64] & (1ULL << ((fd)%64))))

static int fd_table_grow(fd_table_t *t)
{
	int new_cap = t->cap * 2;
	int words   = new_cap / 64;
	vfs_file_t **nf = kmalloc((size_t)new_cap * sizeof(vfs_file_t *));
	uint64_t   *no  = kmalloc((size_t)words   * sizeof(uint64_t));
	uint64_t   *nc  = kmalloc((size_t)words   * sizeof(uint64_t));
	if (!nf || !no || !nc) { kfree(nf); kfree(no); kfree(nc); return -1; }
	memcpy(nf, t->files,   (size_t)t->cap  * sizeof(vfs_file_t *));
	memset(nf + t->cap, 0, (size_t)t->cap  * sizeof(vfs_file_t *));
	memcpy(no, t->open_bm, (size_t)(t->cap/64) * sizeof(uint64_t));
	memset(no + t->cap/64, 0, (size_t)(t->cap/64) * sizeof(uint64_t));
	memcpy(nc, t->cloexec, (size_t)(t->cap/64) * sizeof(uint64_t));
	memset(nc + t->cap/64, 0, (size_t)(t->cap/64) * sizeof(uint64_t));
	kfree(t->files); kfree(t->open_bm); kfree(t->cloexec);
	t->files = nf; t->open_bm = no; t->cloexec = nc; t->cap = new_cap;
	return 0;
}

fd_table_t *fd_table_create(void)
{
	fd_table_t *t = kmalloc(sizeof(*t));
	if (!t) return NULL;
	t->cap     = FD_INIT_CAP;
	t->files   = kmalloc((size_t)FD_INIT_CAP * sizeof(vfs_file_t *));
	t->open_bm = kmalloc((size_t)(FD_INIT_CAP/64) * sizeof(uint64_t));
	t->cloexec = kmalloc((size_t)(FD_INIT_CAP/64) * sizeof(uint64_t));
	if (!t->files || !t->open_bm || !t->cloexec) {
		kfree(t->files); kfree(t->open_bm); kfree(t->cloexec); kfree(t);
		return NULL;
	}
	memset(t->files,   0, (size_t)FD_INIT_CAP * sizeof(vfs_file_t *));
	memset(t->open_bm, 0, (size_t)(FD_INIT_CAP/64) * sizeof(uint64_t));
	memset(t->cloexec, 0, (size_t)(FD_INIT_CAP/64) * sizeof(uint64_t));
	t->refcount = 1;
	t->rlim_nofile = FD_MAX;
	t->lock     = (spinlock_t)SPINLOCK_INIT;
	return t;
}

fd_table_t *fd_table_get(fd_table_t *t)
{
	/* Atomic: threads share one fd table; concurrent thread create/exit on
	 * different CPUs must not race this refcount. */
	if (t) atomic_fetch_add32((volatile uint32_t*)&t->refcount, 1);
	return t;
}

void fd_table_put(fd_table_t *t)
{
	if (!t || (int32_t)atomic_sub_fetch32((volatile uint32_t*)&t->refcount, 1) > 0) return;
	/* refcount hit 0: no other thread shares this table, so no lock needed. */
	for (int i = 0; i < t->cap; i++)
		if (t->files[i]) fput(t->files[i]);
	kfree(t->files); kfree(t->open_bm); kfree(t->cloexec); kfree(t);
}

/* Linux unshare_files: a table another task shares (CLONE_FILES) becomes this
 * one's own copy, and closes or opens here stop reaching the others. exec,
 * close_range(CLOSE_RANGE_UNSHARE) and unshare(CLONE_FILES) take it. */
/* An open fd at or past fs.nr_open (the limit was lowered after it was
 * opened): a copy of the table may not hold it, EMFILE, as Linux dup_fd for
 * fork and unshare(CLONE_FILES) (LTP unshare03; Ranix copied it). */
int fd_table_over_nr_open(fd_table_t *t)
{
	if (!t) return 0;
	int over = 0;
	uint64_t fl = spin_lock_irq(&t->lock);
	for (int i = t->cap - 1; i >= fs_nr_open && i >= 0; i--)
		if (BM_TST(t->open_bm, i)) { over = 1; break; }
	spin_unlock_irq(&t->lock, fl);
	return over;
}

int fd_table_unshare(fd_table_t **tp)
{
	fd_table_t *t = *tp;
	if (!t || __atomic_load_n(&t->refcount, __ATOMIC_ACQUIRE) <= 1) return 0;
	if (fd_table_over_nr_open(t)) return -EMFILE;
	fd_table_t *own = fd_table_copy(t);
	if (!own) return -ENOMEM;
	uint64_t fl = spin_lock_irq(&sched_lock);   /* proc_get_fds reads it under this */
	*tp = own;
	spin_unlock_irq(&sched_lock, fl);
	fd_table_put(t);
	return 0;
}

fd_table_t *fd_table_copy(fd_table_t *old)
{
	if (!old) return NULL;
	fd_table_t *n = kmalloc(sizeof(*n));
	if (!n) return NULL;
	n->cap     = old->cap;
	n->files   = kmalloc((size_t)old->cap * sizeof(vfs_file_t *));
	n->open_bm = kmalloc((size_t)(old->cap/64) * sizeof(uint64_t));
	n->cloexec = kmalloc((size_t)(old->cap/64) * sizeof(uint64_t));
	if (!n->files || !n->open_bm || !n->cloexec) {
		kfree(n->files); kfree(n->open_bm); kfree(n->cloexec); kfree(n);
		return NULL;
	}
	n->refcount = 1;
	n->rlim_nofile = old->rlim_nofile;
	n->lock     = (spinlock_t)SPINLOCK_INIT;
	/* Snapshot the parent's table under its lock. n was sized to old->cap at
	 * entry, so bound the copy by n->cap in case a CLONE_FILES sibling grows
	 * old concurrently (the grow preserves the first n->cap entries). */
	uint64_t fl = spin_lock_irq(&old->lock);
	memset(n->files, 0, (size_t)n->cap * sizeof(vfs_file_t *));
	memcpy(n->open_bm, old->open_bm, (size_t)(n->cap/64) * sizeof(uint64_t));
	memcpy(n->cloexec, old->cloexec, (size_t)(n->cap/64) * sizeof(uint64_t));
	for (int i = 0; i < n->cap; i++) {
		if (old->files[i]) {
			n->files[i] = old->files[i];
			atomic_fetch_add32((volatile uint32_t *)&n->files[i]->refcount, 1);
		}
	}
	spin_unlock_irq(&old->lock, fl);
	return n;
}

/* Drop every fd of t that is not in keep[0..n). */
void fd_table_keep_only(fd_table_t *t, const int *keep, int n)
{
	for (int fd = 0; fd < t->cap; fd++) {
		if (!t->files[fd]) continue;
		int kept = 0;
		for (int i = 0; i < n && !kept; i++) kept = keep[i] == fd;
		if (kept) continue;
		vfs_file_t *f = t->files[fd];
		t->files[fd] = NULL;
		BM_CLR(t->open_bm, fd);
		BM_CLR(t->cloexec, fd);
		fput(f);
	}
}

/* f at the first free number from start on: the table takes over the caller's hold.
 * With none free (-EMFILE) or no memory the caller still has it. */
static int fd_take(fd_table_t *t, vfs_file_t *f, int start, int cloexec)
{
	if (start < 0) return -EINVAL;
	uint64_t fl = spin_lock_irq(&t->lock);
	for (;;) {
		for (int i = start; i < t->cap; i++) {
			if (i >= t->rlim_nofile) { spin_unlock_irq(&t->lock, fl); return -EMFILE; } /* EMFILE */
			if (!BM_TST(t->open_bm, i)) {
				t->files[i] = f;
				BM_SET(t->open_bm, i);
				if (cloexec) BM_SET(t->cloexec, i); else BM_CLR(t->cloexec, i);
				spin_unlock_irq(&t->lock, fl);
				return i;
			}
		}
		if (t->cap >= t->rlim_nofile) { spin_unlock_irq(&t->lock, fl); return -EMFILE; }
		if (fd_table_grow(t) != 0) { spin_unlock_irq(&t->lock, fl); return -ENOMEM; }
	}
}

int fd_alloc_from(fd_table_t *t, vfs_file_t *f, int start, int cloexec)
{
	atomic_fetch_add32((volatile uint32_t *)&f->refcount, 1);
	int fd = fd_take(t, f, start, cloexec);
	if (fd < 0) atomic_sub_fetch32((volatile uint32_t *)&f->refcount, 1);
	return fd;
}

int fd_alloc(fd_table_t *t, vfs_file_t *f)
{
	return fd_alloc_from(t, f, 0, 0);
}

/* A new descriptor of the caller's for f, a file (its flags and priv set) on the
 * inode in, which has no name and no other file: an eventfd, a socket, a message
 * queue. The file is an open of its inode as one by a path is. All of it is set
 * before the number shows: from then on any thread may use it, or close it. On an
 * error f and in are still the caller's. */
int fd_alloc_own(vfs_file_t *f, vfs_inode_t *in, int cloexec)
{
	f->inode = in;
	in->open_refs = 1;
	return fd_alloc_from(task_current()->fds, f, 0, cloexec);
}

/* The caller's hold on f becomes a descriptor's. Whatever is still to be done to f
 * is done before this: from here on any thread may use it, or close it. With no
 * descriptor to be had f goes. The fd or -errno. */
static int fd_install(fd_table_t *t, vfs_file_t *f, int cloexec)
{
	int fd = fd_take(t, f, 0, cloexec);
	if (fd < 0) fput(f);
	return fd;
}

int fd_alloc_at(fd_table_t *t, vfs_file_t *f, int fd)
{
	if (fd < 0) return -EBADF;
	uint64_t fl = spin_lock_irq(&t->lock);
	if (fd >= t->rlim_nofile) { spin_unlock_irq(&t->lock, fl); return -EMFILE; } /* EMFILE */
	while (fd >= t->cap)
		if (fd_table_grow(t) != 0) { spin_unlock_irq(&t->lock, fl); return -ENOMEM; }
	t->files[fd] = f;
	BM_SET(t->open_bm, fd);
	atomic_fetch_add32((volatile uint32_t *)&f->refcount, 1);
	spin_unlock_irq(&t->lock, fl);
	return fd;
}

void fd_free(fd_table_t *t, int fd)
{
	if (!t || fd < 0 || fd >= t->cap) return;
	uint64_t fl = spin_lock_irq(&t->lock);
	t->files[fd] = NULL;
	BM_CLR(t->open_bm, fd);
	BM_CLR(t->cloexec, fd);
	spin_unlock_irq(&t->lock, fl);
}

/* A table nobody else holds (refcount 1: no thread, no CLONE_FILES sharer) is
 * changed only by its owner, and the owner is the caller: every write goes
 * through the caller's own p->fds, nothing writes a table from an interrupt,
 * and another process only reads one (/proc/PID/fd, pidfd_getfd) under its
 * lock. So the lookup needs neither the lock nor its IRQs-off stretch, as
 * Linux's __fget_light. A sharer leaving lowers the count only after it is
 * done with the table. ctxsw_rtt spent ~0.6 us a round trip in these locks. */
int fd_table_own(fd_table_t *t)
{
	return __atomic_load_n(&t->refcount, __ATOMIC_ACQUIRE) == 1 &&
	       task_current() && task_current()->fds == t;
}

static inline vfs_file_t *fd_slot(const fd_table_t *t, int fd)
{
	return fd >= 0 && fd < t->cap && BM_TST(t->open_bm, fd) ? t->files[fd] : NULL;
}

/* The file of the caller's own fd, held till fdput. A table nobody else holds
 * needs no count: nothing but the caller takes a descriptor out of it, and the
 * caller is in this call (fd_table_own). */
fdref_t fdget_raw(int fd)
{
	fd_table_t *t = task_current()->fds;
	fdref_t r = { 0 };
	if (!t) return r;
	if (fd_table_own(t)) { r.file = fd_slot(t, fd); return r; }
	r.file = fget_raw(t, fd);
	r.counted = r.file != NULL;
	return r;
}

fdref_t fdget(int fd)
{
	fdref_t r = fdget_raw(fd);
	if (r.file && (r.file->flags & O_PATH)) {
		fdput(&r);
		r = (fdref_t){ 0 };
	}
	return r;
}

/* Who waits for a file's position, by the file's address. */
static struct { spinlock_t lock; wait_queue_t wait; } pos_wait[16] = {
	[0 ... 15] = { SPINLOCK_INIT, WAIT_QUEUE_INIT }
};
#define POS_WAIT(f) (&pos_wait[((uintptr_t)(f) >> 6) % 16])

/* 0, or -EINTR when the caller is to die */
static int file_pos_lock(vfs_file_t *f)
{
	uint8_t none = 0;
	if (__atomic_compare_exchange_n(&f->pos_held, &none, 1, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return 0;
	for (;; cond_resched()) {   /* a signal that is no reason to give up ends a sleep at once */
		uint64_t fl = spin_lock_irq(&POS_WAIT(f)->lock);
		if (!__atomic_exchange_n(&f->pos_held, 2, __ATOMIC_ACQUIRE)) {
			spin_unlock_irq(&POS_WAIT(f)->lock, fl);
			return 0;
		}
		sleep_on_locked(&POS_WAIT(f)->wait, &POS_WAIT(f)->lock, fl);
		if (fatal_signal_pending(task_current())) return -EINTR;
	}
}

static void file_pos_unlock(vfs_file_t *f)
{
	if (__atomic_exchange_n(&f->pos_held, 0, __ATOMIC_RELEASE) != 2) return;
	uint64_t fl = spin_lock_irq(&POS_WAIT(f)->lock);   /* who set the 2 is on the queue by now */
	spin_unlock_irq(&POS_WAIT(f)->lock, fl);
	wake_up(&POS_WAIT(f)->wait);
}

fdref_t fdget_pos(int fd)
{
	fdref_t r = fdget(fd);
	vfs_file_t *f = r.file;
	if (!f || !f->inode || !(S_ISREG(f->inode->mode) || S_ISDIR(f->inode->mode))) return r;
	if (!r.counted && __atomic_load_n(&f->refcount, __ATOMIC_ACQUIRE) == 1) return r;   /* nobody else's */
	if (file_pos_lock(f)) {   /* no one is left to see what the call says */
		fdput(&r);
		return (fdref_t){ 0 };
	}
	r.pos = 1;
	return r;
}

void fdput_pos(fdref_t *r)
{
	if (r->pos) file_pos_unlock(r->file);
	fdput(r);
}

int fd_is_open(fd_table_t *t, int fd)
{
	if (!t) return 0;
	if (fd_table_own(t)) return fd_slot(t, fd) != NULL;
	uint64_t fl = spin_lock_irq(&t->lock);
	int open = fd_slot(t, fd) != NULL;
	spin_unlock_irq(&t->lock, fl);
	return open;
}

int vfs_deny_write(vfs_file_t *f)
{
	vfs_inode_t *in = f->inode;
	if (!in || !S_ISREG(in->mode)) return 0;
	if (f->deny_write) return 1;
	/* counted first, then the opens looked at; an opener counts itself first,
	 * then looks at exec_files: one of the two sees the other */
	uint32_t n = atomic_fetch_add32((volatile uint32_t *)&in->exec_files, 1) + 1;
	if (__atomic_load_n(&in->open_refs, __ATOMIC_SEQ_CST) != n) {
		atomic_sub_fetch32((volatile uint32_t *)&in->exec_files, 1);
		return 0;
	}
	f->deny_write = 1;
	return 1;
}

/* An open for writing of a running image's file (or swap's), counted in
 * open_refs before it looks: vfs_deny_write's other half */
static int open_write_refused(vfs_inode_t *in, int flags, int opath)
{
	return !opath && ((flags & 3) || (flags & O_TRUNC)) && vfs_inode_write_busy(in);
}

static void deny_write_end(vfs_file_t *f)
{
	if (f->deny_write) atomic_sub_fetch32((volatile uint32_t *)&f->inode->exec_files, 1);
	f->deny_write = 0;
}

/* Drop a file reference; the last one tears the file down. The only way an open
 * file ends, whoever held it last: a descriptor, an fget() reader, a message. */
static void lease_release(vfs_file_t *f);   /* file leases, below */

/* vfs_open: a lease on the file is broken before it opens (may wait) */
static int open_lease_break(vfs_inode_t *in, int flags, int opath)
{
	if (opath || !S_ISREG(in->mode) || !__atomic_load_n(&in->leases, __ATOMIC_ACQUIRE)) return 0;
	vfs_walk_done(task_current());   /* a lease break may wait lease-break-time */
	return vfs_lease_break(in, (flags & 3) || (flags & O_TRUNC), flags & O_NONBLOCK);
}

/* vfs_open: an open for writing, counted so a read lease is refused meanwhile */
static void open_count_writer(vfs_inode_t *in, vfs_file_t *f)
{
	atomic_fetch_add32((volatile uint32_t *)&in->write_refs, 1);
	f->write_counted = 1;
}

/* A put of a file already freed, or of one whose count is already 0: a
 * reference dropped twice somewhere. Said with who put it and who freed it
 * before, and nothing freed again (LTP sendmsg02's close storm freed a socket
 * file twice, "kfree bad ptr ... by fput"). */
__attribute__((noinline)) static void fput_bad(vfs_file_t *f, int freed)
{
	static uint32_t told;
	if (told++ >= 8) return;
	void *by[3] = { 0, 0, 0 };
	int known = freed && kmem_last_free(f, by);
	kprintf(KERN_ERR "vfs: fput of a %s file %p from %p %p %p",
	        freed ? "freed" : "zero-count", (void *)f,
	        ARCH_RETURN_ADDRESS(0), ARCH_RETURN_ADDRESS(1), ARCH_RETURN_ADDRESS(2));
	if (known) kprintf(KERN_CONT "; freed before by %p %p %p", by[0], by[1], by[2]);
	kprintf(KERN_CONT "\n");
}

void fput(vfs_file_t *f)
{
	if (!f) return;
	if (!kmem_is_block(f)) { fput_bad(f, 1); return; }
	if (__atomic_load_n(&f->refcount, __ATOMIC_ACQUIRE) == 0) { fput_bad(f, 0); return; }
	if (atomic_sub_fetch32((volatile uint32_t *)&f->refcount, 1) != 0) return;
	if (__atomic_load_n(&f->watches, __ATOMIC_ACQUIRE)) epoll_file_release(f);
	lease_release(f);
	if (f->write_counted) atomic_sub_fetch32((volatile uint32_t *)&f->inode->write_refs, 1);
	vfs_flock_release(f);
	vfs_posix_drop_ofd(f);
	vfs_dnotify_flush(f, NULL);
	if (!(f->flags & O_PATH)) {         /* an O_PATH file was never opened */
		notify_file(f, (f->flags & 3) != 0 ? IN_CLOSE_WRITE : IN_CLOSE_NOWRITE);
		if (f->inode && f->inode->fops && f->inode->fops->close)
			f->inode->fops->close(f);
	}
	else if (f->path_held && f->inode->fops->path_release) f->inode->fops->path_release(f);
	deny_write_end(f);
	vfs_inode_put(f->inode);
	file_free(f);
}

/* A new open file description of of's file, the caller's own: its position
 * is not of's, so an in-kernel user (a loop device) moves through the file
 * without moving the descriptor it was given. flags as open's (access mode,
 * O_DIRECT...); the file's filesystem counts it as an open. NULL when of has no
 * inode or the filesystem refuses. Release with fput. */
vfs_file_t *vfs_file_reopen(vfs_file_t *of, int flags)
{
	if (!of || !of->inode) return NULL;
	if ((flags & 3) && vfs_inode_write_busy(of->inode)) return NULL;   /* a running image */
	vfs_file_t *f = kmalloc(sizeof(*f));
	if (!f) return NULL;
	memset(f, 0, sizeof(*f));   /* pos, lpath, at, the counted flags: none of of's */
	f->inode       = of->inode;
	f->flags       = flags & ~O_OPEN_ONLY;
	f->mnt_flags   = of->mnt_flags;
	f->sdev        = of->sdev;
	f->opened_root = of->opened_root;
	memcpy(f->path, of->path, sizeof(f->path));
	f->bdev = of->bdev;
	if (f->bdev) block_fs_get(f->bdev);
	f->mnt = of->mnt;
	mount_rehold(f->mnt);
	mount_writer_take(f);
	f->refcount = 1;
	atomic_fetch_add32((volatile uint32_t *)&f->inode->open_refs, 1);
	vfs_fops_t *ops = f->inode->fops;
	if (ops && ops->open && ops->open(f->inode, f, f->flags) != 0) {
		vfs_inode_put(f->inode);
		if (f->bdev) block_fs_put(f->bdev);
		mount_writer_drop(f);
		mount_unhold(f->mnt);
		kfree(f);
		return NULL;
	}
	return f;
}

/* The file of fd in t with a reference, taken under the table lock, so a sibling's
 * close() can't free the file between the look and the count. */
vfs_file_t *fget_raw(fd_table_t *t, int fd)
{
	if (!t) return NULL;
	if (fd_table_own(t)) {   /* the owner, alone: no lock (fd_table_own) */
		vfs_file_t *f = fd_slot(t, fd);
		if (f) atomic_fetch_add32((volatile uint32_t *)&f->refcount, 1);
		return f;
	}
	uint64_t fl = spin_lock_irq(&t->lock);
	vfs_file_t *f = fd_slot(t, fd);
	if (f) atomic_fetch_add32((volatile uint32_t *)&f->refcount, 1);
	spin_unlock_irq(&t->lock, fl);
	return f;
}

/* fsync's work for one file, and that of its relatives (VFS_SYNC_*): what the
 * filesystem still has of it is written, then its disk's cache flushed. */
int vfs_sync_inode(vfs_inode_t *in, int how)
{
	/* only what has storage behind it: a pipe, socket or character device is
	 * EINVAL, as Linux says for a file with no fsync (LTP fsync03) */
	if (!S_ISREG(in->mode) && !S_ISDIR(in->mode) && !S_ISBLK(in->mode)) return -EINVAL;
	if (in->iops && in->iops->fsync) return in->iops->fsync(in, how);
	if (S_ISBLK(in->mode) && block_is_device(in->priv))   /* a write to it has gone to the disk already */
		return how >= VFS_SYNC_OUT ? 0 : block_flush(in->priv);
#if IS_ENABLED(CONFIG_FS_EXT2)
	int r = ext2_sync_inode(in, how);     /* its disk's cache too, and no other disk's */
	if (r <= 0) return r;
#endif
	return 0;                             /* in memory (tmpfs) or read-only: no disk to wait for */
}

/* O_DSYNC and O_SYNC, or how (pwritev2's RWF_DSYNC, RWF_SYNC; 0: only the file's
 * flags): what was just written is on stable storage before the caller hears of it,
 * as Linux's generic_write_sync. r is the write's result, an fsync error replaces it. */
ssize_t vfs_write_synced(vfs_file_t *f, ssize_t r, int how)
{
	if ((f->flags & O_SYNC) == O_SYNC) how = VFS_SYNC_ALL;
	else if (!how && (f->flags & O_DSYNC)) how = VFS_SYNC_DATA;
	if (r <= 0 || !how) return r;
	if (!S_ISREG(f->inode->mode) && !S_ISBLK(f->inode->mode)) return r;
	int e = vfs_sync_inode(f->inode, how);
	return e ? e : r;
}

vfs_file_t *fget(fd_table_t *t, int fd)
{
	vfs_file_t *f = fget_raw(t, fd);
	if (f && (f->flags & O_PATH)) { fput(f); return NULL; }
	return f;
}

/* Atomically detach fd and return its file (the caller fputs it), so two
 * concurrent closes can't both drop the slot's reference. */
vfs_file_t *fd_remove(fd_table_t *t, int fd)
{
	if (!t || fd < 0 || fd >= t->cap) return NULL;
	uint64_t fl = spin_lock_irq(&t->lock);
	vfs_file_t *f = BM_TST(t->open_bm, fd) ? t->files[fd] : NULL;
	if (f) { t->files[fd] = NULL; BM_CLR(t->open_bm, fd); BM_CLR(t->cloexec, fd); }
	spin_unlock_irq(&t->lock, fl);
	return f;
}

vfs_file_t *fd_remove_same(fd_table_t *t, int fd, const vfs_file_t *want)
{
	if (!t || fd < 0 || fd >= t->cap) return NULL;
	uint64_t fl = spin_lock_irq(&t->lock);
	vfs_file_t *f = BM_TST(t->open_bm, fd) ? t->files[fd] : NULL;
	if (f != want) f = NULL;
	if (f) { t->files[fd] = NULL; BM_CLR(t->open_bm, fd); BM_CLR(t->cloexec, fd); }
	spin_unlock_irq(&t->lock, fl);
	return f;
}

/* ── file ops ────────────────────────────────────────────── */

int vfs_open(const char *path, int flags, mode_t mode)
{
	process_t *p = task_current();
	if (!p->fds) return -1;
	flags &= ~O_KEXEC;   /* never from a caller's flags */
	return vfs_open_fds(p->fds, task_fsuid(p), task_fsgid(p), fs_umask_of((struct process *)p), path, flags, mode);
}

/* lexical canonicalization of an absolute path (collapse "//", ".", "..").
 * Stored in f->path so /proc/self/fd/N (realpath), fchdir and fexecve see a
 * clean path. Symlinks are already resolved component-by-component by
 * vfs_dentry_resolve, so this matches the getcwd/chdir model. */
static void vfs_canon_path(const char *in, char *out, size_t outsz)
{
	if (!in || in[0] != '/' || outsz < 2) { if (outsz) out[0] = '\0'; return; }
	char *o = out, *oend = out + outsz - 1;
	const char *p = in;
	while (*p) {
		while (*p == '/') p++;
		if (!*p) break;
		const char *start = p;
		while (*p && *p != '/') p++;
		size_t len = (size_t)(p - start);
		if (len == 1 && start[0] == '.') continue;
		if (len == 2 && start[0] == '.' && start[1] == '.') {
			while (o > out && o[-1] != '/') o--;
			if (o > out) o--;
			continue;
		}
		if (o < oend) *o++ = '/';
		for (size_t i = 0; i < len && o < oend; i++) *o++ = start[i];
	}
	if (o == out) *o++ = '/';
	*o = '\0';
}

static int open_path_rp(vfs_file_t **fp, uid_t uid, gid_t gid, mode_t umask,
                        const char *path, int flags, mode_t mode, char *rp);
/* path opened: the file in *fp, held, or -errno */
static int open_path(vfs_file_t **fp, uid_t uid, gid_t gid, mode_t umask,
                     const char *path, int flags, mode_t mode)
{
	/* where the walk really went, for f->path: see resolve_walk_rp */
	char *rp = path[0] == '/' ? kmalloc_buf(PATH_MAX) : NULL;
	int r = open_path_rp(fp, uid, gid, umask, path, flags, mode, rp);
	kfree(rp);
	return r;
}

int vfs_open_fds(fd_table_t *fds, uid_t uid, gid_t gid, mode_t umask,
                 const char *path, int flags, mode_t mode)
{
	if (!fds) return -1;
	vfs_file_t *f;
	int r = open_path(&f, uid, gid, umask, path, flags, mode);
	return r ? r : fd_install(fds, f, flags & O_CLOEXEC);
}

/* O_CREAT of a name the walk did not find: make it in its parent directory.
 * 0 with *dp and *inp set; 1 when someone made it meanwhile and the caller is to
 * walk again (open_again); else -errno. */
static mode_t prepare_mode(const vfs_inode_t *dir, mode_t mode, mode_t umask);   /* below */

/* Linux may_open's inode-flag rules for a file that is there: O_TRUNC is a write
 * (immutable: EPERM; the plain write modes meet vfs_check_perm), and an append-only
 * file takes writes only with O_APPEND and never a truncate */
static int open_iflags_refused(const vfs_inode_t *in, int flags)
{
	int tr = (flags & O_TRUNC) && S_ISREG(in->mode);
	if (tr && IS_IMMUTABLE(in)) return -EPERM;
	if (IS_APPEND(in) && (((flags & 3) != O_RDONLY && !(flags & O_APPEND)) || tr)) return -EPERM;
	return 0;
}

/* vfs_open: what refuses a found inode before a file is made for it */
static int open_refused(vfs_inode_t *inode, int flags, unsigned long mflags, int opath)
{
	if (!inode) return -EIO;
	if (inode->iops == &snapshot_iops) return -ENXIO;   /* names no file to open */
	/* O_NOATIME: the file's owner or CAP_FOWNER only, as Linux (LTP open02) */
	if (!opath && (flags & O_NOATIME) && !fs_owner_or_capable(inode->uid, inode->gid)) return -EPERM;
	if (!opath && (mflags & MS_NODEV) && (S_ISCHR(inode->mode) || S_ISBLK(inode->mode)))
		return -EACCES;
	if ((flags & O_DIRECTORY) && !S_ISDIR(inode->mode)) return -ENOTDIR;
	if ((flags & O_KEXEC) && (!S_ISREG(inode->mode) || (mflags & MS_NOEXEC))) return -EACCES;
	if (!opath && !inode->fops && !S_ISDIR(inode->mode)) return -ENXIO;
	return 0;
}

/* An open with O_CREAT gives a file, whatever other tasks do to the name. Made since the
 * walk looked (the filesystem says EEXIST), or its file removed before it was open
 * (ESTALE): the open goes again, as one that came a moment later. Each of the two has
 * its own last time here. The first time always; after that a change of the name must
 * have come since the last: a name that no walk shows and the filesystem says is there
 * is not waited for. ended: name_ended, read before the filesystem said so. dir NULL:
 * not known any more, and it is the first time only. */
typedef struct { int seen; uint32_t ended; } open_miss_t;

static int open_again(open_miss_t *last, const vfs_inode_t *dir, const char *name, uint32_t ended)
{
	int go = !last->seen;
	last->seen = 1;
	if (dir) {
		const char *key = name_key(dir, name);
		const name_bucket_t *b = name_bucket(dir->i_sb, dir->ino, key);
		uint64_t f = spin_lock_irq(&vfs_lock);
		go |= b->ended != last->ended || name_changing(b, dir, key);
		spin_unlock_irq(&vfs_lock, f);
		last->ended = ended;
	}
	return go && !fatal_signal_pending(task_current());
}

/* dir's filesystem makes the regular file name in it. *held: that file, whatever the
 * name leads to by now, until create_unhold; NULL from a filesystem that cannot hand
 * it over, and then the name is looked up */
static int dir_make_file(vfs_inode_t *dir, const char *name, mode_t mode, vfs_inode_t **held)
{
	*held = NULL;
	if (dir_dead(dir)) return -ENOENT;
	return dir->iops->create_open ? dir->iops->create_open(dir, name, mode, held)
	                              : dir->iops->create(dir, name, mode);
}

/* The hold of create_open and tmpfile goes: the filesystem's own, else an open's count */
static void create_unhold(vfs_inode_t *in)
{
	if (in && in->iops && in->iops->create_release) in->iops->create_release(in);
	else vfs_inode_put(in);
}

static int open_create(const char *path, uid_t uid, gid_t gid, mode_t umask, mode_t mode,
                       char *rp, open_miss_t *made, unsigned long mflags, vfs_dentry_t **dp, vfs_inode_t **inp, vfs_inode_t **held)
{
	/* find parent directory */
	const char *fname;
	char *dir_path = vfs_parent_alloc(path, &fname);
	if (!dir_path) return -ENOMEM;

	vfs_dentry_t *parent = resolve_walk_rp(dir_path, NULL, rp);
	/* the new name sits in the parent's real directory */
	if (rp && rp[0]) {
		size_t pl = strlen(rp), fl = strlen(fname);
		if (pl == 1) pl = 0;   /* parent is the root */
		if (pl + 1 + fl < PATH_MAX) { rp[pl] = '/'; memcpy(rp + pl + 1, fname, fl + 1); }
		else rp[0] = '\0';
	}
	if (!parent || !parent->inode || !parent->inode->iops) { kfree(dir_path); return -ENOENT; }
	if (not_dir(parent)) { kfree(dir_path); return -ENOTDIR; }
	if ((mflags & MS_RDONLY) || vfs_dentry_readonly(parent)) { kfree(dir_path); return -EROFS; }

	int pr = vfs_check_perm(parent->inode, MAY_WRITE | MAY_EXEC, uid, gid);
	if (!pr) pr = ll_check(parent, LANDLOCK_ACCESS_FS_MAKE_REG);
	if (pr) { kfree(dir_path); return pr; }

	mode_t cmode = prepare_mode(parent->inode, mode, umask);
	/* /proc, /sys and friends have no create */
	if (!parent->inode->iops->create) { kfree(dir_path); return -EACCES; }
	uint32_t ended = name_ended(parent->inode, fname);
	vfs_inode_t *inode;
	int cr = dir_make_file(parent->inode, fname, cmode, &inode);
	if (cr != 0) {
		kfree(dir_path);
		/* someone created it since the walk: this is then a plain open */
		if (cr == -17 && made && open_again(made, parent->inode, fname, ended)) return 1;
		return cr < -1 ? cr : -5;   /* -1 is a filesystem's bare failure, not EPERM */
	}

	if (inode) *held = inode;   /* the caller lets go once the open is done */
	else inode = parent->inode->iops->lookup(parent->inode, fname);
	if (!inode) { kfree(dir_path); return -EIO; }
	*inp = inode;
	/* if a walk cached the new name first, the cache keeps its own copy and the
	 * file this one (uncached: the file lets it go on close). The cached copy is
	 * held by nothing here, so an unlink could free it under the file. */
	*dp = dentry_cache_new(parent, fname, inode, ended);
	/* not cached (a remove raced the create): the file still opens, as on Linux
	 * a file unlinked before open returns; its mount, device and flags are the
	 * parent's, the directory it was made in */
	if (!*dp) *dp = parent;
	if (vfs_inotify_hook) vfs_inotify_hook(dir_path, 0x00000100 /*IN_CREATE*/, fname);
	kfree(dir_path);
	return 0;
}

/* O_CREAT, and the walk found nothing. A last name that is a link was followed to
 * where it points and the file is made there (not with O_EXCL, whose walk stops at
 * the link, Linux open(2)): link is what the walk says of it, WALK_LINK_*, 0 for no link. As open_create. */
static int open_missing(const char *path, uid_t uid, gid_t gid, mode_t umask, mode_t mode, int flags, int link,
                        char *rp, open_miss_t *made, unsigned long mflags, vfs_dentry_t **dp, vfs_inode_t **inp, vfs_inode_t **held)
{
	char *at = NULL;   /* the target's path: rp is written again below */
	if (!(flags & O_EXCL)) {
		/* a loop (LTP creat06), a file among the directories: what the walk says,
		 * not the EEXIST that creating the link's own name gives */
		int we = task_current()->walk_err;
		if (we) return -we;
		if (link == WALK_LINK_LOST) return -ENOENT;
		if (link == WALK_LINK_SLASH) return -EISDIR;
		if (link == WALK_LINK_NAME && rp && rp[0]) {
			at = pathbuf_get();
			if (!at) return -ENOMEM;
			memcpy(at, rp, strlen(rp) + 1);
		}
	}
	/* with O_EXCL a name made meanwhile is the answer */
	int cr = open_create(at ? at : path, uid, gid, umask, mode, rp, flags & O_EXCL ? NULL : made, mflags, dp, inp, held);
	if (at) pathbuf_release(at);
	return cr;
}

/* f->path: where the walk went (rp), else path made canonical. */
static void file_set_path(vfs_file_t *f, const char *path, const char *rp)
{
	/* a truncated path would name some other file to openat and fchdir: too long
	 * stays empty, which they refuse */
	if (strlen(path) < sizeof(f->path)) {
		/* A path that does not fit is no path: cut short it would name another file
		 * for every openat against this descriptor, which now fails instead. */
		if (path[0] == '/' && rp && rp[0] && strlen(rp) < sizeof(f->path)) memcpy(f->path, rp, strlen(rp) + 1);
		else if (path[0] == '/' && strlen(path) < sizeof(f->path)) vfs_canon_path(path, f->path, sizeof(f->path));
		else if (path[0] != '/' && strlen(path) < sizeof(f->path)) memcpy(f->path, path, strlen(path) + 1);
	}
	/* too long for path[]: keep the walked absolute path aside for fchdir */
	if (!f->path[0] && path[0] == '/' && rp && rp[0] == '/') {
		size_t rl = strlen(rp);
		f->lpath = kmalloc(rl + 1);
		if (f->lpath) memcpy(f->lpath, rp, rl + 1);
	}
}

/* f names itself as of does, another open of the same file */
static void file_same_path(vfs_file_t *f, const vfs_file_t *of)
{
	memcpy(f->path, of->path, sizeof(f->path));
	size_t n = of->lpath ? strlen(of->lpath) + 1 : 0;
	f->lpath = n ? kmalloc(n) : NULL;
	if (f->lpath) memcpy(f->lpath, of->lpath, n);
}

/* O_TMPFILE: a file with no name in d's filesystem, as Linux's vfs_tmpfile:
 * write and search on the directory, the mode as create gives it; a filesystem
 * without the operation says EOPNOTSUPP. Without O_EXCL linkat may name it. */
/* O_TMPFILE is its bit with O_DIRECTORY, never O_CREAT, and for writing, as
 * Linux's build_open_flags */
static int tmpfile_flags_ok(int flags)
{
	return (flags & (O_TMPFILE_FLAG | O_DIRECTORY | O_CREAT)) == (O_TMPFILE_FLAG | O_DIRECTORY) &&
	       ((flags & 3) == 1 || (flags & 3) == 2);
}

static int open_tmpfile(vfs_dentry_t *d, uid_t uid, gid_t gid, mode_t umask, mode_t mode,
                        int *flags, vfs_inode_t **out)
{
	if (!d || !d->inode) return -ENOENT;
	vfs_inode_t *dir = d->inode;
	if (!S_ISDIR(dir->mode)) return -ENOTDIR;
	if (vfs_dentry_readonly(d)) return -EROFS;
	int pr = vfs_check_perm(dir, MAY_WRITE | MAY_EXEC, uid, gid);
	if (!pr) pr = ll_check(d, LANDLOCK_ACCESS_FS_MAKE_REG);   /* a file with no name yet is still made here */
	if (pr) return pr;
	if (dir_dead(dir)) return -ENOENT;
	if (!dir->iops || !dir->iops->tmpfile) return -EOPNOTSUPP;
	int tr = dir->iops->tmpfile(dir, prepare_mode(dir, mode, umask), out);
	if (tr) return tr;
	(*out)->linkable = !(*flags & O_EXCL);
	*flags &= ~(O_TMPFILE_FLAG | O_DIRECTORY | O_EXCL);   /* a regular file from here */
	return 0;
}

/* An O_TMPFILE file's f->path: the directory, "#" and its number, as Linux
 * names one in /proc/self/fd ("/tmp/#123 (deleted)", without the suffix) */
static void file_set_tmpfile_path(vfs_file_t *f, const char *dir, uint64_t ino)
{
	char *tp = kmalloc_buf(PATH_MAX);
	size_t pl = strlen(dir);
	if (tp && pl + 24 < PATH_MAX) {
		char num[21];
		int n = 0;
		do { num[n++] = (char)('0' + ino % 10); ino /= 10; } while (ino);
		memcpy(tp, dir, pl);
		if (pl > 1 && tp[pl - 1] == '/') pl--;
		tp[pl++] = '/';
		tp[pl++] = '#';
		while (n) tp[pl++] = num[--n];
		tp[pl] = 0;
		file_set_path(f, tp, NULL);
	}
	if (tp) kfree(tp);
}

/* The open file for inode, in *fp and held: the last part of every open (a found
 * file, a created one, an O_PATH link, an O_TMPFILE file). notrunc: ftruncate
 * through it is refused (Landlock). on: the mount it is on when the walk cannot
 * tell, a detached one. */
static int open_file(vfs_file_t **fp, vfs_dentry_t *d, vfs_inode_t *inode, int flags,
                     unsigned long mflags, int opath, int tmpfile, const char *path,
                     const char *rp, walk_mnts_t *msp, int notrunc, vfs_mount_t *on)
{
	vfs_file_t *f = kmalloc(sizeof(*f));
	if (!f) {
		if (tmpfile) vfs_inode_orphan(inode);   /* nameless: it goes with its last hold */
		return -ENOMEM;
	}
	memset(f, 0, sizeof(*f));
	f->inode    = inode;
	f->flags    = flags & ~O_OPEN_ONLY;   /* fops->open below is given them all */
	f->refcount = 1;
	f->ll_notrunc = notrunc;
	f->bdev     = d ? dentry_bdev_get(d) : NULL;
	f->sdev     = on ? on->sdev : d ? dentry_sdev(d) : 0;
	f->mnt      = on ? on : d ? dentry_mount_hold(d, msp->at) : NULL;
	if (on) vfs_mount_hold(on);
	f->mnt_flags = mflags | (f->mnt ? f->mnt->flags & MS_RDONLY : 0);
	mount_writer_take(f);
	vfs_file_t *jf = jumped_file(d);
	if (tmpfile) file_set_tmpfile_path(f, path, inode->ino);
	else if (jf) file_same_path(f, jf);
	else file_set_path(f, path, rp);
	if (d && S_ISDIR(inode->mode)) f->at = dirpos_new(d, msp);
	f->opened_root = jf ? jf->opened_root : msp->start;

	/* held from here; only an open that may block for good (FIFO, device) leaves the walk */
	atomic_fetch_add32((volatile uint32_t *)&inode->open_refs, 1);
	if (tmpfile) vfs_inode_orphan(inode);   /* nameless: it goes with its last file, a failed open below included */
	if (open_write_refused(inode, flags, opath)) { vfs_inode_put(inode); file_free(f); return -ETXTBSY; }
	if (!S_ISREG(inode->mode) && !S_ISDIR(inode->mode)) vfs_walk_done(task_current());
	{ int lb = open_lease_break(inode, flags, opath); if (lb) { vfs_inode_put(inode); file_free(f); return lb; } }

	int orc = (!opath && inode->fops && inode->fops->open) ? inode->fops->open(inode, f, flags) : 0;
	if (opath && S_ISREG(inode->mode) && inode->fops && inode->fops->path_hold) {
		orc = inode->fops->path_hold(inode, f, flags);
		if (!orc) f->path_held = 1;
	}
	if (orc != 0) {
		vfs_inode_put(inode);
		file_free(f);
		return orc;
	}

	if (flags & O_TRUNC) vfs_remove_privs(inode);   /* the open cut it: a write */
	if (!opath && (flags & 3)) open_count_writer(inode, f);
	if (!opath) notify_file(f, IN_OPEN);
	*fp = f;
	return 0;
}

static int open_path_rp(vfs_file_t **fp, uid_t uid, gid_t gid, mode_t umask,
                        const char *path, int flags, mode_t mode, char *rp)
{
	vfs_inode_t  *inode = NULL;
	vfs_inode_t  *held = NULL;   /* create_open's hold on a file this call made */
	walk_mnts_t ms;
	open_miss_t made = { 0 }, gone = { 0 };   /* the name was made, its file removed, under this open */
	int existed, ll_notrunc;   /* Landlock: the file was there; ftruncate refused later */
	/* O_PATH names a file and opens nothing: the other flags do not apply */
	int opath = (flags & O_PATH) != 0;
	int tmpfile = (flags & O_TMPFILE_FLAG) != 0;   /* the path names the directory */
	if (tmpfile && !tmpfile_flags_ok(flags)) return -EINVAL;
	if (tmpfile) opath = 0;
	if (opath) flags &= O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
	/* a last name that is a link is not followed: O_PATH opens the link itself, any
	 * other open is refused, and to O_EXCL it is there */
	int nofollow = (flags & O_NOFOLLOW) || (flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL);
	int how = nofollow && !tmpfile ? WALK_NOFOLLOW : 0;
again:
	existed = ll_notrunc = 0;
	/* the one walk gives the mount's flags too (a missing name: those of the
	 * directory it would be made in) */
	unsigned long mflags = 0;
	vfs_dentry_t *d = resolve_walk_ms(path, &mflags, rp, &ms, how);
	if (tmpfile) {
		if (mflags & MS_RDONLY) return -EROFS;
		/* Landlock: the nameless file is opened beneath d, by its access mode
		 * (MAKE_REG is open_tmpfile's own check) */
		if (task_current() && task_current()->landlock && d) {
			uint64_t want = ((flags & 3) != O_WRONLY ? LANDLOCK_ACCESS_FS_READ_FILE : 0) |
			                ((flags & 3) != O_RDONLY ? LANDLOCK_ACCESS_FS_WRITE_FILE : 0);
			int lr = ll_check(d, want);
			if (lr) return lr;
			ll_notrunc = ll_check(d, LANDLOCK_ACCESS_FS_TRUNCATE) != 0;
		}
		{ int tr = open_tmpfile(d, uid, gid, umask, mode, &flags, &held); if (tr) return tr; }
		inode = held;   /* until open has it */
		goto make_file;
	}

	if (!d) {
		if (!(flags & O_CREAT) || opath) return -ENOENT;
		int cr = open_missing(path, uid, gid, umask, mode, flags, ms.link, rp, &made, mflags, &d, &inode, &held);
		if (cr == 1) goto again;
		if (cr) return cr;
	} else {
		if ((flags & O_CREAT) && (flags & O_EXCL)) return -EEXIST;
		inode = d->inode;
		if (!inode) return -ENOENT; /* negative dentry — no backing inode, ENOENT */
		if (opath) goto checked;            /* no access is asked for: nothing to check */
		if (how && S_ISLNK(inode->mode)) return flags & O_DIRECTORY ? -ENOTDIR : -ELOOP;
		int acc = flags & 3; /* O_ACCMODE */
		/* O_TRUNC is a write, even with O_RDONLY (Linux build_open_flags, may_open) */
		int trunc = (flags & O_TRUNC) != 0;
		if (S_ISDIR(inode->mode) && (acc == 1 || acc == 2 || trunc)) return -EISDIR;
		if ((acc != 0 || trunc) && vfs_ro_applies(inode->mode) &&
		    ((mflags & MS_RDONLY) || vfs_dentry_readonly(d))) {
			if (vfs_dentry_is_volatile(d)) vfs_inode_free(inode);
			return -EROFS;
		}
		if ((acc != 0 || trunc) && inode->swapfile) return -ETXTBSY;   /* swap owns its blocks */
		/* O_CREAT names a file: a directory there, or a link to one, is EISDIR
		 * even for reading (Linux, LTP open11) */
		if (S_ISDIR(inode->mode) && (flags & O_CREAT)) return -EISDIR;
		/* check read/write permission on existing file */
		int accmode = 0;
		if (acc == 0 || acc == 2) accmode |= MAY_READ;
		if (acc == 1 || acc == 2 || trunc) accmode |= MAY_WRITE;
		if (flags & O_KEXEC) accmode = MAY_EXEC;   /* Linux open_exec: MAY_EXEC | MAY_OPEN */
		int pr = vfs_check_perm(inode, accmode, uid, gid);
		if (!pr) pr = open_iflags_refused(inode, flags);
		if (pr) return pr;
		existed = 1;
	}
checked:
	/* Landlock, on the file the walk (or the create) ended at; O_PATH asks for no access */
	if (!opath && task_current() && task_current()->landlock) {
		int lr = ll_check(d, ll_open_rights(inode, flags, existed));
		if (lr) { create_unhold(held); return lr; }
		/* ftruncate later is allowed only if this open could truncate (Linux ABI 3) */
		ll_notrunc = S_ISREG(inode->mode) && ll_check(d, LANDLOCK_ACCESS_FS_TRUNCATE) != 0;
	}

	{ int rf = open_refused(inode, flags, mflags, opath); if (rf) { create_unhold(held); return rf; } }
make_file:;
	/* a file this call made has nothing to cut, and keeps the mode it was given */
	int r = open_file(fp, d, inode, existed ? flags : flags & ~O_TRUNC, mflags, opath, tmpfile,
	                  path, rp, &ms, ll_notrunc, NULL);
	create_unhold(held);   /* opened, the file holds it now; failed, it goes (orphaned: freed) */
	if (r != -ESTALE) return r;
	/* removed since the walk found it: no such file, and O_CREAT makes one. d stays only
	 * as long as the walk, which waiting for a lease has ended */
	if (flags & O_CREAT) {
		const vfs_inode_t *dir = task_current()->walking && d->parent ? d->parent->inode : NULL;
		if (open_again(&gone, dir, d->name, dir ? name_ended(dir, d->name) : 0)) goto again;
	}
	return -ENOENT;
}

/* execve's open of an image (a program, a script, an interpreter), as Linux's
 * do_open_execat: path's file, or the one src has open. A regular file this task may
 * execute, on a mount that lets it, that nobody has open for writing (ETXTBSY); while
 * it is held nobody opens it for writing either, if every open of it is such a one.
 * The caller holds it in no descriptor table, so whatever other threads do to names
 * and descriptors, its ids, its headers and its pages come from one file. */
int vfs_open_exec(const char *path, vfs_file_t *src, int nofollow, vfs_file_t **fp)
{
	process_t *p = task_current();
	const int flags = O_RDONLY | O_KEXEC | (nofollow ? O_NOFOLLOW : 0);
	vfs_file_t *f = NULL;
	int r;
	if (!src) {
		r = open_path(&f, task_fsuid(p), task_fsgid(p), 0, path, flags, 0);
	} else {
		r = vfs_check_perm(src->inode, MAY_EXEC, task_fsuid(p), task_fsgid(p));
		if (!r) r = open_refused(src->inode, flags, src->mnt_flags, 0);
		if (!r && src->path[0] == '/') r = vfs_ll_check_file(src, LANDLOCK_ACCESS_FS_EXECUTE);
		if (!r && !(f = vfs_file_reopen(src, flags))) r = -EACCES;
	}
	if (r) return r;
	if (!vfs_deny_write(f) && __atomic_load_n(&f->inode->write_refs, __ATOMIC_ACQUIRE)) {
		fput(f);
		return -ETXTBSY;
	}
	*fp = f;
	return 0;
}

/* ── File leases: fcntl F_SETLEASE ──
 * A lease is held by an open file description. An open (or truncate) that
 * conflicts with one - any open against a write lease, an open for writing or a
 * truncate against a read lease - breaks it: the holder's owner (set to the
 * caller when the lease was taken, unless F_SETOWN had one) gets F_SETSIG's
 * signal, SIGIO by default, and the opener waits until the holder downgrades or
 * lets go, or lease-break-time seconds pass and the kernel does it; with
 * O_NONBLOCK it gets EWOULDBLOCK at once. As Linux (fs/locks.c). Samba and
 * NFS servers keep their caches coherent this way. */
#define LEASE_RD   (0 + 1)   /* F_RDLCK + 1 */
#define LEASE_WR   (1 + 1)   /* F_WRLCK + 1 */
#define LEASE_NONE (2 + 1)   /* F_UNLCK + 1: a break's target, the lease removed */
static spinlock_t lease_lock = SPINLOCK_INIT;
int vfs_lease_break_time = 45;

static void lease_unlink_locked(vfs_file_t *f)
{
	for (vfs_file_t **pp = &f->inode->leases; *pp; pp = &(*pp)->lease_next)
		if (*pp == f) { *pp = f->lease_next; break; }
	f->lease_next = NULL;
	f->lease = f->lease_to = 0;
}

static void lease_release(vfs_file_t *f)
{
	if (!f || !f->lease) return;
	uint64_t fl = spin_lock_irq(&lease_lock);
	if (f->lease) lease_unlink_locked(f);
	spin_unlock_irq(&lease_lock, fl);
}

/* Is there a lease on in, other than f's, that type would conflict with? */
static int lease_other_locked(vfs_inode_t *in, vfs_file_t *f)
{
	for (vfs_file_t *o = in->leases; o; o = o->lease_next)
		if (o != f) return 1;
	return 0;
}

long vfs_lease_set(vfs_file_t *f, int type)
{
	vfs_inode_t *in = f->inode;
	if (!in || !S_ISREG(in->mode)) return -EINVAL;
	if (type != 0 && type != 1 && type != 2) return -EINVAL;
	long r = 0;
	uint64_t fl = spin_lock_irq(&lease_lock);
	if (type == 2) {                                   /* F_UNLCK */
		if (f->lease) lease_unlink_locked(f);
	} else if (f->lease_to) {
		/* being broken: only coming down to what the break asks for */
		if (type == 0 && f->lease_to == LEASE_RD) { f->lease = LEASE_RD; f->lease_to = 0; }
		else if (!(type == 0 && f->lease == LEASE_RD)) r = -EAGAIN;
	} else if (type == 0) {                            /* F_RDLCK */
		/* no writer at all, this file included; no write lease elsewhere */
		uint32_t mine = f->write_counted ? 1 : 0;
		if ((f->flags & 3) != 0 || in->write_refs > mine) r = -EAGAIN;
		for (vfs_file_t *o = in->leases; o && !r; o = o->lease_next)
			if (o != f && o->lease == LEASE_WR) r = -EAGAIN;
	} else {                                           /* F_WRLCK */
		/* open nowhere else: this file is the inode's only open one */
		if (in->open_refs > 1 || lease_other_locked(in, f)) r = -EAGAIN;
	}
	if (!r && type != 2 && !f->lease_to) {
		if (!f->lease) { f->lease_next = in->leases; in->leases = f; }
		f->lease = (uint8_t)(type + 1);
	}
	spin_unlock_irq(&lease_lock, fl);
	if (!r && type != 2 && !f->owner) {   /* who the break signals, if F_SETOWN named none */
		process_t *p = task_current();
		vfs_file_set_owner(f, p->tgid ? p->tgid : p->pid, 1);   /* F_OWNER_PID */
	}
	return r;
}

/* F_GETLEASE: the lease, or while it is being broken what it must come down to */
int vfs_lease_get(vfs_file_t *f)
{
	uint64_t fl = spin_lock_irq(&lease_lock);
	int t = f->lease_to ? f->lease_to - 1 : f->lease ? f->lease - 1 : 2;
	spin_unlock_irq(&lease_lock, fl);
	return t;
}

/* Does lease l stand in the way of an open for_write (or for reading)? */
static int lease_conflicts(vfs_file_t *l, int for_write)
{
	return l->lease && (for_write || l->lease == LEASE_WR);
}

#define LEASE_SIGNAL_MAX 8

/* Break what stands in the way of an open of in (for_write: writing or truncate).
 * 0 when nothing does any more; -EWOULDBLOCK for nonblock; -EINTR on a signal.
 * The caller holds the inode (an open reference) and no lock: this may sleep for
 * lease-break-time. */
static int lease_break_inner(vfs_inode_t *in, int for_write, int nonblock);

/* truncate(2) by name: the inode is held like an open's while the break waits */
int vfs_lease_break_truncate(vfs_inode_t *in)
{
	if (!in || !__atomic_load_n(&in->leases, __ATOMIC_ACQUIRE)) return 0;
	atomic_fetch_add32((volatile uint32_t *)&in->open_refs, 1);
	vfs_walk_done(task_current());
	int r = lease_break_inner(in, 1, 0);
	vfs_inode_put(in);
	return r;
}

int vfs_lease_break(vfs_inode_t *in, int for_write, int nonblock)
{
	return lease_break_inner(in, for_write, nonblock);
}

static int lease_break_inner(vfs_inode_t *in, int for_write, int nonblock)
{
	if (!in || !__atomic_load_n(&in->leases, __ATOMIC_ACQUIRE)) return 0;
	uint8_t target = for_write ? LEASE_NONE : LEASE_RD;
	for (;;) {
		vfs_file_t *sig[LEASE_SIGNAL_MAX];
		int nsig = 0, conflict = 0;
		uint64_t now = mono_ns(), next = ~0ULL;
		uint64_t fl = spin_lock_irq(&lease_lock);
		vfs_file_t *l = in->leases;
		while (l) {
			vfs_file_t *nx = l->lease_next;
			if (!lease_conflicts(l, for_write)) { l = nx; continue; }
			if (!l->lease_to || l->lease_to < target) {   /* newly broken, or further */
				if (!l->lease_to)
					l->lease_deadline = now + (uint64_t)vfs_lease_break_time * 1000000000ULL;
				l->lease_to = target;
				if (nsig < LEASE_SIGNAL_MAX) {
					atomic_fetch_add32((volatile uint32_t *)&l->refcount, 1);
					sig[nsig++] = l;
				}
			}
			if (!nonblock && now >= l->lease_deadline) {   /* its holder had the time it gets */
				if (l->lease_to == LEASE_NONE) lease_unlink_locked(l);
				else { l->lease = LEASE_RD; l->lease_to = 0; }
			} else {
				conflict = 1;
				if (l->lease_deadline < next) next = l->lease_deadline;
			}
			l = nx;
		}
		spin_unlock_irq(&lease_lock, fl);
		for (int i = 0; i < nsig; i++) { vfs_file_signal_owner(sig[i]); fput(sig[i]); }
		if (!conflict) return 0;
		if (nonblock) return -EWOULDBLOCK;
		if (task_has_actionable_signal()) return -EINTR;
		uint64_t poll = now + 10000000ULL;   /* the holder's F_SETLEASE is seen within 10 ms */
		task_sleep_until_ns(next < poll ? next : poll);
	}
}

/* Linux mode_strip_sgid: a group-executable setgid non-directory made in a
 * setgid directory by someone outside its group, without CAP_FSETID, must not
 * keep S_ISGID (CVE-2018-13405). */
static int sgid_strip(mode_t dmode, gid_t dgid, mode_t mode)
{
	if (!(dmode & S_ISGID) || S_ISDIR(mode) || (mode & (S_ISGID | 0010)) != (S_ISGID | 0010)) return 0;
	process_t *p = task_current();
	fs_cred_t c;
	fs_cred_task(p, &c);
	return !fs_in_group(&c, dgid) && !capable_task(p, CAP_FSETID);
}

/* Linux file_remove_privs (setattr_should_drop_suidgid): a write, truncate or
 * fallocate on a regular file by a task without CAP_FSETID takes S_ISUID away,
 * and S_ISGID when it means set-group-ID (group execute set) or the writer is
 * outside the file's group. It is done as
 * notify_change with ATTR_FORCE: no permission check, append-only too. */
void vfs_remove_privs(vfs_inode_t *in)
{
	if (!in || !S_ISREG(in->mode) || !(in->mode & (S_ISUID | S_ISGID))) return;
	process_t *p = task_current();
	if (!p || capable_task(p, CAP_FSETID)) return;
	mode_t m = in->mode & 07777 & ~(mode_t)S_ISUID;
	if (m & S_ISGID) {
		/* without group execute it marks mandatory locking: kept for a member */
		fs_cred_t c;
		fs_cred_task(p, &c);
		if ((m & 0010) || !fs_in_group(&c, in->gid)) m &= ~(mode_t)S_ISGID;
	}
	if (m == (in->mode & 07777)) return;
	vfs_iattr_t a = { .valid = ATTR_MODE, .mode = m };
	vfs_iattr_ctime(&a);
	if (in->iops && in->iops->setattr) in->iops->setattr(in, &a);
	else vfs_iattr_apply(in, &a);
}

/* Linux vfs_prepare_mode: S_ISGID is judged before the umask, which may take
 * the group execute bit away (LTP creat09 with umask S_IXGRP kept it). A filesystem
 * with ACLs takes the umask off itself, if the directory has no default ACL. */
static mode_t prepare_mode(const vfs_inode_t *dir, mode_t mode, mode_t umask)
{
	if (dir && sgid_strip(dir->mode, dir->gid, mode)) mode &= ~(mode_t)S_ISGID;
	return dir && dir->posixacl ? mode : mode & ~umask;
}

gid_t vfs_new_inode_gid(mode_t dmode, gid_t dgid, mode_t *mode)
{
	if (!(dmode & S_ISGID)) return task_fsgid(task_current());
	if (S_ISDIR(*mode)) { *mode |= S_ISGID; return dgid; }
	if (sgid_strip(dmode, dgid, *mode)) *mode &= ~(mode_t)S_ISGID;
	return dgid;
}

/* ── flock(2): BSD whole-file advisory locks, tied to the open file ──
 * LOCK_SH=1 LOCK_EX=2 LOCK_NB=4 LOCK_UN=8. The lock follows the open file
 * description (shared by dup/fork), released when the file is finally closed. */
static spinlock_t flock_lock = SPINLOCK_INIT;

void vfs_flock_release(vfs_file_t *f)
{
	if (!f || !f->inode || !f->flock_held) return;
	uint64_t fl = spin_lock_irq(&flock_lock);
	if (f->flock_held == 2 && f->inode->flock_ex == f) f->inode->flock_ex = NULL;
	else if (f->flock_held == 1 && f->inode->flock_sh > 0) f->inode->flock_sh--;
	f->flock_held = 0;
	spin_unlock_irq(&flock_lock, fl);
}

/* try to acquire LOCK_SH(1)/LOCK_EX(2); 0 = got it, -11 (EWOULDBLOCK) = conflict */
int vfs_flock_try(vfs_file_t *f, int cmd)
{
	if (!f || !f->inode) return -EBADF;
	vfs_inode_t *in = f->inode;
	uint64_t fl = spin_lock_irq(&flock_lock);
	int other_ex = in->flock_ex && in->flock_ex != f;
	int other_sh = in->flock_sh - (f->flock_held == 1 ? 1 : 0);
	int conflict = (cmd == 2) ? (other_ex || other_sh > 0) : other_ex;
	if (conflict) { spin_unlock_irq(&flock_lock, fl); return -EAGAIN; }
	if (f->flock_held == 2) in->flock_ex = NULL;          /* drop prior hold */
	else if (f->flock_held == 1) in->flock_sh--;
	if (cmd == 2) { in->flock_ex = f; f->flock_held = 2; }
	else          { in->flock_sh++;  f->flock_held = 1; }
	spin_unlock_irq(&flock_lock, fl);
	return 0;
}

/* ── POSIX advisory record locks (fcntl F_SETLK/F_GETLK) ─────────────
 * Owned by the process (pid); byte ranges; released on close of any fd to the
 * file and on process exit. A global list — fine for the small lock counts in
 * practice (sqlite, dpkg). type: 0=F_RDLCK 1=F_WRLCK.
 * Open file description locks (F_OFD_*) share the table: their owner is the
 * vfs_file_t address, a kernel pointer and so negative as a long, never a pid.
 * They go when the last reference to that open file goes. */
typedef struct posix_lock {
	void              *inode;
	long               pid;   /* owner: pid, or (long)file for OFD locks */
	int                type;
	int64_t            start, end;
	struct posix_lock *next;
} posix_lock_t;

static posix_lock_t *g_plocks = NULL;
static spinlock_t    plock_lock = SPINLOCK_INIT;

static int pl_overlap(posix_lock_t *l, int64_t s, int64_t e)
{ return l->start <= e && s <= l->end; }

/* touching or overlapping: [s,e] and l could be one range (an end of
 * 0x7FFF... is "to EOF and beyond", which has no next byte) */
#define PL_EOF 0x7FFFFFFFFFFFFFFFLL
static int pl_touch(posix_lock_t *l, int64_t s, int64_t e)
{
	return (e == PL_EOF || l->start <= e + 1) && (l->end == PL_EOF || s <= l->end + 1);
}

/* Take [start,end] out of pid's records on inode, as Linux does: a record inside
 * it goes, one that sticks out keeps the part outside, one around it is split in
 * two. An owner's records never overlap, so a split is the only one touched.
 * Caller holds plock_lock. -ENOMEM (nothing changed) if the split finds no memory. */
static int pl_cut(void *inode, long pid, int64_t start, int64_t end)
{
	posix_lock_t **pp = &g_plocks;
	while (*pp) {
		posix_lock_t *l = *pp;
		if (l->inode != inode || l->pid != pid || !pl_overlap(l, start, end)) { pp = &l->next; continue; }
		if (l->start < start && l->end > end) {
			posix_lock_t *r = kmalloc(sizeof(*r));
			if (!r) return -ENOMEM;
			*r = *l;
			r->start = end + 1;
			l->end = start - 1;
			l->next = r;
			return 0;
		}
		if (l->start < start)    { l->end = start - 1; pp = &l->next; }
		else if (l->end > end)   { l->start = end + 1; pp = &l->next; }
		else                     { *pp = l->next; kfree(l); }
	}
	return 0;
}

/* returns 0 if granted, -11 (EAGAIN) on conflict; F_UNLCK via vfs_posix_unlock */
int vfs_posix_setlk(void *inode, long pid, int type, int64_t start, int64_t end)
{
	uint64_t f = spin_lock_irq(&plock_lock);
	for (posix_lock_t *l = g_plocks; l; l = l->next) {
		if (l->inode != inode || l->pid == pid) continue;
		if (pl_overlap(l, start, end) && (type == 1 || l->type == 1)) {
			spin_unlock_irq(&plock_lock, f);
			return -EAGAIN;   /* conflicting lock held by another process */
		}
	}
	/* this pid's own records: one of the same type that touches the range joins
	 * it, then the range is cut out of the rest and added as one record */
	posix_lock_t *nl = kmalloc(sizeof(*nl));
	if (!nl) { spin_unlock_irq(&plock_lock, f); return -ENOMEM; }
	for (posix_lock_t *l = g_plocks; l; l = l->next) {
		if (l->inode != inode || l->pid != pid || l->type != type || !pl_touch(l, start, end)) continue;
		if (l->start < start) start = l->start;
		if (l->end > end) end = l->end;
	}
	if (pl_cut(inode, pid, start, end)) { spin_unlock_irq(&plock_lock, f); kfree(nl); return -ENOMEM; }
	nl->inode = inode; nl->pid = pid; nl->type = type;
	nl->start = start; nl->end = end;
	nl->next = g_plocks; g_plocks = nl;
	spin_unlock_irq(&plock_lock, f);
	return 0;
}

void vfs_posix_unlock(void *inode, long pid, int64_t start, int64_t end)
{
	uint64_t f = spin_lock_irq(&plock_lock);
	pl_cut(inode, pid, start, end);
	spin_unlock_irq(&plock_lock, f);
}

/* find a lock conflicting with the (type,range) request; returns 1 + fills the
 * holder's type/range/pid, or 0 if the range is free. */
int vfs_posix_getlk(void *inode, long pid, int *type, int64_t *start, int64_t *end, int *holder_pid)
{
	/* the conflicting record that starts lowest, as Linux's sorted list gives */
	uint64_t f = spin_lock_irq(&plock_lock);
	posix_lock_t *c = NULL;
	for (posix_lock_t *l = g_plocks; l; l = l->next) {
		if (l->inode != inode || l->pid == pid) continue;
		if (pl_overlap(l, *start, *end) && (*type == 1 || l->type == 1) && (!c || l->start < c->start))
			c = l;
	}
	if (c) { *type = c->type; *start = c->start; *end = c->end; *holder_pid = c->pid < 0 ? -1 : (int)c->pid; }
	spin_unlock_irq(&plock_lock, f);
	return c != NULL;
}

static void plock_drop(void *inode, long pid, int all)
{
	uint64_t f = spin_lock_irq(&plock_lock);
	posix_lock_t **pp = &g_plocks;
	while (*pp) {
		posix_lock_t *l = *pp;
		if (l->pid == pid && (all || l->inode == inode)) { *pp = l->next; kfree(l); }
		else pp = &l->next;
	}
	spin_unlock_irq(&plock_lock, f);
}

void vfs_posix_drop_pid(int pid)              { plock_drop(NULL, pid, 1); }
void vfs_posix_drop_pid_inode(void *in, int pid) { plock_drop(in, pid, 0); }
void vfs_posix_drop_ofd(vfs_file_t *f)        { plock_drop(NULL, (long)(uintptr_t)f, 1); }

int vfs_close(int fd)
{
	process_t  *p = task_current();
	vfs_file_t *f = fd_remove(p->fds, fd);   /* atomic detach: only one close wins */
	if (!f) return -1;
	if (f->inode && p) vfs_posix_drop_pid_inode(f->inode, (int)p->tgid);
	if (p) vfs_dnotify_flush(f, p->fds);    /* its dnotify watch ends with the fd */
	fput(f);
	return 0;
}

/* A read moves the file's atime, as Linux's touch_atime: never on a noatime or
 * read-only mount or for O_NOATIME, not for a directory on a nodiratime one;
 * on strictatime at every read, else (relatime, the default) only when the
 * atime is not past the mtime or ctime, or is a day old. Ranix never moved it
 * (LTP mount03: a read under relatime left it). Regular files and directories. */
static int ts_ge(int64_t s1, uint32_t n1, int64_t s2, uint32_t n2) { return s1 > s2 || (s1 == s2 && n1 >= n2); }
void vfs_file_accessed(vfs_file_t *f)
{
	vfs_inode_t *in = f ? f->inode : NULL;
	unsigned long m = f ? f->mnt_flags : 0;
	if (!in || (f->flags & O_NOATIME) || IS_NOATIME(in) || (m & (MS_NOATIME | MS_RDONLY))) return;
	if (!S_ISREG(in->mode) && !S_ISDIR(in->mode)) return;
	if (S_ISDIR(in->mode) && (m & MS_NODIRATIME)) return;
	int64_t s, ns;
	ranix_walltime(&s, &ns);
	if (!(m & MS_STRICTATIME) && !ts_ge(in->mtime, in->mtime_nsec, in->atime, in->atime_nsec) &&
	    !ts_ge(in->ctime, in->ctime_nsec, in->atime, in->atime_nsec) && s - in->atime < 24 * 3600)
		return;
	if (in->atime == s && in->atime_nsec == (uint32_t)ns) return;
	vfs_iattr_t a;
	memset(&a, 0, sizeof a);
	a.valid = ATTR_ATIME;
	a.atime = s;
	a.atime_nsec = (uint32_t)ns;
	vfs_inode_setattr(in, &a);
}

ssize_t vfs_file_read(vfs_file_t *f, void *buf, size_t len)
{
	ssize_t r;
	mode_t m = f->inode->mode;
	/* Only vfs_open files have these types, so their access mode is real. Without
	 * this a write-only open reads a file its opener has no read permission on. */
	if ((S_ISREG(m) || S_ISBLK(m) || S_ISCHR(m) || S_ISFIFO(m)) && (f->flags & 3) == O_WRONLY)
		r = -9; /* EBADF (a pipe's write end too) */
	else if (S_ISDIR(m))
		r = -21; /* EISDIR */
	else
		r = (f->inode->fops && f->inode->fops->read)
		  ? f->inode->fops->read(f, buf, len) : -22; /* EINVAL */
	if (r > 0) notify_file(f, IN_ACCESS);
	task_io_moved(r, 0);
	if (r >= 0 && len) vfs_file_accessed(f);   /* also a read at the end, as filemap_read (LTP mount03) */
	return r;
}

ssize_t vfs_read(int fd, void *buf, size_t len)
{
	FDGET_POS(f, fd);
	return f.file ? vfs_file_read(f.file, buf, len) : -EBADF;
}

/* RLIMIT_FSIZE, as Linux: a regular file grows no further than the limit; a
 * write is cut to it, and one that starts at or past it raises SIGXFSZ and is
 * EFBIG. The limit was stored and never applied (LTP setrlimit01: 26 bytes
 * written past a limit of 10). 0, or -EFBIG; *len may shrink. */
int vfs_fsize_check(vfs_inode_t *in, off_t pos, size_t *len)
{
	process_t *p = task_current();
	if (!in || !S_ISREG(in->mode) || !p || !p->rlim_set || p->rlim_cur[RLIMIT_FSIZE] == RLIM_INFINITY) return 0;
	uint64_t lim = p->rlim_cur[RLIMIT_FSIZE];
	if (pos < 0 || (uint64_t)pos >= lim) {
		if (*len == 0) return 0;
		task_signal(p, SIGXFSZ);
		return -EFBIG;
	}
	if ((uint64_t)pos + *len > lim) *len = (size_t)(lim - (uint64_t)pos);
	return 0;
}

/* memfd seals (Linux shmem): F_SEAL_WRITE and F_SEAL_FUTURE_WRITE refuse any
 * write, F_SEAL_GROW one past the end; F_SEAL_SHRINK and F_SEAL_GROW a resize
 * that way. Ranix stored no seals and F_ADD_SEALS said EINVAL (LTP
 * memfd_create01). 0 or -EPERM. */
#define F_SEAL_SHRINK_       0x0002
#define F_SEAL_GROW_         0x0004
#define F_SEAL_WRITE_        0x0008
#define F_SEAL_FUTURE_WRITE_ 0x0010
int vfs_seal_write(vfs_inode_t *in, uint64_t pos, size_t len)
{
	uint32_t s = in ? __atomic_load_n(&in->seals, __ATOMIC_ACQUIRE) : 0;
	if (!s || !len) return 0;
	if (s & (F_SEAL_WRITE_ | F_SEAL_FUTURE_WRITE_)) return -EPERM;
	if ((s & F_SEAL_GROW_) && pos + len > in->size) return -EPERM;
	return 0;
}

int vfs_seal_resize(vfs_inode_t *in, uint64_t len)
{
	uint32_t s = in ? __atomic_load_n(&in->seals, __ATOMIC_ACQUIRE) : 0;
	if ((s & F_SEAL_SHRINK_) && len < in->size) return -EPERM;
	if ((s & F_SEAL_GROW_) && len > in->size) return -EPERM;
	return 0;
}

/* write(2) on an open file: the access mode, O_APPEND, an immutable or swap
 * file, RLIMIT_FSIZE and memfd seals, as Linux's vfs_write and
 * generic_write_checks; then the write. pos NULL: at the file's position,
 * which moves, as write(2). Else at *pos through a copy of the file that
 * leaves the shared position alone, as pwrite(2), and *pos ends past what was
 * written. write(2), writev(2) and io_uring's writes all come through here,
 * so none of them can miss a check the others make. */
ssize_t vfs_file_write(vfs_file_t *f, const void *buf, size_t len, off_t *pos)
{
	vfs_file_t c, *w = f;
	if (pos) { memcpy(&c, f, sizeof c); c.pos = *pos; w = &c; }
	ssize_t r;
	mode_t m = f->inode->mode;
	if ((S_ISREG(m) || S_ISBLK(m) || S_ISCHR(m) || S_ISFIFO(m)) && (f->flags & 3) == O_RDONLY) {
		r = -9; /* EBADF */
	} else if (!f->inode->fops || !f->inode->fops->write) {
		r = -22; /* EINVAL */
	} else if (f->inode->swapfile) {
		r = -ETXTBSY;   /* opened before swapon: swap owns its blocks now */
	} else {
		/* O_APPEND: each write lands at end of file, regardless of the seek pos. */
		if ((f->flags & O_APPEND) && S_ISREG(f->inode->mode))
			w->pos = (off_t)f->inode->size;
		r = IS_IMMUTABLE(f->inode) ? -EPERM : 0;   /* Linux generic_write_checks */
		if (!r) r = vfs_fsize_check(f->inode, w->pos, &len);
		if (!r) r = vfs_seal_write(f->inode, (uint64_t)w->pos, len);
		if (!r && len) vfs_remove_privs(f->inode);
		uint64_t was = (uint64_t)f->inode->size;
		if (!r) r = f->inode->fops->write(w, buf, len);
		if (r > 0 && S_ISREG(m) && (uint64_t)f->inode->size > was) filecopy_isize_extended(f->inode, was);
	}
	if (r > 0) notify_file(f, IN_MODIFY);
	task_io_moved(r, 1);
	r = vfs_write_synced(f, r, 0);
	if (pos) *pos = c.pos;
	return r;
}

ssize_t vfs_write(int fd, const void *buf, size_t len)
{
	FDGET_POS(f, fd);
	return f.file ? vfs_file_write(f.file, buf, len, NULL) : -EBADF;
}

/* pread and pwrite: I/O at a given offset that leaves the file's position as
 * it was. The position belongs to the open file, which every thread (and every
 * process after fork) holding the descriptor shares. Moving it there and back,
 * as these used to, let threads move it under each other: four threads reading
 * one file got another block's bytes several times a second, and libext2fs,
 * which reads bitmaps that way, made e2fsck report damage that was not on the
 * disk (Casper, 11-27). A pwrite racing the same way lands in the wrong place.
 * The I/O goes through a copy of the open file with a position of its own: the
 * filesystem sees the same inode, flags and private data, and the shared
 * position is never touched. A file with its own seek sets the copy's. */
static ssize_t vfs_file_pio(vfs_file_t *f, void *buf, size_t len, off_t off, int write)
{
	if (off < 0) return -EINVAL;
	ssize_t r;
	mode_t m = f->inode->mode;
	vfs_file_t c;
	if (S_ISFIFO(m) || (m & 0xF000) == 0xC000 /* socket */ || (S_ISCHR(m) && !(f->inode->fops && f->inode->fops->seek))) {
		r = -ESPIPE;
	} else if (S_ISDIR(m)) {
		r = write ? -EBADF : -EISDIR;
	} else if ((S_ISREG(m) || S_ISBLK(m) || S_ISCHR(m)) && (f->flags & 3) == (write ? O_RDONLY : O_WRONLY)) {
		r = -EBADF;
	} else if (!f->inode->fops || !(write ? (void *)f->inode->fops->write : (void *)f->inode->fops->read)) {
		r = -EINVAL;
	} else if (write && f->inode->swapfile) {
		r = -ETXTBSY;
	} else {
		memcpy(&c, f, sizeof c);
		/* Linux: on an O_APPEND file pwrite appends whatever the offset */
		if (write && (f->flags & O_APPEND) && S_ISREG(m)) off = (off_t)f->inode->size;
		c.pos = off;
		r = 0;
		if (f->inode->fops->seek) {
			off_t at = f->inode->fops->seek(&c, off, SEEK_SET);
			if (at < 0) r = at;
		}
		if (!r && write && IS_IMMUTABLE(f->inode)) r = -EPERM;   /* Linux generic_write_checks */
		if (!r && write) r = vfs_fsize_check(f->inode, off, &len);
		if (!r && write) r = vfs_seal_write(f->inode, (uint64_t)off, len);
		if (!r && write && len) vfs_remove_privs(f->inode);
		uint64_t was = (uint64_t)f->inode->size;
		if (!r) r = write ? f->inode->fops->write(&c, buf, len) : f->inode->fops->read(&c, buf, len);
		/* the copy only moves the offset: per-open state the read or write
		 * set (sysfs's "read since open" for POLLPRI) belongs to the file */
		if (c.priv != f->priv) f->priv = c.priv;
		if (r > 0 && write && S_ISREG(f->inode->mode) && (uint64_t)f->inode->size > was) filecopy_isize_extended(f->inode, was);
	}
	if (r > 0) notify_file(f, write ? IN_MODIFY : IN_ACCESS);
	task_io_moved(r, write);
	if (r >= 0 && len && !write) vfs_file_accessed(f);
	if (write) r = vfs_write_synced(f, r, 0);
	return r;
}

ssize_t vfs_file_pread(vfs_file_t *f, void *buf, size_t len, off_t off)        { return vfs_file_pio(f, buf, len, off, 0); }
ssize_t vfs_file_pwrite(vfs_file_t *f, const void *buf, size_t len, off_t off) { return vfs_file_pio(f, (void *)buf, len, off, 1); }

static ssize_t vfs_pio(int fd, void *buf, size_t len, off_t off, int write)
{
	if (off < 0) return -EINVAL;   /* before the descriptor is looked at, as Linux */
	FDGET(f, fd);
	return f.file ? vfs_file_pio(f.file, buf, len, off, write) : -EBADF;
}

ssize_t vfs_pread(int fd, void *buf, size_t len, off_t off)         { return vfs_pio(fd, buf, len, off, 0); }
ssize_t vfs_pwrite(int fd, const void *buf, size_t len, off_t off)  { return vfs_pio(fd, (void *)buf, len, off, 1); }

/* the call with the task's file I/O buffers taken for the kernel's (hal.h) */
#define VFS_KBUF(call) ({ int k_ = fop_kbuf_enter(); ssize_t r_ = (call); fop_kbuf_leave(k_); r_; })
ssize_t vfs_kread(vfs_file_t *f, void *kbuf, size_t len)        { return VFS_KBUF(f->inode->fops->read(f, kbuf, len)); }
ssize_t vfs_kwrite(vfs_file_t *f, const void *kbuf, size_t len) { return VFS_KBUF(f->inode->fops->write(f, kbuf, len)); }
ssize_t vfs_file_kread(vfs_file_t *f, void *kbuf, size_t len)        { return VFS_KBUF(vfs_file_read(f, kbuf, len)); }
ssize_t vfs_file_kwrite(vfs_file_t *f, const void *kbuf, size_t len) { return VFS_KBUF(vfs_file_write(f, kbuf, len, NULL)); }
ssize_t vfs_kread_fd(int fd, void *kbuf, size_t len)            { return VFS_KBUF(vfs_read(fd, kbuf, len)); }
ssize_t vfs_kwrite_fd(int fd, const void *kbuf, size_t len)     { return VFS_KBUF(vfs_write(fd, kbuf, len)); }

off_t vfs_file_seek(vfs_file_t *f, off_t off, int whence)
{
	/* pipes are not seekable; a character device only when its driver says how
	 * (Linux: /dev/null, zero and full answer 0) */
	if (f->inode && (f->inode->mode & 0170000) == 0010000) return -ESPIPE;   /* S_IFIFO */
	if (f->inode && (f->inode->mode & 0170000) == 0020000 &&
	    !(f->inode->fops && f->inode->fops->seek)) return -ESPIPE;          /* S_IFCHR */
	if (f->inode && (f->inode->mode & 0170000) == 0140000) return -ESPIPE;   /* S_IFSOCK: pread/pwrite too */

	off_t newpos;
	if ((whence == SEEK_DATA || whence == SEEK_HOLE) && f->inode && S_ISREG(f->inode->mode)) {
		/* before a filesystem's own seek (ext2, ntfs know only SET/CUR/END):
		 * one that knows its holes says where they are; any other regular file
		 * is data up to EOF, where the one hole is (Linux's
		 * generic_file_llseek_size); an offset at or past EOF is ENXIO */
		if (f->inode->fops && f->inode->fops->seek_data) {
			newpos = f->inode->fops->seek_data(f->inode, off, whence == SEEK_HOLE);
			if (newpos < 0) return newpos;
		} else {
			if (off < 0 || (uint64_t)off >= f->inode->size) return -ENXIO;
			newpos = whence == SEEK_HOLE ? (off_t)f->inode->size : off;
		}
		f->pos = newpos;
		return newpos;
	}

	if (f->inode->fops && f->inode->fops->seek)
		return f->inode->fops->seek(f, off, whence);

	switch (whence) {
	case SEEK_SET: newpos = off; break;
	case SEEK_CUR: newpos = f->pos + off; break;
	case SEEK_END: newpos = (off_t)f->inode->size + off; break;
	default:       return -EINVAL;
	}
	if (newpos < 0) return -EINVAL;
	f->pos = newpos;
	return newpos;
}

off_t vfs_seek(int fd, off_t off, int whence)
{
	FDGET_POS(f, fd);
	return f.file ? vfs_file_seek(f.file, off, whence) : -EBADF;
}

int vfs_mkdir(const char *path, mode_t mode)
{
	/* An existing target is EEXIST even on a read-only mount: mkdir -p walks every
	 * parent, and a session's read-only root must not stop it at the first one. */
	if (vfs_dentry_resolve(path)) return -EEXIST;
	if (vfs_path_mnt_flags(path) & MS_RDONLY) return -EROFS;

	const char *dname;
	char *dir_path = vfs_parent_alloc(path, &dname);
	if (!dir_path) return -ENOMEM;
	if (new_name_too_long(dname)) { kfree(dir_path); return -ENAMETOOLONG; }

	vfs_dentry_t *parent = vfs_dentry_resolve(dir_path);
	if (!parent || !parent->inode || !parent->inode->iops) { kfree(dir_path); return -ENOENT; }   /* mkdirp callers go by ENOENT */
	if (not_dir(parent)) { kfree(dir_path); return -ENOTDIR; }
	if (vfs_dentry_readonly(parent)) { kfree(dir_path); return -EROFS; } /* EROFS */

	process_t *p = task_current();
	int pr = may_change(parent->inode);
	if (!pr) pr = ll_check(parent, LANDLOCK_ACCESS_FS_MAKE_DIR);
	if (pr) { kfree(dir_path); return pr; }
	if (!parent->inode->iops->mkdir) { kfree(dir_path); return -1; }   /* EPERM, as Linux */

	mode_t cmode = prepare_mode(parent->inode, mode | S_IFDIR, fs_umask_of((struct process *)p)) & ~(mode_t)S_IFDIR;
	uint32_t ended = name_ended(parent->inode, dname);
	int mr = dir_dead(parent->inode) ? -ENOENT : parent->inode->iops->mkdir(parent->inode, dname, cmode);
	if (mr != 0) { kfree(dir_path); return mr < -1 ? mr : -1; }   /* a racing mkdir -p needs EEXIST */

	vfs_inode_t *in = parent->inode->iops->lookup(parent->inode, dname);
	dentry_adopt(parent, dname, in, ended);
	if (vfs_inotify_hook && vfs_inotify_users)
		vfs_inotify_hook(dir_path, 0x00000100 /*IN_CREATE*/ | IN_ISDIR, dname);
	kfree(dir_path);
	return 0;
}

int vfs_mkfifo(const char *path, mode_t mode)
{
	/* An existing target is EEXIST even on a read-only mount: mkdir -p walks every
	 * parent, and a session's read-only root must not stop it at the first one. */
	if (vfs_dentry_resolve(path)) return -EEXIST;
	if (vfs_path_mnt_flags(path) & MS_RDONLY) return -EROFS;
	const char *fname;
	char *dir_path = vfs_parent_alloc(path, &fname);
	if (!dir_path) return -ENOMEM;
	if (new_name_too_long(fname)) { kfree(dir_path); return -ENAMETOOLONG; }

	vfs_dentry_t *parent = vfs_dentry_resolve(dir_path);
	if (!parent || !parent->inode || !parent->inode->iops) { kfree(dir_path); return -ENOENT; }
	if (not_dir(parent)) { kfree(dir_path); return -ENOTDIR; }
	if (vfs_dentry_readonly(parent)) { kfree(dir_path); return -EROFS; } /* EROFS */
	if (!parent->inode->iops->mknod) { kfree(dir_path); return -1; } /* fs doesn't support mknod */
	process_t *p = task_current();
	int pr = may_change(parent->inode);
	if (!pr) pr = ll_check(parent, LANDLOCK_ACCESS_FS_MAKE_FIFO);
	if (pr) { kfree(dir_path); return pr; }

	mode_t cmode = (prepare_mode(parent->inode, mode & 07777, fs_umask_of((struct process *)p)) & 07777) | S_IFIFO;
	uint32_t ended = name_ended(parent->inode, fname);
	int r = dir_dead(parent->inode) ? -ENOENT : parent->inode->iops->mknod(parent->inode, fname, cmode, 0);
	if (r != 0) { kfree(dir_path); return r; }
	vfs_inode_t *in = parent->inode->iops->lookup(parent->inode, fname);
	dentry_adopt(parent, fname, in, ended);
	kfree(dir_path);
	return 0;
}

/* mknod(S_IFREG): a regular file made and not opened, as Linux's vfs_create
 * from mknod. It went through open(O_CREAT | O_WRONLY): an existing name was
 * no error (Linux: EEXIST), and under Landlock the open asked for WRITE_FILE,
 * which a sandbox granted MAKE_REG alone does not have (LTP landlock04). */
int vfs_mkreg(const char *path, mode_t mode)
{
	if (vfs_dentry_resolve(path)) return -EEXIST;
	if (vfs_path_mnt_flags(path) & MS_RDONLY) return -EROFS;
	const char *fname;
	char *dir_path = vfs_parent_alloc(path, &fname);
	if (!dir_path) return -ENOMEM;
	if (new_name_too_long(fname)) { kfree(dir_path); return -ENAMETOOLONG; }
	vfs_dentry_t *parent = vfs_dentry_resolve(dir_path);
	if (!parent || !parent->inode || !parent->inode->iops) { kfree(dir_path); return -ENOENT; }
	if (not_dir(parent)) { kfree(dir_path); return -ENOTDIR; }
	if (vfs_dentry_readonly(parent)) { kfree(dir_path); return -EROFS; }
	if (!parent->inode->iops->create) { kfree(dir_path); return -EACCES; }   /* /proc and the like */
	process_t *p = task_current();
	int pr = may_change(parent->inode);
	if (!pr) pr = ll_check(parent, LANDLOCK_ACCESS_FS_MAKE_REG);
	if (pr) { kfree(dir_path); return pr; }
	mode_t cmode = prepare_mode(parent->inode, mode & 07777, fs_umask_of((struct process *)p));
	uint32_t ended = name_ended(parent->inode, fname);
	vfs_inode_t *held;
	int r = dir_make_file(parent->inode, fname, cmode, &held);
	if (r != 0) { kfree(dir_path); return r < -1 ? r : -EIO; }
	vfs_inode_t *in = parent->inode->iops->lookup(parent->inode, fname);
	dentry_adopt(parent, fname, in, ended);
	create_unhold(held);
	if (vfs_inotify_hook) vfs_inotify_hook(dir_path, 0x00000100 /*IN_CREATE*/, fname);
	kfree(dir_path);
	return 0;
}

/* mknod for character/block device nodes (S_IFCHR/S_IFBLK) — routes to the
 * driver registered for that major:minor (devfs registry). */
int vfs_mknod(const char *path, mode_t mode, dev_t dev)
{
	/* An existing target is EEXIST even on a read-only mount: mkdir -p walks every
	 * parent, and a session's read-only root must not stop it at the first one. */
	if (vfs_dentry_resolve(path)) return -EEXIST;
	if (vfs_path_mnt_flags(path) & MS_RDONLY) return -EROFS;
	const char *fname;
	char *dir_path = vfs_parent_alloc(path, &fname);
	if (!dir_path) return -ENOMEM;
	if (new_name_too_long(fname)) { kfree(dir_path); return -ENAMETOOLONG; }

	vfs_dentry_t *parent = vfs_dentry_resolve(dir_path);
	if (!parent || !parent->inode || !parent->inode->iops) { kfree(dir_path); return -ENOENT; }
	if (not_dir(parent)) { kfree(dir_path); return -ENOTDIR; }
	if (vfs_dentry_readonly(parent)) { kfree(dir_path); return -EROFS; } /* EROFS */
	if (!parent->inode->iops->mknod) { kfree(dir_path); return -1; }
	process_t *p = task_current();
	/* EPERM: device nodes take CAP_MKNOD; anyone may leave a socket name */
	if (p && !capable_task((struct process *)p, CAP_MKNOD) && (mode & 0170000) != 0140000) {
		kfree(dir_path);
		return -EPERM;
	}
	int pr = vfs_check_perm(parent->inode, MAY_WRITE, task_fsuid(p), task_fsgid(p));
	if (!pr) pr = ll_check(parent, ll_make_right(mode));   /* a unix socket's bind comes here too */
	if (pr) { kfree(dir_path); return pr; }

	uint32_t ended = name_ended(parent->inode, fname);
	mode = prepare_mode(parent->inode, mode, fs_umask_of((struct process *)p));
	int r = dir_dead(parent->inode) ? -ENOENT : parent->inode->iops->mknod(parent->inode, fname, mode, dev);
	if (r != 0) { kfree(dir_path); return r; }
	vfs_inode_t *in = parent->inode->iops->lookup(parent->inode, fname);
	dentry_adopt(parent, fname, in, ended);
	kfree(dir_path);
	return 0;
}

int vfs_unlink(const char *path)
{
	return vfs_remove(path, -1);
}

/* want_dir: 1 rmdir, 0 unlink, -1 any (the kernel's own removes). A filesystem
 * with ->remove checks the kind under its lock: the caller's lstat ran
 * unlocked, and a name that turned into another kind since was removed anyway
 * (rmdir took a file a racing creat had made). */
int vfs_remove(const char *path, int want_dir)
{
	const char *fname;
	char *dir_path = vfs_parent_alloc(path, &fname);
	if (!dir_path) return -ENOMEM;

	vfs_dentry_t *parent = vfs_dentry_resolve(dir_path);
	if (not_dir(parent)) { kfree(dir_path); return -ENOTDIR; }
	if (parent && parent->inode && vfs_dentry_readonly(parent)) { kfree(dir_path); return -EROFS; } /* EROFS */
	if (!parent || !parent->inode || !parent->inode->iops || !parent->inode->iops->unlink) {
		kfree(dir_path); return -ENOENT;
	}

	int pr = may_change(parent->inode);
	if (!pr && task_current() && task_current()->landlock) {
		/* rmdir needs REMOVE_DIR, unlink REMOVE_FILE; the kernel's own removes
		 * go by what the name is */
		uint64_t right = want_dir == 1 ? LANDLOCK_ACCESS_FS_REMOVE_DIR : LANDLOCK_ACCESS_FS_REMOVE_FILE;
		if (want_dir < 0 && parent->inode->iops->lookup) {
			vfs_inode_t *vi = parent->inode->iops->lookup(parent->inode, fname);
			if (vi) { right = ll_remove_right(vi->mode); if (!vi->cached) vfs_inode_free(vi); }
		}
		pr = ll_check(parent, right);
	}
	if (pr) { kfree(dir_path); return pr; }
	name_turn_t going;
	pr = names_detach(&going, parent->inode, parent, fname);
	if (pr) { kfree(dir_path); return pr; }
	/* what is refused, told and removed from here on is one and the same file */
	pr = delete_denied(parent->inode, fname);
	if (pr) { names_settle(&going, 0); kfree(dir_path); return pr; }

	uint32_t isdir = 0;
	if (vfs_inotify_hook && vfs_inotify_users && parent->inode->iops->lookup) {
		vfs_inode_t *vi = parent->inode->iops->lookup(parent->inode, fname);
		if (vi) { isdir = S_ISDIR(vi->mode) ? IN_ISDIR : 0; if (!vi->cached) vfs_inode_free(vi); }
	}
	hook_pause(16);   /* test kernels: a second remove of the name lands here */
	int r = want_dir >= 0 && parent->inode->iops->remove
	        ? parent->inode->iops->remove(parent->inode, fname, want_dir)
	        : parent->inode->iops->unlink(parent->inode, fname);
	/* Every filesystem names a missing name -ENOENT; -1 is EPERM. The VFS used to
	 * guess (a name still there after the call: EPERM), and a name re-created by
	 * a racing task turned a plain ENOENT into EPERM (rmdirrace on ramfs). */
	names_settle(&going, r == 0);
	if (r == 0 && vfs_inotify_hook) {
		/* a file's link count changed (IN_ATTRIB), its name went, then the file */
		if (!isdir && vfs_inotify_users) vfs_inotify_hook(path, IN_ATTRIB, NULL);
		vfs_inotify_hook(dir_path, 0x00000200 /*IN_DELETE*/ | isdir, fname);
		if (vfs_inotify_users) vfs_inotify_hook(path, IN_DELETE_SELF, NULL);   /* and its watch goes */
	}
	kfree(dir_path);
	return r;
}

/* write a file from kernel data without going through the fd table */
int vfs_kernel_install(const char *path, const void *data, size_t len)
{
	return vfs_kernel_install_step(path, data, len, len, NULL);
}

int vfs_kernel_install_step(const char *path, const void *data, size_t len, size_t step, void (*passed)(const void *upto))
{
	const char *fname;
	char *dir_path = vfs_parent_alloc(path, &fname);
	if (!dir_path) return -ENOMEM;

	vfs_dentry_t *parent = vfs_dentry_resolve(dir_path);
	kfree(dir_path);
	if (!parent || !parent->inode || !parent->inode->iops || not_dir(parent)) return -1;

	vfs_inode_t *held;
	if (dir_make_file(parent->inode, fname, 0755, &held) != 0) return -1;

	vfs_inode_t *inode = held ? held : parent->inode->iops->lookup(parent->inode, fname);
	if (!inode) return -1;
	vfs_dentry_create(parent, fname, inode);

	int r = inode->fops && inode->fops->write ? 0 : -1;
	vfs_file_t f = {0};
	f.inode = inode;
	f.pos   = 0;
	f.flags = O_WRONLY;

	for (size_t at = 0, n; !r && at < len; at += n) {
		n = len - at < step ? len - at : step;
		if (vfs_kwrite(&f, (const char *)data + at, n) != (ssize_t)n) {
			vfs_unlink(path);   /* a part of the file is no file, and its pages go back */
			r = -1;
		} else if (passed) {
			passed((const char *)data + at + n);
		}
	}
	create_unhold(held);
	return r;
}

int vfs_symlink(const char *target, const char *linkpath)
{
	if (vfs_path_mnt_flags(linkpath) & MS_RDONLY) return -EROFS;
	const char *fname;
	char *dir_path = vfs_parent_alloc(linkpath, &fname);
	if (!dir_path) return -ENOMEM;
	if (new_name_too_long(fname)) { kfree(dir_path); return -ENAMETOOLONG; }

	/* before the walk to parent, which may stand in the task's one slot
	 * (volatile_slot) that the next walk takes */
	vfs_stat_t ls = {0};
	int there = vfs_lstat(linkpath, &ls) == 0;
	vfs_dentry_t *parent = vfs_dentry_resolve(dir_path);
	kfree(dir_path);
	if (!parent || !parent->inode || !parent->inode->iops) return -1;
	if (not_dir(parent)) return -ENOTDIR;
	if (!parent->inode->iops->symlink) return -EPERM;   /* a filesystem without symlinks (vfat): EPERM, as Linux */
	if (vfs_dentry_readonly(parent)) return -EROFS;
	int pr = may_change(parent->inode);
	if (!pr) pr = ll_check(parent, LANDLOCK_ACCESS_FS_MAKE_SYM);
	if (pr) return pr;

	if (there) return -EEXIST;   /* filesystems report it as a bare -1 */
	uint32_t ended = name_ended(parent->inode, fname);
	int sr = dir_dead(parent->inode) ? -ENOENT : parent->inode->iops->symlink(parent->inode, fname, target);
	if (sr) return sr < -1 ? sr : -5;

	vfs_inode_t *in = parent->inode->iops->lookup(parent->inode, fname);
	dentry_adopt(parent, fname, in, ended);
	return 0;
}

/* One inode's attributes: what its filesystem says, else the inode's own
 * fields, plus the storage a regular file holds when its filesystem knows it
 * (tmpfs: the pages present, so a sparse or punched file shows fewer blocks
 * than its size, as on Linux). stat, lstat, fstat and statx all come here. */
int vfs_inode_getattr(vfs_inode_t *in, vfs_stat_t *out)
{
	memset(out, 0, sizeof(*out));
	int rc = 0;
	if (in->iops && in->iops->stat) {
		rc = in->iops->stat(in, out);
	} else {
		out->ino   = in->ino;
		out->mode  = in->mode;
		out->nlink = in->nlink;
		out->uid   = in->uid;
		out->gid   = in->gid;
		out->size  = in->size;
		out->rdev  = in->rdev;
	}
	if (in->deferred_unlink && !S_ISDIR(out->mode) && !in->nlink) out->unlinked = 1;
	out->rmdir_own = in->rmdir_own;
	out->has_acl = in->acl != NULL;
	if (!out->blocks_known && S_ISREG(out->mode) && in->fops && in->fops->alloc_bytes) {
		out->blocks = (in->fops->alloc_bytes(in) + 511) / 512;
		out->blocks_known = 1;
	}
	/* statx attributes from the inode flags, as ext4_getattr and shmem_getattr:
	 * compressed, immutable, append and nodump share their bits with FS_*_FL */
	if (in->iops && in->iops->fileattr_get) {
		vfs_fileattr_t fa = { 0 };
		if (in->iops->fileattr_get(in, &fa) == 0) {
			const uint32_t statx_fl = 0x04 | 0x10 | 0x20 | 0x40;
			out->attributes = fa.flags & statx_fl;
			out->attributes_mask = fa.mask & statx_fl;
		}
	}
	return rc;
}

/* st_nlink: what the filesystem said; 0 for a file with no name left (Linux
 * reports 0 for a file open after its last unlink, and for O_TMPFILE); a
 * filesystem that leaves nlink unset reads as 1 */
uint32_t vfs_stat_nlink(const vfs_stat_t *vs)
{
	if (vs->unlinked) return 0;
	return vs->nlink ? vs->nlink : 1;
}

uint64_t vfs_stat_blocks(const vfs_stat_t *vs)
{
	return vs->blocks_known ? vs->blocks : (vs->size + 511) / 512;
}

int vfs_stat(const char *path, vfs_stat_t *out)
{
	vfs_dentry_t *d = vfs_dentry_resolve(path);
	if (!d) return -1;
	/* For volatile (no_cache) nodes d is the task's slot, which the next resolve
	 * reuses: operate solely on the inode. */
	vfs_inode_t *in = d->inode;
	if (!in) return -1;
	int rc = vfs_inode_getattr(in, out);
	out->sdev = dentry_sdev(d);
	if (!in->cached) vfs_inode_free(in);
	return rc;
}

/* Like vfs_stat, but does NOT follow a final symlink (lstat): resolve the parent
 * directory, then look up the last component directly so a symlink reports as
 * S_IFLNK instead of its target. */
int vfs_lstat(const char *path, vfs_stat_t *out)
{
	int len = (int)strlen(path);
	const char *slash = path + (len > 0 ? len - 1 : 0);
	while (slash > path && *slash != '/') slash--;
	if (slash[1] == '\0') return vfs_stat(path, out);   /* trailing slash / root */

	const char *fname;
	char *parent_path = vfs_parent_alloc(path, &fname);
	if (!parent_path) return -ENOMEM;

	/* "." and ".." are not real directory entries (filesystems synthesize them
	 * only in readdir); they are resolved by the path walker. They can never be
	 * symlinks, so lstat == stat — defer to the full resolver instead of a
	 * doomed lookup() of a literal "." against the parent. */
	if ((fname[0] == '.' && fname[1] == '\0') ||
	    (fname[0] == '.' && fname[1] == '.' && fname[2] == '\0')) {
		kfree(parent_path);
		return vfs_stat(path, out);
	}

	vfs_dentry_t *parent = vfs_dentry_resolve(parent_path);
	/* A volatile parent (e.g. /proc/<pid> reached via /proc/self) comes back in the
	 * task's slot, which the next resolve reuses: drive the lookup from the inode. */
	vfs_inode_t *pin = parent ? parent->inode : NULL;
	uint32_t psdev = parent ? dentry_sdev(parent) : 0;
	kfree(parent_path);
	if (!parent) return -1;
	if (pin && !S_ISDIR(pin->mode)) walk_fail(ENOTDIR);
	if (!pin || !S_ISDIR(pin->mode) || !pin->iops || !pin->iops->lookup || !vfs_may_search(pin)) {
		if (pin && !pin->cached) vfs_inode_free(pin);
		return -1;
	}
	vfs_inode_t *in = pin->iops->lookup(pin, fname);
	if (!pin->cached) vfs_inode_free(pin);
	if (!in) return -1;

	int rc = vfs_inode_getattr(in, out);
	/* a symlink is on its directory's filesystem; anything else may be a mount
	 * point, whose stat is the mounted root's, mode, owner and inode number
	 * included: the lookup above gave the directory under the mount, and
	 * "ls -ld /tmp" after "mount -t tmpfs tmpfs /tmp" showed that one's 0755
	 * while the mounted root was 1777 */
	if (S_ISLNK(out->mode)) {
		out->sdev = psdev;
	} else {
		vfs_dentry_t *d = vfs_dentry_resolve(path);
		uint32_t dsdev = d ? dentry_sdev(d) : 0;
		if (d && d->inode && d->inode != in && (d->inode->ino != in->ino || (dsdev && dsdev != psdev)))
			rc = vfs_inode_getattr(d->inode, out);
		out->sdev = dsdev ? dsdev : psdev;
	}
	if (!in->cached) vfs_inode_free(in);
	return rc;
}

/* For names kept outside the filesystem, which still sit behind its directories.
 * -2 and walk_denied when one refuses; a path leading nowhere is the caller's. */
int vfs_path_searchable(const char *path)
{
	const char *name;
	char *dir = vfs_parent_alloc(path, &name);
	if (!dir) return -ENOMEM;
	vfs_dentry_t *d = vfs_dentry_resolve(dir);
	kfree(dir);
	process_t *p = task_current();
	if (not_dir(d)) return -ENOTDIR;
	if (d ? (d->inode && !vfs_may_search(d->inode)) : p->walk_denied) return -ENOENT;
	return 0;
}

/* A walk that ends in a directory the dentry cache does not keep hands the
 * caller an inode of its own (cached 0); the caller frees it. */
static void put_walked(vfs_inode_t *in)
{
	if (in && !in->cached) vfs_inode_free(in);
}

/* Renames go one at a time, so the ancestry check below sees the tree the move
 * lands in: two tasks moving p into q and q into p would each pass it alone, and
 * a name looked up as a file could be a directory by the time it moves. Linux
 * serialises cross-directory renames with s_vfs_rename_mutex. */
static mutex_t rename_dir_lock = MUTEX_INIT;

/* 1 if the directory numbered ino is d or one of d's ancestors, up to the root
 * of its filesystem. Dentries, not path strings: a symlink or ".." in the new
 * path reaches the moved directory under another spelling. */
static int dentry_under(vfs_dentry_t *d, uint64_t ino)
{
	int hit = 0;
	uint64_t f = spin_lock_irq(&vfs_lock);
	for (vfs_dentry_t *p = d; p && !hit; p = p->parent) hit = p->inode && !p->retired && p->inode->ino == ino;
	spin_unlock_irq(&vfs_lock, f);
	return hit;
}

/* The dentries of a name, out of the cache for a rename, come to be name in dir;
 * they go if dir is not in the cache (or NULL). Caller holds vfs_lock. */
static void names_move(vfs_dentry_t *list, vfs_dentry_t *dir, const char *name)
{
	for (vfs_dentry_t *d; (d = list); ) {
		list = d->next;
		d->next = NULL;
		int n = 0;
		while (name[n] && n < 255) n++;
		memcpy(d->name, name, n);
		d->name[n] = '\0';
		if (dir && !dir->retired) dentry_put_in(dir, d);
		else dentry_let_go(d);
	}
}

/* The filesystem made the rename: the moved dentry takes the target's place, and
 * what was there goes, or for RENAME_EXCHANGE takes the other's. */
static void rename_settle(name_turn_t *from, const char *on, name_turn_t *to, const char *nn, int xchg)
{
	uint64_t f = spin_lock_irq(&vfs_lock);
	names_move(to->out, xchg ? from->dir : NULL, on);
	names_move(from->out, to->dir, nn);
	to->out = from->out = NULL;
	names_settle_locked(to, 0);
	names_settle_locked(from, 0);
	spin_unlock_irq(&vfs_lock, f);
}

static void rename_exchange_notify(const char *old_path, const char *new_path, int odir, int ndir,
                                   const char *old_dir, const char *on, const char *new_dir, const char *nn)
{
	/* the tasks in either directory go with it: through a name neither has */
	if (odir || ndir) {
		char *mark = kmalloc(PATH_MAX);
		if (mark) {
			size_t l = strlen(old_path);
			if (l + 8 < PATH_MAX) {
				memcpy(mark, old_path, l);
				memcpy(mark + l, "/\x01xchg", 7);
				mark[l + 7] = '\0';
				vfs_dentry_t *root = fs_root_of(task_current());
				if (odir) fs_rename_cwds(root, old_path, mark);
				if (ndir) fs_rename_cwds(root, new_path, old_path);
				if (odir) fs_rename_cwds(root, mark, new_path);
			}
			kfree(mark);
		}
	}
	if (vfs_inotify_hook && vfs_inotify_users) {
		vfs_inotify_cookie = __atomic_add_fetch(&vfs_inotify_cookie, 1, __ATOMIC_RELAXED) ?: 1;
		vfs_inotify_hook(old_dir, 0x00000040 | (odir ? IN_ISDIR : 0), on);
		vfs_inotify_hook(new_dir, 0x00000080 | (odir ? IN_ISDIR : 0), nn);
		vfs_inotify_cookie = __atomic_add_fetch(&vfs_inotify_cookie, 1, __ATOMIC_RELAXED) ?: 1;
		vfs_inotify_hook(new_dir, 0x00000040 | (ndir ? IN_ISDIR : 0), nn);
		vfs_inotify_hook(old_dir, 0x00000080 | (ndir ? IN_ISDIR : 0), on);
	}
}

/* A rename the filesystem made: tasks in a moved directory follow it, and inotify
 * hears the move. */
static void rename_notify(const char *old_path, const char *new_path, int moving_dir,
                          const char *old_dir, const char *old_name, const char *new_dir, const char *new_name)
{
	if (moving_dir) fs_rename_cwds(fs_root_of(task_current()), old_path, new_path);
	if (vfs_inotify_hook && vfs_inotify_users) {
		uint32_t isdir = moving_dir ? IN_ISDIR : 0;
		vfs_inotify_cookie = __atomic_add_fetch(&vfs_inotify_cookie, 1, __ATOMIC_RELAXED) ?: 1;
		vfs_inotify_hook(old_dir, 0x00000040 /*IN_MOVED_FROM*/ | isdir, old_name);
		vfs_inotify_hook(new_dir, 0x00000080 /*IN_MOVED_TO*/   | isdir, new_name);
		/* MOVE_SELF's name is where it went: watches on and under it follow */
		vfs_inotify_hook(old_path, IN_MOVE_SELF, new_path);
	}
}

int vfs_rename(const char *old_path, const char *new_path)
{
	return vfs_rename_flags(old_path, new_path, 0);
}

/* rename, and renameat2's NOREPLACE and EXCHANGE: those two are done by the
 * filesystem in one step under its own lock (rename2), so no other task sees a
 * moment with one name missing or the target made in between; a filesystem
 * without it refuses them (EINVAL), as Linux. */
int vfs_rename_flags(const char *old_path, const char *new_path, unsigned flags)
{
	int dir_locked = 0;
	int xchg = (flags & VFS_RENAME_EXCHANGE) != 0;
	const char *old_name, *new_name;
	char *old_dir = vfs_parent_alloc(old_path, &old_name);
	char *new_dir = vfs_parent_alloc(new_path, &new_name);
	vfs_inode_t *old_in = NULL, *new_in = NULL;
	int ret;
	if (!old_dir || !new_dir) { ret = -ENOMEM; goto out; }
	/* from here to the dentry update the tree holds still for every rename:
	 * what is a directory, and where it stands, is decided under the lock */
	mutex_lock(&rename_dir_lock);
	dir_locked = 1;
	/* a directory takes along the tasks standing in it (fs_rename_cwds); looked
	 * up before the parents, whose dentries a later walk may reuse */
	vfs_stat_t mst, tst;
	int old_ok = vfs_lstat(old_path, &mst) == 0;
	int moving_dir = old_ok && S_ISDIR(mst.mode);
	/* the target must be of the same kind, as Linux: a file over a directory is
	 * EISDIR, a directory over a file ENOTDIR (LTP rename05, rename07: the
	 * filesystem replaced it). Two names of one file: nothing to do. */
	int new_ok = old_ok && vfs_lstat(new_path, &tst) == 0;
	int target_dir = new_ok && S_ISDIR(tst.mode);
	if (xchg && old_ok && !new_ok) { ret = -ENOENT; goto out; }   /* both names must be there */
	if (new_ok) {
		if (tst.sdev && tst.ino == mst.ino && tst.sdev == mst.sdev) { ret = 0; goto out; }   /* sdev 0: unknown */
		if ((flags & VFS_RENAME_NOREPLACE)) { ret = -EEXIST; goto out; }
		/* an exchange swaps any two kinds; a rename keeps the kind */
		if (!xchg && moving_dir && !S_ISDIR(tst.mode)) { ret = -ENOTDIR; goto out; }
		if (!xchg && !moving_dir && S_ISDIR(tst.mode)) { ret = -EISDIR; goto out; }
	}

	vfs_dentry_t *old_parent = vfs_dentry_resolve(old_dir);
	if (!old_parent || !old_parent->inode) { ret = -ENOENT; goto out; }
	if (not_dir(old_parent)) { ret = -ENOTDIR; goto out; }
	old_in = old_parent->inode;   /* the next resolve may reuse a volatile dentry */
	/* Landlock on the source's side, while old_parent is still its own: the
	 * name goes from it (an exchange also brings the target in) */
	process_t *llp = task_current();
	int ll_on = llp && llp->landlock && old_ok;
	int llr = ll_on ? ll_check(old_parent, ll_remove_right(mst.mode)) : 0;
	if (!llr && ll_on && xchg && new_ok) llr = ll_check(old_parent, ll_make_right(tst.mode));
	int ro = vfs_dentry_readonly(old_parent);
	uint32_t old_mnt = dentry_mnt_id(old_parent);
	/* two uncached directories both come back in the task's one volatile slot:
	 * equal pointers then say nothing about the directories being the same */
	int old_vol = vfs_dentry_is_volatile(old_parent);
	vfs_dentry_t *new_parent = vfs_dentry_resolve(new_dir);
	if (!new_parent || !new_parent->inode) { ret = -ENOENT; goto out; }
	if (not_dir(new_parent)) { ret = -ENOTDIR; goto out; }
	new_in = new_parent->inode;
	if (ro || vfs_dentry_readonly(new_parent)) { ret = -EROFS; goto out; }
	if (old_mnt != dentry_mnt_id(new_parent)) { ret = -EXDEV; goto out; }
	ret = may_change(old_in);
	if (!ret) ret = may_change(new_in);
	if (ret) goto out;
	int same_dir = !old_vol && old_parent == new_parent;
	if (ll_on) {   /* the destination's side: the name arrives, a target goes; a move between directories is REFER */
		ret = llr;
		if (!ret) ret = ll_check(new_parent, ll_make_right(mst.mode));
		if (!ret && new_ok) ret = ll_check(new_parent, ll_remove_right(tst.mode));
		if (!ret && !same_dir) ret = old_vol ? -EXDEV : ll_refer(old_parent, new_parent);
		if (ret) goto out;
	}
	if (same_dir && strcmp(old_name, new_name) == 0) goto out;
	/* a directory moved under itself would detach a cycle from the tree */
	size_t ol = strlen(old_path);
	if (strncmp(old_path, new_path, ol) == 0 && new_path[ol] == '/') { ret = -EINVAL; goto out; }
	if (moving_dir && !same_dir && dentry_under(new_parent, mst.ino)) { ret = -EINVAL; goto out; }
	if (xchg) {   /* the target moves too: not under itself either */
		size_t nl = strlen(new_path);
		if (strncmp(new_path, old_path, nl) == 0 && old_path[nl] == '/') { ret = -EINVAL; goto out; }
		if (target_dir && !same_dir && dentry_under(old_parent, tst.ino)) { ret = -EINVAL; goto out; }
	}
	/* one rename at a time takes turns: no two wait for each other's second */
	name_turn_t from, to;
	ret = names_detach(&from, old_in, old_vol ? NULL : old_parent, old_name);
	if (ret) goto out;
	ret = names_detach(&to, new_in, new_parent, new_name);
	if (ret) { names_settle(&from, 0); goto out; }
	/* Linux vfs_rename: may_delete of the source and of a target that exists */
	ret = delete_denied(old_in, old_name);
	if (!ret) ret = delete_denied(new_in, new_name);
	if (!ret && (!old_in->iops || !old_in->iops->rename)) ret = -ENOSYS;
	if (!ret && flags && !old_in->iops->rename2) ret = -EINVAL;
	if (!ret && (dir_dead(new_in) || (xchg && dir_dead(old_in)))) ret = -ENOENT;
	if (!ret) ret = flags ? old_in->iops->rename2(old_in, old_name, new_in, new_name, flags)
	                      : old_in->iops->rename(old_in, old_name, new_in, new_name);
	if (ret) {
		names_settle(&to, 0);
		names_settle(&from, 0);
		goto out;
	}
	rename_test_pause();
	if (xchg) rename_exchange_notify(old_path, new_path, moving_dir, target_dir, old_dir, old_name, new_dir, new_name);
	else rename_notify(old_path, new_path, moving_dir, old_dir, old_name, new_dir, new_name);
	rename_settle(&from, old_name, &to, new_name, xchg);
out:
	if (dir_locked) mutex_unlock(&rename_dir_lock);
	put_walked(old_in);
	if (new_in != old_in) put_walked(new_in);
	kfree(old_dir); kfree(new_dir);
	return ret;
}

int vfs_readdir(const char *path, uint32_t idx, vfs_dirent_t *out)
{
	vfs_dentry_t *d = vfs_dentry_resolve(path);
	if (!d || !d->inode) return -1;
	/* The caller's earlier stat is no promise: another task can have put a file
	 * under the name since, and a filesystem's readdir reads the inode's private
	 * data as a directory list (rmdir racing creat: a ramfs page taken for list
	 * entries, a kernel page fault, found by test_fuzz). */
	if (!S_ISDIR(d->inode->mode)) return -ENOTDIR;
	if (d->inode->iops && d->inode->iops->readdir)
		return d->inode->iops->readdir(d->inode, idx, out);
	return -1;
}

int vfs_iattr_apply(vfs_inode_t *in, const vfs_iattr_t *a)
{
	/* the attribute first: only it can be refused, and then nothing has changed */
	int r = 0;
	if (a->valid & ATTR_XATTR_SET) r = vfs_inode_setxattr(in, a->xname, a->xval, a->xlen, a->xflags);
	else if (a->valid & ATTR_XATTR_REMOVE) r = vfs_inode_removexattr(in, a->xname);
	if (r) return r;
	if (a->valid & ATTR_MODE)  in->mode = (in->mode & 0xF000) | (a->mode & 07777);
	if (a->valid & ATTR_UID)   in->uid = a->uid;
	if (a->valid & ATTR_GID)   in->gid = a->gid;
	if (a->valid & ATTR_ATIME) { in->atime = a->atime; in->atime_nsec = a->atime_nsec; }
	if (a->valid & ATTR_MTIME) { in->mtime = a->mtime; in->mtime_nsec = a->mtime_nsec; }
	if (a->valid & ATTR_CTIME) { in->ctime = a->ctime; in->ctime_nsec = a->ctime_nsec; }
	return 0;
}

/* Linux notify_change and xattr_permission: no mode, owner or xattr change on an
 * immutable or append-only inode; a time change that stamps ctime (utimes, not
 * the atime a read leaves) not on an immutable one */
static int setattr_iflags_denied(const vfs_inode_t *in, const vfs_iattr_t *a)
{
	if (!(in->i_flags & (S_IMMUTABLE | S_APPEND))) return 0;
	if (a->valid & (ATTR_MODE | ATTR_UID | ATTR_GID | ATTR_XATTR_SET | ATTR_XATTR_REMOVE)) return -EPERM;
	if (IS_IMMUTABLE(in) && (a->valid & (ATTR_ATIME | ATTR_MTIME)) && (a->valid & ATTR_CTIME)) return -EPERM;
	return 0;
}

int vfs_inode_setattr(vfs_inode_t *in, const vfs_iattr_t *a)
{
	int dr = setattr_iflags_denied(in, a);
	if (dr) return dr;
	if (in->iops && in->iops->setattr) return in->iops->setattr(in, a);
	return vfs_iattr_apply(in, a);
}

void vfs_iattr_ctime(vfs_iattr_t *a)
{
	int64_t s, n;
	ranix_walltime(&s, &n);
	a->valid |= ATTR_CTIME;
	a->ctime = s;
	a->ctime_nsec = (uint32_t)n;
}

ssize_t vfs_xattr_get(vfs_inode_t *in, const char *name, void *val, size_t size)
{
	return vfs_is_acl(name) ? vfs_acl_getxattr(in, name, val, size) : vfs_inode_getxattr(in, name, val, size);
}

int vfs_xattr_change(vfs_inode_t *in, const char *name, const void *val, size_t len, int flags)
{
	if (vfs_is_acl(name)) return vfs_acl_setxattr(in, name, flags < 0 ? NULL : val, len);
	vfs_iattr_t a = { .valid = flags < 0 ? ATTR_XATTR_REMOVE : ATTR_XATTR_SET,
	                  .xname = name, .xval = val, .xlen = len, .xflags = flags };
	vfs_iattr_ctime(&a);
	return vfs_inode_setattr(in, &a);
}

static int current_owns(vfs_inode_t *in)
{
	return fs_owner_or_capable(in->uid, in->gid);
}

mode_t vfs_sgid_allowed(vfs_inode_t *in, mode_t mode)
{
	if (!(mode & S_ISGID)) return mode;
	process_t *p = task_current();
	fs_cred_t c;
	fs_cred_task(p, &c);
	return fs_in_group(&c, in->gid) || capable_task(p, CAP_FSETID) ? mode : mode & ~(mode_t)S_ISGID;
}

/* the owner, or CAP_FOWNER (Linux inode_owner_or_capable) */
int vfs_chmod_inode(vfs_inode_t *in, mode_t mode)
{
	if (!in) return -ENOENT;
	/* a link's own mode cannot change, however it is reached (lchmod, a
	 * /proc/self/fd of an O_PATH link): EOPNOTSUPP, as Linux since 6.6
	 * (LTP chmod09 got EPERM) */
	if (S_ISLNK(in->mode)) return -EOPNOTSUPP;
	if (!current_owns(in)) return -EPERM;
	/* a set-group-ID bit only from a member of the file's group or CAP_FSETID,
	 * dropped quietly otherwise, as Linux setattr_copy (LTP chmod05: the owner,
	 * outside the group, kept it on a directory) */
	vfs_iattr_t a = { .valid = ATTR_MODE, .mode = vfs_sgid_allowed(in, mode) };
	void *acl;
	vfs_iattr_ctime(&a);
	int r = vfs_acl_chmod(in, &a, &acl);
	if (!r) r = vfs_inode_setattr(in, &a);
	if (acl) kfree(acl);
	return r;
}

/* utimensat: naming a time takes ownership; setting "now" only write access */
int vfs_utimes_inode(vfs_inode_t *in, vfs_iattr_t *a, int explicit_times)
{
	/* naming a time (ATTR_TIMES_SET) is no change for an append-only file either */
	if (explicit_times && (IS_IMMUTABLE(in) || IS_APPEND(in))) return -EPERM;
	if (!current_owns(in)) {
		if (explicit_times) return -EPERM;
		process_t *p = task_current();
		int wr = vfs_check_perm(in, MAY_WRITE, task_fsuid(p), task_fsgid(p));
		if (wr) return wr == -EPERM ? wr : -EACCES;
	}
	vfs_iattr_ctime(a);
	return vfs_inode_setattr(in, a);
}

int vfs_chmod(const char *path, mode_t mode)
{
	if (vfs_path_mnt_flags(path) & MS_RDONLY) return -EROFS;
	vfs_dentry_t *d = vfs_dentry_resolve(path);
	if (!d || !d->inode) return -ENOENT;
	if (vfs_dentry_readonly(d)) return -EROFS;
	vfs_inode_t *in = d->inode;
	int r = vfs_chmod_inode(in, mode);
	if (!r) vfs_notify(path, IN_ATTRIB, S_ISDIR(in->mode));
	if (!in->cached) vfs_inode_free(in);
	return r;
}

/* The mode a chown leaves, as Linux's chown_common and setattr_should_drop_sgid:
 * a directory keeps its bits (a setgid directory stays one: LTP mkdir02's
 * directory lost S_ISGID in its setup). Other files lose set-user-ID; and
 * set-group-ID only when it means one (group execute set), or the caller is
 * neither in the file's group nor holds CAP_FSETID: without group execute it
 * marks mandatory locking, which chown leaves (chown02, fchown02). */
static mode_t chown_kept_mode(const vfs_inode_t *in, const fs_cred_t *c)
{
	mode_t m = in->mode & 07777;
	if (S_ISDIR(in->mode)) return m;
	m &= ~(mode_t)S_ISUID;
	if ((m & S_ISGID) && ((m & 0010) ||
	    (!fs_in_group(c, in->gid) && !capable_task(task_current(), CAP_FSETID))))
		m &= ~(mode_t)S_ISGID;
	return m;
}

/* change owner/group of an inode (uid/gid == (uid_t)-1 leaves it unchanged).
 * Linux chown_ok/chgrp_ok: CAP_CHOWN may do anything; the owner may only give
 * the file a group it is in. Set-user/group-ID bits: chown_kept_mode. */
int vfs_chown_inode(vfs_inode_t *in, uid_t uid, gid_t gid)
{
	if (!in) return -ENOENT;
	fs_cred_t c;
	fs_cred_task(task_current(), &c);
	if (!fs_capable(&c, in->uid, in->gid, CAP_CHOWN)) {
		if (in->uid != c.uid) return -EPERM;
		if (uid != (uid_t)-1 && uid != in->uid) return -EPERM;
		if (gid != (gid_t)-1 && gid != in->gid && !fs_in_group(&c, gid)) return -EPERM;
	}
	vfs_iattr_t a = { .valid = ATTR_MODE, .uid = uid, .gid = gid };
	a.mode = chown_kept_mode(in, &c);
	if (uid != (uid_t)-1) a.valid |= ATTR_UID;
	if (gid != (gid_t)-1) a.valid |= ATTR_GID;
	vfs_iattr_ctime(&a);
	return vfs_inode_setattr(in, &a);
}

int vfs_chown(const char *path, uid_t uid, gid_t gid)
{
	if (vfs_path_mnt_flags(path) & MS_RDONLY) return -EROFS;
	vfs_dentry_t *d = vfs_dentry_resolve(path);
	if (!d || !d->inode) return -ENOENT;
	if (vfs_dentry_readonly(d)) return -EROFS;
	vfs_inode_t *in = d->inode;
	int r = vfs_chown_inode(in, uid, gid);
	if (!r) vfs_notify(path, IN_ATTRIB, S_ISDIR(in->mode));
	if (!in->cached) vfs_inode_free(in);
	return r;
}

/* The symlink path names, itself, and in *dir the directory it is in; NULL when
 * the name is none, and on every error. */
static vfs_inode_t *link_itself(const char *path, vfs_dentry_t **dir)
{
	const char *name;
	char *dpath = vfs_parent_alloc(path, &name);
	if (!dpath) return NULL;
	vfs_inode_t *in = NULL;
	/* "", "." and ".." are directories, and no filesystem's names */
	int named = *name && strcmp(name, ".") && strcmp(name, "..");
	vfs_dentry_t *parent = named ? vfs_dentry_resolve(dpath) : NULL;
	if (parent && !name_refused(parent, name) && parent->inode->iops->lookup) {
		vfs_inode_t *pin = parent->inode;
		vfs_dentry_t *c = vfs_dentry_is_volatile(parent) ? NULL : vfs_dentry_child(parent, name);
		in = c ? c->inode : pin->iops->lookup(pin, name);
		*dir = parent;
	}
	kfree(dpath);
	if (in && S_ISLNK(in->mode)) return in;
	vfs_inode_free(in);
	return NULL;
}

/* What path names, a final symlink not followed: for the calls that act on the
 * link itself (lchown, readlink, the AT_SYMLINK_NOFOLLOW ones). Anything but a
 * link is what every walk finds there, so a mount on the name counts: lchown and
 * utimensat of a mount point changed the directory below the mount. The inode is
 * the cached dentry's, the one every later walk checks: a private copy from
 * lookup would take the change while the walk kept the old mode and owner. Only
 * below a directory that caches nothing is it a fresh copy, freed by the caller. */
vfs_inode_t *vfs_lresolve(const char *path, int *ro)
{
	vfs_dentry_t *d;
	vfs_inode_t *in = link_itself(path, &d);
	if (!in) {
		d = vfs_dentry_resolve(path);
		in = d ? d->inode : NULL;
	}
	if (in) *ro = vfs_dentry_readonly(d);
	return in;
}

int vfs_lchown(const char *path, uid_t uid, gid_t gid)
{
	int ro = 0;
	vfs_inode_t *in = vfs_lresolve(path, &ro);
	if (!in) return -ENOENT;
	int rc = ro ? -EROFS : vfs_chown_inode(in, uid, gid);   /* EROFS before EPERM */
	if (!in->cached) vfs_inode_free(in);
	return rc;
}

int vfs_lutimes(const char *path, vfs_iattr_t *a, int explicit_times)
{
	int ro = 0;
	vfs_inode_t *in = vfs_lresolve(path, &ro);
	if (!in) return -ENOENT;
	int rc = ro ? -EROFS : vfs_utimes_inode(in, a, explicit_times);
	if (!in->cached) vfs_inode_free(in);
	return rc;
}

int vfs_lchmod(const char *path, mode_t mode)
{
	int ro = 0;
	vfs_inode_t *in = vfs_lresolve(path, &ro);
	if (!in) return -ENOENT;
	/* a link has no mode */
	int r = ro ? -EROFS : S_ISLNK(in->mode) ? -EOPNOTSUPP : vfs_chmod_inode(in, mode);
	if (!in->cached) vfs_inode_free(in);
	return r;
}

static int vfs_link_inode(vfs_inode_t *old_in, uint32_t old_mnt, vfs_dentry_t *old_dir, const char *newpath);

/* linkat(fd, "", ..., AT_EMPTY_PATH) of an O_TMPFILE file: the file itself */
int vfs_link_file(vfs_file_t *f, const char *newpath)
{
	if (!f || !f->inode) return -EBADF;
	if (vfs_path_mnt_flags(newpath) & MS_RDONLY) return -EROFS;
	if (!f->inode->linkable) return -ENOENT;
	return vfs_link_inode(f->inode, 0, NULL, newpath);   /* no directory it comes from */
}

/* follow: AT_SYMLINK_FOLLOW, a final symlink's target gets the new name. Without
 * it the symlink itself does, as Linux (cp -al keeps a tree's links that way;
 * Ranix said EINVAL, 11-30). */
int vfs_link(const char *oldpath, const char *newpath, int follow)
{
	if (vfs_path_mnt_flags(newpath) & MS_RDONLY) return -EROFS;
	vfs_dentry_t *old_dir = NULL;
	vfs_inode_t *link = follow ? NULL : link_itself(oldpath, &old_dir), *old_in = link;
	uint32_t old_mnt = link ? dentry_mnt_id(old_dir) : 0;
	if (!link) {
		vfs_dentry_t *od = vfs_dentry_resolve(oldpath);
		if (!od || !od->inode) return -ENOENT;
		if (S_ISDIR(od->inode->mode)) return -EPERM;   /* Linux: no hard links to directories */
		old_in = od->inode;   /* the next resolve may reuse a volatile dentry */
		old_mnt = dentry_mnt_id(od);
		old_dir = vfs_dentry_is_volatile(od) ? NULL : od->parent;
	}
	/* Landlock compares the two directories: one the next resolve may reuse
	 * (an uncached /proc one) cannot be compared, and the link is refused */
	if (old_dir && vfs_dentry_is_volatile(old_dir)) old_dir = NULL;
	int r = !old_dir && task_current() && task_current()->landlock ? -EXDEV
	      : vfs_link_inode(old_in, old_mnt, old_dir, newpath);
	vfs_inode_free(link);   /* a copy, below a directory that caches nothing */
	return r;
}

static int vfs_link_inode(vfs_inode_t *old_in, uint32_t old_mnt, vfs_dentry_t *old_dir, const char *newpath)
{
	if (old_in->nlink == 0 && old_in->deferred_unlink && !old_in->linkable) return -ENOENT;
	if (old_in->iops == &snapshot_iops) return -EXDEV;   /* a copy, not the file */

	const char *new_name;
	char *new_dir = vfs_parent_alloc(newpath, &new_name);
	if (!new_dir) return -ENOMEM;

	vfs_dentry_t *nd = vfs_dentry_resolve(new_dir);
	kfree(new_dir);
	if (!nd || !nd->inode) return -ENOENT;
	if (not_dir(nd)) return -ENOTDIR;
	if (!nd->inode->iops || !nd->inode->iops->link) return -1;
	if (vfs_dentry_readonly(nd)) return -EROFS;
	int pr = may_change(nd->inode);
	if (!pr) pr = ll_check(nd, ll_make_right(old_in->mode));
	if (!pr && old_dir) pr = ll_refer(old_dir, nd);   /* the same directory needs no REFER */
	if (pr) return pr;
	/* The new name's mount would decide the flags for the old inode: a link out
	 * of a read-only tree would turn it writable. An O_TMPFILE file has no mount
	 * of its own name to compare (it came through /proc/self/fd): the same
	 * filesystem is the rule for it. */
	if (old_in->linkable) {
		if (!old_in->i_sb || old_in->i_sb != nd->inode->i_sb) return -EXDEV;
	} else if (old_mnt != dentry_mnt_id(nd)) return -EXDEV;

	if (dir_dead(nd->inode)) return -ENOENT;
	/* Linux vfs_link: no new name for an immutable or append-only file (a name
	 * already there is EEXIST first, as filename_create finds it) */
	if (IS_IMMUTABLE(old_in) || IS_APPEND(old_in)) {
		vfs_inode_t *ex = nd->inode->iops->lookup ? nd->inode->iops->lookup(nd->inode, new_name) : NULL;
		if (ex && !ex->cached) vfs_inode_free(ex);
		return ex ? -EEXIST : -EPERM;
	}
	return nd->inode->iops->link(nd->inode, new_name, old_in);
}

/* ── init ────────────────────────────────────────────────── */


void vfs_init(void)
{
	{
		char buf[16];
		if (cmdline_get("vfs_dentry_max", buf, sizeof(buf))) {
			int v = 0;
			for (const char *s = buf; *s >= '0' && *s <= '9'; s++)
				v = v * 10 + (*s - '0');
			if (v > 0) dentry_max_val = v;
		}
	}
	ramfs_register();
#if IS_ENABLED(CONFIG_FS_TMPFS)
	tmpfs_register();
#endif
#if IS_ENABLED(CONFIG_FS_OVERLAY)
	overlay_register();
#endif
	procfs_register();
	devfs_register();
#if IS_ENABLED(CONFIG_FS_EXT2)
	ext2_register();
#endif
#if IS_ENABLED(CONFIG_FS_FAT)
	fat_register();
	exfat_register();
#endif
	ntfs_register();
#if IS_ENABLED(CONFIG_FS_ISO9660)
	iso9660_register();
#endif
	sysfs_register();
	mqueue_fs_register();
	hugetlbfs_register();
	cgroup_register();
	kprintf(KERN_INFO "vfs: initialized\n");
}
