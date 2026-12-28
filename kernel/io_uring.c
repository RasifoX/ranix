/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* io_uring(7) — Linux 5.1+ async I/O submission/completion rings.
 *
 * SQ ring, CQ ring and the SQE array are kernel-allocated pages that userspace
 * mmaps via the ring fd. Both sides reach the pages as normal write-back memory:
 * userspace's mmap goes through a cacheable file mmap fop and the kernel uses the
 * direct map. Matching attributes keep the lock-free head/tail protocol coherent
 * on aarch64 (Normal-NC vs cached aliasing is not). An ioremap() alias per ring
 * would spend the fixed ioremap window, which is never given back, so any user
 * could exhaust it.
 *
 * Submission is synchronous-at-enter: io_uring_enter() drains the SQ, runs each
 * op against the existing vfs/socket paths, and posts the CQE before returning.
 * The ring mechanics are real; true async offload to a worker is follow-up. */

#include <kernel/io_uring.h>
#include <kernel/proc.h>
#include <kernel/vfs.h>
#include <kernel/hal.h>
#include <kernel/sync.h>
#include <kernel/kprintf.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/vm.h>
#include <kernel/mm/mmu.h>
#include <kernel/lib/string.h>
#include <kernel/board.h>
#include <kernel/mm/pmm.h>
#include <kernel/errno.h>
#include <kernel/poll.h>

#define IORING_MAX_ENTRIES 4096
#define UIO_MAXIOV   1024         /* Linux's vector limit */
#define MAX_RW_COUNT 0x7ffff000   /* Linux's: INT_MAX & PAGE_MASK, one I/O's most */

/* A transfer is cut to MAX_RW_COUNT, as Linux's rw_verify_area: a CQE's res
 * is an int32, and a u32 length past it came back negative. */
static size_t rw_count(uint32_t len) { return len < MAX_RW_COUNT ? len : MAX_RW_COUNT; }

/* One ordered struct per ring fd. The three regions are laid out so the SQ and
 * CQ rings can share a page (FEAT_SINGLE_MMAP); the SQE array is its own page. */
typedef struct io_ring {
	uint32_t sq_entries;
	uint32_t cq_entries;
	uint32_t sq_mask;
	uint32_t cq_mask;

	void    *ring_phys;   /* buddy block: SQ ring header + array, then CQ ring */
	void    *sqes_phys;   /* buddy block: io_uring_sqe[sq_entries] */
	uint32_t ring_order;
	uint32_t sqes_order;

	uint8_t *ring;        /* direct-map address of ring_phys */
	struct io_uring_sqe *sqes; /* direct-map address of sqes_phys */

	/* pointers into *ring (the layout userspace sees via the offsets struct) */
	volatile uint32_t *sq_head, *sq_tail, *sq_dropped, *sq_array, *sq_flags;
	volatile uint32_t *cq_head, *cq_tail, *cq_overflow, *cq_flags;
	struct io_uring_cqe *cqes;

	uint32_t sq_local_head; /* last SQ index the kernel consumed */

	spinlock_t   lock;      /* serializes enter() on this ring */
	wait_queue_t cq_wait;   /* waiters in io_uring_enter(GETEVENTS) */

	/* IORING_REGISTER_BUFFERS: the user ranges READ_FIXED/WRITE_FIXED may use.
	 * Ops run synchronously in the submitter, so the ranges are checked, not
	 * pinned. IORING_REGISTER_FILES: a reference on each file, the fd of an
	 * IOSQE_FIXED_FILE SQE being an index here. Both under reg_lock (register
	 * against enter on another thread). */
	spinlock_t reg_lock;
	struct io_reg_buf { uint64_t base, len; } *bufs;
	uint32_t   nbufs;
	vfs_file_t **files;
	uint32_t   nfiles;
} io_ring_t;

#define IORING_MAX_REG_BUFFERS (1U << 14)   /* Linux's */
#define IORING_MAX_FIXED_FILES (1U << 15)

static void reg_drop_files(io_ring_t *r)
{
	uint64_t l = spin_lock_irq(&r->reg_lock);
	vfs_file_t **files = r->files;
	uint32_t n = r->nfiles;
	r->files = NULL;
	r->nfiles = 0;
	spin_unlock_irq(&r->reg_lock, l);
	for (uint32_t i = 0; i < n; i++) if (files[i]) fput(files[i]);
	kfree(files);
}

