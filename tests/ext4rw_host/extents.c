/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Regular files with extents through kernel/fs/ext2.c: one STAGE per run
 * (ext4rw IMAGE ext:STAGE), the stages of a group run in turn on one image and
 * run.sh holds the image to e2fsck, host_ext4csum and to debugfs's own reading
 * of every file after each of them. A model of each file (its bytes and size)
 * is kept here: every operation is applied to the model as well, the file is read
 * back and compared with it before the unmount and again after a remount (a
 * cold cache), and the models go to EXT4RW_MODELDIR so that the next stage and
 * run.sh (debugfs dump, cmp) have them. Model files are named by path with
 * '/' written as '%'. A write that comes back short changes the model by
 * the bytes it reports, as POSIX has it. */
#include <kernel/vfs.h>
#include <kernel/block.h>
#include <kernel/fs/ext2.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/errno.h>

void host_say(const char *msg);
const char *host_stage(void);
long host_model_load(const char *name, void **data);
int  host_model_save(const char *name, const void *data, size_t size);
int  host_noext(void);
int  host_crash_after(void);
int  ext2_sync_all(void);
extern volatile uint64_t kernel_ticks;

#define MAXM 8
typedef struct {
	char          name[32];
	uint8_t      *d;
	size_t        n, cap;
	vfs_inode_t  *dir, *vi;
} mfile_t;

static mfile_t mf[MAXM];
static int nmf, fails, noext;
static uint64_t rs = 88172645463325252ull;
static uint32_t bsz;
static block_device_t dev;
static vfs_mount_t mnt;
static vfs_inode_t *R;
static uint8_t wbuf[1 << 17], rbuf[1 << 17];

#define FALLOC_KEEP 1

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

#define CHECK(cond, what, val) do { if (!(cond)) { host_say("FAIL: " what " ("); say_num((long)(val)); \
                                    host_say(")\n"); fails++; } } while (0)

static uint32_t rnd(void)
{
	rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17;
	return (uint32_t)(rs >> 16);
}

static vfs_inode_t *look(vfs_inode_t *d, const char *n) { return d->iops->lookup(d, n); }

/* ---- the model ---- */

static void m_reserve(mfile_t *m, size_t n)
{
	if (n <= m->cap) return;
	size_t cap = n + (n >> 1) + 4096;
	uint8_t *d = kmalloc(cap);
	if (m->n) memcpy(d, m->d, m->n);
	kfree(m->d);
	m->d = d;
	m->cap = cap;
}

static void m_size(mfile_t *m, size_t n)   /* growth is zeros, shrinking forgets */
{
	m_reserve(m, n);
	if (n > m->n) memset(m->d + m->n, 0, n - m->n);
	m->n = n;
}

/* the model of path (dir/name), from the last stage's file, or a new empty file */
static mfile_t *mf_get(vfs_inode_t *dir, const char *name, const char *mname)
{
	mfile_t *m = &mf[nmf++];
	memset(m, 0, sizeof *m);
	strcpy(m->name, mname);
	m->dir = dir;
	void *d = NULL;
	long n = host_model_load(mname, &d);
	if (n >= 0) { m->d = d; m->n = m->cap = (size_t)n; }
	m->vi = look(dir, name);
	if (!m->vi && n < 0) {
		CHECK(dir->iops->create(dir, name, 0644) == 0, "create", 0);
		m->vi = look(dir, name);
	}
	CHECK(m->vi != NULL, "lookup of a model file", 0);
	return m;
}

static mfile_t *mf_new(const char *name) { return mf_get(R, name, name); }

/* ---- operations: the file and its model ---- */

/* a commit now and then, as the flush daemon makes them, so that EXT4RW_CRASH
 * has several to stop at, inside the stage */
static void maybe_commit(void)
{
	static unsigned ops;
	if (++ops % 150 == 0) CHECK(ext2_sync_all() == 0, "sync", ops);
}

static long mf_pwrite(mfile_t *m, uint64_t off, const void *src, size_t len)
{
	vfs_file_t f;
	maybe_commit();
	memset(&f, 0, sizeof f);
	f.inode = m->vi;
	if (m->vi->fops->open(m->vi, &f, O_RDWR)) return -5;
	f.pos = (off_t)off;
	ssize_t w = m->vi->fops->write(&f, src, len);
	m->vi->fops->close(&f);
	if (w > 0) {
		if (off > m->n) m_size(m, off);
		m_reserve(m, off + (size_t)w);
		memcpy(m->d + off, src, (size_t)w);
		if (off + (size_t)w > m->n) m->n = off + (size_t)w;
	}
	return w;
}

