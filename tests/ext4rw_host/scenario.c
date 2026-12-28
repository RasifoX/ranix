/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What the harness does to an image through kernel/fs/ext2.c, by the VFS's own
 * entry points: mount, a few thousand namespace and data operations, fsyncs,
 * read back, unmount. run.sh then holds the image to e2fsck -fn and to
 * host_ext4csum. The image comes with Linux-made parts (run.sh, debugfs):
 * /linux (an extent file with an xattr block, symlinks, a directory with
 * extents) and /big (an htree directory, with a subdirectory /big/sub). */
#include <kernel/vfs.h>
#include <kernel/block.h>
#include <kernel/fs/ext2.h>
#include <kernel/lib/string.h>
#include <kernel/errno.h>

void host_say(const char *msg);
int  ext2_sync_all(void);
int  ext2_sync_inode(vfs_inode_t *in, int how);
extern uint64_t host_writes;
extern volatile uint64_t kernel_ticks;
int  host_crash_after(void);
int  ext4rw_ext_stage(uint64_t sectors);   /* extents.c */
int  ext4rw_xattr_stage(uint64_t sectors); /* xattrs.c */
int  host_noext(void);                     /* EXT4RW_NOEXT: a filesystem without extents */

static int fails;
static uint8_t buf[80000], rbuf[80000];

static void say_num(long v)
{
	char s[24];
	int n = 0, neg = v < 0;
	unsigned long u = neg ? (unsigned long)-v : (unsigned long)v;
	do { s[n++] = (char)('0' + u % 10); u /= 10; } while (u);
	if (neg) s[n++] = '-';
	char o[24];
	for (int i = 0; i < n; i++) o[i] = s[n - 1 - i];
	o[n] = 0;
	host_say(o);
}

#define EXPECT(cond, what, val) do { if (!(cond)) { host_say("FAIL: " what " ("); say_num((long)(val)); \
                                     host_say(")\n"); fails++; } } while (0)

/* pre followed by i in three digits */
static const char *nm(const char *pre, int i)
{
	static char s[2][96];
	static int w;
	char *o = s[w ^= 1];
	size_t n = strlen(pre);
	memcpy(o, pre, n);
	o[n] = (char)('0' + i / 100 % 10);
	o[n + 1] = (char)('0' + i / 10 % 10);
	o[n + 2] = (char)('0' + i % 10);
	o[n + 3] = 0;
	return o;
}

static vfs_inode_t *look(vfs_inode_t *dir, const char *name) { return dir->iops->lookup(dir, name); }

static void fill(int seed, size_t len)
{
	for (size_t k = 0; k < len; k++) buf[k] = (uint8_t)(seed * 31 + k * 7 + (k >> 9));
}

static int write_file(vfs_inode_t *dir, const char *name, int seed, size_t len, int flags)
{
	vfs_inode_t *vi = look(dir, name);
	if (!vi) return -2;
	vfs_file_t f;
	memset(&f, 0, sizeof f);
	f.inode = vi;
	int r = vi->fops->open(vi, &f, O_RDWR | flags);
	if (r) return r;
	fill(seed, len);
	ssize_t w = len ? vi->fops->write(&f, buf, len) : 0;
	vi->fops->close(&f);
	return w == (ssize_t)len ? 0 : -5;
}

static int check_file(vfs_inode_t *dir, const char *name, int seed, size_t len)
{
	vfs_inode_t *vi = look(dir, name);
	if (!vi) return -2;
	if (vi->size != len) return -22;
	vfs_file_t f;
	memset(&f, 0, sizeof f);
	f.inode = vi;
	if (vi->fops->open(vi, &f, 0)) return -5;
	ssize_t r = vi->fops->read(&f, rbuf, sizeof rbuf);
	vi->fops->close(&f);
	fill(seed, len);
	return r == (ssize_t)len && !memcmp(buf, rbuf, len) ? 0 : -5;
}

