/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Extended attributes through kernel/fs/ext2.c (ext4rw IMAGE attr:STAGE), on every
 * kind of file. Stages:
 *   linux  an attribute debugfs wrote (/linux/file, user.big: 300 times 'v') is
 *          read, listed and kept beside a new one
 *   random some thousand random sets, replacements and removals, held to a model
 *          kept here, read back after each and after remounts; the model's
 *          values go to EXT4RW_MODELDIR as PATH=NAME ('/' as '%') for run.sh to
 *          compare with what debugfs reads
 *   shared /s1 and /s2 have one attribute block between them (run.sh made it): a
 *          change through one leaves the other as it was
 *   old    /e0 and /e28: large inodes whose i_extra_isize is 0 (their room was never
 *          used) and 28 (attributes start inside what the driver keeps of an inode)
 *   acl    a directory's default ACL and what is made in it; one ACL in every copy
 *          of an inode; there again after a remount
 *   full   no free block: what does not fit in the inode is ENOSPC, and nothing
 *          has changed */
#include <kernel/vfs.h>
#include <kernel/vfs_acl.h>
#include <kernel/block.h>
#include <kernel/fs/ext2.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/errno.h>

void host_say(const char *msg);
const char *host_stage(void);
int  host_model_save(const char *name, const void *data, size_t size);
int  host_noext(void);
int  ext2_sync_all(void);

#define NAMES 14
#define FILES 8
typedef struct { int len; uint8_t *val; } attr_t;   /* len -1: not there */

static int fails;
static block_device_t dev;
static vfs_mount_t mnt;
static vfs_inode_t *R;
static uint64_t rs = 0x9E3779B97F4A7C15ull;
static uint8_t got[70000];
static attr_t model[FILES][NAMES];
static const char *const files[FILES] = { "reg", "reg2", "dir", "fast", "slow", "fifo", "chr", "sock" };
static char names[NAMES][256] = {
	"user.a", "user.b", "user.bb", "user.c-somewhat-longer-name", "user.0", "trusted.t",
	"trusted.overlay.opaque", "security.selinux", "security.capability", "user.x1", "user.x2", "user.x3",
};

static void say_num(long v)
{
	char s[24], o[24];
	int n = 0, neg = v < 0;
	unsigned long u = neg ? (unsigned long)-v : (unsigned long)v;
	do { s[n++] = (char)('0' + u % 10); u /= 10; } while (u);
	if (neg) s[n++] = '-';
	for (int i = 0; i < n; i++) o[i] = s[n - 1 - i];
	o[n] = 0;
	host_say(o);
}

#define CHECK(cond, what, val) do { if (!(cond) && fails < 20) { host_say("FAIL: " what " ("); say_num((long)(val)); \
                                    host_say(")\n"); fails++; } } while (0)

static uint32_t rnd(void)
{
	rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17;
	return (uint32_t)(rs >> 16);
}

static vfs_inode_t *look(const char *n) { return R->iops->lookup(R, n); }

/* a look-up's copy goes, as the VFS frees it (a device's or pipe's copy only here) */
static void done(vfs_inode_t *vi) { if (vi) vfs_inode_free(vi); }

static int set(vfs_inode_t *vi, const char *name, const void *val, size_t len, int flags)
{
	vfs_iattr_t a = { .valid = flags < 0 ? ATTR_XATTR_REMOVE : ATTR_XATTR_SET, .xname = name, .xval = val,
	                  .xlen = len, .xflags = flags };
	return vi->iops->setattr(vi, &a);
}
static int rm(vfs_inode_t *vi, const char *name) { return set(vi, name, NULL, 0, -1); }
static ssize_t get(vfs_inode_t *vi, const char *name) { return vi->iops->getxattr(vi, name, got, sizeof got); }

static void remount(void)
{
	mnt.kill_sb(mnt.priv);
	memset(&mnt, 0, sizeof mnt);
	CHECK(ext2_mount(&mnt, &dev) == 0, "mount again", 0);
	R = mnt.root->inode;
}

static int bytes_are(const uint8_t *p, size_t n, uint8_t v)
{
	for (size_t i = 0; i < n; i++) if (p[i] != v) return 0;
	return 1;
}