static void reg_drop_bufs(io_ring_t *r)
{
	uint64_t l = spin_lock_irq(&r->reg_lock);
	struct io_reg_buf *b = r->bufs;
	r->bufs = NULL;
	r->nbufs = 0;
	spin_unlock_irq(&r->reg_lock, l);
	kfree(b);
}

/* round x up to a power of two (x in 1..IORING_MAX_ENTRIES) */
static uint32_t roundup_pow2(uint32_t x)
{
	uint32_t p = 1;
	while (p < x) p <<= 1;
	return p;
}

static int order_for(size_t bytes)
{
	int order = 0;
	size_t pages = (bytes + PAGE_SIZE - 1) / PAGE_SIZE;
	while ((1u << order) < pages) order++;
	return order;
}

static void io_ring_free(io_ring_t *r)
{
	if (!r) return;
	reg_drop_files(r);
	reg_drop_bufs(r);
	/* The ring holds one reference on each of its pages and every user
	 * mapping one more (io_ring_mmap), as Linux's ring pages: a page goes back
	 * when the ring and the last mapping of it are both gone. */
	if (r->ring_phys) pmm_free_block((uint64_t)r->ring_phys, (int)r->ring_order);
	if (r->sqes_phys) pmm_free_block((uint64_t)r->sqes_phys, (int)r->sqes_order);
	kfree(r);
}

static int io_ring_close(vfs_file_t *f)
{
	io_ring_free((io_ring_t *)f->priv);
	f->priv = NULL;
	return 0;
}

/* mmap fop: hand back the physical page backing the requested ring offset so
 * sys_mmap can map it into userspace, with a reference that is the mapping's:
 * unmap and exit drop it. */
static uint64_t io_ring_page(uint64_t pa)
{
	pmm_hold((void *)pa);
	return pa;
}

static uint64_t io_ring_mmap(vfs_file_t *f, off_t off)
{
	io_ring_t *r = (io_ring_t *)f->priv;
	if (!r) return 0;
	uint64_t o = (uint64_t)off;
	if (o >= IORING_OFF_SQES) {
		uint64_t d = o - IORING_OFF_SQES;
		if (d >= ((uint64_t)1 << (r->sqes_order + PAGE_SHIFT))) return 0;
		return io_ring_page((uint64_t)r->sqes_phys + d);
	}
	/* SQ and CQ rings live in the same block; CQ just sits at a higher offset
	 * inside it but userspace addresses it via IORING_OFF_CQ_RING. Both map to
	 * the start of ring_phys (single-mmap), offset applied by the cq_off. */
	uint64_t d = (o >= IORING_OFF_CQ_RING) ? (o - IORING_OFF_CQ_RING) : o;
	if (d >= ((uint64_t)1 << (r->ring_order + PAGE_SHIFT))) return 0;
	return io_ring_page((uint64_t)r->ring_phys + d);
}

/* Readable with a completion to take, writable with room for a submission. The
 * program moves two of the four indexes itself, in the memory it shares. */
static int io_ring_poll(vfs_file_t *f)
{
	io_ring_t *r = (io_ring_t *)f->priv;
	int bits = 0;
	if (*r->cq_tail != *r->cq_head) bits |= POLLIN_SET;
	if (*r->sq_tail - *r->sq_head < r->sq_entries) bits |= POLLOUT_SET;
	return bits;
}
static struct poll_src *io_ring_poll_src(vfs_file_t *f) { return &((io_ring_t *)f->priv)->cq_wait; }

static vfs_fops_t io_ring_fops = {
	.anon_name = "[io_uring]",
	.poll  = io_ring_poll,
	.poll_src = io_ring_poll_src,
	.close = io_ring_close,
	.mmap  = io_ring_mmap,
	.mmap_cacheable  = 1,
};

static vfs_iops_t io_ring_iops = { 0 };

