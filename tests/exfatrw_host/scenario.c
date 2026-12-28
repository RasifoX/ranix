/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What the harness does to an image through kernel/fs/exfat.c, by the VFS's own
 * entry points: mount, a few hundred files with long and short names, writes up
 * to 200 KB, truncates both ways, renames, directories made and removed, times
 * and modes, a file unlinked while open, a contiguous file made to grow around
 * another; everything read back, unmounted, mounted again and read back again.
 * run.sh then holds the image to fsck.exfat -n. Mode 1 fills the disk instead. */
#include <kernel/vfs.h>
#include <kernel/mm/heap.h>
#include <kernel/block.h>
#include <kernel/lib/string.h>
#include <kernel/errno.h>

void host_say(const char *msg);
int  exfat_mount(vfs_mount_t *mnt, void *data);

#define NF 300
#define BIG 200000

static int fails;
static uint8_t buf[1100000], rbuf[1100000];   /* room for a few 128 KiB clusters in phase_convert */
static char fname[NF][112];
static int  fseed[NF], alive[NF], fdir[NF];
static long fsz[NF], fvalid[NF];   /* size, and how many of its leading bytes are the pattern (the rest read 0) */
static block_device_t dev;
static vfs_mount_t mnt;
static vfs_inode_t *R, *W, *D2;
static int64_t t_mtime, t_atime;
static uint32_t t_mtime_ns;
static int t_file = -1;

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

#define EXPECT(cond, what, val) do { if (!(cond)) { host_say("FAIL: " what " ("); say_num((long)(val)); \
                                     host_say(")\n"); fails++; } } while (0)

/* o = a, i in three digits, b */
static void cat(char *o, const char *a, int i, const char *b)
{
	size_t n = strlen(a);
	memcpy(o, a, n);
	o[n] = (char)('0' + i / 100 % 10); o[n + 1] = (char)('0' + i / 10 % 10); o[n + 2] = (char)('0' + i % 10);
	memcpy(o + n + 3, b, strlen(b) + 1);
}

static void name_of(int i, char *o)
{
	switch (i % 6) {
	case 0: cat(o, "F", i, ".TXT"); break;                       /* short, upper */
	case 1: cat(o, "a long file name number ", i, ".txt"); break;
	case 2: cat(o, "MixedCase_", i, ".Dat"); break;
	case 3: cat(o, "verylongprefix", i, ".txt"); break;           /* many alike: the FAT world's ~N aliases */
	case 4: cat(o, "low", i, ""); break;                          /* short, lower */
	default: cat(o, "Doc ", i, ".tar.gz"); break;                 /* space, two dots */
	}
}

static long size_of(int i)
{
	if (i % 50 == 7) return BIG;
	if (i % 7 == 0) return i * 97 % 20000 + 1;
	if (i % 5 == 0) return 0;
	return i * 13 % 3000 + 1;
}

static vfs_inode_t *look(vfs_inode_t *dir, const char *name) { return dir->iops->lookup(dir, name); }

/* let go of a copy the way the VFS does */
static void put(vfs_inode_t *vi)
{
	if (!vi) return;
	vi->iops->release(vi);
	kfree(vi);
}

static void fill(int seed, size_t len)
{
	for (size_t k = 0; k < len; k++) buf[k] = (uint8_t)(seed * 31 + k * 7 + (k >> 9));
}

/* len bytes at pos, in pieces of chunk */
static ssize_t put_data(vfs_inode_t *vi, int flags, off_t pos, const uint8_t *d, size_t len, size_t chunk)
{
	vfs_file_t f;
	memset(&f, 0, sizeof f);
	f.inode = vi;
	f.pos = pos;
	if (vi->fops->open(vi, &f, flags)) return -5;
	size_t done = 0;
	ssize_t w = 0;
	while (done < len) {
		size_t n = len - done < chunk ? len - done : chunk;
		w = vi->fops->write(&f, d + done, n);
		if (w <= 0) break;
		done += (size_t)w;
	}
	vi->fops->close(&f);
	return done ? (ssize_t)done : w;
}

static int new_file(vfs_inode_t *dir, const char *name, int seed, size_t len)
{
	int r = dir->iops->create(dir, name, 0644);
	if (r) return r;
	vfs_inode_t *vi = look(dir, name);
	if (!vi) return -2;
	fill(seed, len);
	ssize_t w = len ? put_data(vi, O_RDWR, 0, buf, len, 1 + (size_t)(seed * 37 % 5000)) : 0;
	put(vi);
	return w == (ssize_t)len ? 0 : w < 0 ? (int)w : -5;
}

static ssize_t get_data(vfs_inode_t *vi, off_t pos, uint8_t *d, size_t len)
{
	vfs_file_t f;
	memset(&f, 0, sizeof f);
	f.inode = vi;
	f.pos = pos;
	if (vi->fops->open(vi, &f, 0)) return -5;
	size_t done = 0;
	for (;;) {
		ssize_t r = vi->fops->read(&f, d + done, len - done < 1777 ? len - done : 1777);
		if (r <= 0) break;
		done += (size_t)r;
	}
	vi->fops->close(&f);
	return (ssize_t)done;
}

