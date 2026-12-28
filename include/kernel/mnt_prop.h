/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * Mount propagation between kernel/vfs.c, kernel/mnt_tree.c and kernel/mnt_prop.c.
 * Every call here runs with vfs_lock held.
 */
#ifndef KERNEL_MNT_PROP_H
#define KERNEL_MNT_PROP_H

#include <kernel/vfs.h>

/* m's type becomes MS_SHARED, MS_SLAVE, MS_PRIVATE or MS_UNBINDABLE */
void     mnt_prop_change(vfs_mount_t *m, unsigned long type);
/* The same for top and all that is on it */
void     mnt_prop_change_tree(vfs_mount_t *top, unsigned long type);
/* The same for m, one of many marked to change (leaving, which ends here), after those of
 * them it receives from: what receives from a group that empties is handed on once then,
 * not by each group on the way up. */
void     mnt_prop_change_marked(vfs_mount_t *m, unsigned long type);
/* b, a new record, is in no group: it becomes a peer of src if src is shared, and
 * receives from where src does */
void     mnt_prop_join(vfs_mount_t *b, const vfs_mount_t *src);
/* The tree tree, on nothing yet, is about to be put on at: if the mount there is
 * shared, the tree becomes shared, and a copy of it is made for each of its peers and
 * slaves that show the directory, in no table yet, chained by next in *copies (the
 * mount each is for in prop_to), and counted in that table. -ENOMEM, -ENOSPC: none
 * made, nothing changed; what is to be freed is in *gone. */
int      mnt_prop_copies(vfs_place_t at, vfs_mount_t *tree, vfs_mount_t **copies, vfs_mount_t **gone);
/* The tree top, each of it marked leaving, is about to be taken: what lies where each of
 * it does, on the peers and slaves of what that is on, goes first, but for one with
 * something mounted in it that stays and, unless lazy, a busy one. */
void     mnt_prop_take(vfs_mount_t *top, int lazy, vfs_mount_t **gone);
/* The nearest group up m's chain of masters that has a member in ns
 * (mountinfo's propagate_from); 0: none. ask: from mnt_prop_ask, one for all the mounts
 * asked about while vfs_lock is held. */
uint32_t mnt_prop_dominating(const mnt_namespace_t *ns, const vfs_mount_t *m, uint32_t ask);
uint32_t mnt_prop_ask(void);

#endif