long io_uring_setup(uint32_t entries, struct io_uring_params *uparams)
{
	struct io_uring_params p;
	if (copy_from_user(&p, uparams, sizeof(p)) != 0) return -EFAULT;
	if (entries == 0 || entries > IORING_MAX_ENTRIES) return -EINVAL;
	/* No flags supported yet (no SQPOLL/IOPOLL/CQSIZE); reject the rest so a
	 * caller relying on them fails loudly rather than silently degrading. */
	if (p.flags != 0) return -EINVAL;
	for (int i = 0; i < 4; i++) if (((uint32_t *)&p.resv)[i]) return -EINVAL;

	uint32_t sq = roundup_pow2(entries);
	uint32_t cq = sq * 2;   /* Linux default: CQ twice the SQ */

	io_ring_t *r = kmalloc(sizeof(*r));
	if (!r) return -ENOMEM;
	memset(r, 0, sizeof(*r));
	r->sq_entries = sq;
	r->cq_entries = cq;
	r->sq_mask    = sq - 1;
	r->cq_mask    = cq - 1;
	r->lock       = (spinlock_t)SPINLOCK_INIT;
	r->reg_lock   = (spinlock_t)SPINLOCK_INIT;
	wait_queue_init(&r->cq_wait);

	/* Ring block layout (single mmap region):
	 *   [0]            sq_head,sq_tail,sq_ring_mask,sq_ring_entries,sq_flags,
	 *                  sq_dropped   (the SQ header — we place fields by hand)
	 *   [cq base]      cq_head,cq_tail,...               (CQ header)
	 *   sq array       uint32_t[sq]                      (SQ index → SQE slot)
	 *   cqes           io_uring_cqe[cq] */
	uint32_t sq_off_head     = 0;
	uint32_t sq_off_tail     = 64;
	uint32_t sq_off_mask     = 128;
	uint32_t sq_off_entries  = 132;
	uint32_t sq_off_flags    = 136;
	uint32_t sq_off_dropped  = 140;
	uint32_t sq_off_array    = 256;
	uint32_t cq_base         = sq_off_array + sq * sizeof(uint32_t);
	cq_base = (cq_base + 63) & ~63u;
	uint32_t cq_off_head     = cq_base + 0;
	uint32_t cq_off_tail     = cq_base + 64;
	uint32_t cq_off_mask     = cq_base + 128;
	uint32_t cq_off_entries  = cq_base + 132;
	uint32_t cq_off_overflow = cq_base + 136;
	uint32_t cq_off_flags    = cq_base + 140;
	uint32_t cq_off_cqes     = cq_base + 256;
	size_t   ring_bytes      = cq_off_cqes + cq * sizeof(struct io_uring_cqe);

	/* Each block at least as big as the cache's colour span, so it starts at
	 * colour 0 and page i has colour i, the colour of the offset userspace maps
	 * it at (IORING_OFF_* are multiples of it): on an aliasing D-cache (mips)
	 * a lone page of any colour left the kernel and the process each looking
	 * at their own cache lines, and io_uring_enter waited for SQEs it never saw. */
	int colour_order = __builtin_ctz(pmm_colours());
	r->ring_order = order_for(ring_bytes);
	r->sqes_order = order_for(sq * sizeof(struct io_uring_sqe));
	if (r->ring_order < colour_order) r->ring_order = colour_order;
	if (r->sqes_order < colour_order) r->sqes_order = colour_order;
	r->ring_phys  = buddy_alloc(r->ring_order);
	r->sqes_phys  = buddy_alloc(r->sqes_order);
	if (!r->ring_phys || !r->sqes_phys) { io_ring_free(r); return -ENOMEM; }

	memset((void *)PHYS_TO_VIRT((uint64_t)r->ring_phys), 0, (size_t)PAGE_SIZE << r->ring_order);
	memset((void *)PHYS_TO_VIRT((uint64_t)r->sqes_phys), 0, (size_t)PAGE_SIZE << r->sqes_order);

	r->ring = (uint8_t *)PHYS_TO_VIRT((uint64_t)r->ring_phys);
	r->sqes = (struct io_uring_sqe *)PHYS_TO_VIRT((uint64_t)r->sqes_phys);

	r->sq_head    = (volatile uint32_t *)(r->ring + sq_off_head);
	r->sq_tail    = (volatile uint32_t *)(r->ring + sq_off_tail);
	r->sq_dropped = (volatile uint32_t *)(r->ring + sq_off_dropped);
	r->sq_flags   = (volatile uint32_t *)(r->ring + sq_off_flags);
	r->sq_array   = (volatile uint32_t *)(r->ring + sq_off_array);
	r->cq_head    = (volatile uint32_t *)(r->ring + cq_off_head);
	r->cq_tail    = (volatile uint32_t *)(r->ring + cq_off_tail);
	r->cq_overflow= (volatile uint32_t *)(r->ring + cq_off_overflow);
	r->cq_flags   = (volatile uint32_t *)(r->ring + cq_off_flags);
	r->cqes       = (struct io_uring_cqe *)(r->ring + cq_off_cqes);
	*(volatile uint32_t *)(r->ring + sq_off_mask)    = r->sq_mask;
	*(volatile uint32_t *)(r->ring + sq_off_entries) = sq;
	*(volatile uint32_t *)(r->ring + cq_off_mask)    = r->cq_mask;
	*(volatile uint32_t *)(r->ring + cq_off_entries) = cq;

	vfs_inode_t *inode = kmalloc(sizeof(*inode));
	vfs_file_t  *file  = kmalloc(sizeof(*file));
	if (!inode || !file) { kfree(inode); kfree(file); io_ring_free(r); return -ENOMEM; }
	memset(inode, 0, sizeof(*inode));
	/* no file type, as Linux's anon inodes (and Ranix's eventfd): typed as a
	 * regular file, the ring took readahead, fstat called it one */
	inode->mode = 0600;
	inode->fops = &io_ring_fops;
	inode->iops = &io_ring_iops;
	/* cached=0: fput() frees this inode when the last fd ref drops, which is
	 * also where io_ring_close() reclaims the ring pages. */
	memset(file, 0, sizeof(*file));
	file->flags    = O_RDWR;
	file->priv     = r;

	p.sq_entries = sq;
	p.cq_entries = cq;
	p.features   = IORING_FEAT_SINGLE_MMAP;
	p.sq_off = (struct io_sqring_offsets){
		.head = sq_off_head, .tail = sq_off_tail, .ring_mask = sq_off_mask,
		.ring_entries = sq_off_entries, .flags = sq_off_flags,
		.dropped = sq_off_dropped, .array = sq_off_array };
	p.cq_off = (struct io_cqring_offsets){
		.head = cq_off_head, .tail = cq_off_tail, .ring_mask = cq_off_mask,
		.ring_entries = cq_off_entries, .overflow = cq_off_overflow,
		.cqes = cq_off_cqes, .flags = cq_off_flags };
	int fd = copy_to_user(uparams, &p, sizeof(p)) != 0 ? -EFAULT : fd_alloc_own(file, inode, 0);
	if (fd < 0) { kfree(file); kfree(inode); io_ring_free(r); }
	return fd;
}