static int check_file(vfs_inode_t *dir, const char *name, int seed, long len, long valid)
{
	vfs_inode_t *vi = look(dir, name);
	if (!vi) return -2;
	int r = 0;
	if (vi->size != (uint64_t)len) r = -22;
	else if (get_data(vi, 0, rbuf, (size_t)len) != len) r = -5;
	else {
		fill(seed, (size_t)len);
		if (valid < len) memset(buf + valid, 0, (size_t)(len - valid));
		if (memcmp(buf, rbuf, (size_t)len)) r = -5;
	}
	put(vi);
	return r;
}

static vfs_dirent_t names[1500];
static int nnames;

static void list_dir(vfs_inode_t *dir)
{
	vfs_dirent_t de;
	nnames = 0;
	for (uint32_t off = 0; dir->iops->readdir(dir, off, &de) == 0 && nnames < 1500; off = de.next_off) {
		if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
		names[nnames++] = de;
	}
}

static int listed(const char *name)
{
	for (int i = 0; i < nnames; i++) if (!strcmp(names[i].name, name)) return 1;
	return 0;
}

/* every live file reads back, and the directory lists exactly them (and extra more) */
static void verify_all(const char *when, int extra)
{
	int live[2] = { 0, 0 };
	for (int i = 0; i < NF; i++) {
		if (!alive[i]) continue;
		vfs_inode_t *d = fdir[i] ? D2 : W;
		live[fdir[i]]++;
		int r = check_file(d, fname[i], fseed[i], fsz[i], fvalid[i]);
		if (r) { host_say("FAIL: read back "); host_say(when); host_say(": "); host_say(fname[i]); host_say(" ("); say_num(r); host_say(")\n"); fails++; }
	}
	for (int d = 0; d < 2; d++) {
		list_dir(d ? D2 : W);
		int ex = d ? 0 : extra;
		EXPECT(nnames == live[d] + ex, "directory lists exactly the live names", nnames - live[d] - ex);
		for (int i = 0; i < NF; i++)
			if (alive[i] && fdir[i] == d && !listed(fname[i])) { host_say("FAIL: not listed: "); host_say(fname[i]); host_say("\n"); fails++; }
	}
}

static void rm_all(vfs_inode_t *dir);

static void rm_all(vfs_inode_t *dir)
{
	vfs_dirent_t de;
	char nm[256];
	for (uint32_t off = 0; dir->iops->readdir(dir, off, &de) == 0; off = de.next_off) {
		if (!strcmp(de.name, ".") || !strcmp(de.name, "..")) continue;
		memcpy(nm, de.name, strlen(de.name) + 1);
		if (S_ISDIR(de.mode)) {                 /* rm -r: the directory first, while the listing goes on */
			vfs_inode_t *sub = look(dir, nm);
			rm_all(sub);
			put(sub);
		}
		int r = dir->iops->unlink(dir, nm);
		if (r) host_say(nm);
		EXPECT(r == 0, "unlink while listing", r);
	}
}

/* rm -r of one name */
static void rm_tree(vfs_inode_t *dir, const char *name)
{
	vfs_inode_t *sub = look(dir, name);
	if (!sub) return;
	if (S_ISDIR(sub->mode)) rm_all(sub);
	put(sub);
	EXPECT(dir->iops->unlink(dir, name) == 0, "rm_tree", 0);
}

static uint64_t bfree(void)
{
	vfs_statfs_t st;
	memset(&st, 0, sizeof st);
	R->iops->statfs(R, &st);
	return st.bfree;
}

static uint32_t cbytes(void)
{
	uint8_t bs[512];
	block_read(&dev, 0, bs, 1);
	return 1u << (bs[108] + bs[109]);
}

static void phase_create(void)
{
	for (int i = 0; i < NF; i++) {
		name_of(i, fname[i]);
		fseed[i] = i + 1; fsz[i] = size_of(i); fvalid[i] = fsz[i]; alive[i] = 1;
		int r = new_file(W, fname[i], fseed[i], (size_t)fsz[i]);
		if (r) { host_say("FAIL: create "); host_say(fname[i]); host_say(" ("); say_num(r); host_say(")\n"); fails++; alive[i] = 0; }
	}
	EXPECT(W->iops->create(W, fname[1], 0644) == -EEXIST, "create over an existing name is EEXIST", 0);
	vfs_inode_t *a = look(W, "F000.TXT"), *b = look(W, "f000.txt");
	EXPECT(a && b && a->ino == b->ino, "lookup ignores case", 0);
	put(a); put(b);
	EXPECT(W->iops->create(W, "f000.Txt", 0644) == -EEXIST, "create under another case is EEXIST", 0);
	a = look(W, "MIXEDCASE_002.DAT");
	EXPECT(a != NULL, "mixed case name found in upper case", 0);
	put(a);
	EXPECT(new_file(W, "caf\xc3\xa9.txt", 2, 20) == 0, "UTF-8 name", 0);
	a = look(W, "caf\xc3\xa9.txt"); b = look(W, "CAF\xc3\x89.TXT");
	EXPECT(a && b && a->ino == b->ino, "lookup folds case through the up-case table", 0);
	put(a); put(b);
	EXPECT(W->iops->unlink(W, "CAF\xc3\x89.TXT") == 0, "remove it by the other case", 0);
}

