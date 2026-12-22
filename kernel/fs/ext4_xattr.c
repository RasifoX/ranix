/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The on-disk form of ext2/3/4 extended attributes, written from its published
 * description (kernel.org, "ext4 Data Structures and Algorithms", Extended
 * Attributes). No I/O and no locks here: the driver (ext2.c) does both, and
 * tests/ext4rw_host holds the two to e2fsprogs.
 *
 * An inode's attributes are in up to two places: the space after its fixed part,
 * when inodes are larger than 128 bytes, and one block that i_file_acl names. Each
 * place has a magic number, then entries (16 bytes and the name, in units of 4)
 * growing up, closed by 4 zero bytes, and the values growing down from its end.
 * The block has a header with a reference count (inodes with equal attributes may
 * share it) and hashes, and its entries are sorted: Linux stops looking at the
 * first larger name. Entries in the inode carry hash 0, which e2fsck insists on. */
#include <kernel/fs/ext4_xattr.h>
#ifndef HOST_TEST
#include <kernel/lib/string.h>
#endif

enum { E_NLEN = 0, E_INDEX = 1, E_OFFS = 2, E_INUM = 4, E_SIZE = 8, E_HASH = 12, E_NAME = 16 };
enum { H_MAGIC = 0, H_REFS = 4, H_BLOCKS = 8, H_HASH = 12 };

static uint32_t get16(const uint8_t *p) { return (uint32_t)(p[0] | p[1] << 8); }
static uint32_t get32(const uint8_t *p) { return get16(p) | get16(p + 2) << 16; }
static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { put16(p, v); put16(p + 2, v >> 16); }
static uint32_t round4(uint32_t n) { return (n + 3) & ~3u; }
static uint32_t entry_len(uint32_t nlen) { return round4(E_NAME + nlen); }

int ext4_ea_in_inode(uint8_t *inode, uint32_t isize, uint32_t extra, ext4_ea_area_t *a)
{
	if (isize <= 128 || (extra & 3) || 128 + extra + 4 + E_NAME > isize) return -1;
	uint8_t *head = inode + 128 + extra;
	a->base  = head + 4;
	a->first = 0;
	a->end   = isize - 128 - extra - 4;
	a->block = 0;
	return get32(head) == EXT4_EA_MAGIC && get32(a->base) != 0;
}

int ext4_ea_in_block(uint8_t *blk, uint32_t bs, ext4_ea_area_t *a)
{
	if (get32(blk + H_MAGIC) != EXT4_EA_MAGIC || get32(blk + H_BLOCKS) != 1) return -1;
	a->base  = blk;
	a->first = EXT4_EA_BLOCK_HEAD;
	a->end   = bs;
	a->block = 1;
	return get32(blk + a->first) != 0;
}

int ext4_ea_sane(const ext4_ea_area_t *a)
{
	uint32_t at = a->first, low = a->end;
	/* the entries first: the lowest value must stay clear of all of them */
	while (at + 4 <= a->end && get32(a->base + at) != 0) {
		const uint8_t *e = a->base + at;
		if (at + E_NAME > a->end || at + entry_len(e[E_NLEN]) > a->end) return 0;
		uint32_t size = get32(e + E_SIZE), offs = get16(e + E_OFFS);
		if (size && !get32(e + E_INUM)) {
			if (offs > a->end || size > a->end - offs) return 0;
			if (offs < low) low = offs;
		}
		at += entry_len(e[E_NLEN]);
	}
	return at + 4 <= low;
}

int ext4_ea_next(const ext4_ea_area_t *a, uint32_t *pos, ext4_ea_t *ea)
{
	if (!*pos) *pos = a->first;
	const uint8_t *e = a->base + *pos;
	if (*pos + 4 > a->end || !get32(e)) return 0;
	ea->index = e[E_INDEX];
	ea->nlen  = e[E_NLEN];
	ea->name  = e + E_NAME;
	ea->len   = get32(e + E_SIZE);
	/* a value in an inode of its own (ea_inode) is not read here: seen as empty */
	if (get32(e + E_INUM)) ea->len = 0;
	ea->val      = a->base + (ea->len ? get16(e + E_OFFS) : a->first);
	ea->in_inode = !a->block;
	*pos += entry_len(ea->nlen);
	return 1;
}

int ext4_ea_is(const ext4_ea_t *ea, int index, const uint8_t *name, size_t nlen)
{
	return ea->index == index && ea->nlen == nlen && !memcmp(ea->name, name, nlen);
}

static const struct { const char *prefix; uint8_t index, whole; } ea_names[] = {
	{ "system.posix_acl_access",  EXT4_EA_ACL_ACCESS,  1 },
	{ "system.posix_acl_default", EXT4_EA_ACL_DEFAULT, 1 },
	{ "user.",     EXT4_EA_USER,     0 },
	{ "trusted.",  EXT4_EA_TRUSTED,  0 },
	{ "security.", EXT4_EA_SECURITY, 0 },
};
#define EA_NAMES (sizeof(ea_names) / sizeof(ea_names[0]))