/* Post one completion. The CQ has cq_entries slots; if userspace hasn't reaped
 * and it's full, bump the overflow counter and drop. */
static void cqe_post(io_ring_t *r, uint64_t user_data, int32_t res)
{
	uint32_t tail = *r->cq_tail;
	uint32_t head = *r->cq_head;
	if (tail - head >= r->cq_entries) { (*r->cq_overflow)++; return; }
	struct io_uring_cqe *c = &r->cqes[tail & r->cq_mask];
	c->user_data = user_data;
	c->res       = res < 0 ? -arch_errno_value(-res) : res;   /* a -errno, as the ABI numbers it */
	c->flags     = 0;
	__sync_synchronize();      /* fill the CQE before publishing the new tail */
	*r->cq_tail = tail + 1;
}

/* Run one SQE synchronously against the file/socket layer and return the result
 * to place in res. user_data is copied straight to the CQE by the caller. */
/* The access-mode gate of vfs_read/vfs_write: only vfs_open files have a real one */
static int sqe_badmode(const vfs_file_t *f, int refused)
{
	mode_t m = f->inode->mode;
	return (S_ISREG(m) || S_ISBLK(m) || S_ISCHR(m)) && (f->flags & 3) == refused;
}

/* The SQE's file, with a reference: a registered one for IOSQE_FIXED_FILE
 * (its fd an index; Ranix took the index for an fd number and acted on
 * whatever file that was), else the submitter's fd. */
static vfs_file_t *sqe_file(io_ring_t *r, const struct io_uring_sqe *s)
{
	if (!(s->flags & IOSQE_FIXED_FILE)) return fget(task_current()->fds, s->fd);
	vfs_file_t *f = NULL;
	uint64_t l = spin_lock_irq(&r->reg_lock);
	if (s->fd >= 0 && (uint32_t)s->fd < r->nfiles) f = r->files[s->fd];
	if (f) atomic_fetch_add32((volatile uint32_t *)&f->refcount, 1);
	spin_unlock_irq(&r->reg_lock, l);
	return f;
}

