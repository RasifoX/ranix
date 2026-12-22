/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* POSIX access control lists, as acl(5) describes them, in the form the xattr
 * calls carry (system.posix_acl_access, _default): a 32-bit version, 2, then for
 * each entry a 16-bit tag, 16 bits of permissions and a 32-bit id, little-endian.
 * Everything works on that form in place; whose ids they are is the caller's. */
#ifndef KERNEL_LIB_ACL_H
#define KERNEL_LIB_ACL_H
#ifdef HOST_TEST
#include <stddef.h>
#include <stdint.h>
#else
#include <uapi/types.h>
#endif

#define ACL_VERSION   2
#define ACL_USER_OBJ  0x01
#define ACL_USER      0x02
#define ACL_GROUP_OBJ 0x04
#define ACL_GROUP     0x08
#define ACL_MASK      0x10
#define ACL_OTHER     0x20

typedef struct { uint16_t tag, perm; uint32_t id; } acl_entry_t;

/* How many entries: -1 when the length is none an ACL has */
int  acl_count(size_t len);
uint32_t acl_version(const void *acl);
acl_entry_t acl_entry(const void *acl, int i);
void acl_set_id(void *acl, int i, uint32_t id);

/* One each of USER_OBJ, GROUP_OBJ and OTHER, a MASK when anyone is named, in the
 * order USER_OBJ, USER, GROUP_OBJ, GROUP, MASK, OTHER; permissions within rwx and
 * an id with every name */
int  acl_valid(const void *acl, size_t len);

/* The permission bits of *mode become those the ACL stands for (its mask is the
 * group class). 1: and the bits say all of it, no ACL needs to be kept. */
int  acl_to_mode(const void *acl, size_t len, uint32_t *mode);
/* chmod on a file with an ACL: owner, mask (or owning group) and other follow */
void acl_set_mode(void *acl, size_t len, uint32_t mode);
/* An ACL inherited by a new file asked for with *mode: neither grants what the
 * other does not. Returns as acl_to_mode. */
int  acl_limit(void *acl, size_t len, uint32_t *mode);

/* Is all of want (rwx, 4 2 1) granted to a task that does not own the file?
 * in_group: is the task in this group. */
int  acl_grants(const void *acl, size_t len, uint32_t uid, uint32_t file_gid,
                int (*in_group)(const void *task, uint32_t gid), const void *task, unsigned want);

#endif