int ext4_ea_split(const char *name, const char **rest)
{
	for (unsigned i = 0; i < EA_NAMES; i++) {
		size_t n = strlen(ea_names[i].prefix);
		if (strncmp(name, ea_names[i].prefix, n)) continue;
		if (ea_names[i].whole ? name[n] != 0 : name[n] == 0) continue;
		*rest = name + n;
		return ea_names[i].index;
	}
	return -1;
}

const char *ext4_ea_prefix(int index)
{
	for (unsigned i = 0; i < EA_NAMES; i++)
		if (ea_names[i].index == index) return ea_names[i].prefix;
	return NULL;
}

int ext4_ea_fits(const ext4_ea_area_t *a, const ext4_ea_t *ea, int n)
{
	uint32_t need = 4;
	for (int i = 0; i < n; i++) {
		if (ea[i].len > a->end) return 0;
		need += entry_len(ea[i].nlen) + round4(ea[i].len);
	}
	return need <= a->end - a->first;
}

/* by index, then length, then bytes */
static int ea_cmp(const ext4_ea_t *x, const ext4_ea_t *y)
{
	if (x->index != y->index) return x->index - y->index;
	if (x->nlen != y->nlen) return x->nlen - y->nlen;
	return memcmp(x->name, y->name, x->nlen);
}

static uint32_t rol32(uint32_t v, int n) { return v << n | v >> (32 - n); }

/* e_hash: the name's bytes, then the value's 32-bit words */
static uint32_t entry_hash(const uint8_t *name, uint32_t nlen, const uint8_t *val, uint32_t len)
{
	uint32_t h = 0;
	for (uint32_t i = 0; i < nlen; i++) h = rol32(h, 5) ^ name[i];
	for (uint32_t i = 0; i < round4(len); i += 4) h = rol32(h, 16) ^ get32(val + i);
	return h;
}

void ext4_ea_store(const ext4_ea_area_t *a, ext4_ea_t *ea, int n)
{
	for (int i = 1; i < n; i++) {      /* few of them: an insertion sort */
		ext4_ea_t x = ea[i];
		int k = i;
		for (; k > 0 && ea_cmp(&ea[k - 1], &x) > 0; k--) ea[k] = ea[k - 1];
		ea[k] = x;
	}
	memset(a->base + a->first, 0, a->end - a->first);
	if (!a->block) put32(a->base - 4, n ? EXT4_EA_MAGIC : 0);
	uint32_t at = a->first, low = a->end, all = 0;
	for (int i = 0; i < n; i++) {
		uint8_t *e = a->base + at;
		low -= round4(ea[i].len);
		if (ea[i].len) memcpy(a->base + low, ea[i].val, ea[i].len);
		e[E_NLEN]  = ea[i].nlen;
		e[E_INDEX] = ea[i].index;
		put16(e + E_OFFS, ea[i].len ? low : 0);
		put32(e + E_SIZE, ea[i].len);
		memcpy(e + E_NAME, ea[i].name, ea[i].nlen);
		if (a->block) {
			uint32_t h = entry_hash(e + E_NAME, ea[i].nlen, a->base + low, ea[i].len);
			put32(e + E_HASH, h);
			all = rol32(all, 16) ^ h;
		}
		at += entry_len(ea[i].nlen);
	}
	if (a->block) put32(a->base + H_HASH, all);
}

void ext4_ea_block_init(uint8_t *blk, uint32_t bs)
{
	memset(blk, 0, bs);
	put32(blk + H_MAGIC, EXT4_EA_MAGIC);
	put32(blk + H_REFS, 1);
	put32(blk + H_BLOCKS, 1);
}

uint32_t ext4_ea_refs(const uint8_t *blk) { return get32(blk + H_REFS); }
void ext4_ea_set_refs(uint8_t *blk, uint32_t n) { put32(blk + H_REFS, n); }

/* ACL_USER and ACL_GROUP, the two tags that name someone */
static int acl_named(uint32_t tag) { return tag == 0x02 || tag == 0x08; }

int ext4_acl_to_disk(const uint8_t *x, size_t len, uint8_t *out, size_t cap)
{
	if (len < 4 || (len - 4) % 8 || get32(x) != 2) return -1;
	size_t n = 4;
	for (size_t i = 4; i < len; i += 8) {
		size_t l = acl_named(get16(x + i)) ? 8 : 4;
		if (n + l > cap) return -1;
		memcpy(out + n, x + i, l);
		n += l;
	}
	put32(out, 1);
	return (int)n;
}

int ext4_acl_from_disk(const uint8_t *d, size_t len, uint8_t *out, size_t cap)
{
	if (len < 4 || get32(d) != 1) return -1;
	size_t n = 4;
	for (size_t i = 4; i < len; ) {
		if (i + 4 > len) return -1;
		size_t l = acl_named(get16(d + i)) ? 8 : 4;
		if (i + l > len || (out && n + 8 > cap)) return -1;
		if (out) memcpy(out + n, d + i, l);
		if (out && l == 4) put32(out + n + 4, 0xffffffffu);
		n += 8;
		i += l;
	}
	if (out) put32(out, 2);
	return (int)n;
}
