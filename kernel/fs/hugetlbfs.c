/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/vfs.h>
#include <kernel/fscred.h>
#include <kernel/hal.h>
#include <kernel/proc.h>
#include <kernel/mm/hugetlb.h>
#include <kernel/mm/pmm.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/mmu.h>
#include <kernel/lib/string.h>
#include <kernel/kprintf.h>
#include <kernel/sync.h>
#include <kernel/errno.h>

/*
 * hugetlbfs — a filesystem whose regular files are backed by 2 MB huge pages
 * drawn from the nr_hugepages pool (kernel/mm/hugetlb.c). It is the portable
 * interface databases and numeric libraries use for big buffers: open a file here, ftruncate
 * to size, mmap it, and the mapping covers physically-contiguous 2 MB blocks,
 * cutting TLB pressure.
 *
 * Backing is an array of 2 MB block physical addresses, one per 2 MB of the
 * file's huge-rounded length; the inode owns one page reference per backing
 * page. The mmap_page fop hands the fault path (mm/vm.c, fault_file) the page
 * at an offset with an extra reference, so an unmap drops only the mapping's
 * and the file keeps its own; mappings are in whole huge pages (mmap_align) and
 * a writable one past the end grows the file (mmap_extend). The last name goes
 * by vfs_inode_orphan and evict frees the file after its last close; a block
 * still mapped survives until the last unmap.
 *
 * Limitation: the user PTEs are 4 KB (write-back) even though the backing is
 * one contiguous 2 MB block; 2 MB leaf entries would need the fault path to
 * map a whole aligned block at once. The backing contiguity and the pool
 * accounting are correct regardless.
 */

#define HPAGES_PER_BLOCK  (HUGE_2M_SIZE / PAGE_SIZE)   /* 512 */

typedef struct {
	uint64_t *blocks;   /* physical base of each 2 MB block; 0: a hole (PUNCH_HOLE) */
	uint64_t  nblocks;  /* allocated blocks */
	uint64_t  size;     /* logical size in bytes */
} hugetlbfs_file_t;

typedef struct hugetlbfs_entry {
	char                    name[256];
	vfs_inode_t            *inode;
	struct hugetlbfs_entry *next;
} hugetlbfs_entry_t;

typedef struct {
	hugetlbfs_entry_t *entries;
} hugetlbfs_dir_t;

static uint64_t   next_ino = 1;
static spinlock_t ino_lock = SPINLOCK_INIT;
static vfs_iops_t hugetlbfs_iops;
static vfs_fops_t hugetlbfs_fops;
static vfs_fops_t hugetlbfs_dir_fops = { 0 };

static vfs_inode_t *hugetlbfs_inode_alloc(mode_t mode)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	if (!in) return NULL;
	memset(in, 0, sizeof(*in));
	uint64_t f = spin_lock_irq(&ino_lock);
	in->ino = next_ino++;
	spin_unlock_irq(&ino_lock, f);
	in->mode     = mode;
	in->nlink    = 1;
	in->refcount = 1;
	in->cached   = 1;   /* fs-owned: freed by evict, never by the VFS transient-free path */
	in->iops     = &hugetlbfs_iops;
	process_t *p = task_current();
	in->uid = task_fsuid(p);
	in->gid = task_fsgid(p);
	int64_t s, ns; ranix_walltime(&s, &ns);
	in->atime = in->mtime = in->ctime = s;
	in->atime_nsec = in->mtime_nsec = in->ctime_nsec = (uint32_t)ns;
	return in;
}

/* Grow/shrink a file's huge-page backing to cover `bytes` (rounded up to 2 MB).
 * Returns 0 or -ENOSPC when the pool is exhausted. */
static int file_resize(hugetlbfs_file_t *hf, uint64_t bytes)
{
	uint64_t want = (bytes + HUGE_2M_SIZE - 1) / HUGE_2M_SIZE;

	if (want > hf->nblocks) {
		uint64_t *nb = kmalloc((size_t)want * sizeof(uint64_t));
		if (!nb) return -ENOSPC;
		if (hf->blocks) memcpy(nb, hf->blocks, (size_t)hf->nblocks * sizeof(uint64_t));
		kfree(hf->blocks);
		hf->blocks = nb;
		while (hf->nblocks < want) {
			uint64_t blk = huge2m_alloc();
			if (!blk) return -ENOSPC;
			memset((void *)PHYS_TO_VIRT(blk), 0, HUGE_2M_SIZE);
			hf->blocks[hf->nblocks++] = blk;
		}
	} else if (want < hf->nblocks) {
		while (hf->nblocks > want)
			huge2m_free(hf->blocks[--hf->nblocks]);   /* a hole's 0: nothing */
	}
	hf->size = bytes;
	return 0;
}