/* shrink, empty and grow files; the grown part must read as zeros */
static void phase_truncate(void)
{
	for (int i = 0; i < NF; i++) {
		if (!alive[i]) continue;
		long nl = -1;
		if (i % 11 == 1 && fsz[i] > 1) nl = fsz[i] / 2 + 1;
		else if (i % 13 == 2) nl = 0;
		else if (i % 17 == 3) nl = fsz[i] + 5000 + i;
		else if (i % 19 == 4 && fsz[i] > 0) nl = fsz[i] - 1;
		if (nl < 0) continue;
		vfs_inode_t *vi = look(W, fname[i]);
		int r = vi->iops->truncate(vi, (off_t)nl);
		EXPECT(r == 0, "truncate", r);
		EXPECT(vi->size == (uint64_t)nl, "size after truncate", vi->size);
		put(vi);
		if (nl < fvalid[i]) fvalid[i] = nl;
		fsz[i] = nl;
	}
	/* a write far past the end: the gap is zeros */
	EXPECT(new_file(W, "gap.bin", 99, 1000) == 0, "gap file", 0);
	vfs_inode_t *vi = look(W, "gap.bin");
	fill(5, 700);
	EXPECT(put_data(vi, O_RDWR, 5000, buf, 700, 700) == 700, "write past the end", 0);
	EXPECT(vi->size == 5700, "size after a gap write", vi->size);
	fill(99, 1000);
	memcpy(rbuf, buf, 1000);
	memset(rbuf + 1000, 0, 4000);
	fill(5, 700);
	memcpy(rbuf + 5000, buf, 700);
	get_data(vi, 0, buf, 5700);
	EXPECT(memcmp(buf, rbuf, 5700) == 0, "gap reads as zeros", 0);
	/* grow, shrink below the valid length, grow again: the old bytes must not come back */
	EXPECT(vi->iops->truncate(vi, 100000) == 0, "grow", 0);
	EXPECT(vi->iops->truncate(vi, 500) == 0, "shrink", 0);
	EXPECT(vi->iops->truncate(vi, 9000) == 0, "grow again", 0);
	fill(99, 500);
	memcpy(rbuf, buf, 500);
	memset(rbuf + 500, 0, 8500);
	get_data(vi, 0, buf, 9000);
	EXPECT(memcmp(buf, rbuf, 9000) == 0, "regrown part is zeros", 0);
	put(vi);
	EXPECT(W->iops->unlink(W, "gap.bin") == 0, "remove gap file", 0);
}

/* a contiguous file that must grow where another file stands becomes a FAT chain */
static void phase_convert(void)
{
	uint32_t cb = cbytes();
	EXPECT(R->iops->mkdir(R, "conv", 0755) == 0, "mkdir conv", 0);
	vfs_inode_t *C = look(R, "conv");
	EXPECT(C != NULL, "conv found", 0);
	EXPECT(new_file(C, "a", 11, cb) == 0 && new_file(C, "b", 12, cb) == 0, "two one-cluster files", 0);
	vfs_inode_t *a = look(C, "a");
	fill(11, cb + 3 * cb / 2);
	EXPECT(put_data(a, O_RDWR, 0, buf, cb + 3 * cb / 2, 7000) == (ssize_t)(cb + 3 * cb / 2), "a grows around b", 0);
	put(a);
	EXPECT(check_file(C, "a", 11, cb + 3 * cb / 2, cb + 3 * cb / 2) == 0, "a reads back", 0);
	EXPECT(check_file(C, "b", 12, cb, cb) == 0, "b is intact", 0);
	a = look(C, "a");
	EXPECT(a->iops->truncate(a, 100) == 0, "a shrinks", 0);
	EXPECT(put_data(a, O_RDWR, 100, buf, 3 * cb, 4096) == (ssize_t)(3 * cb), "a grows again", 0);
	put(a);
	EXPECT(check_file(C, "b", 12, cb, cb) == 0, "b is intact after", 0);
	for (int i = 0; i < 40; i++) {                /* a directory that grows past its first cluster, in the middle of files */
		char nm[112];
		cat(nm, "a-name-long-enough-to-take-three-entries-", i, ".dat");
		EXPECT(new_file(C, nm, i, 10) == 0, "many names", i);
	}
	put(C);
	rm_tree(R, "conv");
}