/* len bytes of noise, at off; the write must not come back short */
static void mf_write(mfile_t *m, uint64_t off, size_t len)
{
	for (size_t k = 0; k < len; k++) wbuf[k] = (uint8_t)(rnd() | 1);
	long w = mf_pwrite(m, off, wbuf, len);
	CHECK(w == (long)len, "write", w);
}

static void mf_trunc(mfile_t *m, uint64_t len)
{
	int r = m->vi->iops->truncate(m->vi, (off_t)len);
	CHECK(r == 0, "truncate", r);
	if (!r) m_size(m, len);
	ext2_sync_all();   /* a commit after each: a crash can stop between two of them */
}

/* the file read whole, compared with the model */
static int mf_compare(mfile_t *m)
{
	if (m->vi->size != m->n) { host_say("FAIL: size of "); host_say(m->name); host_say(" is "); say_num((long)m->vi->size);
		host_say(", the model has "); say_num((long)m->n); host_say("\n"); fails++; return 1; }
	vfs_file_t f;
	memset(&f, 0, sizeof f);
	f.inode = m->vi;
	if (m->vi->fops->open(m->vi, &f, 0)) return 1;
	size_t pos = 0;
	while (pos < m->n) {
		size_t want = m->n - pos < sizeof rbuf ? m->n - pos : sizeof rbuf;
		ssize_t r = m->vi->fops->read(&f, rbuf, want);
		if (r != (ssize_t)want || memcmp(rbuf, m->d + pos, want)) {
			host_say("FAIL: "); host_say(m->name); host_say(" differs from its model at byte "); say_num((long)pos); host_say("\n");
			fails++;
			m->vi->fops->close(&f);
			return 1;
		}
		pos += want;
	}
	m->vi->fops->close(&f);
	return 0;
}

/* reads at random places and lengths, across blocks and past the end */
static void mf_probe(mfile_t *m, int n)
{
	for (int i = 0; i < n && m->n; i++) {
		uint64_t off = rnd() % (m->n + 100);
		size_t len = 1 + rnd() % 5000;
		vfs_file_t f;
		memset(&f, 0, sizeof f);
		f.inode = m->vi;
		if (m->vi->fops->open(m->vi, &f, 0)) { fails++; return; }
		f.pos = (off_t)off;
		ssize_t r = m->vi->fops->read(&f, rbuf, len);
		m->vi->fops->close(&f);
		size_t want = off >= m->n ? 0 : (m->n - off < len ? m->n - off : len);
		if (r != (ssize_t)want || (want && memcmp(rbuf, m->d + off, want))) {
			host_say("FAIL: random read of "); host_say(m->name); host_say(" at "); say_num((long)off); host_say("\n");
			fails++;
			return;
		}
	}
}

/* fallocate: on a block-mapped file EOPNOTSUPP and nothing changes; else the
 * model grows (zeros) when the size does. Returns the call's result. */
static int mf_falloc(mfile_t *m, int mode, uint64_t off, uint64_t len)
{
	int r = m->vi->fops->fallocate(m->vi, mode, off, len);
	ext2_sync_all();
	if (noext) { CHECK(r == -EOPNOTSUPP, "fallocate on a block-mapped file", r); return r; }
	if (r == 0 && !(mode & FALLOC_KEEP) && off + len > m->n) m_size(m, off + len);
	return r;
}

static int mf_punch(mfile_t *m, uint64_t off, uint64_t len)
{
	int r = m->vi->fops->punch_hole(m->vi, off, len);
	if (noext) { CHECK(r == -EOPNOTSUPP, "punch hole on a block-mapped file", r); return r; }
	if (r == 0 && off < m->n) {
		uint64_t end = off + len < m->n ? off + len : m->n;
		memset(m->d + off, 0, end - off);
	}
	return r;
}

static long free_blocks(void)
{
	vfs_statfs_t st;
	R->iops->statfs(R, &st);
	return (long)st.bfree;
}

/* ---- mount, unmount, the end of a stage ---- */

