/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Landlock: a process confines itself (and what it starts) to the files it
 * names, as Linux's security/landlock with the same system calls and numbers
 * (docs/landlock-design.md).
 *
 * A ruleset (an fd) says which rights it handles and, per file or directory,
 * which of them are allowed there; restrict_self freezes it into a layer on
 * the task's domain. A domain is a chain of layers, newest first, shared by
 * reference: fork gives the child the parent's chain, exec keeps it, and it
 * only ever grows. An access is allowed when every layer that handles the
 * right finds a rule granting it on the file or on a directory above it.
 *
 * Objects are named by (st_dev, inode number). A rule pins the O_PATH file it
 * was made from, so the inode stays allocated (an unlinked one stays an
 * orphan) and its number cannot be given to another file while the rule lives. */
#include <kernel/landlock.h>
#include <kernel/proc.h>
#include <kernel/vfs.h>
#include <kernel/capabilities.h>
#include <kernel/hal.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>
#include <kernel/sync.h>
#include <kernel/errno.h>
#include <uapi/landlock.h>

#define LL_MAX_LAYERS 16
#define LL_MAX_RULES  4096

typedef struct {
	uint32_t     sdev;
	uint64_t     ino;
	uint64_t     access;
	vfs_file_t  *pin;
} ll_rule_t;

typedef struct {
	spinlock_t  lock;
	uint64_t    handled;
	int         n, cap;
	ll_rule_t  *rules;
} ll_ruleset_t;

struct ll_layer {
	uint32_t          refs;
	struct ll_layer  *prev;      /* the layer it was put on, held */
	int               depth;     /* 1 for the first */
	uint64_t          handled;
	int               n;
	ll_rule_t         rules[];
};

static void pins_drop(ll_rule_t *r, int n)
{
	for (int i = 0; i < n; i++) if (r[i].pin) fput(r[i].pin);
}

/* ── the ruleset fd ──────────────────────────────────────── */

static int ruleset_close(vfs_file_t *file)
{
	ll_ruleset_t *rs = file->inode->priv;
	if (rs) {
		pins_drop(rs->rules, rs->n);
		kfree(rs->rules);
		kfree(rs);
	}
	file->inode->priv = NULL;   /* vfs_close frees the inode */
	return 0;
}

static vfs_fops_t ruleset_fops = {
	.no_poll = 1,
	.anon_name = "landlock-ruleset",
	.close     = ruleset_close,
};

/* the ruleset behind fd, with a reference on its file (the caller fputs it):
 * -EBADF for no fd, -EBADFD for an fd that is not a ruleset */
static long ruleset_get(int fd, vfs_file_t **fp)
{
	vfs_file_t *f = fget_raw(task_current()->fds, fd);
	if (!f) return -EBADF;
	if (!f->inode || f->inode->fops != &ruleset_fops || !f->inode->priv || (f->flags & O_PATH)) {
		fput(f);
		return -EBADFD;
	}
	*fp = f;
	return 0;
}

static long sys_create_ruleset(const struct landlock_ruleset_attr *uattr, size_t size, uint32_t flags)
{
	if (flags == LANDLOCK_CREATE_RULESET_VERSION) {
		if (uattr || size) return -EINVAL;
		return LANDLOCK_ABI;
	}
	if (flags) return -EINVAL;
	/* a smaller struct from an older program is fine, a larger one only if
	 * what this kernel does not know is zero (copy_min_struct_from_user) */
	if (size < sizeof(uint64_t)) return -EINVAL;
	if (size > 4096) return -E2BIG;   /* copy_min_struct_from_user: more than a page */
	struct landlock_ruleset_attr a;
	memset(&a, 0, sizeof a);
	size_t take = size < sizeof a ? size : sizeof a;
	if (copy_from_user(&a, uattr, take)) return -EFAULT;
	for (size_t off = sizeof a; off < size; off++) {
		uint8_t c;
		if (copy_from_user(&c, (const uint8_t *)uattr + off, 1)) return -EFAULT;
		if (c) return -E2BIG;
	}
	if (a.handled_access_fs & ~LANDLOCK_FS_ALL) return -EINVAL;
	if (a.handled_access_net || a.scoped) return -EINVAL;   /* not in this ABI */
	if (!a.handled_access_fs) return -ENOMSG;

	ll_ruleset_t *rs = kmalloc(sizeof *rs);
	if (!rs) return -ENOMEM;
	memset(rs, 0, sizeof *rs);
	rs->lock = (spinlock_t)SPINLOCK_INIT;
	rs->handled = a.handled_access_fs;
	vfs_inode_t *in = kmalloc(sizeof *in);
	if (!in) { kfree(rs); return -ENOMEM; }
	memset(in, 0, sizeof *in);
	in->fops = &ruleset_fops;
	in->priv = rs;
	in->refcount = 1;
	vfs_file_t *f = kmalloc(sizeof *f);
	if (!f) { kfree(in); kfree(rs); return -ENOMEM; }
	memset(f, 0, sizeof *f);
	f->flags = O_RDWR;
	int fd = fd_alloc_own(f, in, 1);   /* close-on-exec, as Linux: a ruleset fd never crosses exec */
	if (fd < 0) { kfree(f); kfree(in); kfree(rs); }
	return fd;
}

