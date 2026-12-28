/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/mm/vm.h>
#include <kernel/kprintf.h>
#include <kernel/fs/pagefile.h>
#include <kernel/hal.h>
#include <kernel/proc.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/mmu.h>
#include <kernel/mm/pmm.h>
#include <kernel/lib/string.h>
#include <kernel/cgroup.h>
#include <asm/mmu.h>
#include <kernel/errno.h>

#define FANOUT_BITS 9
#define FANOUT      (1U << FANOUT_BITS)
#define MAX_SIZE    (1ULL << 47)

/* root is a data page at height 0 and an index page above it, so a one-page file
 * costs one page. Index pages count against the cgroup, since sparse writes could
 * otherwise pin unaccounted memory, but not against limit, which is file data.
 *
 * busy serializes everything that changes the file. It sleeps, because copying
 * from user memory can fault. lock only guards the index against readers, who
 * take a page reference under it and copy outside it. */
struct pagefile {
	uint64_t      root;
	int           height;
	int           busy;
	uint64_t      charged;      /* with the cgroup */
	uint64_t      data_bytes;   /* with limit */
	int           shmem;        /* a shmem file: memfd, shared anonymous memory, SysV shm */
	void         *cg;
	const pagefile_limit_t *limit;
	void         *limit_ctx;
	spinlock_t    lock;
	wait_queue_t  waiters;
	vfs_turn_t    turn;         /* of the calls that move its end, over all their pieces */
};

static uint8_t zeroes[PAGE_SIZE];

static void pf_enter(pagefile_t *pf)
{
	uint64_t f = spin_lock_irq(&pf->lock);
	while (pf->busy) {
		sleep_on_locked(&pf->waiters, &pf->lock, f);
		f = spin_lock_irq(&pf->lock);
	}
	pf->busy = 1;
	spin_unlock_irq(&pf->lock, f);
}

static void pf_leave(pagefile_t *pf)
{
	uint64_t f = spin_lock_irq(&pf->lock);
	pf->busy = 0;
	wake_up(&pf->waiters);
	spin_unlock_irq(&pf->lock, f);
}

static uint64_t *slots(uint64_t pa)
{
	return (uint64_t *)PHYS_TO_VIRT(pa);
}

static uint64_t pf_find(pagefile_t *pf, uint64_t idx)
{
	if (idx >> (FANOUT_BITS * pf->height)) return 0;
	uint64_t e = pf->root;
	for (int l = pf->height; l > 0 && e; l--)
		e = slots(e)[(idx >> (FANOUT_BITS * (l - 1))) & (FANOUT - 1)];
	return e;
}

/* Data bytes in every pagefile (ramfs, tmpfs, memfd, SysV shm): /proc/meminfo
 * counts them in Cached, as Linux counts ramfs and shmem pages. Only tmpfs
 * was counted (as Shmem), so the modem, whose root is a ramfs, showed Cached 0
 * for everything it held in files. */
static volatile uint64_t pf_all_data, pf_shmem_data;

uint64_t pagefile_data_total(void) { return __atomic_load_n(&pf_all_data, __ATOMIC_RELAXED); }
/* the part in shmem files (pagefile_set_shmem): meminfo Shmem with tmpfs */
uint64_t pagefile_shmem_total(void) { return __atomic_load_n(&pf_shmem_data, __ATOMIC_RELAXED); }

static void pf_data_add(pagefile_t *pf, int64_t d)
{
	pf->data_bytes += (uint64_t)d;
	__atomic_fetch_add(&pf_all_data, (uint64_t)d, __ATOMIC_RELAXED);
	if (pf->shmem) __atomic_fetch_add(&pf_shmem_data, (uint64_t)d, __ATOMIC_RELAXED);
}

/* pf holds shmem as Linux counts it (Shmem): set before any data goes in */
void pagefile_set_shmem(pagefile_t *pf)
{
	pf_enter(pf);
	if (!pf->shmem) {
		pf->shmem = 1;
		__atomic_fetch_add(&pf_shmem_data, pf->data_bytes, __ATOMIC_RELAXED);
	}
	pf_leave(pf);
}