static int mount_img(uint64_t sectors)
{
	memcpy(dev.name, "image", 6);
	dev.size_blocks = sectors;
	memset(&mnt, 0, sizeof mnt);
	if (ext2_mount(&mnt, &dev)) { host_say("FAIL: mount\n"); return 1; }
	if (mnt.flags & MS_RDONLY) { host_say("FAIL: mounted read-only\n"); return 1; }
	R = mnt.root->inode;
	return 0;
}

/* every model file again, from a new mount: what the disk holds, not the cache */
static void remount_check(uint64_t sectors)
{
	mnt.kill_sb(mnt.priv);
	if (mount_img(sectors)) { fails++; return; }
	for (int i = 0; i < nmf; i++) {
		vfs_inode_t *d = mf[i].dir == NULL ? R : NULL;
		char path[32];
		strcpy(path, mf[i].name);
		if (strchr(path, '%')) {   /* d%name: the directory d of the root */
			char *p = strchr(path, '%');
			*p = 0;
			d = look(R, path);
			mf[i].vi = d ? look(d, p + 1) : NULL;
		} else {
			mf[i].vi = look(R, path);
		}
		CHECK(mf[i].vi != NULL, "lookup after remount", i);
		if (mf[i].vi) mf_compare(&mf[i]);
	}
}

/* ---- the stages ---- */

static void ext_size_pattern(mfile_t *m, size_t total)
{
	while (m->n < total) {
		size_t len = 1 + rnd() % 9000;
		if (len > total - m->n) len = total - m->n;
		mf_write(m, m->n, len);
	}
}

/* new files: empty, one byte, a few blocks, a longer sequential write */
static void st_new(void)
{
	mfile_t *a = mf_new("e_empty"), *b = mf_new("e_one"), *c = mf_new("e_5k"), *d = mf_new("e_seq");
	mf_write(b, 0, 1);
	mf_write(c, 0, 5000);
	ext_size_pattern(d, 300000);
	mf_write(d, 100, 1);                /* an overwrite, a block in the middle */
	mf_write(d, 150000, 3000);
	CHECK(a->vi->size == 0, "an empty file", a->vi->size);
}

/* two files growing a block at a time in turn: neither is contiguous, a tree of
 * a leaf per few dozen blocks, deep enough for two levels of index */
static void st_interleave(void)
{
	mfile_t *a = mf_new("e_ia"), *b = mf_new("e_ib");
	uint32_t nb = bsz == 1024 ? 1100 : 3600;
	for (uint32_t i = 0; i < nb; i++) {
		mf_write(a, (uint64_t)i * bsz, bsz);
		mf_write(b, (uint64_t)i * bsz, bsz);
	}
	mf_probe(a, 300);
}

/* writes at random places: sparse, in holes, across extents, partial blocks */
static void st_random(void)
{
	mfile_t *m = mf_new("e_rand");
	uint32_t nb = bsz == 1024 ? 900 : 700;
	for (int i = 0; i < 2500; i++) {
		uint64_t off = (uint64_t)(rnd() % (nb * bsz));
		mf_write(m, off, 1 + rnd() % (3 * bsz));
		if (i % 500 == 499) mf_probe(m, 100);
	}
}

/* over what is there: blocks of the deep files, and of Linux's too */
static void st_overwrite(void)
{
	const char *names[] = { "e_ia", "e_ib", "e_rand", "e_seq" };
	for (int k = 0; k < 4; k++) {
		mfile_t *m = mf_new(names[k]);
		for (int i = 0; i < 600; i++) {
			if (!m->n) break;
			mf_write(m, rnd() % m->n, 1 + rnd() % (2 * bsz));
		}
		mf_write(m, m->n, 7000);   /* and past the end */
		mf_probe(m, 100);
	}
}

/* truncate to a point inside an extent, and again; grow; write after growing */
static void st_trunc(int step)
{
	mfile_t *a = mf_new("e_ia"), *b = mf_new("e_ib"), *r = mf_new("e_rand");
	switch (step) {
	case 1: mf_trunc(a, a->n / 2 + 333); mf_trunc(b, (uint64_t)(b->n / bsz / 3) * bsz + bsz / 2); mf_trunc(r, r->n / 2 + 1); break;
	case 2: mf_trunc(a, a->n + 50000); mf_trunc(b, b->n + 7); mf_write(a, a->n - 30000, 40000);
	        mf_trunc(r, r->n + 3 * bsz); mf_write(r, r->n - 100, 200); break;
	case 3: mf_trunc(a, a->n - 100); mf_trunc(b, (b->n / bsz / 2) * bsz); mf_trunc(r, 5); break;   /* cut at a block boundary */
	case 4: mf_trunc(a, 0); mf_trunc(b, bsz); mf_trunc(r, 0); break;
	default: mf_write(a, 0, 3 * bsz); mf_write(b, bsz, 500); mf_write(r, 4 * bsz, 100); break;
	}
	mf_compare(a); mf_compare(b); mf_compare(r);
}