/* Block i of the file, a hole filled from the pool first (zeroed); 0 when the
 * pool is dry. As Linux, a page comes back where it was punched out once it is
 * written or touched through a mapping. */
static uint64_t file_block(hugetlbfs_file_t *hf, uint64_t i)
{
	if (i >= hf->nblocks) return 0;
	if (!hf->blocks[i]) {
		uint64_t blk = huge2m_alloc();
		if (!blk) return 0;
		memset((void *)PHYS_TO_VIRT(blk), 0, HUGE_2M_SIZE);
		hf->blocks[i] = blk;
	}
	return hf->blocks[i];
}

static void file_free(hugetlbfs_file_t *hf)
{
	for (uint64_t i = 0; i < hf->nblocks; i++)
		huge2m_free(hf->blocks[i]);
	kfree(hf->blocks);
	kfree(hf);
}

/* ── file ops ────────────────────────────────────────────── */

static ssize_t hugetlbfs_read(vfs_file_t *f, void *buf, size_t len)
{
	hugetlbfs_file_t *hf = f->inode->priv;
	if (!hf || f->pos >= (off_t)hf->size) return 0;
	uint64_t avail = hf->size - (uint64_t)f->pos;
	if (len > avail) len = (size_t)avail;
	uint64_t pos = (uint64_t)f->pos, done = 0;
	while (done < len) {
		uint64_t blk = pos / HUGE_2M_SIZE, boff = pos % HUGE_2M_SIZE;
		uint64_t n = HUGE_2M_SIZE - boff;
		if (n > len - done) n = len - done;
		if (hf->blocks[blk]) {
			if (fop_copy_to((uint8_t *)buf + done, (void *)(PHYS_TO_VIRT(hf->blocks[blk]) + boff), (size_t)n) != 0) break;
		} else {   /* a hole reads zeros and stays a hole */
			static const uint8_t zeros[512];
			uint64_t z = 0;
			for (; z < n; z += sizeof(zeros)) {
				size_t k = n - z < sizeof(zeros) ? (size_t)(n - z) : sizeof(zeros);
				if (fop_copy_to((uint8_t *)buf + done + z, zeros, k) != 0) break;
			}
			if (z < n) break;
		}
		pos += n; done += n;
	}
	f->pos += (off_t)done;
	return (ssize_t)done;
}

static ssize_t hugetlbfs_write(vfs_file_t *f, const void *buf, size_t len)
{
	hugetlbfs_file_t *hf = f->inode->priv;
	if (!hf) return -1;
	if ((uint64_t)f->pos + len > hf->size) {
		int r = file_resize(hf, (uint64_t)f->pos + len);
		if (r != 0) return r;
		f->inode->size = hf->size;
	}
	uint64_t pos = (uint64_t)f->pos, done = 0;
	while (done < len) {
		uint64_t blk = pos / HUGE_2M_SIZE, boff = pos % HUGE_2M_SIZE;
		uint64_t n = HUGE_2M_SIZE - boff;
		if (n > len - done) n = len - done;
		uint64_t pa = file_block(hf, blk);
		if (!pa) { if (!done) return -ENOSPC; break; }
		if (fop_copy_from((void *)(PHYS_TO_VIRT(pa) + boff), (const uint8_t *)buf + done, (size_t)n) != 0) break;
		pos += n; done += n;
	}
	f->pos += (off_t)done;
	int64_t s, ns; ranix_walltime(&s, &ns);
	f->inode->mtime = f->inode->ctime = s;
	f->inode->mtime_nsec = f->inode->ctime_nsec = (uint32_t)ns;
	return (ssize_t)done;
}

/* The page of the file at off, with a reference for the mapping (its unmap
 * drops that one, the file keeps its own), for the fault path (mm/vm.c,
 * fault_file): pages come in as touched, a PROT_NONE mapping is denied, a
 * private one is copied on its first write. Mapped all at mmap time before,
 * a PROT_NONE shared mapping could still be read (LTP hugemmap23), and an
 * mprotect back from PROT_NONE had no way to bring the file's page back. */