static void pf_uncharge(pagefile_t *pf, uint64_t n, uint64_t data)
{
	if (pf->limit && data) pf->limit->uncharge(pf->limit_ctx, data);
	pf_data_add(pf, -(int64_t)data);
	if (!n) return;
	cgroup_file_uncharge(pf->cg, (long)n);
	pf->charged -= n;
}

/* What a new page is for: the index, a write's data, a mapping's first touch,
 * or data whose bytes the caller charged with the limit already (fallocate
 * charges the whole range at once, so ENOSPC leaves nothing behind). */
typedef enum { PF_INDEX, PF_WRITE, PF_TOUCH, PF_PAID } pf_use_t;

/* a zeroed, charged page; 0 with *err set when it cannot be had. A data page
 * takes the cache colour of its index, where every mapping of it lands. */
static uint64_t pf_new_page(pagefile_t *pf, int *err, pf_use_t use, uint64_t idx)
{
	int is_data = use != PF_INDEX;
	uint64_t data = is_data ? PAGE_SIZE : 0;
	*err = -28; /* ENOSPC */
	if (pf->limit && (use == PF_WRITE || (use == PF_TOUCH && !pf->limit->reserve)) &&
	    pf->limit->charge(pf->limit_ctx, data) != 0)
		return 0;
	pf_data_add(pf, (int64_t)data);
	if (cgroup_charge_file(&pf->cg, (long)pf->charged, PAGE_SIZE) != 0) {
		pf_uncharge(pf, 0, data);
		return 0;
	}
	pf->charged += PAGE_SIZE;
	uint64_t pa = (uint64_t)(is_data ? pmm_alloc_colour(idx) : buddy_alloc(0));
	if (!pa) { pf_uncharge(pf, PAGE_SIZE, data); return 0; }
	memset((void *)PHYS_TO_VIRT(pa), 0, PAGE_SIZE);
	return pa;
}

static void pf_publish(pagefile_t *pf, uint64_t *slot, uint64_t pa)
{
	uint64_t f = spin_lock_irq(&pf->lock);
	*slot = pa;
	spin_unlock_irq(&pf->lock, f);
}

/* The slot that holds (or will hold) page idx, with the index pages down to it
 * made. Index pages left behind by a failure stay in the tree and go with it. */
static uint64_t *pf_slot(pagefile_t *pf, uint64_t idx, int *err)
{
	while (idx >> (FANOUT_BITS * pf->height)) {
		uint64_t n = 0;
		if (pf->root) {
			n = pf_new_page(pf, err, PF_INDEX, 0);
			if (!n) return NULL;
			slots(n)[0] = pf->root;
		}
		uint64_t f = spin_lock_irq(&pf->lock);
		pf->root = n;
		pf->height++;
		spin_unlock_irq(&pf->lock, f);
	}

	uint64_t *slot = &pf->root;
	for (int l = pf->height; l > 0; l--) {
		if (!*slot) {
			uint64_t n = pf_new_page(pf, err, PF_INDEX, 0);
			if (!n) return NULL;
			pf_publish(pf, slot, n);
		}
		slot = &slots(*slot)[(idx >> (FANOUT_BITS * (l - 1))) & (FANOUT - 1)];
	}
	return slot;
}

static uint64_t pf_get_page(pagefile_t *pf, uint64_t idx, int *err, pf_use_t use)
{
	uint64_t *slot = pf_slot(pf, idx, err);
	if (!slot) return 0;
	if (!*slot) {
		uint64_t n = pf_new_page(pf, err, use, idx);
		if (!n) return 0;
		pf_publish(pf, slot, n);
	}
	return *slot;
}

/* Bytes gone from the tree at or past page first. A data page someone still maps
 * stays in place, zeroed: the mapping must keep seeing the file if it grows back.
 * With all set everything goes and the result counts only what reached the
 * allocator, since a mapped page lives on and is paid for until it is unmapped. */