static long sys_add_rule(int ruleset_fd, int rule_type, const void *uattr, uint32_t flags)
{
	if (flags) return -EINVAL;
	vfs_file_t *rf;
	long r = ruleset_get(ruleset_fd, &rf);
	if (r) return r;
	ll_ruleset_t *rs = rf->inode->priv;
	if (rule_type != LANDLOCK_RULE_PATH_BENEATH) { fput(rf); return -EINVAL; }
	struct landlock_path_beneath_attr a;
	if (copy_from_user(&a, uattr, sizeof a)) { fput(rf); return -EFAULT; }
	if (!a.allowed_access) { fput(rf); return -ENOMSG; }
	if (a.allowed_access & ~rs->handled) { fput(rf); return -EINVAL; }
	vfs_file_t *pf = fget_raw(task_current()->fds, a.parent_fd);
	if (!pf) { fput(rf); return -EBADF; }
	/* a file that names something in a filesystem: not a pipe, socket or
	 * another anonymous file */
	if (!pf->inode || !pf->sdev || pf->inode->fops == &ruleset_fops ||
	    (!S_ISDIR(pf->inode->mode) && !S_ISREG(pf->inode->mode) && !S_ISCHR(pf->inode->mode) &&
	     !S_ISBLK(pf->inode->mode) && !S_ISLNK(pf->inode->mode) && !S_ISFIFO(pf->inode->mode) &&
	     !S_ISSOCK(pf->inode->mode))) {
		fput(pf); fput(rf);
		return -EBADFD;
	}
	/* on a file only the rights a file has (Linux: EINVAL) */
	if (!S_ISDIR(pf->inode->mode) && (a.allowed_access & ~LANDLOCK_ACCESS_FS_FILE_RIGHTS)) {
		fput(pf); fput(rf);
		return -EINVAL;
	}
	ll_rule_t *spare = NULL;   /* a table of spare_cap rules, made with the lock dropped */
	int spare_cap = 0;
	uint64_t f = spin_lock_irq(&rs->lock);
	for (;;) {   /* looked at from the start again each time the lock is taken */
		for (int i = 0; i < rs->n; i++)        /* the same object again: the rights add up */
			if (rs->rules[i].sdev == pf->sdev && rs->rules[i].ino == pf->inode->ino) {
				rs->rules[i].access |= a.allowed_access;
				spin_unlock_irq(&rs->lock, f);
				kfree(spare);
				fput(pf); fput(rf);
				return 0;
			}
		if (rs->n < rs->cap) break;
		if (spare_cap > rs->cap) {
			if (rs->n) memcpy(spare, rs->rules, sizeof(ll_rule_t) * (size_t)rs->n);
			ll_rule_t *old = rs->rules;
			rs->rules = spare;
			rs->cap = spare_cap;
			spare = old;   /* freed below */
			break;
		}
		int nc = rs->cap ? rs->cap * 2 : 8;
		spin_unlock_irq(&rs->lock, f);
		kfree(spare);
		spare = nc > LL_MAX_RULES ? NULL : kmalloc(sizeof(ll_rule_t) * (size_t)nc);
		if (!spare) { fput(pf); fput(rf); return nc > LL_MAX_RULES ? -E2BIG : -ENOMEM; }
		spare_cap = nc;
		f = spin_lock_irq(&rs->lock);
	}
	rs->rules[rs->n++] = (ll_rule_t){ pf->sdev, pf->inode->ino, a.allowed_access, pf };   /* pf's reference is the pin */
	spin_unlock_irq(&rs->lock, f);
	kfree(spare);
	fput(rf);
	return 0;
}