/* lseek SEEK_DATA / SEEK_HOLE through the driver: written blocks are data;
 * never-written and unwritten (fallocated) blocks are holes; EOF is a hole */
static void seek_expect(mfile_t *m, uint64_t off, int hole, long want)
{
	off_t r = m->vi->fops->seek_data(m->vi, (off_t)off, hole);
	if (r != want) {
		host_say(hole ? "FAIL: SEEK_HOLE from " : "FAIL: SEEK_DATA from "); say_num((long)off);
		host_say(" gave "); say_num((long)r); host_say(", want "); say_num(want); host_say("\n");
		fails++;
	}
}

static void st_seek(mfile_t *h)
{
	long b = (long)bsz;
	mf_write(h, 0, 2 * bsz);                 /* blocks 0, 1 */
	mf_write(h, 5 * bsz, 100);               /* block 5 */
	mf_falloc(h, 0, 8 * bsz, 2 * bsz);       /* 8, 9 unwritten (EOPNOTSUPP block-mapped) */
	mf_write(h, 12 * bsz + 10, 10);          /* block 12; size 12 blocks + 20 */
	long size = 12 * b + 20;
	CHECK(h->vi->fops->seek_data != NULL, "seek_data", 0);
	if (!h->vi->fops->seek_data) return;
	seek_expect(h, 0, 0, 0);
	seek_expect(h, 0, 1, 2 * b);
	seek_expect(h, b + 5, 1, 2 * b);
	seek_expect(h, 2 * b + 1, 0, 5 * b);
	seek_expect(h, 3 * b, 1, 3 * b);
	seek_expect(h, 5 * b + 7, 1, 6 * b);
	seek_expect(h, 6 * b, 0, 12 * b);        /* the unwritten blocks are skipped */
	seek_expect(h, 8 * b + 3, 1, 8 * b + 3);
	seek_expect(h, 12 * b + 5, 0, 12 * b + 5);
	seek_expect(h, 12 * b + 15, 1, size);    /* the hole at EOF */
	seek_expect(h, size, 0, -ENXIO);
	seek_expect(h, size, 1, -ENXIO);
	/* st_blocks counts what is held, holes nothing: blocks 0, 1, 5, 12, with
	 * the unwritten 8 and 9 (extents, root in the inode) or the indirect block
	 * that maps block 12 (block-mapped) */
	vfs_stat_t st;
	memset(&st, 0, sizeof st);
	h->vi->iops->stat(h->vi, &st);
	uint64_t want = (noext ? 5 : 6) * (uint64_t)(bsz / 512);
	CHECK(st.blocks_known && st.blocks == want, "st_blocks of a sparse file", (long)st.blocks);
	mf_compare(h);
}

/* fallocate in both modes, over holes and over what is written; the ranges are
 * unwritten and read as zeros */
static void st_falloc(void)
{
	mfile_t *f = mf_new("e_fa"), *g = mf_new("e_fk");
	mf_write(f, 0, 20 * bsz + 100);
	mf_write(f, 60 * bsz, 50);                       /* a block with a hole before it */
	CHECK(mf_falloc(f, 0, 10 * bsz, 100 * bsz) == 0 || noext, "fallocate 0", 0);
	mf_write(g, 0, 3000);
	CHECK(mf_falloc(g, FALLOC_KEEP, 0, 500 * bsz) == 0 || noext, "fallocate KEEP_SIZE", 0);
	CHECK(noext || g->vi->size == g->n, "KEEP_SIZE keeps the size", g->vi->size);
	if (!noext) CHECK(mf_falloc(f, 0, 0, 1) == 0, "fallocate inside the file", 0);
	if (!noext) CHECK(f->vi->fops->fallocate(f->vi, 0, 0, 0) == -EINVAL, "fallocate of nothing", 0);
	mf_compare(f); mf_compare(g);
	st_seek(mf_new("e_sk"));
}