static uint64_t pf_prune(uint64_t *slot, int level, uint64_t base, uint64_t first, uint64_t last,
                         int all, uint64_t *data)
{
	uint64_t e = *slot;
	if (!e) return 0;
	if (level == 0) {
		if (base < first || base >= last) return 0;   /* a hole's range: pages [first, last) */
		if (!all && paddr_to_page(e)->refcount != 1) {
			memset((void *)PHYS_TO_VIRT(e), 0, PAGE_SIZE);
			return 0;
		}
		*slot = 0;
		*data += PAGE_SIZE;
		return pmm_free((void *)e) || !all ? PAGE_SIZE : 0;
	}

	uint64_t span = 1ULL << (FANOUT_BITS * (level - 1)), gone = 0;
	uint64_t *n = slots(e);
	int empty = 1;
	for (uint32_t i = 0; i < FANOUT; i++) {
		if (n[i] && base + (i + 1) * span > first && base + i * span < last)
			gone += pf_prune(&n[i], level - 1, base + i * span, first, last, all, data);
		if (n[i]) empty = 0;
	}
	if (empty) {
		*slot = 0;
		pmm_free((void *)e);
		gone += PAGE_SIZE;
	}
	return gone;
}

/* a store through a mapping can reach past EOF inside the last page */
static void pf_clear_tail(pagefile_t *pf, uint64_t size)
{
	uint32_t off = (uint32_t)(size & (PAGE_SIZE - 1));
	if (!off) return;
	uint64_t pa = pf_find(pf, size >> PAGE_SHIFT);
	if (pa) memset((uint8_t *)PHYS_TO_VIRT(pa) + off, 0, PAGE_SIZE - off);
}

vfs_turn_t *pagefile_turn(pagefile_t *pf) { return &pf->turn; }

pagefile_t *pagefile_new(const pagefile_limit_t *limit, void *ctx)
{
	pagefile_t *pf = kmalloc(sizeof(*pf));
	if (!pf) return NULL;
	memset(pf, 0, sizeof(*pf));
	pf->limit = limit;
	pf->limit_ctx = ctx;
	pf->lock = (spinlock_t)SPINLOCK_INIT;
	wait_queue_init(&pf->waiters);
	return pf;
}

void pagefile_evict(pagefile_t *pf)
{
	if (pf->height == 0xDEAD) {             /* freed already: say by whom it came again */
		kprintf(KERN_ERR "pagefile: %p evicted twice, via %p %p %p\n", pf, ARCH_RETURN_ADDRESS(0),
		        ARCH_RETURN_ADDRESS(1), ARCH_RETURN_ADDRESS(2));
		return;
	}
	uint64_t data = 0, freed = pf_prune(&pf->root, pf->height, 0, 0, ~0ULL, 1, &data);
	if (pf->limit) pf->limit->uncharge(pf->limit_ctx, pf->data_bytes);
	pf_data_add(pf, -(int64_t)pf->data_bytes);
	cgroup_file_release(pf->cg, (long)freed);
	pf->height = 0xDEAD;
	kfree(pf);
}

ssize_t pagefile_read(vfs_file_t *f, void *buf, size_t len)
{
	pagefile_t *pf = f->inode->priv;
	if (!pf) return 0;
	if (f->pos < 0) return -EINVAL;
	uint64_t pos = (uint64_t)f->pos;
	size_t done = 0;

	while (done < len) {
		uint64_t l = spin_lock_irq(&pf->lock);
		uint64_t size = f->inode->size;
		if (pos >= size) { spin_unlock_irq(&pf->lock, l); break; }
		uint64_t pa = pf_find(pf, pos >> PAGE_SHIFT);
		if (pa) pmm_hold((void *)pa);
		spin_unlock_irq(&pf->lock, l);

		uint32_t off = (uint32_t)(pos & (PAGE_SIZE - 1));
		size_t n = PAGE_SIZE - off;
		if (n > len - done) n = len - done;
		if (n > size - pos) n = (size_t)(size - pos);
		const uint8_t *src = pa ? (uint8_t *)PHYS_TO_VIRT(pa) + off : zeroes;
		long rc = fop_copy_to((uint8_t *)buf + done, src, n);
		if (pa) pmm_free((void *)pa);
		if (rc != 0) {
			if (!done) return -EFAULT;
			break;
		}
		pos  += n;
		done += n;
	}
	f->pos = (off_t)pos;
	return (ssize_t)done;
}

