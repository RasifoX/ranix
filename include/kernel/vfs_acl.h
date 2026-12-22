/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* POSIX ACLs of files. kernel/lib/acl.c has the rules, kernel/vfs_acl.c applies
 * them. A filesystem that keeps ACLs marks its inodes (vfs_inode_t.posixacl) and
 *   - stores the two attributes below like any other, ids being kuids and kgids;
 *     what may be set, and the mode that goes with it, is seen to before;
 *   - gives a new inode its mode and ACLs with vfs_acl_inherit or vfs_acl_init:
 *     the mode it is asked for has not had the umask taken off, since a default ACL
 *     on the directory stands in for the umask;
 *   - keeps the access ACL in force on each in-core copy (vfs_inode_set_acl): the
 *     walk asks for it under vfs_lock, where nothing can be read. The in-core
 *     attribute list (vfs_inode_setxattr) does that by itself. */
#ifndef KERNEL_VFS_ACL_H
#define KERNEL_VFS_ACL_H
#include <kernel/vfs.h>
#include <kernel/fscred.h>

#define XATTR_ACL_ACCESS  "system.posix_acl_access"
#define XATTR_ACL_DEFAULT "system.posix_acl_default"

/* Shared by an inode's copies, never changed. len 0: an ACL that could not be
 * read, which grants nothing to anyone but the owner. */
typedef struct vfs_acl {
	volatile uint32_t refs;
	uint32_t          len;
	uint8_t           x[];
} vfs_acl_t;

int        vfs_is_acl(const char *name);
vfs_acl_t *vfs_acl_new(const void *x, size_t len);   /* one reference; NULL: no memory */
void       vfs_acl_put(vfs_acl_t *a);
void       vfs_inode_set_acl(vfs_inode_t *in, vfs_acl_t *a);   /* takes a reference of its own; NULL: none */
void       vfs_inode_copy_acl(vfs_inode_t *in, vfs_inode_t *from);

/* fs_permission with the inode's ACL */
int     vfs_inode_permission(const fs_cred_t *c, vfs_inode_t *in, int mask);
/* getxattr and setxattr (val NULL: removexattr) of an ACL, ids as the caller's
 * user namespace has them */
ssize_t vfs_acl_getxattr(vfs_inode_t *in, const char *name, void *val, size_t size);
int     vfs_acl_setxattr(vfs_inode_t *in, const char *name, const void *val, size_t len);
/* A change of the mode (a) takes the ACL's entries with it; *copy is to be freed after */
int     vfs_acl_chmod(vfs_inode_t *in, vfs_iattr_t *a, void **copy);

/* A new inode asked for with *mode in a directory whose default ACL is dflt (len 0:
 * none): *mode as it is to be, *acc the access ACL to store (NULL: none needed) */
int     vfs_acl_inherit(const void *dflt, size_t len, mode_t *mode, vfs_acl_t **acc);
/* The same and stored, for attributes on the in-core list */
int     vfs_acl_init(vfs_inode_t *dir, vfs_inode_t *in);

#endif