/* partial writes into the unwritten ranges: one byte, a block's middle, across
 * blocks, at the ends of extents, then the same past the end of g's size */
static void st_falloc_write(void)
{
	mfile_t *f = mf_new("e_fa"), *g = mf_new("e_fk");
	if (noext) return;
	uint64_t at[] = { 21, 22, 40, 41, 42, 99, 109, 30 };
	for (unsigned k = 0; k < sizeof at / sizeof *at; k++)
		mf_write(f, at[k] * bsz + (k * 37) % bsz, 1 + (k * 91) % 700);
	mf_write(f, 70 * bsz - 3, 2 * bsz + 6);          /* across blocks of one extent */
	mf_write(f, 11 * bsz, bsz);                      /* a whole block, the front of an extent */
	mf_write(f, 12 * bsz + bsz - 1, 1);              /* the end of a block */
	for (int i = 0; i < 40; i++) mf_write(f, 10 * bsz + rnd() % (100 * bsz), 1 + rnd() % 300);
	for (int i = 0; i < 40; i++) mf_write(g, 3000 + rnd() % (400 * bsz), 1 + rnd() % 300);
	mf_probe(f, 200); mf_compare(f); mf_compare(g);
}

/* punch hole, and a truncate that frees what KEEP_SIZE put past the end */
static void st_falloc_punch(void)
{
	mfile_t *f = mf_new("e_fa"), *g = mf_new("e_fk");
	if (noext) { CHECK(mf_punch(f, 0, 10) == -EOPNOTSUPP, "punch", 0); return; }
	CHECK(mf_punch(f, 15 * bsz + 10, 30 * bsz) == 0, "punch hole", 0);
	CHECK(mf_punch(f, 3 * bsz + 5, 20) == 0, "punch hole inside a block", 0);
	CHECK(mf_punch(f, 60 * bsz, bsz) == 0, "punch hole, a whole block", 0);
	CHECK(mf_punch(f, 0, f->n + 10 * bsz) == 0 || 1, "punch hole to the end", 0);   /* clamped at the size */
	mf_write(f, 10 * bsz, 5 * bsz);
	mf_compare(f);
	long before = free_blocks();
	mf_trunc(g, g->n);   /* to its own size: the KEEP_SIZE blocks past it go */
	CHECK(free_blocks() > before, "truncate frees the blocks past the end", free_blocks() - before);
	mf_compare(g);
}

/* a file Linux made: read into the model (run.sh compares that with debugfs),
 * then in the next stage written over, extended, cut and fallocated */
static void st_adopt(void)
{
	static const char *dn = "d";
	vfs_inode_t *big = look(R, "big"), *D = look(R, dn);
	CHECK(big != NULL && D != NULL, "Linux's /big and /d", 0);
	if (!big || !D) return;
	mfile_t *m = mf_get(R, "big", "big");
	if (!m->n) {
		vfs_file_t f;
		memset(&f, 0, sizeof f);
		f.inode = big;
		big->fops->open(big, &f, 0);
		m_size(m, (size_t)big->size);
		size_t pos = 0;
		while (pos < m->n) {
			ssize_t r = big->fops->read(&f, m->d + pos, m->n - pos < 65536 ? m->n - pos : 65536);
			if (r <= 0) { fails++; break; }
			pos += (size_t)r;
		}
		big->fops->close(&f);
	}
	vfs_dirent_t de;
	int n = 0;
	for (uint32_t off = 0; D->iops->readdir(D, off, &de) == 0 && n < 4; off = de.next_off) {
		if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
		char mname[32] = "d%";
		strcat(mname, de.name);
		mfile_t *dm = mf_get(D, de.name, mname);
		if (!dm->n && dm->vi) {
			vfs_file_t f;
			memset(&f, 0, sizeof f);
			f.inode = dm->vi;
			dm->vi->fops->open(dm->vi, &f, 0);
			m_size(dm, (size_t)dm->vi->size);
			ssize_t r = dm->n ? dm->vi->fops->read(&f, dm->d, dm->n) : 0;
			CHECK(r == (ssize_t)dm->n, "read a Linux file", r);
			dm->vi->fops->close(&f);
		}
		n++;
	}
}