/* every attribute of file f as the model has it, and no other */
static void verify(int f, int when)
{
	vfs_inode_t *vi = look(files[f]);
	CHECK(vi != NULL, "lookup", f);
	if (!vi) return;
	size_t want = 0;
	for (int k = 0; k < NAMES; k++) {
		attr_t *m = &model[f][k];
		ssize_t n = get(vi, names[k]);
		if (m->len < 0) { CHECK(n == -ENODATA, "an attribute that should not be there", when); continue; }
		CHECK(n == m->len && !memcmp(got, m->val, (size_t)m->len), "an attribute's value", when);
		CHECK(vi->iops->getxattr(vi, names[k], NULL, 0) == m->len, "its length alone", when);
		if (m->len > 1) CHECK(vi->iops->getxattr(vi, names[k], got, 1) == -ERANGE, "a short buffer", when);
		want += strlen(names[k]) + 1;
	}
	ssize_t n = vi->iops->listxattr(vi, NULL, 0);
	CHECK(n == (ssize_t)want, "the length of the list", n);
	CHECK(vi->iops->listxattr(vi, (char *)got, sizeof got) == (ssize_t)want, "the list", when);
	size_t seen = 0;
	for (size_t at = 0; at < want; at += strlen((char *)got + at) + 1)
		for (int k = 0; k < NAMES; k++)
			if (model[f][k].len >= 0 && !strcmp((char *)got + at, names[k])) seen += strlen(names[k]) + 1;
	CHECK(seen == want, "the names in the list", seen);
	if (want > 1) CHECK(vi->iops->listxattr(vi, (char *)got, want - 1) == -ERANGE, "a short list buffer", when);
	done(vi);
}

/* Would f's attributes, with k now len bytes long, all fit in one block? On the
 * disk a name lacks its prefix. */
static int fits_block(int f, int k, uint32_t len, uint32_t bs)
{
	uint32_t need = 32 + 4;
	for (int i = 0; i < NAMES; i++) {
		int l = i == k ? (int)len : model[f][i].len;
		const char *rest = names[i];
		if (l < 0) continue;
		while (*rest != '.') rest++;
		need += ((16 + (uint32_t)strlen(rest + 1) + 3) & ~3u) + (((uint32_t)l + 3) & ~3u);
	}
	return need <= bs;
}

static void random_stage(uint32_t bs)
{
	memcpy(names[12], "user.", 5);
	memset(names[12] + 5, 'n', 200);
	memcpy(names[13], "trusted.", 8);
	memset(names[13] + 8, 'm', 247);   /* 255 in all, the longest there is */
	for (int f = 0; f < FILES; f++) for (int k = 0; k < NAMES; k++) model[f][k].len = -1;
	CHECK(R->iops->create(R, "reg", 0644) == 0 && R->iops->create(R, "reg2", 0600) == 0, "create", 0);
	CHECK(R->iops->mkdir(R, "dir", 0755) == 0, "mkdir", 0);
	CHECK(R->iops->symlink(R, "fast", "short") == 0, "symlink", 0);
	CHECK(R->iops->symlink(R, "slow", "/a/target/long/enough/for/a/block/of/its/own/and/then/some/more/padding/here") == 0, "symlink", 1);
	CHECK(R->iops->mknod(R, "fifo", 0010644, 0) == 0 && R->iops->mknod(R, "chr", 0020600, 0x103) == 0 &&
	      R->iops->mknod(R, "sock", 0140755, 0) == 0, "mknod", 0);
	int sets = 0, full = 0, removed = 0;
	for (int i = 0; i < 4000 && fails < 20; i++) {
		int f = (int)(rnd() % FILES), k = (int)(rnd() % NAMES);
		attr_t *m = &model[f][k];
		vfs_inode_t *vi = look(files[f]);
		CHECK(vi != NULL, "lookup", f);
		if (!vi) break;
		if (rnd() % 3 == 0) {
			int r = rm(vi, names[k]);
			CHECK(r == (m->len < 0 ? -ENODATA : 0), "remove", r);
			if (!r) { m->len = -1; removed++; }
		} else {
			uint32_t w = rnd() % 10, len = w == 0 ? 0 : w < 7 ? rnd() % 40 : w < 9 ? rnd() % 300 : rnd() % (bs + bs / 4);
			uint8_t *v = kmalloc(len + 1);
			for (uint32_t b = 0; b < len; b++) v[b] = (uint8_t)rnd();
			int flags = (int)(rnd() % 4);
			if (flags == 3) flags = 0;
			int r = set(vi, names[k], len ? v : NULL, len, flags);
			int want = flags == XATTR_CREATE && m->len >= 0 ? -EEXIST : flags == XATTR_REPLACE && m->len < 0 ? -ENODATA : 0;
			if (r == -ENOSPC && !want) {
				CHECK(!fits_block(f, k, len, bs), "refused for want of room, with room", len);
				full++;
			} else CHECK(r == want, "set", r);
			if (!r) { kfree(m->val); m->val = v; m->len = (int)len; sets++; }
			else kfree(v);
		}
		done(vi);
		verify(f, i);
		if (i % 97 == 0) CHECK(ext2_sync_all() == 0, "sync", i);
		if (i % 1000 == 999) {
			remount();
			for (int j = 0; j < FILES; j++) verify(j, i);
		}
	}
	CHECK(sets > 1000 && full > 5 && removed > 200, "enough of each happened", full);
	/* one goes with all it has, and its block with it */
	CHECK(R->iops->unlink(R, "reg2") == 0 && R->iops->unlink(R, "slow") == 0, "unlink", 0);
	for (int f = 0; f < FILES; f++) for (int k = 0; k < NAMES; k++) {
		if (f == 1 || f == 4 || model[f][k].len < 0) continue;
		char p[300];
		strcpy(p, files[f]);
		strcpy(p + strlen(p), "=");
		strcpy(p + strlen(p), names[k]);
		if (strlen(p) < 250) CHECK(host_model_save(p, model[f][k].val, (size_t)model[f][k].len) == 0, "save the model", k);
	}
}