/* READ_FIXED / WRITE_FIXED: [addr, addr+len) must lie in registered buffer
 * buf_index (Linux: EFAULT otherwise, and with none registered) */
static int sqe_fixed_ok(io_ring_t *r, const struct io_uring_sqe *s)
{
	int ok = 0;
	uint64_t l = spin_lock_irq(&r->reg_lock);
	if (s->buf_index < r->nbufs) {
		const struct io_reg_buf *b = &r->bufs[s->buf_index];
		ok = s->addr >= b->base && s->addr - b->base <= b->len && s->len <= b->len - (s->addr - b->base);
	}
	spin_unlock_irq(&r->reg_lock, l);
	return ok;
}

static int32_t sqe_execute(io_ring_t *r, const struct io_uring_sqe *s)
{

	/* The file ops trust f->pos, which lseek keeps non-negative. An SQE sets it
	 * straight from user memory, and a negative one indexes /proc's scratch
	 * buffers and the page files backwards. -1 alone means "current position". */
	if (s->opcode != IORING_OP_NOP && s->off != (uint64_t)-1 && (int64_t)s->off < 0)
		return -EINVAL;

	switch (s->opcode) {
	case IORING_OP_NOP:
		return 0;

	case IORING_OP_READ_FIXED:
	case IORING_OP_WRITE_FIXED:
		if (!sqe_fixed_ok(r, s)) return -EFAULT;
		if (s->opcode == IORING_OP_WRITE_FIXED) goto write;
		/* fall through: a READ into the registered range */
	case IORING_OP_READ:
	case IORING_OP_RECV: {
		void *buf = (void *)(uintptr_t)s->addr;
		if (!access_ok(buf, s->len)) return -EFAULT;
		vfs_file_t *f = sqe_file(r, s);
		if (!f) return -EBADF;
		int32_t res;
		if (sqe_badmode(f, O_WRONLY)) { res = -9; }   /* as read(2) */
		else if (!f->inode->fops || !f->inode->fops->read) { res = -22; }
		else {
			vfs_file_t tmp = *f;
			/* off==-1 means "use the file's current position" (Linux) */
			int positioned = s->opcode != IORING_OP_RECV;
			if (positioned && s->off != (uint64_t)-1) tmp.pos = (off_t)s->off;
			res = (int32_t)f->inode->fops->read(&tmp, buf, rw_count(s->len));
			if (positioned && s->off == (uint64_t)-1 && res > 0) f->pos = tmp.pos;
		}
		fput(f);
		return res;
	}

	case IORING_OP_WRITE:
	case IORING_OP_SEND:
	write: {
		const void *buf = (const void *)(uintptr_t)s->addr;
		if (!access_ok(buf, s->len)) return -EFAULT;
		vfs_file_t *f = sqe_file(r, s);
		if (!f) return -EBADF;
		/* write(2)'s checks, as Linux's io_write (rw_verify_area and
		 * generic_write_checks): at the file's position for off -1 or a SEND */
		off_t at = (off_t)s->off;
		int here = s->opcode == IORING_OP_SEND || s->off == (uint64_t)-1;
		int rwf = s->opcode == IORING_OP_SEND ? 0 : (int)s->rw_flags;   /* a SEND has MSG_ flags there */
		int32_t res = vfs_rwf_refused(f, rwf);
		if (!res) {
			vfs_file_t c, *w = vfs_rwf_file(f, rwf, &c);
			res = (int32_t)vfs_file_write(w, buf, rw_count(s->len), here ? NULL : &at);
			if (w != f && here) f->pos = w->pos;
			res = (int32_t)vfs_rwf_synced(f, res, rwf);
		}
		fput(f);
		return res;
	}

	case IORING_OP_READV:
	case IORING_OP_WRITEV: {
		const struct { void *base; size_t len; } *uiov =
			(const void *)(uintptr_t)s->addr;
		/* at most UIO_MAXIOV vectors, as Linux's import_iovec (EINVAL); a
		 * u32 count times the vector size also wrapped on 32-bit */
		if (s->len > UIO_MAXIOV) return -EINVAL;
		if (!access_ok(uiov, (size_t)s->len * sizeof(*uiov))) return -EFAULT;
		vfs_file_t *f = sqe_file(r, s);
		if (!f) return -EBADF;
		int is_write = (s->opcode == IORING_OP_WRITEV);
		vfs_fops_t *fo = f->inode->fops;
		int32_t total = 0, res = 0;
		if (!fo || (is_write ? !fo->write : !fo->read)) { fput(f); return -EINVAL; }
		if (sqe_badmode(f, is_write ? O_RDONLY : O_WRONLY)) { fput(f); return -EBADF; }
		int rwf = is_write ? (int)s->rw_flags : 0;
		if ((res = vfs_rwf_refused(f, rwf))) { fput(f); return res; }
		vfs_file_t tmp = *f, *w = vfs_rwf_file(f, rwf, &tmp);
		int here = s->off == (uint64_t)-1;   /* at and moving the file's position */
		off_t at = here ? f->pos : (off_t)s->off;
		tmp.pos = at;
		vfs_turn_t *turn = NULL;   /* the pieces are one write */
		if (is_write && vfs_write_turn(w, at, MAX_RW_COUNT, &turn)) { fput(f); return -EINTR; }
		for (uint32_t i = 0; i < s->len; i++) {
			struct { void *base; size_t len; } iov;
			if (copy_from_user(&iov, &uiov[i], sizeof(iov)) != 0) { res = -14; break; }
			if (iov.len > ((size_t)-1 >> 1)) { res = -22; break; }   /* a negative ssize_t: EINVAL */
			size_t n = iov.len < (size_t)(MAX_RW_COUNT - total) ? iov.len : (size_t)(MAX_RW_COUNT - total);
			if (!n) { if (iov.len) break; continue; }
			if (!access_ok(iov.base, n)) { res = -14; break; }
			ssize_t r = is_write ? vfs_file_write(w, iov.base, n, here ? NULL : &at)
			                     : fo->read(&tmp, iov.base, n);
			if (r < 0) { res = (int32_t)r; break; }
			total += (int32_t)r;
			if (r == 0 || (size_t)r < iov.len) break;
		}
		vfs_turn_end(&turn);
		if ((!is_write || w != f) && here && total > 0) f->pos = tmp.pos;
		if (total > 0) total = (int32_t)vfs_rwf_synced(f, total, rwf);
		fput(f);
		return total ? total : res;
	}

	case IORING_OP_SENDMSG:
	case IORING_OP_RECVMSG: {
		vfs_file_t *f = sqe_file(r, s);
		if (!f) return -EBADF;
		int32_t res = (int32_t)(s->opcode == IORING_OP_SENDMSG
		                        ? net_sendmsg_file(f, (const void *)(uintptr_t)s->addr, (int)s->msg_flags)
		                        : net_recvmsg_file(f, (void *)(uintptr_t)s->addr, (int)s->msg_flags));
		fput(f);
		return res;
	}

	case IORING_OP_FSYNC: {   /* as fsync(2), or fdatasync(2) */
		if (s->fsync_flags & ~IORING_FSYNC_DATASYNC) return -EINVAL;
		vfs_file_t *f = sqe_file(r, s);
		if (!f) return -EBADF;
		int32_t res = vfs_sync_inode(f->inode, s->fsync_flags ? VFS_SYNC_DATA : VFS_SYNC_ALL);
		fput(f);
		return res;
	}

	default:
		return -EINVAL;   /* unsupported opcode */
	}
}

