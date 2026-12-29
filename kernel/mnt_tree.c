/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * The mount tree. A mount lies on one directory of one other mount, its parent, and is
 * seen there only by a walk that is in that parent: the directories of a filesystem are
 * shared by all the mounts that show it, so a directory alone does not say what is on
 * it. No two lie at one place; a later one lies on the root of the one before.
 */
#include <kernel/mnt_tree.h>
#include <kernel/mnt_prop.h>
#include <kernel/lib/string.h>

#define MNT_HASH_N 4096
static vfs_mount_t *mnt_hash[MNT_HASH_N];   /* by parent and mountpoint */

static vfs_mount_t **mnt_bucket(const vfs_mount_t *m, const vfs_dentry_t *d)
{
	uintptr_t h = ((uintptr_t)m >> 6) * 31 + ((uintptr_t)d >> 5);
	return &mnt_hash[(h ^ (h >> 10)) % MNT_HASH_N];
}

void mnt_root_unpin(vfs_mount_t *m)
{
	if (m->pin_root) vfs_dentry_unpin_locked(mnt_top(m));
}

vfs_mount_t *mnt_on(const vfs_mount_t *m, const vfs_dentry_t *d)
{
	if (!m || !m->kids || !d->pins) return NULL;   /* a mount pins what it lies on */
	vfs_mount_t *k = *mnt_bucket(m, d);
	while (k && (k->parent != m || k->mountpoint != d)) k = k->hash_next;
	return k;
}

vfs_place_t mnt_top_at(vfs_place_t at)
{
	for (vfs_mount_t *k; (k = mnt_on(at.m, at.d)); ) at = (vfs_place_t){ k, k->root };
	return at;
}

vfs_mount_t *mnt_skip(const vfs_mount_t *m, const vfs_mount_t *top)
{
	for (; m != top; m = m->parent)
		if (m->kid_next) return m->kid_next;
	return NULL;
}

vfs_mount_t *mnt_next(const vfs_mount_t *m, const vfs_mount_t *top)
{
	return m->kids ? m->kids : mnt_skip(m, top);
}

int mnt_dir_below(const vfs_dentry_t *d, const vfs_dentry_t *top)
{
	while (d && d != top) d = d->parent != d ? d->parent : NULL;
	return d != NULL;
}

static void mnt_link(vfs_mount_t *m, vfs_mount_t *parent, vfs_dentry_t *d)
{
	vfs_mount_t **b = mnt_bucket(parent, d);
	m->parent     = parent;
	m->mountpoint = d;
	m->hash_next  = *b;
	*b = m;
	m->kid_next = NULL;
	m->kid_prev = parent->kid_last;
	if (parent->kid_last) parent->kid_last->kid_next = m;
	else parent->kids = m;
	parent->kid_last = m;
	d->pins++;
}

void mnt_unhang(vfs_mount_t *m)
{
	vfs_mount_t *p = m->parent, **pp = p ? mnt_bucket(p, m->mountpoint) : NULL;
	if (!p) return;
	while (*pp != m) pp = &(*pp)->hash_next;
	*pp = m->hash_next;
	if (m->kid_prev) m->kid_prev->kid_next = m->kid_next;
	else p->kids = m->kid_next;
	if (m->kid_next) m->kid_next->kid_prev = m->kid_prev;
	else p->kid_last = m->kid_prev;
	vfs_dentry_unpin_locked(m->mountpoint);
	m->parent = m->kid_next = m->kid_prev = m->hash_next = NULL;
	m->mountpoint = NULL;
}

void mnt_hang(vfs_mount_t *m, vfs_place_t at)
{
	vfs_mount_t *was = mnt_on(at.m, at.d);
	mnt_link(m, at.m, at.d);
	if (!was) return;
	mnt_unhang(was);
	at = mnt_top_at((vfs_place_t){ m, m->root });
	mnt_link(was, at.m, at.d);
}

void mnt_table_add(mnt_namespace_t *ns, vfs_mount_t *top)
{
	for (vfs_mount_t *m = top; m; m = mnt_next(m, top)) {
		m->ns   = ns;
		m->prev = NULL;
		m->next = ns->mounts;
		if (ns->mounts) ns->mounts->prev = m;
		else ns->oldest = m;
		ns->mounts = m;
		ns->nmounts++;
	}
	if (!ns->top) ns->top = top;
}

static void mnt_table_del(vfs_mount_t *m)
{
	mnt_namespace_t *ns = m->ns;
	if (m->prev) m->prev->next = m->next;
	else ns->mounts = m->next;
	if (m->next) m->next->prev = m->prev;
	else ns->oldest = m->prev;
	if (ns->top == m) ns->top = NULL;
	ns->nmounts--;
	m->next = m->prev = NULL;
	m->ns = NULL;
}