/* user, group, one named user and a mask, as a program gives it (version 2) */
static const uint8_t acl2[] = { 2,0,0,0, 1,0,6,0,255,255,255,255, 2,0,4,0,232,3,0,0, 4,0,4,0,255,255,255,255,
                                16,0,4,0,255,255,255,255, 32,0,0,0,255,255,255,255 };

static void linux_stage(void)
{
	vfs_inode_t *L = look("linux"), *f = L ? L->iops->lookup(L, "file") : NULL;
	CHECK(f != NULL, "/linux/file", 0);
	if (!f) return;
	ssize_t n = get(f, "user.big");
	CHECK(n == 300 && bytes_are(got, 300, 'v'), "the attribute debugfs wrote", n);
	CHECK(set(f, "user.new", "beside it", 9, 0) == 0, "one more", 0);
	CHECK(set(f, "system.posix_acl_access", acl2, sizeof acl2, 0) == 0, "an ACL", 0);
	CHECK(set(f, "system.posix_acl_access", acl2, sizeof acl2 - 3, 0) == -EINVAL, "a torn ACL", 0);
	CHECK(set(f, "bogus.x", "v", 1, 0) == -EOPNOTSUPP, "a name with no index", 0);
	remount();
	L = look("linux");
	f = L->iops->lookup(L, "file");
	CHECK(get(f, "user.big") == 300 && bytes_are(got, 300, 'v'), "still there", 0);
	CHECK(get(f, "user.new") == 9 && !memcmp(got, "beside it", 9), "the new one", 0);
	CHECK(get(f, "system.posix_acl_access") == (ssize_t)sizeof acl2 && !memcmp(got, acl2, sizeof acl2), "the ACL as given", 0);
	CHECK(f->iops->listxattr(f, NULL, 0) == 9 + 9 + 24, "three names", f->iops->listxattr(f, NULL, 0));
	CHECK(rm(f, "user.new") == 0, "remove it", 0);
}

static void shared_stage(void)
{
	vfs_inode_t *a = look("s1"), *b = look("s2");
	CHECK(a && b, "s1 and s2", 0);
	if (!a || !b) return;
	CHECK(get(a, "user.big") == 300 && get(b, "user.big") == 300, "both have it", 0);
	CHECK(set(a, "user.big", "mine", 4, 0) == 0, "replace it in one", 0);
	CHECK(get(b, "user.big") == 300 && bytes_are(got, 300, 'v'), "the other's is the same", 0);
	CHECK(get(a, "user.big") == 4 && !memcmp(got, "mine", 4), "the one's is new", 0);
	remount();
	a = look("s1"); b = look("s2");
	CHECK(get(b, "user.big") == 300 && bytes_are(got, 300, 'v'), "the same after a remount", 0);
	CHECK(rm(b, "user.big") == 0 && get(b, "user.big") == -ENODATA, "gone from the other", 0);
	CHECK(get(a, "user.big") == 4, "not from the one", 0);
}