/* Take the entries of one io_uring_enter off the queue: up to nr of those
 * userspace has published, copied to batch, and the head moved past them. All
 * of it in one hold of the lock: an entry belongs to one call and a linked
 * chain to one call whole, whoever else submits to the ring. An invalid index
 * is dropped (sq_dropped) and ends the call, as Linux's io_get_sqe; its slot is
 * consumed. Returns how many were taken. */
static uint32_t sqes_take(io_ring_t *r, struct io_uring_sqe *batch, uint32_t nr)
{
	uint32_t n = 0;
	uint64_t lf = spin_lock_irq(&r->lock);
	uint32_t ready = *r->sq_tail - r->sq_local_head;
	__sync_synchronize();   /* read the SQEs userspace wrote before the tail */
	if (nr > ready) nr = ready;
	while (n < nr) {
		uint32_t idx = r->sq_array[r->sq_local_head & r->sq_mask];
		r->sq_local_head++;
		if (idx >= r->sq_entries) { (*r->sq_dropped)++; break; }
		batch[n++] = r->sqes[idx];
	}
	__sync_synchronize();   /* the copies are made before the slots are given back */
	*r->sq_head = r->sq_local_head;
	spin_unlock_irq(&r->lock, lf);
	return n;
}

#define SQES_ON_STACK 4