static long sys_restrict_self(int ruleset_fd, uint32_t flags)
{
	if (flags) return -EINVAL;
	process_t *p = task_current();
	/* a setuid program must not run confined in ways it never expects */
	if (!p->no_new_privs && !capable_task(p, CAP_SYS_ADMIN)) return -EPERM;
	vfs_file_t *rf;
	long r = ruleset_get(ruleset_fd, &rf);
	if (r) return r;
	ll_ruleset_t *rs = rf->inode->priv;
	int depth = p->landlock ? p->landlock->depth + 1 : 1;
	if (depth > LL_MAX_LAYERS) { fput(rf); return -E2BIG; }
	uint64_t f = spin_lock_irq(&rs->lock);
	int n = rs->n;
	spin_unlock_irq(&rs->lock, f);
	struct ll_layer *l = kmalloc(sizeof *l + sizeof(ll_rule_t) * (size_t)n);
	if (!l) { fput(rf); return -ENOMEM; }
	f = spin_lock_irq(&rs->lock);
	if (rs->n < n) n = rs->n;   /* never fewer while the fd is held; kept safe */
	memcpy(l->rules, rs->rules, sizeof(ll_rule_t) * (size_t)n);
	l->handled = rs->handled;
	spin_unlock_irq(&rs->lock, f);
	for (int i = 0; i < n; i++) atomic_fetch_add32((volatile uint32_t *)&l->rules[i].pin->refcount, 1);
	l->n = n;
	l->refs = 1;
	l->depth = depth;
	l->prev = p->landlock;   /* takes over the task's reference */
	p->landlock = l;
	fput(rf);
	return 0;
}

long sys_landlock(int which, long a0, long a1, long a2, long a3)
{
	switch (which) {
	case 0: return sys_create_ruleset((const void *)a0, (size_t)a1, (uint32_t)a2);
	case 1: return sys_add_rule((int)a0, (int)a1, (const void *)a2, (uint32_t)a3);
	case 2: return sys_restrict_self((int)a0, (uint32_t)a1);
	}
	return -ENOSYS;
}

/* ── domains ─────────────────────────────────────────────── */

void landlock_get(struct ll_layer *l)
{
	if (l) atomic_fetch_add32(&l->refs, 1);
}

void landlock_put(struct ll_layer *l)
{
	while (l && atomic_sub_fetch32(&l->refs, 1) == 0) {
		struct ll_layer *prev = l->prev;
		pins_drop(l->rules, l->n);
		kfree(l);
		l = prev;
	}
}

/* Is want (one or more rights) refused to a task with domain d on the object
 * whose lineage (the object, then each directory above it) is lin[0..n)? */
int landlock_denied(const struct ll_layer *d, const vfs_objid_t *lin, int n, uint64_t want)
{
	for (const struct ll_layer *l = d; l; l = l->prev) {
		uint64_t need = want & l->handled;
		if (!need) continue;
		uint64_t got = 0;
		for (int i = 0; i < n && (need & ~got); i++)
			for (int k = 0; k < l->n; k++)
				if (l->rules[k].ino == lin[i].ino && l->rules[k].sdev == lin[i].sdev)
					got |= l->rules[k].access;
		if (need & ~got) return 1;
	}
	return 0;
}

/* Linking or renaming a file into another directory (Linux REFER, ABI 2): a
 * layer that does not handle REFER forbids it outright, as Linux does for
 * rulesets made before ABI 2; one that does needs REFER on both sides, and the
 * file may not gain any right it lacked where it was. 0, or -EXDEV. */
int landlock_refer_denied(const struct ll_layer *d, const vfs_objid_t *src, int ns,
                          const vfs_objid_t *dst, int nd)
{
	for (const struct ll_layer *l = d; l; l = l->prev) {
		if (!(l->handled & LANDLOCK_ACCESS_FS_REFER)) return -EXDEV;
		uint64_t gs = 0, gd = 0;
		for (int i = 0; i < ns; i++)
			for (int k = 0; k < l->n; k++)
				if (l->rules[k].ino == src[i].ino && l->rules[k].sdev == src[i].sdev) gs |= l->rules[k].access;
		for (int i = 0; i < nd; i++)
			for (int k = 0; k < l->n; k++)
				if (l->rules[k].ino == dst[i].ino && l->rules[k].sdev == dst[i].sdev) gd |= l->rules[k].access;
		if (!(gs & LANDLOCK_ACCESS_FS_REFER) || !(gd & LANDLOCK_ACCESS_FS_REFER)) return -EXDEV;
		if ((gd & ~gs) & l->handled) return -EXDEV;
	}
	return 0;
}