static uint64_t hugetlbfs_mmap_page(vfs_file_t *f, off_t off, int shared_write)
{
	(void)shared_write;   /* the blocks are allocated: a store needs nothing more */
	hugetlbfs_file_t *hf = f->inode->priv;
	if (!hf || off < 0) return 0;
	uint64_t base = file_block(hf, (uint64_t)off / HUGE_2M_SIZE);   /* a hole: a new page, none left: SIGBUS */
	if (!base) return 0;
	uint64_t pa = base + ((uint64_t)off % HUGE_2M_SIZE);
	pmm_hold((void *)pa);
	return pa;
}

/* As Linux's hugetlbfs_file_mmap: a writable mapping past the end makes the
 * file that long, its huge pages taken from the pool now (none left: ENOMEM).
 * The file stayed at its size and the mapping had nothing behind it there. */
static int hugetlbfs_mmap_extend(vfs_file_t *f, uint64_t end)
{
	hugetlbfs_file_t *hf = f->inode->priv;
	if (!hf) return -ENODEV;
	if (end <= hf->size) return 0;
	if (file_resize(hf, end)) return -ENOMEM;
	f->inode->size = hf->size;
	return 0;
}

/* fallocate: the huge pages come out of the pool when the file grows, so a pool
 * that runs dry is ENOSPC and the file goes back to its size (file_resize keeps
 * the blocks it got); holes punched inside the range are filled again, as
 * Linux's hugetlbfs_fallocate. KEEP_SIZE would put pages past the size, which
 * this file layout cannot hold: EOPNOTSUPP. */
static int hugetlbfs_fallocate(vfs_inode_t *inode, int mode, uint64_t off, uint64_t len)
{
	hugetlbfs_file_t *hf = inode->priv;
	if (!hf) return -EINVAL;
	if (mode) return -EOPNOTSUPP;
	if (off + len < off) return -EFBIG;
	uint64_t end = off + len < hf->size ? off + len : hf->size;
	for (uint64_t i = off / HUGE_2M_SIZE; i * HUGE_2M_SIZE < end; i++)
		if (!file_block(hf, i)) return -ENOSPC;
	if (off + len <= hf->size) return 0;
	uint64_t old = hf->size;
	int r = file_resize(hf, off + len);
	if (r != 0) { file_resize(hf, old); return r; }
	inode->size = hf->size;
	return 0;
}

/* PUNCH_HOLE, as Linux's hugetlbfs_punch_hole: only the huge pages wholly
 * inside the range go back to the pool (the start rounded up, the end down);
 * the size stays. LTP hugefallocate01/02. As tmpfs here, a page still mapped
 * keeps its mappings until they go (Linux unmaps it from them first). */
static int hugetlbfs_punch_hole(vfs_inode_t *inode, uint64_t off, uint64_t len)
{
	hugetlbfs_file_t *hf = inode->priv;
	if (!hf) return -EINVAL;
	uint64_t first = (off + HUGE_2M_SIZE - 1) / HUGE_2M_SIZE;
	uint64_t last = (len > ~0ULL - off ? ~0ULL : off + len) / HUGE_2M_SIZE;
	if (last > hf->nblocks) last = hf->nblocks;
	for (uint64_t i = first; i < last; i++) {
		huge2m_free(hf->blocks[i]);
		hf->blocks[i] = 0;
	}
	int64_t s, ns; ranix_walltime(&s, &ns);
	inode->mtime = inode->ctime = s;
	inode->mtime_nsec = inode->ctime_nsec = (uint32_t)ns;
	return 0;
}

static vfs_fops_t hugetlbfs_fops = {
	.fallocate = hugetlbfs_fallocate,
	.punch_hole = hugetlbfs_punch_hole,
	.read  = hugetlbfs_read,
	.write = hugetlbfs_write,
	.mmap_page = hugetlbfs_mmap_page,   /* RAM, mapped write-back as the direct map has it */
	.mmap_extend = hugetlbfs_mmap_extend,
	.mmap_align = HUGE_2M_SIZE,   /* as Linux's hugetlbfs: whole huge pages */
};

/* ── inode ops ───────────────────────────────────────────── */