static void rename_data(int dst, int src)   /* the model after a rename over an existing name */
{
	fseed[dst] = fseed[src]; fsz[dst] = fsz[src]; fvalid[dst] = fvalid[src]; alive[src] = 0;
}

static void phase_rename(void)
{
	char nn[112];
	for (int i = 5; i + 1 < NF; i += 23) {          /* file over file */
		if (!alive[i] || !alive[i + 1] || fdir[i] || fdir[i + 1]) continue;
		int r = W->iops->rename(W, fname[i], W, fname[i + 1]);
		EXPECT(r == 0, "rename over an existing file", r);
		rename_data(i + 1, i);
	}
	for (int i = 6; i < NF; i += 29) {              /* to a longer name */
		if (!alive[i]) continue;
		cat(nn, "renamed-to-a-much-longer-name-than-before-", i, ".bin");
		int r = W->iops->rename(W, fname[i], W, nn);
		EXPECT(r == 0, "rename to a long name", r);
		memcpy(fname[i], nn, strlen(nn) + 1);
	}
	for (int i = 8; i < NF; i += 31) {              /* across directories */
		if (!alive[i]) continue;
		int r = W->iops->rename(W, fname[i], D2, fname[i]);
		EXPECT(r == 0, "rename into another directory", r);
		fdir[i] = 1;
	}
	for (int i = 12; i < NF; i += 41) {             /* a name that is only a case change */
		if (!alive[i] || fdir[i]) continue;
		char up[112];
		size_t n = strlen(fname[i]);
		for (size_t k = 0; k <= n; k++) up[k] = fname[i][k] >= 'a' && fname[i][k] <= 'z' ? (char)(fname[i][k] - 32) : fname[i][k];
		int r = W->iops->rename(W, fname[i], W, up);
		EXPECT(r == 0, "rename changing only the case", r);
		memcpy(fname[i], up, n + 1);
	}
	EXPECT(W->iops->rename(W, "no such name", W, "x") == -ENOENT, "rename of a missing name", 0);
}

static void phase_dirs_move(void)
{
	EXPECT(W->iops->mkdir(W, "dsrc", 0755) == 0, "mkdir dsrc", 0);
	vfs_inode_t *ds = look(W, "dsrc");
	EXPECT(ds && S_ISDIR(ds->mode), "dsrc is a directory", 0);
	EXPECT(new_file(ds, "inner.txt", 7, 4000) == 0, "file in dsrc", 0);
	EXPECT(ds->iops->mkdir(ds, "deep", 0755) == 0, "mkdir deep", 0);
	vfs_inode_t *dp = look(ds, "deep");
	EXPECT(new_file(dp, "leaf with a long name.txt", 8, 9000) == 0, "file in deep", 0);
	int r = W->iops->rename(W, "dsrc", D2, "moved directory");
	EXPECT(r == 0, "move a directory across", r);
	put(ds);
	ds = look(D2, "moved directory");
	EXPECT(ds && S_ISDIR(ds->mode), "moved directory is found", 0);
	vfs_inode_t *up = ds ? look(ds, "..") : NULL;
	EXPECT(up && up->ino == D2->ino, "its .. names the new parent", 0);
	put(up);
	EXPECT(ds && check_file(ds, "inner.txt", 7, 4000, 4000) == 0, "file survives the directory move", 0);
	EXPECT(look(W, "dsrc") == NULL, "old name is gone", 0);
	EXPECT(D2->iops->unlink(D2, "moved directory") == -ENOTEMPTY, "rmdir of a full directory is ENOTEMPTY", 0);
	r = D2->iops->rename(D2, "moved directory", R, "toroot");
	EXPECT(r == 0, "move a directory to the root", r);
	put(ds);
	ds = look(R, "toroot");
	up = ds ? look(ds, "..") : NULL;
	EXPECT(up && up->ino == R->ino, "its .. names the root", 0);
	put(up);
	dp = ds ? look(ds, "deep") : NULL;
	EXPECT(dp && check_file(dp, "leaf with a long name.txt", 8, 9000, 9000) == 0, "deep file after both moves", 0);
	/* a directory into itself is refused */
	EXPECT(R->iops->rename(R, "toroot", dp, "loop") == -EINVAL, "a directory into its own subtree", 0);
	/* a directory over an empty directory, over a full one, over a file */
	EXPECT(R->iops->mkdir(R, "empty", 0755) == 0, "mkdir empty", 0);
	EXPECT(R->iops->rename(R, "toroot", R, "empty") == 0, "directory over an empty directory", 0);
	EXPECT(R->iops->mkdir(R, "second", 0755) == 0, "mkdir second", 0);
	EXPECT(R->iops->rename(R, "second", R, "empty") == -ENOTEMPTY, "directory over a full one is ENOTEMPTY", 0);
	EXPECT(new_file(R, "plain", 3, 100) == 0, "plain file", 0);
	EXPECT(R->iops->rename(R, "second", R, "plain") == -ENOTDIR, "directory over a file is ENOTDIR", 0);
	EXPECT(R->iops->rename(R, "plain", R, "second") == -EISDIR, "file over a directory is EISDIR", 0);
	put(dp); put(ds);
	vfs_inode_t *e = look(R, "empty");
	dp = look(e, "deep");
	EXPECT(dp && check_file(dp, "leaf with a long name.txt", 8, 9000, 9000) == 0, "deep file after replacing a directory", 0);
	put(dp); put(e);
	rm_tree(R, "empty"); rm_tree(R, "second"); rm_tree(R, "plain");
	EXPECT(R->iops->unlink(R, "empty") == -ENOENT, "all gone", 0);
}