ssize_t pagefile_write(vfs_file_t *f, const void *buf, size_t len)
{
	vfs_inode_t *in = f->inode;
	pagefile_t *pf = in->priv;
	if (!pf) return -1;
	if (!len) return 0;

	pf_enter(pf);
	int err = 0;
	size_t done = 0;
	uint64_t pos = (uint64_t)f->pos;
	if (f->pos < 0) { err = -22; goto out; }
	if (pos >= MAX_SIZE || len > MAX_SIZE - pos) { err = -27; goto out; } /* EFBIG */
	if (pos > in->size) pf_clear_tail(pf, in->size);

	while (done < len) {
		uint64_t pa = pf_find(pf, pos >> PAGE_SHIFT);
		if (!pa) pa = pf_get_page(pf, pos >> PAGE_SHIFT, &err, PF_WRITE);
		if (!pa) break;

		uint32_t off = (uint32_t)(pos & (PAGE_SIZE - 1));
		size_t n = PAGE_SIZE - off;
		if (n > len - done) n = len - done;
		if (fop_copy_from((uint8_t *)PHYS_TO_VIRT(pa) + off, (const uint8_t *)buf + done, n) != 0) {
			err = -14;
			break;
		}
		pos  += n;
		done += n;
		if (pos > in->size) {
			uint64_t l = spin_lock_irq(&pf->lock);
			in->size = pos;
			spin_unlock_irq(&pf->lock, l);
		}
	}
	if (done) {
		f->pos = (off_t)pos;
		int64_t s, ns; ranix_walltime(&s, &ns);
		in->mtime = in->ctime = s;
		in->mtime_nsec = in->ctime_nsec = (uint32_t)ns;
	}
out:
	pf_leave(pf);
	return done ? (ssize_t)done : err;
}

/* The page at off that the file holds, with a reference for a mapping, or 0; lock
 * held. As for a reader: what leaves the tree leaves it under lock, and a page
 * that somebody holds by then stays the file's (pf_prune). */
static uint64_t pf_take(pagefile_t *pf, const vfs_inode_t *in, off_t off)
{
	uint64_t pa = off >= 0 && (uint64_t)off < in->size ? pf_find(pf, (uint64_t)off >> PAGE_SHIFT) : 0;
	if (pa) pmm_hold((void *)pa);
	return pa;
}

/* Hand the generic mmap path the file's own page covering off, with a reference
 * for the mapping. A hole gets its page now: mappings are built eagerly and stores
 * through them must land in the file. Past EOF returns 0 (EINVAL). */
uint64_t pagefile_mmap(vfs_file_t *f, off_t off)
{
	vfs_inode_t *in = f->inode;
	pagefile_t *pf = in->priv;
	if (!pf || off < 0) return 0;

	/* most are there already, and need no turn among the file's writers */
	uint64_t l = spin_lock_irq(&pf->lock), pa = pf_take(pf, in, off);
	spin_unlock_irq(&pf->lock, l);
	if (pa) return pa;

	pf_enter(pf);
	int err;
	if ((uint64_t)off < in->size) {
		uint64_t idx = (uint64_t)off >> PAGE_SHIFT;
		pa = pf_find(pf, idx);
		if (!pa) pa = pf_get_page(pf, idx, &err, PF_TOUCH);
		if (pa) pmm_hold((void *)pa);
	}
	pf_leave(pf);
	return pa;
}

/* The page a fault wants (mmap_page fop, mm/vm.c fault_file), as Linux's
 * shmem_fault: the file's own page, so MAP_SHARED stores are the file's and
 * read() sees them; MAP_PRIVATE maps it read-only and copies on write. The
 * mapping holds the file, so a page past the end is SIGBUS and a truncate takes
 * mapped pages away. The eager fop (pagefile_mmap) mapped every page at mmap
 * time into a VMA without the file: a mapping reaching past the end was
 * EINVAL, and neither SIGBUS nor truncate worked on tmpfs. */
uint64_t pagefile_mmap_page(vfs_file_t *f, off_t off, int shared_write)
{
	(void)shared_write;
	return pagefile_mmap(f, off);
}