static vfs_inode_t *hugetlbfs_lookup(vfs_inode_t *dir, const char *name)
{
	hugetlbfs_dir_t *hd = dir->priv;
	if (!hd) return NULL;
	for (hugetlbfs_entry_t *e = hd->entries; e; e = e->next)
		if (strcmp(e->name, name) == 0) return e->inode;
	return NULL;
}

static hugetlbfs_entry_t *dir_new_entry(hugetlbfs_dir_t *hd, const char *name, vfs_inode_t *in)
{
	hugetlbfs_entry_t *ent = kmalloc(sizeof(*ent));
	if (!ent) return NULL;
	int nlen = 0; while (name[nlen] && nlen < 255) nlen++;
	memcpy(ent->name, name, nlen); ent->name[nlen] = '\0';
	ent->inode  = in;
	ent->next   = hd->entries;
	hd->entries = ent;
	return ent;
}

static int hugetlbfs_create(vfs_inode_t *dir, const char *name, mode_t mode)
{
	hugetlbfs_dir_t *hd = dir->priv;
	if (!hd) return -1;
	for (hugetlbfs_entry_t *e = hd->entries; e; e = e->next)
		if (strcmp(e->name, name) == 0) return -EEXIST;

	vfs_inode_t *in = hugetlbfs_inode_alloc(mode | S_IFREG);
	if (!in) return -ENOMEM;
	hugetlbfs_file_t *hf = kmalloc(sizeof(*hf));
	if (!hf) { kfree(in); return -ENOMEM; }
	memset(hf, 0, sizeof(*hf));
	in->priv = hf;
	in->fops = &hugetlbfs_fops;

	if (!dir_new_entry(hd, name, in)) { kfree(hf); kfree(in); return -ENOMEM; }
	return 0;
}

/* memfd_create(MFD_HUGETLB): a file of huge pages with no name, gone with its
 * last close (as ramfs_create_anon for a plain memfd) */
vfs_inode_t *hugetlbfs_create_anon(void)
{
	vfs_inode_t *in = hugetlbfs_inode_alloc(S_IFREG | 0600);
	if (!in) return NULL;
	hugetlbfs_file_t *hf = kmalloc(sizeof(*hf));
	if (!hf) { kfree(in); return NULL; }
	memset(hf, 0, sizeof(*hf));
	in->priv = hf;
	in->fops = &hugetlbfs_fops;
	in->nlink = 0;
	in->deferred_unlink = 1;
	return in;
}

static int hugetlbfs_mkdir(vfs_inode_t *dir, const char *name, mode_t mode)
{
	hugetlbfs_dir_t *hd = dir->priv;
	if (!hd) return -1;
	for (hugetlbfs_entry_t *e = hd->entries; e; e = e->next)
		if (strcmp(e->name, name) == 0) return -EEXIST;

	vfs_inode_t *in = hugetlbfs_inode_alloc(mode | S_IFDIR);
	if (!in) return -ENOMEM;
	hugetlbfs_dir_t *nhd = kmalloc(sizeof(*nhd));
	if (!nhd) { kfree(in); return -ENOMEM; }
	memset(nhd, 0, sizeof(*nhd));
	in->priv = nhd;
	in->fops = &hugetlbfs_dir_fops;

	if (!dir_new_entry(hd, name, in)) { kfree(nhd); kfree(in); return -ENOMEM; }
	dir->nlink++;
	return 0;
}

/* After the last name and the last fd: the file's huge pages go back to the
 * pool (a page still mapped stays until its unmap, by its own reference). */
static void hugetlbfs_evict(vfs_inode_t *in)
{
	if (S_ISREG(in->mode) && in->priv) file_free(in->priv);
	else if (S_ISDIR(in->mode)) kfree(in->priv);
	in->priv = NULL;
	kfree(in);
}

static int hugetlbfs_unlink(vfs_inode_t *dir, const char *name)
{
	hugetlbfs_dir_t *hd = dir->priv;
	if (!hd) return -ENOENT;
	hugetlbfs_entry_t **pp = &hd->entries;
	while (*pp) {
		if (strcmp((*pp)->name, name) == 0) {
			hugetlbfs_entry_t *e = *pp;
			vfs_inode_t *in = e->inode;
			if (S_ISDIR(in->mode) && in->priv && ((hugetlbfs_dir_t *)in->priv)->entries)
				return -ENOTEMPTY;   /* its entries would be lost with it */
			*pp = e->next;
			/* the last name goes, not the file: an fd or a mapping may still use
			 * it (LTP's files are unlinked the moment they are made). It was
			 * freed here, and the next mmap read freed memory: Casper reset. */
			if (S_ISDIR(in->mode)) {
				dir->nlink--;
				in->nlink = 0;
				vfs_inode_orphan(in);
			} else if (in->nlink > 0 && --in->nlink == 0) {
				vfs_inode_orphan(in);
			}
			kfree(e);
			return 0;
		}
		pp = &(*pp)->next;
	}
	return -ENOENT;
}