static void phase_mkdir(void)
{
	char nm[112];
	EXPECT(W->iops->mkdir(W, "dirs", 0755) == 0, "mkdir dirs", 0);
	vfs_inode_t *C = look(W, "dirs");
	for (int i = 0; i < 100; i++) {
		if (i & 1) cat(nm, "Directory Number ", i, ""); else cat(nm, "d", i, "");
		int r = C->iops->mkdir(C, nm, 0755);
		EXPECT(r == 0, "mkdir", r);
		if (i % 3 == 0) {
			vfs_inode_t *d = look(C, nm);
			EXPECT(d && new_file(d, "f.txt", i, 300 + (size_t)i) == 0, "file in a new directory", i);
			put(d);
		}
	}
	EXPECT(C->iops->mkdir(C, "d000", 0755) == -EEXIST, "mkdir of an existing name is EEXIST", 0);
	for (int i = 0; i < 50; i++) {
		if (i & 1) cat(nm, "Directory Number ", i, ""); else cat(nm, "d", i, "");
		if (i % 3 == 0) {
			EXPECT(C->iops->unlink(C, nm) == -ENOTEMPTY, "rmdir of a non-empty directory", i);
			vfs_inode_t *d = look(C, nm);
			EXPECT(d && d->iops->unlink(d, "f.txt") == 0, "remove the file first", i);
			put(d);
		}
		int r = C->iops->unlink(C, nm);
		EXPECT(r == 0, "rmdir", r);
		EXPECT(look(C, nm) == NULL, "removed directory is gone", i);
	}
	list_dir(C);
	EXPECT(nnames == 50, "50 directories left", nnames);
	/* the rest go the way rm -r does it: unlink while the listing goes on */
	for (int i = 50; i < 100; i++) {
		if (i & 1) cat(nm, "Directory Number ", i, ""); else cat(nm, "d", i, "");
		vfs_inode_t *d = look(C, nm);
		if (d && i % 3 == 0) d->iops->unlink(d, "f.txt");
		put(d);
	}
	rm_all(C);
	list_dir(C);
	EXPECT(nnames == 0, "directory emptied", nnames);
	put(C);
	EXPECT(W->iops->unlink(W, "dirs") == 0, "rmdir dirs", 0);
}

static void phase_unlink(void)
{
	int n = 0;
	for (int i = 0; i < NF && n < 100; i++) {
		if (!alive[i] || i % 3 != 0) continue;
		vfs_inode_t *d = fdir[i] ? D2 : W;
		EXPECT(d->iops->unlink(d, fname[i]) == 0, "unlink", i);
		EXPECT(look(d, fname[i]) == NULL, "unlinked name is gone", i);
		alive[i] = 0; n++;
	}
}