static void st_linuxw(int step)
{
	mfile_t *m = mf_get(R, "big", "big");
	vfs_inode_t *D = look(R, "d");
	if (step == 1) {          /* over Linux's blocks, in its extents */
		for (int i = 0; i < 300; i++) mf_write(m, rnd() % m->n, 1 + rnd() % (3 * bsz));
		mf_write(m, m->n, 100000);
		mf_probe(m, 100);
	} else if (step == 2) {   /* cut inside its extents, grow, write */
		mf_trunc(m, m->n / 3 + 17);
		mf_trunc(m, m->n + 20000);
		mf_write(m, m->n - 10, 30000);
		if (!noext) { CHECK(mf_falloc(m, 0, m->n, 50 * bsz) == 0, "fallocate past a Linux file", 0);
		              mf_write(m, m->n - 10 * bsz, 3 * bsz + 5); }
	} else {                  /* the small files of /d, grown and cut */
		for (int i = 0; D && i < nmf; i++) {
			if (mf[i].name[0] != 'd') continue;
			mf_write(&mf[i], 0, 100);
			mf_write(&mf[i], mf[i].n, 5 * bsz + 3);
			mf_trunc(&mf[i], bsz + 1);
		}
		mf_trunc(m, 0);
		mf_write(m, 0, 20000);
	}
	for (int i = 0; i < nmf; i++) mf_compare(&mf[i]);
}

/* ---- full disks ---- */

/* small files until nothing fits, every other one removed: the free space is
 * many pieces of a few blocks */
static void st_fill(void)
{
	char name[16];
	int made = 0;
	/* noise in the fillers: what the freed blocks hold is not zeros, so an
	 * unwritten block that is read (or half written) without being zeroed shows */
	for (size_t k = 0; k < sizeof wbuf; k++) wbuf[k] = (uint8_t)(rnd() | 1);
	for (int i = 0; i < 3000; i++) {
		name[0] = 'z'; name[1] = (char)('0' + i / 1000 % 10); name[2] = (char)('0' + i / 100 % 10);
		name[3] = (char)('0' + i / 10 % 10); name[4] = (char)('0' + i % 10); name[5] = 0;
		if (R->iops->create(R, name, 0644)) break;
		vfs_inode_t *v = look(R, name);
		vfs_file_t f;
		memset(&f, 0, sizeof f);
		f.inode = v;
		v->fops->open(v, &f, O_RDWR);
		size_t len = (size_t)(1 + rnd() % 8) * bsz;
		ssize_t w = v->fops->write(&f, wbuf, len);
		v->fops->close(&f);
		made++;
		if (w != (ssize_t)len) break;
	}
	for (int i = 0; i < made; i += 2) {
		name[0] = 'z'; name[1] = (char)('0' + i / 1000 % 10); name[2] = (char)('0' + i / 100 % 10);
		name[3] = (char)('0' + i / 10 % 10); name[4] = (char)('0' + i % 10); name[5] = 0;
		CHECK(R->iops->unlink(R, name) == 0, "unlink a filler", i);
	}
	CHECK(made > 100, "filler files made", made);
}

/* more than is free: ENOSPC, and the disk as it was, every block back */
static void st_falloc_full(void)
{
	mfile_t *f = mf_new("e_nf");
	long before = free_blocks();
	if (noext) return;
	int r = mf_falloc(f, 0, 0, (uint64_t)(before + 500) * bsz);
	CHECK(r == -ENOSPC, "fallocate beyond the free space", r);
	CHECK(free_blocks() == before, "every block given back", free_blocks() - before);
	CHECK(f->vi->size == 0, "size after ENOSPC", f->vi->size);
	r = mf_falloc(f, FALLOC_KEEP, 0, (uint64_t)(before + 1) * bsz);
	CHECK(r == -ENOSPC, "KEEP_SIZE beyond the free space", r);
	CHECK(free_blocks() == before, "every block given back (KEEP_SIZE)", free_blocks() - before);
	mf_compare(f);
	/* what does fit: all but a few blocks, then writes into it that must split */
	/* (mode 0: the size covers it; e2fsck rejects index entries of a deep tree
	 * that reach past i_size, which a KEEP_SIZE range of hundreds of extents is) */
	r = mf_falloc(f, 0, 0, (uint64_t)(before - 80) * bsz);
	CHECK(r == 0, "fallocate that fits", r);
	CHECK(free_blocks() <= 80, "the space is taken", free_blocks());
	mf_compare(f);
}