/* Execute up to to_submit SQEs that userspace published and post their CQEs.
 * Returns the number submitted, or -ENOMEM with the queue as it was. */
static long submit_sqes(io_ring_t *r, uint32_t to_submit)
{
	/* At most sq_entries slots a call, as Linux's io_submit_sqes and
	 * io_sqring_entries: the tail is the user's to write, and may be far ahead
	 * of the head over slots of invalid indices. */
	uint32_t nr = *r->sq_tail - *(volatile uint32_t *)&r->sq_local_head;
	if (nr > r->sq_entries) nr = r->sq_entries;
	if (nr > to_submit) nr = to_submit;
	if (!nr) return 0;
	struct io_uring_sqe few[SQES_ON_STACK], *batch = few;
	if (nr > SQES_ON_STACK && !(batch = kmalloc(nr * sizeof(*batch)))) return -ENOMEM;
	nr = sqes_take(r, batch, nr);

	/* A failed SQE of an IOSQE_IO_LINK chain cancels the rest of the chain
	 * (-ECANCELED, up to and with its last SQE, the first without a link
	 * flag); IO_HARDLINK does not break on failure. Ops run one after another
	 * in submission order, so IO_DRAIN and ASYNC hold as they are. No lock is
	 * held: a read or write can sleep, fault and close, and what it waits for
	 * may be another thread's submission to this ring. */
	int cancel = 0;
	for (uint32_t n = 0; n < nr; n++) {
		const struct io_uring_sqe *s = &batch[n];
		int chained = (s->flags & (IOSQE_IO_LINK | IOSQE_IO_HARDLINK)) != 0;
		int32_t res;
		if (cancel) {
			res = -ECANCELED;
		} else if (s->flags & ~(IOSQE_FIXED_FILE | IOSQE_IO_DRAIN | IOSQE_IO_LINK | IOSQE_IO_HARDLINK |
		                        IOSQE_ASYNC | IOSQE_CQE_SKIP_SUCCESS)) {
			res = -EINVAL;   /* BUFFER_SELECT (no provided buffers here) or unknown */
		} else {
			res = sqe_execute(r, s);
		}
		if (!cancel && res < 0 && chained && !(s->flags & IOSQE_IO_HARDLINK && res != -EINVAL)) cancel = 1;
		else if (cancel && !chained) cancel = 0;
		if (res >= 0 && (s->flags & IOSQE_CQE_SKIP_SUCCESS)) continue;   /* no completion wanted */
		uint64_t lf = spin_lock_irq(&r->lock);
		cqe_post(r, s->user_data, res);
		spin_unlock_irq(&r->lock, lf);
	}
	if (batch != few) kfree(batch);
	return nr;
}

long io_uring_enter(int fd, uint32_t to_submit, uint32_t min_complete,
                    uint32_t flags, const void *argp, size_t argsz)
{
	(void)argp; (void)argsz;
	process_t *p = task_current();
	vfs_file_t *f = fget(p->fds, fd);
	if (!f) return -EBADF;
	if (f->inode->fops != &io_ring_fops) { fput(f); return -EINVAL; }
	io_ring_t *r = (io_ring_t *)f->priv;

	long submitted = submit_sqes(r, to_submit);
	if (submitted < 0) { fput(f); return submitted; }
	if (submitted) wake_up(&r->cq_wait);   /* let a sibling enter()-waiter re-check */

	/* Submission is synchronous, so completions are already posted; GETEVENTS
	 * only ever has to wait if min_complete exceeds what we just produced. */
	if (flags & IORING_ENTER_GETEVENTS) {
		while (min_complete && (*r->cq_tail - *r->cq_head) < min_complete) {
			if (task_has_actionable_signal()) { fput(f); return -EINTR; }
			/* r->lock, as completions post under it. sleep_on_locked takes the
			 * queue's own lock, so the caller must not already hold that one. */
			uint64_t wf = spin_lock_irq(&r->lock);
			if ((*r->cq_tail - *r->cq_head) >= min_complete) {
				spin_unlock_irq(&r->lock, wf);
				break;
			}
			sleep_on_locked(&r->cq_wait, &r->lock, wf);
		}
	}

	fput(f);
	return (long)submitted;
}