static void phase_attrs(void)
{
	int i = 1;
	while (!alive[i] || fdir[i]) i++;
	t_file = i;
	vfs_inode_t *vi = look(W, fname[i]);
	vfs_iattr_t a;
	memset(&a, 0, sizeof a);
	a.valid = ATTR_MTIME | ATTR_ATIME;
	a.mtime = 1700000001; a.mtime_nsec = 123456789; a.atime = 1700050001; a.atime_nsec = 5;
	EXPECT(vi->iops->setattr(vi, &a) == 0, "utimes", 0);
	EXPECT(vi->mtime == 1700000001 && vi->mtime_nsec == 120000000, "mtime has 10 ms precision", vi->mtime_nsec);
	EXPECT(vi->atime == 1700050000 && vi->atime_nsec == 0, "atime has two-second resolution", vi->atime);
	t_mtime = vi->mtime; t_mtime_ns = vi->mtime_nsec; t_atime = vi->atime;
	put(vi);
	vi = look(W, fname[i]);
	a.mtime = 100; a.mtime_nsec = 0; a.valid = ATTR_MTIME;
	vi->iops->setattr(vi, &a);
	EXPECT(vi->mtime == 315532800, "before 1980 reads as 1980", vi->mtime);
	a.mtime = 1700000001; a.mtime_nsec = 123456789;
	vi->iops->setattr(vi, &a);

	EXPECT(vi->mode == (S_IFREG | 0755), "file mode 0755", vi->mode);
	memset(&a, 0, sizeof a);
	a.valid = ATTR_MODE; a.mode = 0555;
	EXPECT(vi->iops->setattr(vi, &a) == 0 && vi->mode == (S_IFREG | 0555), "chmod to read-only", vi->mode);
	put(vi);
	vi = look(W, fname[i]);
	EXPECT(vi->mode == (S_IFREG | 0555), "read-only is on the disk", vi->mode);
	a.mode = 0644;
	EXPECT(vi->iops->setattr(vi, &a) == 0 && vi->mode == (S_IFREG | 0555), "chmod exFAT cannot keep changes nothing", vi->mode);
	a.mode = 0755;
	EXPECT(vi->iops->setattr(vi, &a) == 0 && vi->mode == (S_IFREG | 0755), "chmod back", vi->mode);
	a.mode = 04755;
	EXPECT(vi->iops->setattr(vi, &a) == -1, "setuid is EPERM", 0);
	a.valid = ATTR_UID; a.uid = 5;
	EXPECT(vi->iops->setattr(vi, &a) == -1, "chown is EPERM", 0);
	a.uid = 0; a.valid = ATTR_UID | ATTR_GID;
	EXPECT(vi->iops->setattr(vi, &a) == 0, "chown to the same ids is fine", 0);
	put(vi);
	EXPECT(W->mode == (S_IFDIR | 0755), "directory mode 0755", W->mode);
	a.valid = ATTR_MODE; a.mode = 0700;
	EXPECT(W->iops->setattr(W, &a) == 0 && W->mode == (S_IFDIR | 0755), "directory chmod changes nothing", W->mode);
	EXPECT(!W->iops->symlink && !W->iops->link && !W->iops->mknod, "no symlink, link or mknod", 0);
	vfs_statfs_t st;
	memset(&st, 0, sizeof st);
	W->iops->statfs(W, &st);
	EXPECT(st.namelen == 255 * 6, "statfs name length", st.namelen);
}

static void names_in(vfs_inode_t *N)
{
	char n255[300], n256[300], smp[600];
	for (int k = 0; k < 255; k++) n255[k] = (char)('a' + k % 26);
	n255[255] = 0;
	memcpy(n256, n255, 256); n256[255] = 'x'; n256[256] = 0;
	EXPECT(new_file(N, n255, 1, 10) == 0, "255-character name", 0);
	vfs_inode_t *vi = look(N, n255);
	EXPECT(vi != NULL, "255-character name found", 0);
	put(vi);
	EXPECT(N->iops->create(N, n256, 0644) == -ENAMETOOLONG, "256-character name", 0);
	EXPECT(N->iops->create(N, "a*b", 0644) == -EINVAL, "'*' in a name", 0);
	EXPECT(new_file(N, "trailing ", 0, 5) == 0, "trailing space is a name", 0);
	vi = look(N, "trailing ");
	EXPECT(vi != NULL, "trailing space found", 0);
	put(vi);
	for (int k = 0; k < 63; k++) memcpy(smp + 4 * k, "\xf0\x9f\x98\x80", 4);   /* 63 pairs: 252 bytes, 126 units */
	smp[4 * 63] = 0;
	EXPECT(new_file(N, smp, 2, 20) == 0, "a name of supplementary characters", 0);
	vi = look(N, smp);
	EXPECT(vi != NULL, "supplementary characters found", 0);
	put(vi);
	EXPECT(new_file(N, "caf\xc3\xa9 \xe2\x82\xac.txt", 2, 20) == 0, "UTF-8 name", 0);
	vi = look(N, "caf\xc3\xa9 \xe2\x82\xac.txt");
	EXPECT(vi != NULL, "UTF-8 name found", 0);
	put(vi);
	EXPECT(new_file(N, "...dots", 2, 20) == 0, "name with leading dots", 0);
	EXPECT(new_file(N, "trail.", 2, 20) == 0, "trailing dot is dropped", 0);
	vi = look(N, "trail");
	EXPECT(vi != NULL, "trailing dot names the same file", 0);
	put(vi);
	EXPECT(new_file(N, ".hidden", 2, 20) == 0, "dot file", 0);
	list_dir(N);
	EXPECT(listed("caf\xc3\xa9 \xe2\x82\xac.txt") && listed("...dots") && listed(".hidden") && listed("trailing "),
	       "odd names list as made", 0);
	EXPECT(listed(n255) && listed(smp), "long names list as made", 0);
}

static void phase_names(void)
{
	EXPECT(R->iops->mkdir(R, "names", 0755) == 0, "mkdir names", 0);
	vfs_inode_t *N = look(R, "names");
	names_in(N);
	put(N);
	rm_tree(R, "names");
}