/* user::rwx user:7:rwx group::r-x mask::rwx other::r-- */
static const uint8_t dflt[] = { 2,0,0,0, 1,0,7,0,255,255,255,255, 2,0,7,0,7,0,0,0, 4,0,5,0,255,255,255,255,
                                16,0,7,0,255,255,255,255, 32,0,4,0,255,255,255,255 };
/* what is left of it for a file asked for with 0640: owner rw-, mask r--, other --- ... */
static const uint8_t f640[] = { 2,0,0,0, 1,0,6,0,255,255,255,255, 2,0,7,0,7,0,0,0, 4,0,5,0,255,255,255,255,
                                16,0,4,0,255,255,255,255, 32,0,0,0,255,255,255,255 };

static int acl_is(vfs_inode_t *vi, const void *x, size_t n)
{
	return vi->acl && vi->acl->len == n && !memcmp(vi->acl->x, x, n);
}

static void acl_stage(void)
{
	CHECK(R->iops->mkdir(R, "inh", 0755) == 0 && R->iops->mkdir(R, "zero", 0) == 0, "mkdir", 0);
	vfs_inode_t *d = look("inh"), *z = look("zero");
	CHECK((z->mode & 07777) == 0, "mkdir with mode 0", z->mode);
	CHECK(set(d, XATTR_ACL_DEFAULT, dflt, sizeof dflt, 0) == 0 && !d->acl, "a default ACL checks nobody", 0);
	CHECK(d->iops->create(d, "f", 0640) == 0 && d->iops->mkdir(d, "sub", 0777) == 0 &&
	      d->iops->mknod(d, "p", 0010640, 0) == 0 && d->iops->symlink(d, "l", "x") == 0, "make in it", 0);
	vfs_inode_t *f = d->iops->lookup(d, "f"), *f2 = d->iops->lookup(d, "f"), *sub = d->iops->lookup(d, "sub"),
	            *p = d->iops->lookup(d, "p"), *l = d->iops->lookup(d, "l");
	CHECK((f->mode & 07777) == 0640 && acl_is(f, f640, sizeof f640), "a file's mode and ACL", f->mode);
	CHECK((p->mode & 07777) == 0640 && acl_is(p, f640, sizeof f640), "a fifo's", p->mode);
	CHECK((sub->mode & 07777) == 0774 && acl_is(sub, dflt, sizeof dflt), "a directory's", sub->mode);
	CHECK(get(sub, XATTR_ACL_DEFAULT) == (ssize_t)sizeof dflt && !memcmp(got, dflt, sizeof dflt), "and its default", 0);
	CHECK(!l->acl && l->iops->listxattr(l, NULL, 0) == 0, "a link has none", 0);
	/* through one copy, for all */
	CHECK(set(f, XATTR_ACL_ACCESS, dflt, sizeof dflt, 0) == 0 && acl_is(f2, dflt, sizeof dflt), "the other copy", 0);
	CHECK(rm(f2, XATTR_ACL_ACCESS) == 0 && !f->acl && !f2->acl, "gone from both", 0);
	CHECK(set(f, XATTR_ACL_ACCESS, f640, sizeof f640, 0) == 0, "set again", 0);
	remount();
	d = look("inh");
	f = d->iops->lookup(d, "f");
	p = d->iops->lookup(d, "p");
	CHECK(acl_is(f, f640, sizeof f640) && acl_is(p, f640, sizeof f640), "after a remount", 0);
	CHECK(get(d, XATTR_ACL_DEFAULT) == (ssize_t)sizeof dflt && !d->acl, "the default one too", 0);
	CHECK(d->iops->unlink(d, "p") == 0 && d->iops->unlink(d, "l") == 0, "unlink", 0);
}

