/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* POSIX ACLs of files: see include/kernel/vfs_acl.h. */
#include <kernel/vfs_acl.h>
#include <kernel/lib/acl.h>
#include <kernel/lib/string.h>
#include <kernel/capabilities.h>
#include <kernel/errno.h>
#include <kernel/fs_struct.h>
#include <kernel/mm/heap.h>
#include <kernel/proc.h>
#include <kernel/sync.h>
#include <kernel/user_namespace.h>

static spinlock_t acl_lock = SPINLOCK_INIT;   /* every inode's acl pointer */

int vfs_is_acl(const char *name)
{
	return !strcmp(name, XATTR_ACL_ACCESS) || !strcmp(name, XATTR_ACL_DEFAULT);
}

vfs_acl_t *vfs_acl_new(const void *x, size_t len)
{
	vfs_acl_t *a = kmalloc(sizeof(*a) + len);
	if (!a) return NULL;
	a->refs = 1;
	a->len = (uint32_t)len;
	if (len) memcpy(a->x, x, len);
	return a;
}

void vfs_acl_put(vfs_acl_t *a)
{
	if (a && atomic_sub_fetch32(&a->refs, 1) == 0) kfree(a);
}

void vfs_inode_set_acl(vfs_inode_t *in, vfs_acl_t *a)
{
	if (a) atomic_fetch_add32(&a->refs, 1);
	uint64_t f = spin_lock_irq(&acl_lock);
	vfs_acl_t *old = in->acl;
	in->acl = a;
	spin_unlock_irq(&acl_lock, f);
	vfs_acl_put(old);
}

static vfs_acl_t *acl_hold(vfs_inode_t *in)
{
	if (!in->acl) return NULL;
	uint64_t f = spin_lock_irq(&acl_lock);
	vfs_acl_t *a = in->acl;
	if (a) atomic_fetch_add32(&a->refs, 1);
	spin_unlock_irq(&acl_lock, f);
	return a;
}

void vfs_inode_copy_acl(vfs_inode_t *in, vfs_inode_t *from)
{
	vfs_acl_t *a = acl_hold(from);
	if (a || in->acl) vfs_inode_set_acl(in, a);
	vfs_acl_put(a);
}

static int cred_in_group(const void *c, uint32_t gid) { return fs_in_group(c, gid); }

int vfs_inode_permission(const fs_cred_t *c, vfs_inode_t *in, int mask)
{
	int own = in->iops && in->iops->permission ? in->iops->permission(in, mask) : 1;
	if (own <= 0) return own;
	/* The owner has the mode's owner bits. A group class with no bit set is taken as
	 * no ACL, as Linux takes it: acl(5) would have a named user refused by the empty
	 * mask, where here they are everyone else. */
	vfs_acl_t *a = c->uid != in->uid && (in->mode & 0070) ? acl_hold(in) : NULL;
	if (!a) return fs_permission(c, in->mode, in->uid, in->gid, mask);
	int ok = acl_grants(a->x, a->len, c->uid, in->gid, cred_in_group, c, (unsigned)mask & 7);
	vfs_acl_put(a);
	return ok ? 0 : fs_cap_override(c, in->mode, in->uid, in->gid, mask);
}

/* The ids of named entries, from the caller's user namespace to ours (in) or back.
 * One that has no counterpart becomes -1, which is no valid id. */
static void acl_map_ids(void *x, size_t len, int in)
{
	user_namespace_t *ns = current_user_ns();
	for (int i = 0; i < acl_count(len); i++) {
		acl_entry_t e = acl_entry(x, i);
		uint32_t id = e.id;
		if (e.tag == ACL_USER)
			id = in ? make_kuid(ns, id) : kuid_has_mapping(ns, id) ? from_kuid(ns, id) : ~0u;
		else if (e.tag == ACL_GROUP)
			id = in ? make_kgid(ns, id) : kgid_has_mapping(ns, id) ? from_kgid(ns, id) : ~0u;
		if (id != e.id) acl_set_id(x, i, id);
	}
}

ssize_t vfs_acl_getxattr(vfs_inode_t *in, const char *name, void *val, size_t size)
{
	if (!in->posixacl || S_ISLNK(in->mode)) return -EOPNOTSUPP;
	if (!in->acl && !strcmp(name, XATTR_ACL_ACCESS)) return -ENODATA;
	ssize_t n = vfs_inode_getxattr(in, name, val, size);
	if (n > 0 && size) acl_map_ids(val, (size_t)n, 0);
	return n;
}