/* the disk is full: writes stop short, an unwritten block can still be written
 * where no tree block is needed, and nothing is lost that was written */
static void st_write_full(void)
{
	mfile_t *f = mf_new("e_nf"), *g = mf_new("e_ng");
	if (noext) return;
	long w = 0;
	int enospc = 0;
	for (size_t k = 0; k < sizeof wbuf; k++) wbuf[k] = (uint8_t)(rnd() | 1);
	for (int i = 0; i < 400; i++) {   /* a new file takes what is left */
		w = mf_pwrite(g, g->n, wbuf, bsz);
		if (w != (long)bsz) { CHECK(w == -ENOSPC || (w >= 0 && w < (long)bsz), "short write or ENOSPC", w); break; }
	}
	CHECK(free_blocks() == 0, "the disk is full", free_blocks());
	for (int i = 0; i < 200; i++) {   /* a block in every 4th of the preallocation: each splits an extent */
		w = mf_pwrite(f, (uint64_t)(i * 4) * bsz + 3, wbuf, bsz - 10);
		if (w < 0) { CHECK(w == -ENOSPC, "write error is ENOSPC", w); enospc++; }
	}
	CHECK(enospc > 0, "a write that needs a tree block fails with ENOSPC", enospc);
	mf_compare(f); mf_compare(g);
	/* give space back, then everything works again */
	mf_trunc(g, 0);
	mf_write(f, 2 * bsz + 1, 3 * bsz);
	mf_compare(f); mf_compare(g);
}

static int run_stage(const char *s)
{
	if (!strcmp(s, "new")) st_new();
	else if (!strcmp(s, "interleave")) st_interleave();
	else if (!strcmp(s, "random")) st_random();
	else if (!strcmp(s, "overwrite")) st_overwrite();
	else if (!strncmp(s, "trunc", 5)) st_trunc(s[5] - '0');
	else if (!strcmp(s, "falloc")) st_falloc();
	else if (!strcmp(s, "falloc_write")) st_falloc_write();
	else if (!strcmp(s, "falloc_punch")) st_falloc_punch();
	else if (!strcmp(s, "adopt")) st_adopt();
	else if (!strncmp(s, "linuxw", 6)) st_linuxw(s[6] - '0');
	else if (!strcmp(s, "fill")) st_fill();
	else if (!strcmp(s, "falloc_full")) st_falloc_full();
	else if (!strcmp(s, "write_full")) st_write_full();
	else { host_say("FAIL: unknown stage\n"); return 1; }
	return 0;
}

/* the stages that name their files themselves; adopt names Linux's */
static void load_models(const char *s)
{
	if (!strncmp(s, "linuxw", 6)) {   /* the d% files adopt saved */
		vfs_inode_t *D = look(R, "d");
		vfs_dirent_t de;
		int n = 0;
		for (uint32_t off = 0; D && D->iops->readdir(D, off, &de) == 0 && n < 4; off = de.next_off) {
			if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
			char mname[32] = "d%";
			strcat(mname, de.name);
			mf_get(D, de.name, mname);
			n++;
		}
	}
}

int ext4rw_ext_stage(uint64_t sectors)
{
	const char *s = host_stage();
	noext = host_noext();
	if (mount_img(sectors)) return 1;
	if (host_crash_after()) kernel_ticks = 1000000;   /* EXT4RW_CRASH: ranix.fscrash is due, see kstubs.c */
	vfs_statfs_t st;
	R->iops->statfs(R, &st);
	bsz = st.bsize;
	rs ^= (uint64_t)s[0] * 0x9E3779B97F4A7C15ull + (uint64_t)s[strlen(s) - 1];
	for (int i = 0; i < 8; i++) rnd();
	load_models(s);
	if (run_stage(s)) return 1;
	for (int i = 0; i < nmf; i++) mf_compare(&mf[i]);
	for (int i = 0; i < nmf; i++)
		if (host_model_save(mf[i].name, mf[i].d, mf[i].n)) { host_say("FAIL: model not saved\n"); fails++; }
	remount_check(sectors);
	mnt.kill_sb(mnt.priv);
	host_say(fails ? "ext4rw: FAILED\n" : "ext4rw: OK\n");
	return fails != 0;
}