/* The pages of a fault's window that the file holds (mmap_pages fop) */
int pagefile_mmap_pages(vfs_file_t *f, const off_t *offs, int n, uint64_t *phys)
{
	vfs_inode_t *in = f->inode;
	pagefile_t *pf = in->priv;
	int got = 0;
	if (!pf) { for (int i = 0; i < n; i++) phys[i] = 0; return 0; }
	uint64_t l = spin_lock_irq(&pf->lock);
	for (int i = 0; i < n; i++) got += (phys[i] = pf_take(pf, in, offs[i])) != 0;
	spin_unlock_irq(&pf->lock, l);
	return got;
}

/* fallocate(PUNCH_HOLE): the bytes [off, off+len) read as zeros from now on,
 * and the whole pages among them go back (a mapped one is zeroed in place, as
 * truncate does); the size stays. Ranix could not punch a hole on tmpfs or a
 * memfd (EOPNOTSUPP: LTP memfd_create01). */
/* st_blocks: the data pages the file holds */
uint64_t pagefile_alloc_bytes(vfs_inode_t *in)
{
	pagefile_t *pf = in->priv;
	return pf ? __atomic_load_n(&pf->data_bytes, __ATOMIC_RELAXED) : 0;
}

#define PF_NONE (~0ULL)

/* The first page index at or past start that holds a page (want 1) or none
 * (want 0), under the node at slot e of the given level covering base onward;
 * PF_NONE when the subtree has no such index. Empty subtrees are skipped whole,
 * so a sparse file is not walked page by page. */
static uint64_t pf_next(uint64_t e, int level, uint64_t base, uint64_t start, int want)
{
	uint64_t span = 1ULL << (FANOUT_BITS * level);   /* pages under this node */
	if (!e) return want ? PF_NONE : (start > base ? start : base);
	/* a leaf is exactly page base: a start past it is past this subtree (at the
	 * root of a one-page file it read as data at every index, so fallocate
	 * counted a whole range present and reserved nothing) */
	if (level == 0) return start > base ? (want ? PF_NONE : start) : (want ? base : PF_NONE);
	uint64_t cs = span >> FANOUT_BITS;
	uint32_t i = start > base ? (uint32_t)((start - base) / cs) : 0;
	for (; i < FANOUT; i++) {
		uint64_t r = pf_next(slots(e)[i], level - 1, base + i * cs, start, want);
		if (r != PF_NONE) return r;
	}
	return PF_NONE;
}

/* lseek SEEK_DATA / SEEK_HOLE on a pagefile, as Linux's shmem_file_llseek: page
 * granular, a hole runs to EOF at the latest (EOF is a hole), and an offset at
 * or past EOF is ENXIO. */
off_t pagefile_seek_data(vfs_inode_t *in, off_t off, int hole)
{
	pagefile_t *pf = in->priv;
	uint64_t size = in->size;
	if (off < 0 || (uint64_t)off >= size) return -ENXIO;
	if (!pf) return hole ? (off_t)size : off;
	uint64_t start = (uint64_t)off >> PAGE_SHIFT, idx;
	uint64_t l = spin_lock_irq(&pf->lock);
	if (start >> (FANOUT_BITS * pf->height))   /* past what the tree covers: all hole */
		idx = hole ? start : PF_NONE;
	else
		idx = pf_next(pf->root, pf->height, 0, start, !hole);
	/* data up to the end of what the tree covers: the hole starts there */
	if (hole && idx == PF_NONE && FANOUT_BITS * pf->height < 64)
		idx = 1ULL << (FANOUT_BITS * pf->height);
	spin_unlock_irq(&pf->lock, l);
	if (hole) {
		uint64_t at = idx == PF_NONE ? size : idx << PAGE_SHIFT;
		if (at < (uint64_t)off) at = (uint64_t)off;
		return (off_t)(at < size ? at : size);
	}
	if (idx == PF_NONE || (idx << PAGE_SHIFT) >= size) return -ENXIO;
	uint64_t at = idx << PAGE_SHIFT;
	return (off_t)(at > (uint64_t)off ? at : (uint64_t)off);
}