static int hugetlbfs_readdir(vfs_inode_t *dir, uint32_t idx, vfs_dirent_t *out)
{
	hugetlbfs_dir_t *hd = dir->priv;
	if (!hd) return -1;
	if (idx == 0 || idx == 1) {
		out->ino      = dir->ino;
		out->mode     = dir->mode;
		out->next_off = idx + 1;
		out->name[0]  = '.';
		out->name[1]  = (idx == 1) ? '.' : '\0';
		out->name[2]  = '\0';
		return 0;
	}
	hugetlbfs_entry_t *e = hd->entries;
	for (uint32_t i = 0; i < idx - 2 && e; i++) e = e->next;
	if (!e) return -1;
	out->ino      = e->inode->ino;
	out->mode     = e->inode->mode;
	out->next_off = idx + 1;
	int nlen = 0; while (e->name[nlen] && nlen < 255) nlen++;
	memcpy(out->name, e->name, nlen); out->name[nlen] = '\0';
	return 0;
}

static int hugetlbfs_stat(vfs_inode_t *inode, vfs_stat_t *out)
{
	out->ino   = inode->ino;
	out->mode  = inode->mode;
	out->nlink = inode->nlink ? inode->nlink : 1;
	out->uid   = inode->uid;
	out->gid   = inode->gid;
	out->size  = inode->size;
	out->rdev  = inode->rdev;
	out->atime = inode->atime; out->atime_nsec = inode->atime_nsec;
	out->mtime = inode->mtime; out->mtime_nsec = inode->mtime_nsec;
	out->ctime = inode->ctime; out->ctime_nsec = inode->ctime_nsec;
	return 0;
}

static int hugetlbfs_truncate(vfs_inode_t *inode, off_t len)
{
	if (!S_ISREG(inode->mode)) return -EINVAL;
	hugetlbfs_file_t *hf = inode->priv;
	if (!hf || len < 0) return -EINVAL;
	int r = file_resize(hf, (uint64_t)len);
	if (r != 0) return r;
	inode->size = hf->size;
	return 0;
}

/* The pool is every mount's: a mount without a limit of its own counts nothing */
static int hugetlbfs_statfs(vfs_inode_t *inode, vfs_statfs_t *out)
{
	(void)inode;
	out->bsize   = HUGE_2M_SIZE;
	out->blocks  = 0;
	out->bfree   = 0;
	out->bavail  = 0;
	out->files   = 0;
	out->ffree   = 0;
	out->namelen = 255;
	return 0;
}

static vfs_iops_t hugetlbfs_iops = {
	.lookup   = hugetlbfs_lookup,
	.create   = hugetlbfs_create,
	.mkdir    = hugetlbfs_mkdir,
	.unlink   = hugetlbfs_unlink,
	.evict    = hugetlbfs_evict,
	.readdir  = hugetlbfs_readdir,
	.stat     = hugetlbfs_stat,
	.truncate = hugetlbfs_truncate,
	.statfs   = hugetlbfs_statfs,
};

/* ── mount ───────────────────────────────────────────────── */

int hugetlbfs_mount(vfs_mount_t *mnt, void *data)
{
	(void)data;
	vfs_inode_t *root = hugetlbfs_inode_alloc(S_IFDIR | 0755);
	if (!root) return -1;
	hugetlbfs_dir_t *hd = kmalloc(sizeof(*hd));
	if (!hd) { kfree(root); return -1; }
	memset(hd, 0, sizeof(*hd));
	root->priv = hd;
	root->fops = &hugetlbfs_dir_fops;

	vfs_dentry_t *rd = vfs_dentry_create(NULL, "/", root);
	if (!rd) { kfree(hd); kfree(root); return -1; }
	mnt->root = rd;
	return 0;
}

void hugetlbfs_register(void)
{
	vfs_register_fs("hugetlbfs", hugetlbfs_mount);
}
