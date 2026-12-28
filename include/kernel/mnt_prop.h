/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * Mount propagation between kernel/vfs.c and kernel/mnt_prop.c. Every call
 * here runs with vfs_lock held.
 */
#ifndef KERNEL_MNT_PROP_H
#define KERNEL_MNT_PROP_H

#include <kernel/vfs.h>

/* vfs.c: a new entry showing what m shows (the same root on the same
 * mountpoint), its holds taken as a namespace copy takes them, in no table
 * yet and with a mountinfo ID of its own. NULL: no memory. */
vfs_mount_t *vfs_mount_copy_locked(const vfs_mount_t *m);
void vfs_mount_sb_link(vfs_mount_t *m);   /* the copy counts for its filesystem */

/* The view a mount made inside m lives in (vfs_mount_t.under_id): m's own ID
 * when m is a bind of a tree into another place, else the view m lives in. */
uint32_t     mnt_prop_view(const vfs_mount_t *m);
/* The mount of ns whose tree holds d, as the view key sees it; skip is left
 * out. NULL: none. */
vfs_mount_t *mnt_prop_holder(mnt_namespace_t *ns, const vfs_dentry_t *d, uint32_t key,
                             const vfs_mount_t *skip);
/* m's type becomes MS_SHARED, MS_SLAVE, MS_PRIVATE or MS_UNBINDABLE */
void         mnt_prop_change(vfs_mount_t *m, unsigned long type);
/* Is the mount o of ns m, or somewhere below it, by the mounts and not by directories? */
int          mnt_prop_holds(mnt_namespace_t *ns, const vfs_mount_t *m, const vfs_mount_t *o);
/* ... and, with rec, that of every mount of ns below m */
void         mnt_prop_change_tree(mnt_namespace_t *ns, vfs_mount_t *m, unsigned long type, int rec);
/* b, a bind of a tree src shows, starts as src's peer if src is shared and
 * receives from where src does */
void         mnt_prop_bind_from(vfs_mount_t *b, const vfs_mount_t *src);
/* m leaves the mount tables for good: if it was the last of its group, those
 * that received from the group receive from the group's master instead */
void         mnt_prop_leave(vfs_mount_t *m);
/* c (and the mounts below it) was just attached in ns: copies go to the
 * peers and slaves of its parent. The namespaces changed have their event
 * counts raised; ns's own is the caller's. Returns the copies made. */
int          mnt_prop_attach(mnt_namespace_t *ns, vfs_mount_t *c);
/* c, whose parent was p, just left ns: its copies in p's peers and slaves
 * that have nothing mounted below them leave their tables too (a lazy one:
 * busy or not), unlinked into out (at most cap) for the caller to free
 * after vfs_lock. Returns how many. */
int          mnt_prop_umount(mnt_namespace_t *ns, vfs_mount_t *c, vfs_mount_t *p, int lazy,
                             vfs_mount_t **out, int cap);
/* The nearest group up m's chain of masters that has a member in ns
 * (mountinfo's propagate_from); 0: none */
uint32_t     mnt_prop_dominating(mnt_namespace_t *ns, const vfs_mount_t *m);

#endif