int vfs_acl_setxattr(vfs_inode_t *in, const char *name, const void *val, size_t len)
{
	int n = 0, keep = 0;
	uint8_t *x = NULL;
	vfs_iattr_t a = { .xname = name };
	if (!in->posixacl || S_ISLNK(in->mode)) return -EOPNOTSUPP;
	if (val && len) {
		if (len < 4) return -EINVAL;
		if (acl_version(val) != ACL_VERSION) return -EOPNOTSUPP;
		if ((n = acl_count(len)) < 0) return -EINVAL;
	}
	int access = !strcmp(name, XATTR_ACL_ACCESS);
	if (!access && !S_ISDIR(in->mode)) return n ? -EACCES : 0;
	if (!fs_owner_or_capable(in->uid, in->gid)) return -EPERM;
	if (n) {
		if (!(x = kmalloc(len))) return -ENOMEM;
		memcpy(x, val, len);
		acl_map_ids(x, len, 1);
		if (!acl_valid(x, len)) { kfree(x); return -EINVAL; }
		keep = 1;
	}
	if (n && access) {
		uint32_t m = in->mode & 07777;
		keep = !acl_to_mode(x, len, &m);   /* three entries: the mode is all there is to keep */
		a.valid |= ATTR_MODE;
		a.mode = vfs_sgid_allowed(in, m);
	}
	if (keep) {
		a.valid |= ATTR_XATTR_SET;
		a.xval = x;
		a.xlen = len;
	} else if (vfs_inode_getxattr(in, name, NULL, 0) >= 0) {
		a.valid |= ATTR_XATTR_REMOVE;
	}
	vfs_iattr_ctime(&a);
	int r = vfs_inode_setattr(in, &a);
	if (x) kfree(x);
	return r;
}

int vfs_acl_chmod(vfs_inode_t *in, vfs_iattr_t *a, void **copy)
{
	*copy = NULL;
	vfs_acl_t *acl = acl_hold(in);
	if (!acl) return 0;
	int r = acl->len ? 0 : -EUCLEAN;
	uint8_t *x = r ? NULL : kmalloc(acl->len);
	if (!r && !x) r = -ENOMEM;
	if (!r) {
		memcpy(x, acl->x, acl->len);
		acl_set_mode(x, acl->len, a->mode);
		a->valid |= ATTR_XATTR_SET;
		a->xname = XATTR_ACL_ACCESS;
		a->xval = x;
		a->xlen = acl->len;
		*copy = x;
	}
	vfs_acl_put(acl);
	return r;
}

int vfs_acl_inherit(const void *dflt, size_t len, mode_t *mode, vfs_acl_t **acc)
{
	*acc = NULL;
	if (!len) {
		*mode &= ~fs_umask_of(task_current());
		return 0;
	}
	vfs_acl_t *a = vfs_acl_new(dflt, len);
	if (!a) return -ENOMEM;
	uint32_t m = *mode;
	if (acl_limit(a->x, len, &m)) {
		vfs_acl_put(a);
		a = NULL;
	}
	*mode = m;
	*acc = a;
	return 0;
}

int vfs_acl_init(vfs_inode_t *dir, vfs_inode_t *in)
{
	void *d = NULL;
	vfs_acl_t *acc;
	ssize_t n;
	if (S_ISLNK(in->mode)) return 0;
	do {   /* again when a longer one was set between the two calls */
		if (d) kfree(d);
		d = NULL;
		if ((n = vfs_inode_getxattr(dir, XATTR_ACL_DEFAULT, NULL, 0)) <= 0) break;
		if (!(d = kmalloc((size_t)n))) return -ENOMEM;
		n = vfs_inode_getxattr(dir, XATTR_ACL_DEFAULT, d, (size_t)n);
	} while (n == -ERANGE);
	size_t len = n > 0 ? (size_t)n : 0;
	int r = vfs_acl_inherit(d, len, &in->mode, &acc);
	if (!r && acc) r = vfs_inode_setxattr(in, XATTR_ACL_ACCESS, acc->x, acc->len, 0);
	if (!r && len && S_ISDIR(in->mode)) r = vfs_inode_setxattr(in, XATTR_ACL_DEFAULT, d, len, 0);
	vfs_acl_put(acc);
	if (d) kfree(d);
	return r;
}