static int count_names(vfs_inode_t *dir)
{
	vfs_dirent_t de;
	int n = 0;
	for (uint32_t off = 0; dir->iops->readdir(dir, off, &de) == 0; off = de.next_off)
		if (strcmp(de.name, ".") && strcmp(de.name, "..")) n++;
	return n;
}

static size_t size_of(int i) { return i % 7 ? 0 : (size_t)(i * 997 % 70000) + 1; }

/* What a Linux mount left in the images of img/: /big, a file of extents, and
 * /d with files f1... Read the first, remove both. */
static void linux_files(vfs_inode_t *R)
{
	static char names[600][16];
	vfs_inode_t *big = look(R, "big");
	EXPECT(big && !(big->mode & 040000), "/big is a file", 0);
	if (big) {
		vfs_file_t f;
		memset(&f, 0, sizeof f);
		f.inode = big;
		EXPECT(big->fops->open(big, &f, 0) == 0 && big->fops->read(&f, rbuf, sizeof rbuf) == (ssize_t)sizeof rbuf,
		       "read /big", 0);
		big->fops->close(&f);
		EXPECT(R->iops->unlink(R, "big") == 0, "unlink /big", 0);
	}
	vfs_inode_t *D = look(R, "d");
	EXPECT(D != NULL, "lookup /d", 0);
	if (!D) return;
	vfs_dirent_t de;
	int n = 0;
	for (uint32_t off = 0; D->iops->readdir(D, off, &de) == 0 && n < 600; off = de.next_off)
		if (strcmp(de.name, ".") && strcmp(de.name, "..") && strlen(de.name) < 16) strcpy(names[n++], de.name);
	for (int i = 0; i < n; i++) EXPECT(D->iops->unlink(D, names[i]) == 0, "unlink in /d", i);
	EXPECT(R->iops->unlink(R, "d") == 0, "rmdir /d", 0);
	EXPECT(R->iops->create(R, "after-linux", 0644) == 0 && write_file(R, "after-linux", 3, 20000, 0) == 0,
	       "new file in the root", 0);
}

/* mode 0: metadata_csum, 1: no checksums, 2: must come up read-only, 3: as 0 on
 * an image Linux has mounted (no /linux), 4: mount, change one name, unmount,
 * 8: as 4, asked for read-only first, 9: as 8, e2fsck putting the counts right meanwhile */
