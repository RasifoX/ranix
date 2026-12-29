/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * The mount tree, between kernel/vfs.c and kernel/mnt_prop.c: which mount lies on
 * which (vfs_mount_t.parent) and at what directory of it. Every call here runs with
 * vfs_lock held.
 */
#ifndef KERNEL_MNT_TREE_H
#define KERNEL_MNT_TREE_H

#include <kernel/vfs.h>

/* A mount table holds this many at most (Linux fs.mount-max, 100000 there): ENOSPC past
 * it. Each MS_REC bind of a tree into itself doubles the tree, and a copy of a whole table
 * is made with interrupts off. */
#define MNT_NS_MAX 32768

/* How much of it is taken, with what is being put in: never more than MNT_NS_MAX */
static inline uint32_t mnt_ns_filled(const mnt_namespace_t *ns)
{
	return ns->nmounts + ns->coming < MNT_NS_MAX ? ns->nmounts + ns->coming : MNT_NS_MAX;
}

/* vfs.c: a record that shows directory root of the filesystem m shows, with m's flags
 * and holds of its own, in no table or tree yet. id 0: a new mountinfo ID. NULL: no
 * memory. */
vfs_mount_t *vfs_mount_dup_locked(vfs_mount_t *m, vfs_dentry_t *root, uint32_t id);

/* the mount that lies on directory d of m, NULL without one */
vfs_mount_t *mnt_on(const vfs_mount_t *m, const vfs_dentry_t *d);
/* at, or the root of the topmost mount stacked there */
vfs_place_t  mnt_top_at(vfs_place_t at);
/* The mounts of top's tree in order, each before those on it: NULL after the last.
 * mnt_skip: past those on m. */
vfs_mount_t *mnt_next(const vfs_mount_t *m, const vfs_mount_t *top);
vfs_mount_t *mnt_skip(const vfs_mount_t *m, const vfs_mount_t *top);
/* Is directory d in the tree below top, in one filesystem? */
int          mnt_dir_below(const vfs_dentry_t *d, const vfs_dentry_t *top);
/* m, on nothing, goes on at. What lay there already lies on m's root then. */
void         mnt_hang(vfs_mount_t *m, vfs_place_t at);
void         mnt_unhang(vfs_mount_t *m);
/* top and all that is on it are ns's from now on, the newest of it */
void         mnt_table_add(mnt_namespace_t *ns, vfs_mount_t *top);
void         mnt_table_renew(vfs_mount_t *top);   /* moved: the newest again */
/* A copy of src's directory dir, on nothing and in no table; rec: with a copy of each
 * mount below dir, but for the unbindable ones and what is on those. *n: how many may be
 * made, then how many were. All or none: NULL when memory runs out, or with *n 0 when
 * there are more. */
vfs_mount_t *mnt_copy_tree(vfs_mount_t *src, vfs_dentry_t *dir, int rec, uint32_t *n, vfs_mount_t **gone);
/* All of top's tree came from a more trusted table: none of its flags may be cleared, and none
 * but top comes off by itself */
void         mnt_lock_tree(vfs_mount_t *top);
/* its hold on the directory it shows is given back */
void         mnt_root_unpin(vfs_mount_t *m);
void         mnt_tie_to(vfs_mount_t *m, vfs_mount_t *on);
/* Those tied to m, which is about to be freed: chained in *gone, their hold on being there given back */
void         mnt_untie(vfs_mount_t *m, vfs_mount_t **gone);
/* m, which nothing is on, leaves its table and tree, for the caller to free once
 * vfs_lock is dropped: it is put first in the chain *gone (by next). Its groups it leaves
 * with the rest of what goes (mnt_take_tree). */
void         mnt_take(vfs_mount_t *m, vfs_mount_t **gone);
/* top goes, and all that is on it before it; prop: with their copies at the parents' peers
 * and slaves (lazy: busy ones too) */
void         mnt_take_tree(vfs_mount_t *top, int prop, int lazy, vfs_mount_t **gone);

#endif
