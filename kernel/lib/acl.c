/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What acl(5) says of POSIX access control lists: which are valid, how they and
 * a file's mode go together, who is granted what. No calls out and no memory of
 * its own (tests/host_acl.c). */
#include <kernel/lib/acl.h>

enum { HEAD = 4, ENTRY = 8 };

static uint32_t get16(const uint8_t *p) { return (uint32_t)(p[0] | p[1] << 8); }
static uint32_t get32(const uint8_t *p) { return get16(p) | get16(p + 2) << 16; }
static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }

static uint8_t *at(const void *acl, int i) { return (uint8_t *)acl + HEAD + i * ENTRY; }

int acl_count(size_t len)
{
	return len < HEAD || (len - HEAD) % ENTRY ? -1 : (int)((len - HEAD) / ENTRY);
}

uint32_t acl_version(const void *acl) { return get32(acl); }

acl_entry_t acl_entry(const void *acl, int i)
{
	const uint8_t *e = at(acl, i);
	return (acl_entry_t){ (uint16_t)get16(e), (uint16_t)get16(e + 2), get32(e + 4) };
}

void acl_set_id(void *acl, int i, uint32_t id) { put32(at(acl, i) + 4, id); }
static void set_perm(void *acl, int i, uint32_t perm) { put16(at(acl, i) + 2, perm); }

int acl_valid(const void *acl, size_t len)
{
	int n = acl_count(len), named = 0;
	uint32_t last = 0, seen = 0;
	if (n < 0 || acl_version(acl) != ACL_VERSION) return 0;
	for (int i = 0; i < n; i++) {
		acl_entry_t e = acl_entry(acl, i);
		int name = e.tag == ACL_USER || e.tag == ACL_GROUP;
		if (!e.tag || (e.tag & (e.tag - 1)) || e.tag > ACL_OTHER || e.perm > 7) return 0;
		/* the tags are bits in the order the entries must have; only names repeat */
		if (e.tag < last || (e.tag == last && !name)) return 0;
		if (name && e.id == 0xffffffffu) return 0;
		named |= name;
		last = e.tag;
		seen |= e.tag;
	}
	uint32_t need = ACL_USER_OBJ | ACL_GROUP_OBJ | ACL_OTHER | (named ? ACL_MASK : 0);
	return (seen & need) == need;
}

int acl_to_mode(const void *acl, size_t len, uint32_t *mode)
{
	uint32_t m = 0, mask = 0;
	int all = 1, masked = 0;
	for (int i = 0; i < acl_count(len); i++) {
		acl_entry_t e = acl_entry(acl, i);
		if (e.tag == ACL_USER_OBJ) m |= (uint32_t)e.perm << 6;
		else if (e.tag == ACL_GROUP_OBJ) m |= (uint32_t)e.perm << 3;
		else if (e.tag == ACL_OTHER) m |= e.perm;
		else all = 0;
		if (e.tag == ACL_MASK) { mask = e.perm; masked = 1; }
	}
	if (masked) m = (m & 0707) | mask << 3;
	*mode = (*mode & ~0777u) | m;
	return all;
}

/* The class bits of mode an entry stands for, -1 for a named one. The owning
 * group's are the mask's as long as there is one. */
static int class_bits(uint32_t tag, int masked, uint32_t mode)
{
	switch (tag) {
	case ACL_USER_OBJ:  return (int)(mode >> 6 & 7);
	case ACL_GROUP_OBJ: return masked ? -1 : (int)(mode >> 3 & 7);
	case ACL_MASK:      return (int)(mode >> 3 & 7);
	case ACL_OTHER:     return (int)(mode & 7);
	default:            return -1;
	}
}

static int has_mask(const void *acl, size_t len)
{
	for (int i = 0; i < acl_count(len); i++)
		if (acl_entry(acl, i).tag == ACL_MASK) return 1;
	return 0;
}

void acl_set_mode(void *acl, size_t len, uint32_t mode)
{
	int masked = has_mask(acl, len);
	for (int i = 0; i < acl_count(len); i++) {
		int b = class_bits(acl_entry(acl, i).tag, masked, mode);
		if (b >= 0) set_perm(acl, i, (uint32_t)b);
	}
}

int acl_limit(void *acl, size_t len, uint32_t *mode)
{
	int masked = has_mask(acl, len);
	for (int i = 0; i < acl_count(len); i++) {
		acl_entry_t e = acl_entry(acl, i);
		int b = class_bits(e.tag, masked, *mode);
		if (b >= 0) set_perm(acl, i, e.perm & (uint32_t)b);
	}
	return acl_to_mode(acl, len, mode);
}

int acl_grants(const void *acl, size_t len, uint32_t uid, uint32_t file_gid,
               int (*in_group)(const void *task, uint32_t gid), const void *task, unsigned want)
{
	unsigned mask = 7, other = 0, user = 0;
	int named = 0, member = 0, group_ok = 0;
	for (int i = 0; i < acl_count(len); i++) {
		acl_entry_t e = acl_entry(acl, i);
		switch (e.tag) {
		case ACL_USER:
			if (!named && e.id == uid) { named = 1; user = e.perm; }
			break;
		case ACL_GROUP_OBJ:
		case ACL_GROUP:
			/* any one group that has all of it is enough, two that have a part are not */
			if (!in_group(task, e.tag == ACL_GROUP ? e.id : file_gid)) break;
			member = 1;
			if ((e.perm & want) == want) group_ok = 1;
			break;
		case ACL_MASK:  mask = e.perm; break;
		case ACL_OTHER: other = e.perm; break;
		}
	}
	if (named) return (user & mask & want) == want;
	if (member) return group_ok && (mask & want) == want;
	return (other & want) == want;
}