int pagefile_punch(vfs_inode_t *in, uint64_t off, uint64_t len)
{
	pagefile_t *pf = in->priv;
	if (!pf) return -EINVAL;
	pf_enter(pf);
	uint64_t end = off + len < in->size ? off + len : in->size;
	if (off < end) {
		/* the partial pages at either edge: their bytes only */
		uint64_t a = off, b = end;
		while (a < b) {
			uint64_t pg = a >> PAGE_SHIFT, pend = (pg + 1) << PAGE_SHIFT;
			uint64_t to = pend < b ? pend : b;
			if (a & (PAGE_SIZE - 1) || to - a < PAGE_SIZE) {
				uint64_t pa = pf_find(pf, pg);
				if (pa) memset((uint8_t *)PHYS_TO_VIRT(pa) + (a & (PAGE_SIZE - 1)), 0, to - a);
			}
			a = to;
		}
		uint64_t first = (off + PAGE_SIZE - 1) >> PAGE_SHIFT, last = end >> PAGE_SHIFT;
		if (first < last) {   /* whole pages: out of the tree */
			uint64_t data = 0, gone = 0;
			uint64_t l = spin_lock_irq(&pf->lock);
			if (first < 1ULL << (FANOUT_BITS * pf->height) || pf->height == 0)
				gone = pf_prune(&pf->root, pf->height, 0, first, last, 0, &data);
			if (!pf->root) pf->height = 0;
			spin_unlock_irq(&pf->lock, l);
			pf_uncharge(pf, gone, data);
		}
	}
	pf_leave(pf);
	return 0;
}

/* Data pages of [first, last) already in the tree. Only the present pages are
 * visited, so a huge sparse range costs what the file holds, not its length. */
static uint64_t pf_count_present(pagefile_t *pf, uint64_t first, uint64_t last)
{
	uint64_t n = 0, idx = first;
	unsigned shift = FANOUT_BITS * pf->height;
	if (shift < 64) {
		uint64_t cover = 1ULL << shift;   /* pages the tree spans; at height 0 the root is page 0 */
		if (first >= cover) return 0;
		if (last > cover) last = cover;   /* pf_next does not bound its index to the tree */
	}
	while (idx < last) {
		uint64_t r = pf_next(pf->root, pf->height, 0, idx, 1);
		if (r == PF_NONE || r >= last) break;
		n++;
		idx = r + 1;
	}
	return n;
}

/* How many of its pages [first, last) the file holds; a hole has none until it is
 * written or mapped. One index page at a time under the lock, so a large file
 * keeps nobody waiting. */
uint64_t pagefile_present(vfs_inode_t *in, uint64_t first, uint64_t last)
{
	pagefile_t *pf = in->priv;
	uint64_t n = 0;
	while (pf && first < last) {
		uint64_t l = spin_lock_irq(&pf->lock);
		uint64_t i = first >> (FANOUT_BITS * pf->height) ? PF_NONE : pf_next(pf->root, pf->height, 0, first, 1);
		uint64_t end = i | (FANOUT - 1);
		if (i < last) n += pf_count_present(pf, i, end < last ? end + 1 : last);
		spin_unlock_irq(&pf->lock, l);
		if (i >= last || end >= last) break;
		first = end + 1;
	}
	return n;
}

/* Pages of a chain not yet in the tree go back, and with them the limit and
 * cgroup charges taken for them. spare: pages charged to the limit but never
 * allocated. */
static void pf_chain_drop(pagefile_t *pf, uint64_t chain, uint64_t spare)
{
	while (chain) {
		uint64_t next = *(uint64_t *)PHYS_TO_VIRT(chain);
		pmm_free((void *)chain);
		pf_uncharge(pf, PAGE_SIZE, PAGE_SIZE);
		chain = next;
	}
	if (pf->limit && spare) pf->limit->uncharge(pf->limit_ctx, spare * PAGE_SIZE);
}

/* fallocate(mode 0 / KEEP_SIZE), as Linux's shmem_fallocate: every page of
 * [off, off+len) that is a hole gets a zeroed page, charged against the limit
 * (tmpfs size=), so a full filesystem is ENOSPC instead of a success that
 * reserved nothing. All or nothing, which is what Linux's undo of its partial
 * work comes to: the pages are first charged as one amount and taken into a
 * chain nobody can see, and only when all of them exist are they put into the
 * tree (the index pages that needs are made before the first one goes in, and
 * an index page left over by a failure is harmless). KEEP_SIZE leaves i_size,
 * the pages past it are dropped by the next shrinking truncate. */