/* IORING_REGISTER_BUFFERS: nr iovecs, each a user range of at most 1 GB (a
 * NULL base only with length 0), as Linux's io_buffer_validate */
static long reg_buffers(io_ring_t *r, const void *arg, unsigned int nr)
{
	if (!nr || nr > IORING_MAX_REG_BUFFERS) return -EINVAL;
	struct io_reg_buf *b = kmalloc(sizeof(*b) * nr);
	if (!b) return -ENOMEM;
	const struct { void *base; size_t len; } *uiov = arg;
	for (unsigned int i = 0; i < nr; i++) {
		struct { void *base; size_t len; } iov;
		if (copy_from_user(&iov, &uiov[i], sizeof iov)) { kfree(b); return -EFAULT; }
		if ((!iov.base && iov.len) || iov.len > (1UL << 30) ||
		    (iov.len && !access_ok(iov.base, iov.len))) { kfree(b); return -EFAULT; }
		b[i].base = (uintptr_t)iov.base;
		b[i].len  = iov.len;
	}
	uint64_t l = spin_lock_irq(&r->reg_lock);
	int busy = r->bufs != NULL;
	if (!busy) { r->bufs = b; r->nbufs = nr; }
	spin_unlock_irq(&r->reg_lock, l);
	if (busy) { kfree(b); return -EBUSY; }
	return 0;
}

/* IORING_REGISTER_FILES: nr fds, -1 leaving a slot empty; a reference on each
 * file is held until unregistered or the ring goes. An io_uring fd cannot be
 * registered (Linux: a ring holding itself would never be freed). */
static long reg_files(io_ring_t *r, const void *arg, unsigned int nr)
{
	if (!nr || nr > IORING_MAX_FIXED_FILES) return -EINVAL;
	vfs_file_t **files = kmalloc(sizeof(*files) * nr);
	if (!files) return -ENOMEM;
	memset(files, 0, sizeof(*files) * nr);
	const int32_t *ufd = arg;
	long err = 0;
	for (unsigned int i = 0; i < nr && !err; i++) {
		int32_t fd;
		if (copy_from_user(&fd, &ufd[i], sizeof fd)) { err = -EFAULT; break; }
		if (fd == -1) continue;
		files[i] = fget(task_current()->fds, fd);
		if (!files[i]) err = -EBADF;
		else if (files[i]->inode && files[i]->inode->fops == &io_ring_fops) err = -EBADF;
	}
	if (!err) {
		uint64_t l = spin_lock_irq(&r->reg_lock);
		if (r->files) err = -EBUSY;
		else { r->files = files; r->nfiles = nr; }
		spin_unlock_irq(&r->reg_lock, l);
		if (!err) return 0;
	}
	for (unsigned int i = 0; i < nr; i++) if (files[i]) fput(files[i]);
	kfree(files);
	return err;
}

long io_uring_register(int fd, unsigned int opcode, void *arg, unsigned int nr_args)
{
	process_t *p = task_current();
	vfs_file_t *f = fget(p->fds, fd);
	if (!f) return -EBADF;
	if (f->inode->fops != &io_ring_fops) { fput(f); return -EINVAL; }
	io_ring_t *r = (io_ring_t *)f->priv;
	long ret;
	switch (opcode) {
	case IORING_REGISTER_BUFFERS: ret = reg_buffers(r, arg, nr_args); break;
	case IORING_REGISTER_FILES:   ret = reg_files(r, arg, nr_args); break;
	case IORING_UNREGISTER_BUFFERS:
	case IORING_UNREGISTER_FILES: {
		/* nothing registered: ENXIO, as Linux */
		int files = opcode == IORING_UNREGISTER_FILES;
		uint64_t l = spin_lock_irq(&r->reg_lock);
		int any = files ? r->files != NULL : r->bufs != NULL;
		spin_unlock_irq(&r->reg_lock, l);
		if (arg || nr_args) ret = -EINVAL;
		else if (!any) ret = -ENXIO;
		else { if (files) reg_drop_files(r); else reg_drop_bufs(r); ret = 0; }
		break;
	}
	default:
		ret = -EINVAL;
	}
	fput(f);
	return ret;
}