/* a file unlinked while open lives until the last close */
static void phase_orphan(void)
{
	EXPECT(new_file(R, "orphan.bin", 4, 30000) == 0, "orphan file", 0);
	vfs_inode_t *vi = look(R, "orphan.bin");
	vfs_file_t f;
	memset(&f, 0, sizeof f);
	f.inode = vi;
	EXPECT(vi->fops->open(vi, &f, O_RDWR) == 0, "open", 0);
	uint64_t before = bfree();
	EXPECT(R->iops->unlink(R, "orphan.bin") == 0, "unlink an open file", 0);
	EXPECT(look(R, "orphan.bin") == NULL, "no name left", 0);
	EXPECT(bfree() == before, "its clusters stay while it is open", 0);
	fill(4, 30000);
	f.pos = 0;
	EXPECT(vi->fops->read(&f, rbuf, 30000) == 30000 && !memcmp(buf, rbuf, 30000), "still readable", 0);
	f.pos = 30000;
	EXPECT(vi->fops->write(&f, buf, 5000) == 5000, "still writable", 0);
	vi->fops->close(&f);
	EXPECT(bfree() > before, "the last close frees them", 0);
	put(vi);
}

/* the root has no fixed size: it takes more clusters as the names come */
static void phase_rootgrow(void)
{
	char nm[112];
	int made = 0, r = 0;
	for (int i = 0; i < 700 && !r; i++) {
		cat(nm, "root-fill-with-a-long-name-", i, ".txt");
		r = R->iops->create(R, nm, 0644);
		if (!r) made++;
	}
	EXPECT(r == 0 && made == 700, "the root grows", r);
	for (int i = 0; i < made; i += 2) {
		cat(nm, "root-fill-with-a-long-name-", i, ".txt");
		EXPECT(R->iops->unlink(R, nm) == 0, "remove a filler", i);
	}
	for (int i = 0; i < 300; i++) {               /* the holes are used again */
		cat(nm, "again-and-again-with-a-long-name-", i, ".txt");
		EXPECT(R->iops->create(R, nm, 0644) == 0, "reuse a hole", i);
	}
	for (int i = 0; i < 300; i++) {
		cat(nm, "again-and-again-with-a-long-name-", i, ".txt");
		EXPECT(R->iops->unlink(R, nm) == 0, "remove a reused one", i);
	}
	for (int i = 1; i < made; i += 2) {
		cat(nm, "root-fill-with-a-long-name-", i, ".txt");
		EXPECT(R->iops->unlink(R, nm) == 0, "remove a filler", i);
	}
}

/* sector 0's VolumeFlags and the boot region's checksum, which must not change */
static int boot_dirty(void)
{
	uint8_t bs[512];
	block_read(&dev, 0, bs, 1);
	return bs[106] | bs[107] << 8;
}

static void boot_checksum(const char *when)
{
	uint8_t s[512];
	block_read(&dev, 0, s, 1);
	uint32_t secsz = 1u << s[108], sum = 0, want;
	for (uint32_t i = 0; i < 11 * secsz; i++) {
		if (i % 512 == 0) block_read(&dev, i / 512, s, 1);
		if (i == 106 || i == 107 || i == 112) continue;
		sum = (sum << 31 | sum >> 1) + s[i % 512];
	}
	block_read(&dev, 11 * secsz / 512, s, 1);
	want = s[0] | s[1] << 8 | s[2] << 16 | (uint32_t)s[3] << 24;
	if (sum != want) { host_say("FAIL: boot checksum "); host_say(when); host_say("\n"); fails++; }
}

static int remount(void)
{
	mnt.kill_sb(mnt.priv);
	EXPECT((boot_dirty() & 2) == 0, "clean unmount clears the dirty bit", boot_dirty());
	boot_checksum("after unmount");
	memset(&mnt, 0, sizeof mnt);
	if (exfat_mount(&mnt, &dev)) { host_say("FAIL: remount\n"); return 1; }
	EXPECT((boot_dirty() & 2) == 0, "mounting alone writes nothing", boot_dirty());
	R = mnt.root->inode;
	W = look(R, "work");
	D2 = look(R, "other");
	return !W || !D2;
}

static void after_remount_attrs(void)
{
	vfs_inode_t *vi = look(W, fname[t_file]);
	EXPECT(vi && vi->mtime == t_mtime && vi->mtime_nsec == t_mtime_ns, "mtime survives a remount", vi ? vi->mtime_nsec : 0);
	EXPECT(vi && vi->atime == t_atime, "atime survives a remount", vi ? vi->atime : 0);
	put(vi);
}