int pagefile_fallocate(vfs_inode_t *in, int mode, uint64_t off, uint64_t len)
{
	pagefile_t *pf = in->priv;
	if (!pf) return -EINVAL;
	if (off >= MAX_SIZE || len > MAX_SIZE - off) return -EFBIG;
	uint64_t end = off + len, first = off >> PAGE_SHIFT, last = (end + PAGE_SIZE - 1) >> PAGE_SHIFT;
	int err = -ENOSPC;

	pf_enter(pf);
	uint64_t missing = (last - first) - pf_count_present(pf, first, last), chain = 0, got = 0;
	if (missing && pf->limit && pf->limit->charge(pf->limit_ctx, missing * PAGE_SIZE) != 0) goto out;

	for (; got < missing; got++) {
		uint64_t pa = pf_new_page(pf, &err, PF_PAID, first);
		if (!pa) { pf_chain_drop(pf, chain, missing - got - 1); goto out; }
		*(uint64_t *)PHYS_TO_VIRT(pa) = chain;
		chain = pa;
	}
	for (uint64_t i = first; i < last; i++) {   /* the index pages, before anything is visible */
		if (!pf_find(pf, i) && !pf_slot(pf, i, &err)) { pf_chain_drop(pf, chain, 0); goto out; }
	}
	if (end > in->size && !(mode & 1)) pf_clear_tail(pf, in->size);
	for (uint64_t i = first; i < last && chain; i++) {
		uint64_t *slot = pf_slot(pf, i, &err);
		if (!slot || *slot) continue;
		uint64_t pa = chain;
		chain = *(uint64_t *)PHYS_TO_VIRT(pa);
		*(uint64_t *)PHYS_TO_VIRT(pa) = 0;   /* the link was the only thing in the page */
		pf_publish(pf, slot, pa);
	}
	err = 0;
	if (missing || (end > in->size && !(mode & 1))) {
		int64_t s, ns; ranix_walltime(&s, &ns);
		in->mtime = in->ctime = s;
		in->mtime_nsec = in->ctime_nsec = (uint32_t)ns;
	}
	if (end > in->size && !(mode & 1)) {
		uint64_t l = spin_lock_irq(&pf->lock);
		in->size = end;
		spin_unlock_irq(&pf->lock, l);
	}
out:
	pf_leave(pf);
	return err;
}

int pagefile_truncate(vfs_inode_t *in, off_t len)
{
	pagefile_t *pf = in->priv;
	if (!pf || len < 0) return -EINVAL;
	if ((uint64_t)len > MAX_SIZE) return -EFBIG;
	uint64_t newlen = (uint64_t)len;

	pf_enter(pf);
	if (newlen > in->size) {
		pf_clear_tail(pf, in->size);
		uint64_t l = spin_lock_irq(&pf->lock);
		in->size = newlen;
		spin_unlock_irq(&pf->lock, l);
	} else if (newlen < in->size) {
		uint64_t first = (newlen + PAGE_SIZE - 1) >> PAGE_SHIFT, gone = 0, data = 0;
		uint64_t l = spin_lock_irq(&pf->lock);
		in->size = newlen;
		if (first < 1ULL << (FANOUT_BITS * pf->height))
			gone = pf_prune(&pf->root, pf->height, 0, first, ~0ULL, 0, &data);
		if (!pf->root) pf->height = 0;
		spin_unlock_irq(&pf->lock, l);
		pf_uncharge(pf, gone, data);
		pf_clear_tail(pf, newlen);
	}
	pf_leave(pf);
	return 0;
}

int pagefile_open(vfs_inode_t *inode, vfs_file_t *file, int flags)
{
	if ((flags & O_TRUNC) && inode->priv) {
		uint64_t was = inode->size;
		if (was && vfs_seal_resize(inode, 0)) return -EPERM;   /* a memfd sealed against shrinking */
		int r = pagefile_truncate(inode, 0);
		if (r) return r;
		if (was) vm_unmap_file_beyond(inode, 0);   /* mapped pages go, as truncate(2) */
	}
	/* O_APPEND leaves the position at 0 until a write, which goes to the end
	 * and moves it there (as Linux; it was put at the end here, LTP open12) */
	return 0;
}