int ext4rw_scenario(uint64_t sectors, int mode)
{
	static block_device_t dev;
	static vfs_mount_t mnt;
	if (mode == 6) return ext4rw_ext_stage(sectors);   /* extent files: extents.c */
	if (mode == 7) return ext4rw_xattr_stage(sectors); /* extended attributes: xattrs.c */
	memcpy(dev.name, "image", 6);
	dev.size_blocks = sectors;
	int fixed = mode == 9;
	uint32_t sb[128], was_blocks = 0, was_inodes = 0;   /* sector 2; words 3 and 4 are the free counts */
	if (fixed) mode = 8;
	if (mode == 8) mnt.flags = MS_RDONLY;   /* mount -o ro of a disk that takes writes */
	if (ext2_mount(&mnt, &dev)) { host_say("FAIL: mount\n"); return 1; }
	vfs_inode_t *R = mnt.root->inode;
	if (host_crash_after()) kernel_ticks = 1000000;   /* ranix.fscrash is due: see kstubs.c */
	int ro = !!(mnt.flags & MS_RDONLY);
	EXPECT(ro == (mode == 2 || mode == 5 || mode == 8), "read-only as expected", ro);
	/* a remount may lift what was asked for, never what the filesystem said */
	EXPECT((mnt.ro_lock == MNT_RO_FS) == (mode == 2 || mode == 5), "read-only for good as expected", mnt.ro_lock);
	if (mode == 8) {
		EXPECT(host_writes == 0, "a mount asked for read-only writes nothing", host_writes);
		ro = 0;   /* and now remount,rw */
		if (fixed) {
			EXPECT(block_read(&dev, 2, (void *)sb, 1) == 0, "read the superblock", 0);
			was_blocks = sb[3]; was_inodes = sb[4];
			sb[3] += 3; sb[4] += 5;
			EXPECT(block_write(&dev, 2, (void *)sb, 1) == 0, "write the superblock", 0);
		}
	}
	if (ro) {
		EXPECT(count_names(R) > 0, "the root lists", 0);
		mnt.kill_sb(mnt.priv);
		if (mode == 2) EXPECT(host_writes == 0, "a read-only mount writes nothing", host_writes);
		host_say(fails ? "ext4rw: FAILED\n" : "ext4rw: read-only mount OK\n");
		return fails != 0;
	}

	if (mode == 4 || mode == 8) {   /* what the log held is replayed at mount; this commits once more */
		/* lost+found: empty and roomy, unlike a root a crashed run filled */
		vfs_inode_t *LF = look(R, "lost+found");
		int cr = -2;
		/* the name comes from the write count, which two runs can share: the next one then */
		for (int k = 0; LF && k < 50; k++)
			if ((cr = LF->iops->create(LF, nm("after-replay-", (int)((host_writes + k) % 1000)), 0644)) != -EEXIST) break;
		EXPECT(cr == 0, "create after replay", cr);
		mnt.kill_sb(mnt.priv);
		if (fixed) {
			EXPECT(block_read(&dev, 2, (void *)sb, 1) == 0, "read the superblock", 0);
			EXPECT(sb[3] == was_blocks + 3, "e2fsck's free blocks kept", (int)(sb[3] - was_blocks));
			EXPECT(sb[4] == was_inodes + 5 - 1, "e2fsck's free inodes kept, less the new file", (int)(sb[4] - was_inodes));
		}
		host_say(fails ? "ext4rw: FAILED\n" : "ext4rw: OK\n");
		return fails != 0;
	}
	EXPECT(R->iops->mkdir(R, "t", 0755) == 0, "mkdir t", 0);
	vfs_inode_t *T = look(R, "t");
	if (!T) { host_say("FAIL: lookup t\n"); return 1; }
	int names = 0;

	/* 300 files, a seventh with data; the root (extents on mkfs.ext4) grows
	 * by 200 long names meanwhile, its new blocks between file blocks */
	for (int i = 0; i < 300; i++) {
		EXPECT(T->iops->create(T, nm("f", i), 0644) == 0, "create", i);
		names++;
		if (size_of(i)) EXPECT(write_file(T, nm("f", i), i, size_of(i), 0) == 0, "write", i);
		if (i < 200) EXPECT(R->iops->create(R, nm("root-entry-with-a-long-name-", i), 0600) == 0, "root create", i);
		if (i % 50 == 49) EXPECT(ext2_sync_inode(T, VFS_SYNC_ALL) == 0, "fsync", i);
	}
	for (int i = 0; i < 300; i += 3) EXPECT(T->iops->rename(T, nm("f", i), T, nm("r", i)) == 0, "rename", i);
	EXPECT(T->iops->rename2(T, "f001", T, "f002", VFS_RENAME_EXCHANGE) == 0, "exchange", 0);
	vfs_inode_t *f4 = look(T, "f004");
	EXPECT(f4 && T->iops->link(T, "hard004", f4) == 0, "link", 0);
	names++;
	EXPECT(T->iops->symlink(T, "sfast", "short") == 0, "fast symlink", 0);
	EXPECT(T->iops->symlink(T, "sslow", "/a/target/long/enough/for/a/block/of/its/own/and/then/some/more/padding/here") == 0,
	       "slow symlink", 0);
	EXPECT(T->iops->mknod(T, "fifo", 0010644, 0) == 0, "mknod", 0);
	names += 3;
	for (int i = 1; i < 300; i += 3) {
		EXPECT(T->iops->unlink(T, nm("f", i)) == 0, "unlink", i);
		names--;
	}
	for (int i = 0; i < 200; i++) EXPECT(T->iops->mkdir(T, nm("d", i), 0755) == 0, "mkdir", i);
	for (int i = 0; i < 200; i += 2) EXPECT(T->iops->unlink(T, nm("d", i)) == 0, "rmdir", i);
	names += 100;
	for (int i = 1; i < 200; i += 2) {
		vfs_inode_t *d = look(T, nm("d", i));
		EXPECT(d && d->iops->create(d, "inside", 0644) == 0, "create in subdir", i);
	}
	/* a directory changes parent: its .. and both link counts */
	EXPECT(T->iops->mkdir(T, "a", 0755) == 0 && T->iops->mkdir(T, "b", 0755) == 0, "mkdir a b", 0);
	vfs_inode_t *A = look(T, "a"), *B = look(T, "b");
	EXPECT(A && B && A->iops->mkdir(A, "x", 0755) == 0 && A->iops->rename(A, "x", B, "x") == 0, "move x", 0);
	names += 2;
	/* unlinked while open: on the orphan list until the last close */
	EXPECT(T->iops->create(T, "orphan", 0644) == 0, "create orphan", 0);
	vfs_inode_t *o = look(T, "orphan");
	vfs_file_t of;
	memset(&of, 0, sizeof of);
	of.inode = o;
	EXPECT(o && o->fops->open(o, &of, O_RDWR) == 0, "open orphan", 0);
	fill(7, 5000);
	EXPECT(o->fops->write(&of, buf, 5000) == 5000, "write orphan", 0);
	EXPECT(T->iops->unlink(T, "orphan") == 0, "unlink orphan", 0);
	EXPECT(ext2_sync_all() == 0, "sync with an orphan", 0);
	o->fops->close(&of);
	/* truncation (f035 and f014 hold data and keep their names), attributes */
	EXPECT(write_file(T, "f035", 35, 0, O_TRUNC) == 0, "O_TRUNC", 0);
	vfs_inode_t *f14 = look(T, "f014");
	EXPECT(f14 && f14->iops->truncate(f14, 10) == 0, "truncate", 0);
	vfs_iattr_t ia;
	memset(&ia, 0, sizeof ia);
	ia.valid = ATTR_MODE;
	ia.mode = 0600;
	EXPECT(f14 && f14->iops->setattr(f14, &ia) == 0, "chmod", 0);
	/* fallocate: Linux gives EOPNOTSUPP on a block-mapped file in every mode
	 * (ext2/ext3 have no op, ext4_fallocate refuses indirect files), and nothing
	 * may change, space included: the old fake grew the size and reserved nothing */
	if (f14) {
		uint64_t size0 = f14->size;
		EXPECT(f14->fops->fallocate != NULL, "an fallocate op that says why not", 0);
		if (host_noext()) {
			for (int m = 0; m <= 1; m++)
				EXPECT(f14->fops->fallocate(f14, m, 0, 3000000) == -EOPNOTSUPP, "fallocate on a block-mapped file", m);
		} else {   /* new files of an extents filesystem are extent files: KEEP_SIZE allocates, the truncate frees it */
			EXPECT(f14->fops->fallocate(f14, 1, 0, 3000000) == 0, "fallocate on a new extent file", 0);
			EXPECT(f14->iops->truncate(f14, (off_t)size0) == 0, "truncate to the size frees it", 0);
		}
		EXPECT(f14->size == size0, "fallocate leaves the size", f14->size);
	}

	/* Linux's files: extent trees, an xattr block, symlinks, a directory */
	vfs_inode_t *L = look(R, "linux");
	EXPECT(L != NULL || mode == 3, "lookup linux", 0);
	if (L) {
		/* an extent file: fallocate adds unwritten extents (extents.c holds it to
		 * the details), and the size grows as it asks */
		vfs_inode_t *xf = look(L, "file");
		if (xf) {
			uint64_t size0 = xf->size, want = host_noext() ? size0 : size0 + 1000000;
			int fr = xf->fops->fallocate ? xf->fops->fallocate(xf, 0, 0, size0 + 1000000) : -1;
			EXPECT(fr == (host_noext() ? -EOPNOTSUPP : 0), "fallocate on a Linux file", fr);
			EXPECT(xf->size == want, "a Linux file's size after fallocate", xf->size);
		}
		EXPECT(L->iops->unlink(L, "file") == 0, "unlink an extent file with an xattr block", 0);
		EXPECT(L->iops->unlink(L, "slow") == 0, "unlink a slow symlink", 0);
		EXPECT(L->iops->unlink(L, "fast") == 0, "unlink a fast symlink", 0);
		vfs_inode_t *LD = look(L, "dir");
		EXPECT(LD != NULL, "lookup linux/dir", 0);
		for (int i = 0; LD && i < 20; i++) EXPECT(LD->iops->unlink(LD, nm("g", i)) == 0, "unlink in linux/dir", i);
		EXPECT(L->iops->unlink(L, "dir") == 0, "rmdir a directory with extents", 0);
		EXPECT(L->iops->create(L, "after", 0644) == 0 && write_file(L, "after", 9, 3000, 0) == 0, "new file in linux", 0);
	}
	/* an htree: a name is added in every mode; with checksums the index is
	 * first rewritten as linear blocks with leaf tails (dir_drop_index), and
	 * the driver's e2fsck reads the result as valid */
	vfs_inode_t *BIG = look(R, "big");
	EXPECT(BIG != NULL, "lookup big", 0);
	if (mode == 3) linux_files(R);
	if (BIG && mode != 3) {
		int r = BIG->iops->create(BIG, "newcomer", 0644);
		EXPECT(r == 0, "create in an htree", r);
		EXPECT(look(BIG, "newcomer") != NULL, "the new name in the htree is found", 0);
		EXPECT(look(BIG, nm("entry-with-a-longish-name-0", 60)) != NULL, "an old name in the htree is still found", 0);
		for (int i = 0; i < 50; i++)
			EXPECT(BIG->iops->unlink(BIG, nm("entry-with-a-longish-name-0", i)) == 0, "unlink in htree", i);
		EXPECT(BIG->iops->rename(BIG, "sub", T, "fromhtree") == 0, "move a directory out of an htree", 0);
		names++;
		EXPECT(look(T, "fromhtree") && T->iops->rename(T, "fromhtree", T, "fromhtree2") == 0, "rename it again", 0);
	}
	EXPECT(ext2_sync_all() == 0, "sync", 0);

	/* read back */
	for (int i = 0; i < 300; i++) {
		if (i % 3 == 1 || !size_of(i) || i == 14 || i == 35) continue;
		EXPECT(check_file(T, nm(i % 3 == 0 ? "r" : "f", i), i, size_of(i)) == 0, "read back", i);
	}
	EXPECT(check_file(T, "f035", 35, 0) == 0, "truncated to 0", 0);
	EXPECT(look(T, "f014") && look(T, "f014")->size == 10, "truncated to 10", 0);
	EXPECT(count_names(T) == names, "names in t", count_names(T));
	EXPECT(count_names(R) >= 200, "names in the root", count_names(R));
	vfs_inode_t *X = B ? look(B, "x") : NULL;
	EXPECT(X && look(X, "..") && look(X, "..")->ino == B->ino, "x/.. is b", 0);
	EXPECT(!look(T, "orphan"), "orphan gone", 0);

	mnt.kill_sb(mnt.priv);   /* the last mount: flushed and marked clean */
	host_say(fails ? "ext4rw: FAILED\n" : "ext4rw: OK\n");
	return fails != 0;
}