void mnt_table_renew(vfs_mount_t *top)
{
	mnt_namespace_t *ns = top->ns;
	for (vfs_mount_t *m = top; m; m = mnt_next(m, top)) mnt_table_del(m);
	mnt_table_add(ns, top);
}

vfs_mount_t *mnt_copy_tree(vfs_mount_t *src, vfs_dentry_t *dir, int rec, uint32_t *n, vfs_mount_t **gone)
{
	const uint32_t room = *n;
	vfs_mount_t *top = room ? vfs_mount_dup_locked(src, dir, 0) : NULL;
	*n = room ? 1 : 0;
	for (vfs_mount_t *m = top && rec ? src->kids : NULL; m; ) {
		int in = m->parent == src;
		if (m->unbindable || (in && !mnt_dir_below(m->mountpoint, dir))) {
			m = mnt_skip(m, src);
			continue;
		}
		vfs_mount_t *c = *n < room ? vfs_mount_dup_locked(m, m->root, 0) : NULL;
		if (!c) {
			if (*n == room) *n = 0;
			mnt_take_tree(top, 0, 0, gone);
			return NULL;
		}
		m->twin = c;
		mnt_link(c, in ? top : m->parent->twin, m->mountpoint);
		++*n;
		m = mnt_next(m, src);
	}
	return top;
}

void mnt_lock_tree(vfs_mount_t *top)
{
	for (vfs_mount_t *m = top; m; m = mnt_next(m, top)) {
		m->lock_flags |= (m->flags & (MS_RDONLY | MS_NOSUID | MS_NODEV | MS_NOEXEC)) | MS_NOATIME;
		m->locked = m != top;
	}
}

/* m is about to be taken from the tree with its parent on, which goes too: they stay together */
void mnt_tie_to(vfs_mount_t *m, vfs_mount_t *on)
{
	if (!m->locked || !on) return;
	m->tie_to = on;
	m->tie_on = m->mountpoint;
	m->tie_on->pins++;
	if (m->pin_root) mnt_top(m)->pins++;
}

/* A locked mount hides what is under it from whoever still stands in its parent (umount -l
 * with a directory open there): the two part only when the parent is freed, as Linux's
 * disconnect_mount leaves them. It is held meanwhile, and its root stays pinned. */
static void mnt_tie(vfs_mount_t *m)
{
	if (!m->tie_to->left) {                   /* its parent stayed after all */
		vfs_dentry_unpin_locked(m->tie_on);
		mnt_root_unpin(m);
		m->tie_to = NULL;
		m->tie_on = NULL;
		return;
	}
	mnt_link(m, m->tie_to, m->tie_on);
	vfs_dentry_unpin_locked(m->tie_on);       /* the link has its own */
	m->tie_to = NULL;
	m->tie_on = NULL;
	m->tied = 1;
	m->files++;
}

void mnt_untie(vfs_mount_t *m, vfs_mount_t **gone)
{
	for (vfs_mount_t *k; (k = m->kids); ) {
		mnt_unhang(k);
		mnt_root_unpin(k);
		k->tied = 0;
		k->next = NULL;
		if (--k->files) continue;         /* a file is open through it: its close frees it */
		k->next = *gone;
		*gone = k;
	}
}

void mnt_take(vfs_mount_t *m, vfs_mount_t **gone)
{
	mnt_unhang(m);
	if (m->ns) mnt_table_del(m);
	mnt_root_unpin(m);
	m->leaving = MNT_LEAVES;
	m->detached = 0;
	m->left = 1;
	m->next = *gone;
	*gone = m;
}

void mnt_take_tree(vfs_mount_t *top, int prop, int lazy, vfs_mount_t **gone)
{
	vfs_mount_t *const was = *gone;
	for (vfs_mount_t *m = top; m; m = mnt_next(m, top)) m->leaving = MNT_LEAVES;
	if (prop) mnt_prop_take(top, lazy, gone);
	for (vfs_mount_t *m = top, *on; m; m = on) {
		while (m->kids) m = m->kids;
		on = m == top ? NULL : m->parent;
		mnt_tie_to(m, on);
		mnt_take(m, gone);
	}
	for (vfs_mount_t *m = *gone; m != was; m = m->next)
		if (m->tie_to) mnt_tie(m);
	for (vfs_mount_t *m = *gone; m != was; m = m->next)
		if (m->leaving) mnt_prop_change_marked(m, MS_PRIVATE);
}