static void old_stage(void)
{
	static const char *const f[2] = { "e0", "e28" };
	for (int i = 0; i < 2; i++) {
		vfs_inode_t *vi = look(f[i]);
		CHECK(vi && vi->iops->listxattr(vi, NULL, 0) == 0, "none at first", i);
		if (!vi) return;
		vfs_iattr_t a = { .valid = ATTR_MTIME, .mtime = 1234567890 };
		CHECK(set(vi, "user.first", "one", 3, 0) == 0, "set", i);
		CHECK(vi->iops->setattr(vi, &a) == 0 && get(vi, "user.first") == 3, "the inode is written, it stays", i);
	}
	remount();
	for (int i = 0; i < 2; i++) {
		vfs_inode_t *vi = look(f[i]);
		CHECK(get(vi, "user.first") == 3 && !memcmp(got, "one", 3), "there after a remount", i);
		CHECK(vi->mtime == 1234567890, "and the time", vi->mtime);
	}
}

static void full_stage(uint32_t bs)
{
	static uint8_t big[70000];
	uint32_t blen = bs - 100;
	vfs_file_t f;
	memset(&f, 0, sizeof f);
	memset(big, 'B', sizeof big);
	CHECK(R->iops->create(R, "f", 0644) == 0 && R->iops->create(R, "fill", 0644) == 0 &&
	      R->iops->mkdir(R, "d", 0755) == 0, "create", 0);
	vfs_inode_t *vi = look("f"), *fill = look("fill"), *d = look("d");
	CHECK(set(d, XATTR_ACL_DEFAULT, dflt, sizeof dflt, 0) == 0, "a default ACL", 0);
	for (int i = 0; i < 14; i++) {   /* room in d for the names below */
		static char nm[8] = "r00";
		nm[1] = (char)('0' + i / 10); nm[2] = (char)('0' + i % 10);
		CHECK(d->iops->create(d, nm, 0600) == 0 && d->iops->unlink(d, nm) == 0, "make room", i);
	}
	CHECK(set(vi, "user.big", big, blen, 0) == 0 && set(vi, "user.small", "s", 1, 0) == 0, "set with room", 0);
	f.inode = fill;
	CHECK(fill->fops->open(fill, &f, O_RDWR) == 0, "open", 0);
	while (fill->fops->write(&f, big, sizeof big) == (ssize_t)sizeof big) ;
	while (fill->fops->write(&f, big, 1) == 1) ;
	fill->fops->close(&f);
	CHECK(R->iops->create(R, "g", 0644) == 0, "create on a full disk", 0);
	vfs_inode_t *g = look("g");
	int r = set(g, "user.big", big, blen, 0);
	CHECK(r == -ENOSPC && get(g, "user.big") == -ENODATA, "no block for it", r);
	/* made there with its ACL, or not at all (no block for it: no file, nothing lost) */
	r = d->iops->create(d, "h", 0640);
	vfs_inode_t *h = d->iops->lookup(d, "h");
	CHECK(r == 0 ? h && acl_is(h, f640, sizeof f640) : r == -ENOSPC && !h, "a new file and its ACL", r);
	/* in place: its block is its own, no other is needed */
	CHECK(set(vi, "user.big", "less", 4, XATTR_REPLACE) == 0, "replace on a full disk", 0);
	CHECK(set(vi, "user.big", big, blen, 0) == 0 || get(vi, "user.big") == 4, "or it stays as it was", 0);
	CHECK(get(vi, "user.small") == 1, "the others stay", 0);
	CHECK(rm(vi, "user.small") == 0, "remove on a full disk", 0);
}

int ext4rw_xattr_stage(uint64_t sectors)
{
	const char *st = host_stage();
	memcpy(dev.name, "image", 6);
	dev.size_blocks = sectors;
	if (ext2_mount(&mnt, &dev)) { host_say("FAIL: mount\n"); return 1; }
	R = mnt.root->inode;
	vfs_statfs_t sf;
	R->iops->statfs(R, &sf);
	if (!strcmp(st, "linux")) linux_stage();
	else if (!strcmp(st, "random")) random_stage(sf.bsize);
	else if (!strcmp(st, "shared")) shared_stage();
	else if (!strcmp(st, "acl")) acl_stage();
	else if (!strcmp(st, "old")) old_stage();
	else if (!strcmp(st, "full")) full_stage(sf.bsize);
	else CHECK(0, "no such stage", 0);
	mnt.kill_sb(mnt.priv);
	host_say(fails ? "ext4rw: FAILED\n" : "ext4rw: OK\n");
	return fails != 0;
}