static void mode_full(int keep)
{
	char nm[112];
	EXPECT(new_file(R, "keep", 1, 5000) == 0, "small file", 0);
	EXPECT(R->iops->create(R, "big", 0644) == 0, "big", 0);
	vfs_inode_t *vi = look(R, "big");
	uint64_t total = 0;
	fill(3, 60000);
	for (int k = 0; k < 4000; k++) {
		ssize_t w = put_data(vi, O_RDWR, (off_t)total, buf, 60000, 60000);
		if (w > 0) total += (uint64_t)w;
		if (w < 60000) { EXPECT(w > 0 || w == -ENOSPC, "the full disk says ENOSPC", w); break; }
	}
	EXPECT(vi->size == total, "size is what was written", vi->size);
	EXPECT(bfree() == 0, "no cluster left free", bfree());
	EXPECT(put_data(vi, O_RDWR, (off_t)total, buf, 100, 100) == -ENOSPC, "nothing more fits", 0);
	EXPECT(vi->iops->truncate(vi, (off_t)(total + 5000000000LL)) == -ENOSPC, "growing past the disk is ENOSPC", 0);
	EXPECT(vi->size == total && bfree() == 0, "a failed grow changes nothing", vi->size);
	/* Linux 6.1 exfat has no ->fallocate: EOPNOTSUPP in every mode, full disk or
	 * not, and no op here either (the syscall layer turns that into EOPNOTSUPP) */
	EXPECT(vi->fops->fallocate == NULL, "exfat has no fallocate op", 0);
	/* a directory that needs a cluster fails cleanly too */
	int r = 0;
	for (int i = 0; i < 400 && !r; i++) { cat(nm, "full-disk-name-long-enough-", i, ".txt"); r = R->iops->create(R, nm, 0644); }
	EXPECT(r == -ENOSPC || r == 0, "creating on a full disk", r);
	r = R->iops->mkdir(R, "nodir", 0755);
	EXPECT(r == -ENOSPC || r == 0, "mkdir on a full disk", r);
	if (keep) { put(vi); return; }                /* fsck sees a full volume */
	EXPECT(vi->iops->truncate(vi, 1000) == 0, "shrink frees space", 0);
	EXPECT(bfree() > 0, "space is back", bfree());
	EXPECT(check_file(R, "keep", 1, 5000, 5000) == 0, "the small file is intact", 0);
	put(vi);
	rm_all(R);
	EXPECT(new_file(R, "after", 2, 3000) == 0, "the disk works again", 0);
	rm_all(R);
}

int exfatrw_scenario(uint64_t sectors, int mode)
{
	memcpy(dev.name, "image", 6);
	dev.size_blocks = sectors;
	boot_checksum("before mount");
	int dirty0 = boot_dirty();
	if (exfat_mount(&mnt, &dev)) { host_say("FAIL: mount\n"); return 1; }
	R = mnt.root->inode;
	EXPECT(boot_dirty() == dirty0 && !(dirty0 & 2), "mounting alone writes nothing", boot_dirty());
	EXPECT(R->mode == (S_IFDIR | 0755), "root mode", R->mode);
	if (mode & 1) {
		mode_full(mode == 3);
		mnt.kill_sb(mnt.priv);
		boot_checksum("after the full run");
		EXPECT((boot_dirty() & 2) == 0, "clean unmount clears the dirty bit", boot_dirty());
		host_say(fails ? "exfatrw: FAILED\n" : "exfatrw: disk-full OK\n");
		return fails != 0;
	}

	int mk = R->iops->mkdir(R, "work", 0755);
	EXPECT(mk == 0, "mkdir work", mk);
	EXPECT((boot_dirty() & 2) != 0, "the first write sets the dirty bit", boot_dirty());
	EXPECT(R->iops->mkdir(R, "other", 0755) == 0, "mkdir other", 0);
	W = look(R, "work");
	D2 = look(R, "other");
	if (!W || !D2) { host_say("FAIL: work dirs\n"); return 1; }
	uint64_t free0 = bfree();

	phase_create();
	verify_all("after create", 0);
	phase_truncate();
	verify_all("after truncate", 0);
	phase_convert();
	phase_rename();
	verify_all("after rename", 0);
	phase_dirs_move();
	phase_mkdir();
	phase_unlink();
	phase_attrs();
	verify_all("after unlink", 0);
	phase_names();
	phase_orphan();
	phase_rootgrow();
	verify_all("before unmount", 0);

	uint64_t free1 = bfree();
	EXPECT(free1 < free0, "the files take space", free0 * 100000 + free1);
	if (remount()) return 1;
	EXPECT(bfree() == free1, "free count survives a remount", bfree());
	verify_all("after remount", 0);
	after_remount_attrs();
	/* a clean directory tree at the end: remove every other file of the model */
	for (int i = 0; i < NF; i++) {
		if (!alive[i] || i % 2 || mode == 2) continue;
		vfs_inode_t *d = fdir[i] ? D2 : W;
		EXPECT(d->iops->unlink(d, fname[i]) == 0, "unlink after remount", i);
		alive[i] = 0;
	}
	verify_all("after the second unlink", 0);
	mnt.kill_sb(mnt.priv);
	boot_checksum("at the end");
	EXPECT((boot_dirty() & 2) == 0, "the image ends clean", boot_dirty());
	host_say(fails ? "exfatrw: FAILED\n" : "exfatrw: scenario OK\n");
	return fails != 0;
}
