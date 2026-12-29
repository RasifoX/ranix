/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Ranix DRM core: /dev/dri/card0 and /dev/dri/renderD128, the ioctl dispatcher,
 * per-open state (GEM handles, the event queue), GEM objects with dumb buffers and
 * mmap, PRIME (dma-buf fds). Fences are in drm_fence.c, syncobjs in drm_syncobj.c.
 *
 * Written for Ranix from the published uAPI (Linux include/uapi/drm) and libdrm's
 * behaviour; no Linux code. Display (KMS) lives in drm_kms.c.
 *
 * Locking: drm_lock (a sleeping mutex) around every ioctl and every object
 * refcount; drm_ev_lock (IRQ-safe) around event queues, which the 1 ms tick fills.
 */
#include <kernel/vfs.h>
#include <kernel/fs/devfs.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/pmm.h>
#include <kernel/lib/string.h>
#include <kernel/proc.h>
#include <kernel/capabilities.h>
#include <kernel/hal.h>
#include <kernel/kprintf.h>
#include <kernel/tick.h>
#include <kernel/sync.h>
#include <kernel/pci.h>
#include <kernel/export.h>
#include <kernel/lib/kfmt.h>
#include "drm_priv.h"
#include <kernel/poll.h>

mutex_t      drm_lock    = MUTEX_INIT;
spinlock_t   drm_ev_lock = SPINLOCK_INIT;
drm_filep_t *drm_master;
char         drm_driver_name[16] = "simpledrm";

int     drm_pci_found;
uint8_t drm_pci_bus, drm_pci_dev, drm_pci_fn;

const drm_driver_t *drm_drv;           /* the hardware driver's ioctls and hooks, or none */
static int        drm_ready;
static drm_gem_t *gem_named;          /* the objects with a flink name */
static uint32_t   gem_next_name = 1;
static uint64_t   gem_next_off  = 0x10000000ULL;   /* fake mmap offsets, never reused */
static uint32_t   drm_next_magic = 1;

#define EVENT_SPACE 4096

uint64_t drm_now_ns(void) { return mono_ns(); }

void drm_sleep_ms(uint32_t ms) { task_sleep_until(kernel_ticks + ms); }   /* 1 kHz tick */

/* Write the CPU's cache lines for [p, p+len) back to memory: the display and the
 * GPU's GGTT walks do not snoop (asm/arch.h). */
void drm_cache_flush(void *p, uint64_t len)
{
	arch_dcache_wb_range(p, (size_t)len);
}

/* the same for part of an object, page by page (its pages are not contiguous) */
void drm_gem_flush(drm_gem_t *o, uint64_t off, uint64_t len)
{
	uint64_t end = off + len > o->size ? o->size : off + len;
	for (uint64_t a = off; a < end; ) {
		uint64_t av;
		uint8_t *p = drm_gem_vaddr(o, a, &av);   /* the rest of this page */
		uint64_t n = a + av < end ? av : end - a;
		drm_cache_flush(p, n);
		a += n;
	}
}

/* ── GEM objects ─────────────────────────────────────────────── */

drm_gem_t *drm_gem_alloc(uint64_t size)
{
	size = (size + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
	if (!size || size > (1ULL << 31)) return NULL;
	uint64_t n = size / PAGE_SIZE;
	if (n > buddy_free_pages() / 2) return NULL;     /* leave the system its memory */
	drm_gem_t *o = kmalloc(sizeof(*o));
	if (!o) return NULL;
	memset(o, 0, sizeof(*o));
	o->pages = kmalloc(n * sizeof(uint64_t));
	if (!o->pages) { kfree(o); return NULL; }
	for (uint64_t i = 0; i < n; i++) {
		void *pg = buddy_alloc(0);
		if (!pg) {
			while (i--) pmm_free((void *)o->pages[i]);
			kfree(o->pages); kfree(o);
			return NULL;
		}
		memset((void *)PHYS_TO_VIRT((uint64_t)pg), 0, PAGE_SIZE);
		o->pages[i] = (uint64_t)pg;
	}
	o->npages   = (uint32_t)n;
	o->size     = size;
	o->refcount = 1;
	o->uses     = o->use0;
	o->cap_uses = sizeof(o->use0) / sizeof(o->use0[0]);
	return o;
}

/* An object of one card in the hands of another: its own object there, on the same
 * pages. The device may let go of those in an interrupt, so the source is put later. */
typedef struct drm_import { work_t work; drm_gem_t *src; } drm_import_t;

static workq_t imports = WORKQ_INIT(imports);

static void import_put(work_t *w)
{
	drm_import_t *i = (drm_import_t *)w;     /* its first member */
	mutex_lock(&drm_lock);
	drm_gem_put(i->src);
	mutex_unlock(&drm_lock);
	kfree(i);
}

static int gem_import(drm_filep_t *fp, drm_gem_t *src, drm_gem_t **out)
{
	if (src->io || !src->npages) return -EINVAL_;            /* another card cannot be sure to reach it; no memory at all: a semaphore's handle */
	drm_gem_t *o = kmalloc(sizeof(*o));
	drm_import_t *i = kmalloc(sizeof(*i));
	uint64_t *pages = kmalloc(src->npages * sizeof(*pages));
	if (!o || !i || !pages) { kfree(o); kfree(i); kfree(pages); return -ENOMEM_; }
	memset(o, 0, sizeof(*o));
	memset(i, 0, sizeof(*i));
	memcpy(pages, src->pages, src->npages * sizeof(*pages));
	work_init(&i->work, import_put);
	i->src = src;
	drm_gem_get(src);
	o->refcount = 1;
	o->npages = src->npages;
	o->size = src->size;
	o->pages = pages;
	o->modifier = src->modifier;
	o->stride = src->stride;
	o->uses = o->use0;
	o->cap_uses = sizeof(o->use0) / sizeof(o->use0[0]);
	o->card = fp->card;
	o->import = i;
	*out = o;
	return 0;
}

void drm_gem_free_pages(drm_gem_t *o)
{
	if (o->import) {
		work_queue(&imports, &o->import->work);
		kfree(o->pages);
		kfree(o);
		return;
	}
	for (uint32_t i = 0; i < o->npages; i++) pmm_free((void *)o->pages[i]);
	kfree(o->pages);
	kfree(o);
}

static const drm_driver_t *driver_of(const drm_card_t *c) { return c ? c->drv : drm_drv; }

void drm_gem_get(drm_gem_t *o) { if (o) o->refcount++; }

void drm_gem_put(drm_gem_t *o)
{
	if (!o || --o->refcount) return;
	drm_kms_gem_release(o);                 /* off the display, out of the GGTT */
	for (drm_gem_t **pp = &gem_named; o->name && *pp; pp = &(*pp)->next)
		if (*pp == o) { *pp = o->next; break; }
	for (uint32_t i = 0; i < o->nuses; i++) drm_fence_put(o->uses[i].f);
	if (o->uses != o->use0) kfree(o->uses);
	const drm_driver_t *v = driver_of(o->card);
	if (v && v->gem_free) v->gem_free(o);
	else drm_gem_free_pages(o);
}

/* ── what the GPU still has to do with an object ─────────────── */

static void uses_prune(drm_gem_t *o)
{
	uint32_t n = 0;
	for (uint32_t i = 0; i < o->nuses; i++) {
		if (drm_fence_done(o->uses[i].f)) drm_fence_put(o->uses[i].f);
		else o->uses[n++] = o->uses[i];
	}
	o->nuses = n;
}

int drm_gem_use_reserve(drm_gem_t *o)
{
	if (o->nuses < o->cap_uses) return 0;
	uses_prune(o);
	if (o->nuses < o->cap_uses) return 0;
	drm_use_t *u = kmalloc(2 * o->cap_uses * sizeof(*u));
	if (!u) return -ENOMEM_;
	memcpy(u, o->uses, o->nuses * sizeof(*u));
	if (o->uses != o->use0) kfree(o->uses);
	o->uses = u;
	o->cap_uses *= 2;
	return 0;
}

void drm_gem_use(drm_gem_t *o, drm_fence_t *f, int write)
{
	uint32_t i = 0;
	uint64_t ctx = drm_fence_ctx(f);
	while (i < o->nuses && drm_fence_ctx(o->uses[i].f) != ctx) i++;
	if (i == o->nuses) { uses_prune(o); i = o->nuses++; }     /* reserved: there is room */
	else {
		/* the later of the two stands for both, so it also ends the other's write */
		drm_fence_t *was = o->uses[i].f;
		write |= o->uses[i].write && !drm_fence_done(was);
		if (!drm_fence_later(f, was)) f = was;
		drm_fence_get(f);
		drm_fence_put(was);
		o->uses[i] = (drm_use_t){ f, write };
		return;
	}
	o->uses[i] = (drm_use_t){ drm_fence_get(f), write };
}

int drm_gem_busy(drm_gem_t *o, int write)
{
	for (uint32_t i = 0; i < o->nuses; i++)
		if ((write || o->uses[i].write) && !drm_fence_done(o->uses[i].f)) return 1;
	return 0;
}

int drm_gem_fence(drm_gem_t *o, int write, drm_fence_t **out)
{
	uses_prune(o);
	*out = NULL;
	uint32_t n = 0;
	drm_fence_t *few[8], **f = o->nuses > 8 ? kmalloc(o->nuses * sizeof(*f)) : few;
	if (!f) return -ENOMEM_;
	for (uint32_t i = 0; i < o->nuses; i++) if (write || o->uses[i].write) f[n++] = o->uses[i].f;
	if (n) *out = drm_fence_all(f, n);
	if (f != few) kfree(f);
	return n && !*out ? -ENOMEM_ : 0;
}

int drm_gem_wait(drm_gem_t *o, int write, uint64_t end_ns)
{
	drm_fence_t *f;
	if (mutex_lock_killable(&drm_lock)) return -EINTR_;
	int e = drm_gem_fence(o, write, &f);
	mutex_unlock(&drm_lock);
	if (e || !f) return e;
	e = drm_fence_wait(f, end_ns);
	drm_fence_put(f);
	return e;
}

/* kernel address of byte off, and how many bytes follow it in the same page */
void *drm_gem_vaddr(drm_gem_t *o, uint64_t off, uint64_t *avail)
{
	if (off >= o->size) { if (avail) *avail = 0; return NULL; }
	uint64_t in = off & (PAGE_SIZE - 1);
	if (avail) *avail = PAGE_SIZE - in;
	return (void *)(PHYS_TO_VIRT(o->pages[off / PAGE_SIZE]) + in);
}

drm_gem_t *drm_gem_lookup(drm_filep_t *fp, uint32_t h)
{
	if (!h || h > fp->nhandles) return NULL;
	return fp->handles[h - 1];
}

/* the handle this file already has for o, else 0 */
static uint32_t gem_handle_of(drm_filep_t *fp, drm_gem_t *o)
{
	for (uint32_t i = 0; i < fp->nhandles; i++)
		if (fp->handles[i] == o || (fp->handles[i] && fp->handles[i]->import && fp->handles[i]->import->src == o)) return i + 1;
	return 0;
}

int drm_slot_grow(void ***arr, uint32_t *n)
{
	uint32_t nn = *n ? *n * 2 : 16;
	if (nn > 65536) return -ENOSPC_;
	void **na = kmalloc(nn * sizeof(void *));
	if (!na) return -ENOMEM_;
	memset(na, 0, nn * sizeof(void *));
	if (*arr) { memcpy(na, *arr, *n * sizeof(void *)); kfree(*arr); }
	*arr = na;
	*n = nn;
	return 0;
}

/* takes a new reference for the handle */
int drm_gem_handle_new(drm_filep_t *fp, drm_gem_t *o, uint32_t *handle)
{
	uint32_t i = fp->free_from;
	while (i < fp->nhandles && fp->handles[i]) i++;
	if (i == fp->nhandles) {
		int e = drm_slot_grow((void ***)&fp->handles, &fp->nhandles);
		if (e) return e;
	}
	fp->free_from = i;
	const drm_driver_t *v = driver_of(fp->card);
	if (v && v->handle_open) {
		int e = v->handle_open(fp, i + 1, o);
		if (e) return e;
	}
	fp->handles[i] = o;
	fp->free_from = i + 1;
	drm_gem_get(o);
	*handle = i + 1;
	return 0;
}

static int gem_handle_delete(drm_filep_t *fp, uint32_t h)
{
	drm_gem_t *o = drm_gem_lookup(fp, h);
	if (!o) return -EINVAL_;
	const drm_driver_t *v = driver_of(fp->card);
	if (v && v->handle_close) v->handle_close(fp, h, o);
	fp->handles[h - 1] = NULL;
	if (h - 1 < fp->free_from) fp->free_from = h - 1;
	drm_gem_put(o);
	return 0;
}

/* ── events ──────────────────────────────────────────────────── */

int drm_event_space_take(drm_filep_t *fp, uint32_t len)
{
	uint64_t f = spin_lock_irq(&drm_ev_lock);
	int ok = fp->ev_space >= len;
	if (ok) fp->ev_space -= len;
	spin_unlock_irq(&drm_ev_lock, f);
	return ok ? 0 : -ENOMEM_;
}

/* under drm_ev_lock: into the file's read queue, wake readers and pollers */
void drm_event_deliver(drm_pending_t *p)
{
	drm_filep_t *fp = p->file;
	p->next = NULL;
	if (fp->evq_tail) fp->evq_tail->next = p; else fp->evq = p;
	fp->evq_tail = p;
	poll_src_wake(&fp->wq, POLLIN_SET);
}

/* an event that will never be delivered: give its space back */
void drm_event_free_unqueued(drm_pending_t *p)
{
	uint64_t f = spin_lock_irq(&drm_ev_lock);
	p->file->ev_space += p->len;
	spin_unlock_irq(&drm_ev_lock, f);
	kfree(p);
}

static ssize_t drm_read(vfs_file_t *f, void *buf, size_t len)
{
	drm_filep_t *fp = f->priv;
	if (!fp) return -EBADF_;
	uint64_t fl;
	for (;;) {
		fl = spin_lock_irq(&drm_ev_lock);
		if (fp->evq) break;
		if (f->flags & O_NONBLOCK) { spin_unlock_irq(&drm_ev_lock, fl); return -EAGAIN_; }
		sleep_on_locked(&fp->wq, &drm_ev_lock, fl);
		if (task_has_actionable_signal()) return -EINTR_;
	}
	/* take what fits, then copy with the lock dropped */
	drm_pending_t *take = NULL, **tail = &take;
	size_t total = 0;
	while (fp->evq && total + fp->evq->len <= len) {
		drm_pending_t *p = fp->evq;
		fp->evq = p->next;
		if (!fp->evq) fp->evq_tail = NULL;
		total += p->len;
		*tail = p; tail = &p->next; p->next = NULL;
	}
	spin_unlock_irq(&drm_ev_lock, fl);
	if (!take) return -EINVAL_;          /* buffer smaller than one event */
	size_t done = 0;
	int fault = 0;
	while (take) {
		drm_pending_t *p = take;
		take = p->next;
		if (!fault && fop_copy_to((char *)buf + done, &p->ev, p->len) != 0) fault = 1;
		else if (!fault) done += p->len;
		fl = spin_lock_irq(&drm_ev_lock);
		fp->ev_space += p->len;
		spin_unlock_irq(&drm_ev_lock, fl);
		kfree(p);
	}
	return done ? (ssize_t)done : -EFAULT_;
}

static int drm_poll(vfs_file_t *f)
{
	drm_filep_t *fp = f->priv;
	return POLLOUT_SET | (fp && fp->evq ? POLLIN_SET : 0);
}
static struct poll_src *drm_poll_src(vfs_file_t *f) { return f->priv ? &((drm_filep_t *)f->priv)->wq : NULL; }

/* ── anonymous files: mappings and dma-buf here, syncobj and sync_file elsewhere ── */

/* one without a reference yet */
static vfs_file_t *anon_file(vfs_fops_t *fops, void *priv, uint64_t ino, int flags)
{
	vfs_inode_t *in = kmalloc(sizeof(*in));
	vfs_file_t *f = kmalloc(sizeof(*f));
	if (!in || !f) { kfree(in); kfree(f); return NULL; }
	memset(in, 0, sizeof(*in));
	in->ino      = ino;
	in->mode     = 0600;
	in->nlink    = 1;
	in->refcount = 1;
	in->fops     = fops;
	in->priv     = priv;
	memset(f, 0, sizeof(*f));
	f->inode    = in;
	f->flags    = flags;
	return f;
}

int drm_anon_fd(vfs_fops_t *fops, void *priv, uint64_t ino, int flags)
{
	vfs_file_t *f = anon_file(fops, priv, ino, (flags & DRM_RDWR) ? O_RDWR : 0);
	if (!f) return -ENOMEM_;
	process_t *p = task_current();
	int fd = fd_alloc(p->fds, f);            /* takes the reference */
	if (fd < 0) { kfree(f->inode); kfree(f); return fd; }
	if (flags & DRM_CLOEXEC) fd_set_cloexec(p->fds, fd, 1);
	return fd;
}

/* ── mappings ─────────────────────────────────────────────────── */

/* A mapping through the card is one of a file of the buffer's own. It holds the
 * buffer, through fork, mremap and a munmap of a part, whatever handle the program
 * closes before it touches a page; and it holds the open card, as any mapping holds
 * its file: the screen stays until the last mapping goes too. The fault path needs
 * no lock: the pages of a buffer do not change. */
static uint64_t object_page(const drm_gem_t *o, off_t off)
{
	if (off < 0 || (uint64_t)off >= o->size) return 0;
	uint64_t phys = o->pages[(uint64_t)off / PAGE_SIZE];
	if (!o->io) pmm_hold((void *)phys);      /* the mapping's */
	return phys;
}

/* offsets are the card's where it came from one, else from the buffer's start */
static uint64_t map_page(vfs_file_t *f, off_t off, int sw)
{
	const drm_gem_t *o = f->inode->priv;
	(void)sw;
	return object_page(o, f->priv ? off - (off_t)o->mmap_off : off);
}

static int map_close(vfs_file_t *f)
{
	mutex_lock(&drm_lock);
	drm_gem_put(f->inode->priv);
	mutex_unlock(&drm_lock);
	f->inode->priv = NULL;                   /* the inode is freed with the file */
	fput(f->priv);                           /* the card, if any */
	return 0;
}

static vfs_fops_t map_fops = { .mmap_page = map_page, .mmap_mode = 1, .close = map_close };
static vfs_fops_t map_io_fops = { .mmap_page = map_page, .mmap_mode = 1, .close = map_close, .mmap_keep_pages = 1, .mmap_wc = 1 };

vfs_file_t *drm_gem_file(drm_gem_t *o, uint64_t ino, int mode)
{
	vfs_file_t *f = anon_file(o->io ? &map_io_fops : &map_fops, o, ino, mode);
	if (!f) return NULL;
	f->refcount = 1;
	drm_gem_get(o);
	return f;
}

/* mmap of the card fd: the buffer that off, from MAP_DUMB or a driver's own ioctl,
 * is in. Where there is none the card is mapped itself, and has no pages. */
static vfs_file_t *drm_mmap_file(vfs_file_t *card, uint64_t off, int *err)
{
	drm_filep_t *fp = card->priv;
	drm_gem_t *o = NULL;
	if (mutex_lock_killable(&drm_lock)) { *err = -EINTR_; return NULL; }
	for (uint32_t i = 0; i < fp->nhandles && !o; i++) {
		o = fp->handles[i];
		if (o && (!o->mmap_off || off < o->mmap_off || off - o->mmap_off >= o->size)) o = NULL;
	}
	vfs_file_t *f = o ? drm_gem_file(o, card->inode->ino, (int)(card->flags & 3)) : NULL;
	mutex_unlock(&drm_lock);
	*err = o ? -ENOMEM_ : 0;
	if (!f) return NULL;
	atomic_fetch_add32((volatile uint32_t *)&card->refcount, 1);
	f->priv = card;
	f->sdev = card->sdev;
	/* lpath: the name for /proc/PID/maps. Not path, which says it was opened by that
	 * name: its close would be an inotify event of the card's */
	const char *name = card->lpath ? card->lpath : card->path;
	f->lpath = kmalloc(strlen(name) + 1);
	if (!f->lpath) { fput(f); return NULL; }
	strcpy(f->lpath, name);
	return f;
}

static uint64_t drm_mmap_page(vfs_file_t *f, off_t off, int sw) { (void)f; (void)off; (void)sw; return 0; }

/* dma-buf: the object's pages, mappable and passable between processes. Its poll
 * says when the GPU is done with them: for reading (POLLIN) once the writes are,
 * for writing (POLLOUT) once everything is. */
typedef struct { drm_fence_t *f; drm_fence_cb_t cb; struct poll_src *src; uint32_t event; } watch_t;
typedef struct { drm_gem_t *o; struct poll_src src; watch_t watch[2]; } dmabuf_t;   /* for reading, for writing; under drm_lock */
static vfs_fops_t dmabuf_fops;

static uint64_t dmabuf_mmap_page(vfs_file_t *f, off_t off, int sw)
{
	(void)sw;
	dmabuf_t *b = f->inode->priv;            /* the mapping holds the file, and it the object */
	return object_page(b->o, off);
}

/* A card's memory is mapped through the card that has it, write-combined: here it
 * would be a second mapping of another kind. */
static int dmabuf_mmap_check(vfs_file_t *f, uint64_t off, uint64_t len, int rd, int wr)
{
	const dmabuf_t *b = f->inode->priv;
	(void)off; (void)len; (void)rd; (void)wr;
	return b->o->io ? -ENODEV_ : 0;
}

static off_t dmabuf_seek(vfs_file_t *f, off_t off, int whence)
{
	dmabuf_t *b = f->inode->priv;
	off_t np;
	if (whence == 0) np = off;
	else if (whence == 1) np = f->pos + off;
	else if (whence == 2) np = (off_t)b->o->size + off;
	else return -EINVAL_;
	if (np < 0) return -EINVAL_;
	f->pos = np;
	return np;
}

static void watch_wake(drm_fence_t *f, drm_fence_cb_t *cb)
{
	(void)f;
	watch_t *w = (watch_t *)((char *)cb - __builtin_offsetof(watch_t, cb));
	poll_src_wake(w->src, w->event);
}

/* 1 when its wake was still to come */
static int watch_end(watch_t *w)
{
	if (!w->f) return 0;
	int waited = drm_fence_del_cb(w->f, &w->cb);
	drm_fence_put(w->f);
	w->f = NULL;
	return waited;
}

/* Is the object free for the access; if not, pollers of the fd hear when it is. Asked
 * anew after each wake: there may be other work on it by then, to hear of next. */
static int watch_ready(dmabuf_t *b, int write)
{
	watch_t *w = &b->watch[write];
	drm_fence_t *f;
	if (drm_gem_fence(b->o, write, &f)) return 1;     /* no memory to watch with: an access waits by itself, a poll would for ever */
	if (f && f == w->f) { drm_fence_put(f); return 0; }
	int waited = watch_end(w);
	if (f) {
		w->f = f;
		w->src = &b->src;
		w->event = write ? POLLOUT : POLLIN;
		if (!drm_fence_add_cb(f, &w->cb, watch_wake)) { drm_fence_want(f); return 0; }
		watch_end(w);
	}
	if (waited) poll_src_wake(&b->src, write ? POLLOUT : POLLIN);   /* the fd's other pollers slept on the wake just taken away */
	return 1;
}

static int dmabuf_poll(vfs_file_t *f)
{
	dmabuf_t *b = f->inode->priv;
	mutex_lock(&drm_lock);
	int r = (watch_ready(b, 0) ? POLLIN : 0) | (watch_ready(b, 1) ? POLLOUT : 0);
	mutex_unlock(&drm_lock);
	return r;
}

static struct poll_src *dmabuf_poll_src(vfs_file_t *f) { return &((dmabuf_t *)f->inode->priv)->src; }

static int dmabuf_close(vfs_file_t *f)
{
	dmabuf_t *b = f->inode->priv;
	f->inode->priv = NULL;               /* the inode is freed with the file */
	mutex_lock(&drm_lock);
	watch_end(&b->watch[0]);
	watch_end(&b->watch[1]);
	drm_gem_put(b->o);
	mutex_unlock(&drm_lock);
	kfree(b);
	return 0;
}

static int dmabuf_ioctl(vfs_file_t *file, uint32_t cmd, uint64_t arg)
{
	dmabuf_t *b = file->inode->priv;
	struct { uint32_t flags; int32_t fd; } a;
	drm_fence_t *f;
	int e, fd;
	switch (cmd) {
	case DMA_BUF_IOCTL_SYNC: {               /* READ 1, WRITE 2, END 4; pages are CPU-coherent: only the GPU's work to wait for */
		uint64_t fl;
		if (copy_from_user(&fl, (void *)(uintptr_t)arg, 8)) return -EFAULT_;
		if (fl & ~7ULL) return -EINVAL_;
		return (fl & 4) || !(fl & 3) ? 0 : drm_gem_wait(b->o, (fl & 2) != 0, DRM_FENCE_FOREVER);
	}
	case DMA_BUF_SET_NAME_A: case DMA_BUF_SET_NAME_B:
		return 0;
	case DMA_BUF_IOCTL_EXPORT_SYNC_FILE:     /* what an access like this would wait for */
		if (copy_from_user(&a, (void *)(uintptr_t)arg, sizeof(a))) return -EFAULT_;
		if (!(a.flags & 3) || (a.flags & ~3u)) return -EINVAL_;
		if (mutex_lock_killable(&drm_lock)) return -EINTR_;
		e = drm_gem_fence(b->o, (a.flags & 2) != 0, &f);
		mutex_unlock(&drm_lock);
		if (e) return e;
		if (!f) f = drm_fence_none();
		fd = drm_fence_fd(f);
		drm_fence_put(f);
		if (fd < 0) return fd;
		a.fd = fd;
		return copy_to_user((void *)(uintptr_t)arg, &a, sizeof(a)) ? -EFAULT_ : 0;
	case DMA_BUF_IOCTL_IMPORT_SYNC_FILE:     /* later accesses wait for this one too */
		if (copy_from_user(&a, (void *)(uintptr_t)arg, sizeof(a))) return -EFAULT_;
		if (!(a.flags & 3) || (a.flags & ~3u)) return -EINVAL_;
		f = drm_fence_from_fd(a.fd);
		if (!f) return -EINVAL_;
		if (mutex_lock_killable(&drm_lock)) e = -EINTR_;
		else {
			e = drm_gem_use_reserve(b->o);
			if (!e) drm_gem_use(b->o, f, (a.flags & 2) != 0);
			mutex_unlock(&drm_lock);
		}
		drm_fence_put(f);
		return e;
	}
	return -ENOTTY_;
}

static vfs_fops_t dmabuf_fops = {
	.mmap_page = dmabuf_mmap_page,
	.mmap_check = dmabuf_mmap_check,
	.mmap_mode = 1,
	.seek      = dmabuf_seek,
	.close     = dmabuf_close,
	.ioctl     = dmabuf_ioctl,
	.poll      = dmabuf_poll,
	.poll_src  = dmabuf_poll_src,
};

/* ── the card / render fd ────────────────────────────────────── */

#define CARDS 8
static drm_card_t *cards[CARDS];             /* besides the one with the screen; they stay */

static drm_filep_t **master_of(const drm_filep_t *fp) { return fp->card ? &fp->card->master : &drm_master; }

static int drm_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	(void)flags;
	uint32_t other = in->rdev & 0x7f;
	if (other ? other > CARDS || !cards[other - 1] : !drm_ready) return -ENODEV_;
	if ((in->rdev & 0xff) == DRM_MINOR_RENDER && !drm_renders()) return -ENODEV_;   /* a node made by hand */
	if (other && cards[other - 1]->may_open && !cards[other - 1]->may_open()) return -EACCES_;
	drm_filep_t *fp = kmalloc(sizeof(*fp));
	if (!fp) return -ENOMEM_;
	memset(fp, 0, sizeof(*fp));
	fp->render   = (in->rdev & 0xff) >= DRM_MINOR_RENDER;
	fp->ev_space = EVENT_SPACE;
	wait_queue_init(&fp->wq);
	if (mutex_lock_killable(&drm_lock)) { kfree(fp); return -EINTR_; }
	if (in->rdev & 0x7f) fp->card = cards[(in->rdev & 0x7f) - 1];
	if (!fp->render && !*master_of(fp)) *master_of(fp) = fp;   /* first opener of the card */
	mutex_unlock(&drm_lock);
	f->priv = fp;
	return 0;
}

static int drm_close(vfs_file_t *f)
{
	drm_filep_t *fp = f->priv;
	if (!fp) return 0;
	mutex_lock(&drm_lock);
	const drm_driver_t *v = driver_of(fp->card);
	if (v && v->close) v->close(fp);   /* contexts, address space: before the handles go */
	drm_kms_file_close(fp);                  /* its framebuffers, its pending vblank events */
	uint64_t fl = spin_lock_irq(&drm_ev_lock);
	drm_pending_t *q = fp->evq;
	fp->evq = fp->evq_tail = NULL;
	spin_unlock_irq(&drm_ev_lock, fl);
	while (q) { drm_pending_t *n = q->next; kfree(q); q = n; }
	for (uint32_t i = 0; i < fp->nhandles; i++) drm_gem_put(fp->handles[i]);
	kfree(fp->handles);
	drm_syncobj_file_close(fp);
	if (*master_of(fp) == fp) *master_of(fp) = NULL;
	mutex_unlock(&drm_lock);
	f->priv = NULL;
	kfree(fp);
	return 0;
}

/* ── a program's memory ──────────────────────────────────────── */

/* It is never touched while drm_lock is held: a page of it can take any time to come. */

typedef struct give { struct give *next; uint64_t to; size_t n; uint8_t data[]; } give_t;
static give_t *gives;                        /* of the call that holds drm_lock */

int drm_fetch(void *to, uint64_t from, size_t n)
{
	mutex_unlock(&drm_lock);
	int e = n && copy_from_user(to, (void *)(uintptr_t)from, n) ? -EFAULT_ : 0;
	mutex_lock(&drm_lock);
	return e;
}

int drm_give(uint64_t to, const void *from, size_t n)
{
	if (!n) return 0;
	give_t *g = kmalloc(sizeof(*g) + n);
	if (!g) return -ENOMEM_;
	*g = (give_t){ .next = gives, .to = to, .n = n };
	memcpy(g->data, from, n);
	gives = g;
	return 0;
}

/* the call is over (its result: r) and drm_lock is free */
static int gives_out(give_t *g, int r)
{
	while (g) {
		give_t *n = g->next;
		if (r >= 0 && copy_to_user((void *)(uintptr_t)g->to, g->data, g->n)) r = -EFAULT_;
		kfree(g);
		g = n;
	}
	return r;
}

/* ── core ioctls ─────────────────────────────────────────────── */

static int put_str(uint64_t uptr, uint64_t *ulen, const char *s)
{
	uint64_t n = strlen(s), c = *ulen < n ? *ulen : n;
	int e = uptr ? drm_give(uptr, s, c) : 0;
	if (e) return e;
	*ulen = n;
	return 0;
}

static int ioc_version(drm_filep_t *fp, void *d)
{
	struct drm_version *v = d;
	const drm_card_t *c = fp->card;
	if (c) {
		v->version_major = (int)c->version_major;
		v->version_minor = (int)c->version_minor;
		v->version_patchlevel = (int)c->version_patch;
		int e = put_str(v->name, &v->name_len, c->name);
		if (!e) e = put_str(v->date, &v->date_len, "20261228");
		return e ? e : put_str(v->desc, &v->desc_len, c->desc);
	}
	const drm_display_t *hw = drm_display();
	v->version_major = hw ? (int)hw->version_major : 1;
	v->version_minor = hw ? (int)hw->version_minor : 0;
	v->version_patchlevel = hw ? (int)hw->version_patch : 0;
	int e;
	if ((e = put_str(v->name, &v->name_len, drm_driver_name))) return e;
	if ((e = put_str(v->date, &v->date_len, "20261108"))) return e;
	return put_str(v->desc, &v->desc_len, hw ? hw->desc : "Ranix firmware framebuffer");
}

static void busid(char *o, uint8_t bus, uint8_t dev, uint8_t fn)
{
	const char *h = "0123456789abcdef";
	memcpy(o, "0000:00:00.0", 13);
	o[5] = h[bus >> 4]; o[6] = h[bus & 15];
	o[8] = h[dev >> 4]; o[9] = h[dev & 15];
	o[11] = (char)('0' + fn);
}

/* The bus id appears once a client has asked for interface 1.1+ through
 * SET_VERSION, as on Linux: libdrm's drmOpenByName takes an empty one to mean
 * "this is the device", drmOpenByBusid sets the version and compares. */
static int busid_set;

static int ioc_get_unique(drm_filep_t *fp, void *d)
{
	struct drm_unique *u = d;
	char b[24] = "";
	if (fp->card) {
		memcpy(b, "pci:", 4);
		busid(b + 4, fp->card->bus, fp->card->dev, fp->card->fn);
	} else if (busid_set) {
		if (drm_pci_found) { memcpy(b, "pci:", 4); busid(b + 4, drm_pci_bus, drm_pci_dev, drm_pci_fn); }
		else strcpy(b, "simplefb");
	}
	return put_str(u->unique, &u->unique_len, b);
}

struct drm_set_version { int32_t di_major, di_minor, dd_major, dd_minor; };

static int ioc_set_version(drm_filep_t *fp, void *d)
{
	struct drm_set_version *v = d;
	const drm_display_t *hw = drm_display();
	int dd_major = hw ? (int)hw->version_major : 1, dd_minor = hw ? (int)hw->version_minor : 0;
	if (fp->card) { dd_major = (int)fp->card->version_major; dd_minor = (int)fp->card->version_minor; }
	int e = 0;
	if (v->di_major != -1) {
		if (v->di_major != 1 || v->di_minor < 0 || v->di_minor > 4) e = -EINVAL_;
		else if (v->di_minor >= 1 && !fp->card) busid_set = 1;
	}
	if (!e && v->dd_major != -1 && (v->dd_major != dd_major || v->dd_minor < 0 || v->dd_minor > dd_minor)) e = -EINVAL_;
	v->di_major = 1; v->di_minor = 4;
	v->dd_major = dd_major; v->dd_minor = dd_minor;
	return e;
}

static int ioc_get_magic(drm_filep_t *fp, void *d)
{
	struct drm_auth *a = d;
	if (!fp->magic) fp->magic = drm_next_magic++;
	a->magic = fp->magic;
	return 0;
}

static int ioc_auth_magic(drm_filep_t *fp, void *d)
{
	struct drm_auth *a = d;
	if (fp != *master_of(fp)) return -EACCES_;
	return a->magic ? 0 : -EINVAL_;          /* libdrm's drmIsMaster asks with 0 */
}

static int ioc_set_master(drm_filep_t *fp, void *d)
{
	(void)d;
	if (*master_of(fp) && *master_of(fp) != fp) return -EBUSY_;
	*master_of(fp) = fp;
	return 0;
}

static int ioc_drop_master(drm_filep_t *fp, void *d)
{
	(void)d;
	if (*master_of(fp) != fp) return -EINVAL_;
	*master_of(fp) = NULL;
	return 0;
}

/* KMS of a card whose outputs nothing here lights (drm_driver_t.heads): they are named, and none is connected */
#define DARK_CRTC 0x100u
#define DARK_ENC  0x200u
#define DARK_CONN 0x300u
static int has_heads(const drm_filep_t *fp) { return fp->card && fp->card->drv && fp->card->drv->heads; }
static int dark_ids(uint64_t to, uint32_t room, uint32_t first, uint32_t n)
{
	uint32_t ids[DRM_HEADS];
	for (uint32_t i = 0; i < n; i++) ids[i] = first + i;
	/* drm_lock is not held here */
	return n && room >= n && to && copy_to_user((void *)(uintptr_t)to, ids, n * sizeof(ids[0])) ? -EFAULT_ : 0;
}
static int dark_kms(drm_filep_t *fp, uint32_t nr, void *d)
{
	uint32_t nc = 0, no = 0, i;
	uint8_t type[DRM_HEADS];
	int e = 0;
	if (nr == DRM_NR_MODE_ADDFB || nr == DRM_NR_MODE_ADDFB2) return -EINVAL_;      /* no plane takes any format */
	if (nr == DRM_NR_WAIT_VBLANK || nr == DRM_NR_MODE_ATOMIC || nr == DRM_NR_MODE_CREATEPROPBLOB) return -EOPNOTSUPP_;
	if (nr == DRM_NR_MODE_GETPLANERESOURCES) { ((struct drm_mode_get_plane_res *)d)->count_planes = 0; return 0; }
	if ((e = fp->card->drv->heads(fp->card, &nc, &no, type))) return e;
	switch (nr) {
	case DRM_NR_MODE_GETRESOURCES: {
		struct drm_mode_card_res *r = d;
		if ((e = dark_ids(r->crtc_id_ptr, r->count_crtcs, DARK_CRTC, nc)) || (e = dark_ids(r->encoder_id_ptr, r->count_encoders, DARK_ENC, no)) ||
		    (e = dark_ids(r->connector_id_ptr, r->count_connectors, DARK_CONN, no))) return e;
		r->count_fbs = 0;
		r->count_crtcs = nc;
		r->count_encoders = r->count_connectors = no;
		r->min_width = r->min_height = 0;
		r->max_width = r->max_height = 32767;
		return 0;
	}
	case DRM_NR_MODE_GETCRTC: {
		struct drm_mode_crtc *c = d;
		uint32_t id = c->crtc_id;
		if (id - DARK_CRTC >= nc) return -ENOENT_;
		memset(c, 0, sizeof(*c));
		c->crtc_id = id;
		return 0;
	}
	case DRM_NR_MODE_GETENCODER: {
		struct drm_mode_get_encoder *c = d;
		if (c->encoder_id - DARK_ENC >= no) return -ENOENT_;
		c->encoder_type = DRM_MODE_ENCODER_TMDS;
		c->crtc_id = c->possible_clones = 0;
		c->possible_crtcs = (1u << nc) - 1;
		return 0;
	}
	case DRM_NR_MODE_GETCONNECTOR: {
		struct drm_mode_get_connector *c = d;
		if ((i = c->connector_id - DARK_CONN) >= no) return -ENOENT_;
		if ((e = dark_ids(c->encoders_ptr, c->count_encoders, DARK_ENC + i, 1))) return e;
		c->count_encoders = 1;
		c->count_modes = c->count_props = 0;
		c->encoder_id = 0;
		c->connector_type = type[i];
		c->connector_type_id = 1;
		for (uint32_t k = 0; k < i; k++) c->connector_type_id += type[k] == type[i];
		c->connection = DRM_MODE_DISCONNECTED;
		c->mm_width = c->mm_height = c->pad = 0;
		c->subpixel = DRM_MODE_SUBPIXEL_UNKNOWN;
		return 0;
	}
	case DRM_NR_MODE_OBJ_GETPROPERTIES: {
		struct drm_mode_obj_get_properties *c = d;
		if (c->obj_id - DARK_CRTC >= nc && c->obj_id - DARK_CONN >= no) return -ENOENT_;
		c->count_props = 0;
		return 0;
	}
	}
	return -ENOENT_;
}

static int ioc_get_cap(drm_filep_t *fp, void *d)
{
	struct drm_get_cap *c = d;
	if (has_heads(fp) && c->capability == DRM_CAP_ASYNC_PAGE_FLIP) return (int)(c->value = 0);
	if (fp->card && !has_heads(fp))
		switch (c->capability) {         /* the rest is about a screen */
		case DRM_CAP_PRIME: case DRM_CAP_TIMESTAMP_MONOTONIC: case DRM_CAP_SYNCOBJ: case DRM_CAP_SYNCOBJ_TIMELINE: break;
		default: return -EOPNOTSUPP_;
		}
	switch (c->capability) {
	case DRM_CAP_DUMB_BUFFER:          c->value = 1; break;
	case DRM_CAP_VBLANK_HIGH_CRTC:     c->value = 1; break;
	case DRM_CAP_DUMB_PREFERRED_DEPTH: c->value = 24; break;
	case DRM_CAP_DUMB_PREFER_SHADOW:   c->value = 0; break;   /* dumb maps are cached RAM */
	case DRM_CAP_PRIME:                c->value = DRM_PRIME_CAP_IMPORT | DRM_PRIME_CAP_EXPORT; break;
	case DRM_CAP_TIMESTAMP_MONOTONIC:  c->value = 1; break;
	case DRM_CAP_ASYNC_PAGE_FLIP:      c->value = (uint64_t)drm_kms_async(); break;
	case DRM_CAP_CURSOR_WIDTH:         c->value = 64; break;
	case DRM_CAP_CURSOR_HEIGHT:        c->value = 64; break;
	case DRM_CAP_ADDFB2_MODIFIERS:     c->value = 1; break;
	case DRM_CAP_PAGE_FLIP_TARGET:     c->value = 0; break;
	case DRM_CAP_CRTC_IN_VBLANK_EVENT: c->value = 1; break;
	case DRM_CAP_SYNCOBJ:              c->value = 1; break;
	case DRM_CAP_SYNCOBJ_TIMELINE:     c->value = 1; break;
	case DRM_CAP_ATOMIC_ASYNC_PAGE_FLIP: c->value = 0; break;
	default: return -EINVAL_;
	}
	return 0;
}

static int ioc_set_client_cap(drm_filep_t *fp, void *d)
{
	struct drm_set_client_cap *c = d;
	if (c->value > 1) return -EINVAL_;
	switch (c->capability) {
	case DRM_CLIENT_CAP_STEREO_3D:        fp->stereo = (int)c->value; return 0;
	case DRM_CLIENT_CAP_UNIVERSAL_PLANES: fp->universal_planes = (int)c->value; return 0;
	case DRM_CLIENT_CAP_ASPECT_RATIO:     fp->aspect = (int)c->value; return 0;
	case DRM_CLIENT_CAP_ATOMIC:           return -EOPNOTSUPP_;   /* legacy KMS only, for now */
	case DRM_CLIENT_CAP_WRITEBACK_CONNECTORS:
	case DRM_CLIENT_CAP_CURSOR_PLANE_HOTSPOT: return -EINVAL_;
	}
	return -EINVAL_;
}

static int ioc_gem_close(drm_filep_t *fp, void *d)
{
	struct drm_gem_close *c = d;
	return gem_handle_delete(fp, c->handle);
}

static int ioc_gem_flink(drm_filep_t *fp, void *d)
{
	struct drm_gem_flink *a = d;
	drm_gem_t *o = drm_gem_lookup(fp, a->handle);
	if (!o) return -ENOENT_;
	if (!o->name) { o->name = gem_next_name++; o->next = gem_named; gem_named = o; }
	a->name = o->name;
	return 0;
}

static int ioc_gem_open(drm_filep_t *fp, void *d)
{
	struct drm_gem_open *a = d;
	if (!a->name) return -ENOENT_;
	for (drm_gem_t *o = gem_named; o; o = o->next)
		if (o->name == a->name && o->card == fp->card) {
			int e = drm_gem_handle_new(fp, o, &a->handle);
			if (e) return e;
			a->size = o->size;
			return 0;
		}
	return -ENOENT_;
}

static int ioc_create_dumb(drm_filep_t *fp, void *d)
{
	struct drm_mode_create_dumb *c = d;
	if (c->flags || !c->width || !c->height || !c->bpp) return -EINVAL_;
	if (c->width > 16384 || c->height > 16384 || c->bpp > 64) return -EINVAL_;
	uint32_t cpp = (c->bpp + 7) / 8;
	uint64_t pitch = ((uint64_t)c->width * cpp + 63) & ~63ULL;   /* scanout wants 64-byte strides */
	uint64_t size = (pitch * c->height + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
	drm_gem_t *o = drm_gem_alloc(size);
	if (!o) return -ENOMEM_;
	o->stride = (uint32_t)pitch;             /* before the driver sees it (handle_open) */
	o->card = fp->card;
	uint32_t h;
	int e = drm_gem_handle_new(fp, o, &h);
	drm_gem_put(o);                          /* the handle holds it now */
	if (e) return e;
	c->handle = h;
	c->pitch  = (uint32_t)pitch;
	c->size   = size;
	return 0;
}

uint64_t drm_gem_mmap_offset(drm_gem_t *o)
{
	if (!o->mmap_off) { o->mmap_off = gem_next_off; gem_next_off += o->size + PAGE_SIZE; }
	return o->mmap_off;
}

static int ioc_map_dumb(drm_filep_t *fp, void *d)
{
	struct drm_mode_map_dumb *m = d;
	drm_gem_t *o = drm_gem_lookup(fp, m->handle);
	if (!o) return -ENOENT_;
	m->offset = drm_gem_mmap_offset(o);
	return 0;
}

static int ioc_destroy_dumb(drm_filep_t *fp, void *d)
{
	struct drm_mode_destroy_dumb *m = d;
	return gem_handle_delete(fp, m->handle);
}

static int ioc_prime_handle_to_fd(drm_filep_t *fp, void *d)
{
	struct drm_prime_handle *a = d;
	if (a->flags & ~(uint32_t)(DRM_CLOEXEC | DRM_RDWR)) return -EINVAL_;
	drm_gem_t *o = drm_gem_lookup(fp, a->handle);
	if (!o) return -ENOENT_;
	dmabuf_t *b = kmalloc(sizeof(*b));
	if (!b) return -ENOMEM_;
	memset(b, 0, sizeof(*b));
	poll_src_init(&b->src);
	b->o = o;
	int fd = drm_anon_fd(&dmabuf_fops, b, 0xdb000000ULL + (uint64_t)(uintptr_t)o / 64, (int)a->flags);
	if (fd < 0) { kfree(b); return fd; }
	drm_gem_get(o);
	a->fd = fd;
	return 0;
}

/* runs without drm_lock: the fput at its end may be the last and close a dma-buf */
static int ioc_prime_fd_to_handle(drm_filep_t *fp, void *d)
{
	struct drm_prime_handle *a = d;
	vfs_file_t *f = fget(task_current()->fds, a->fd);
	if (!f) return -EBADF_;
	int e = -EINVAL_;
	if (mutex_lock_killable(&drm_lock)) { e = -EINTR_; goto out; }
	if (f->inode && f->inode->fops == &dmabuf_fops && f->inode->priv) {
		drm_gem_t *o = ((dmabuf_t *)f->inode->priv)->o;
		uint32_t h = gem_handle_of(fp, o);
		drm_gem_t *in = o;
		e = h || o->card == fp->card ? 0 : gem_import(fp, o, &in);
		if (!e && !h) e = drm_gem_handle_new(fp, in, &h);
		if (in != o) drm_gem_put(in);    /* the handle holds it now */
		if (!e) a->handle = h;
	}
	mutex_unlock(&drm_lock);
out:
	fput(f);
	return e;
}

static int ioc_atomic(drm_filep_t *fp, void *d) { (void)fp; (void)d; return -EOPNOTSUPP_; }

/* ── dispatch ────────────────────────────────────────────────── */

#define D(nr, st, fl, f) [nr] = { sizeof(st), fl, f }
static const drm_ioctl_desc_t drm_ioctls[256] = {
	D(DRM_NR_VERSION,           struct drm_version,        F_RENDER, ioc_version),
	D(DRM_NR_GET_UNIQUE,        struct drm_unique,         0, ioc_get_unique),
	D(DRM_NR_GET_MAGIC,         struct drm_auth,           0, ioc_get_magic),
	D(DRM_NR_SET_VERSION,       struct drm_set_version,    0, ioc_set_version),
	D(DRM_NR_AUTH_MAGIC,        struct drm_auth,           0, ioc_auth_magic),
	D(DRM_NR_SET_MASTER,        uint32_t,                  0, ioc_set_master),
	D(DRM_NR_DROP_MASTER,       uint32_t,                  0, ioc_drop_master),
	D(DRM_NR_GEM_CLOSE,         struct drm_gem_close,      F_RENDER, ioc_gem_close),
	D(DRM_NR_GEM_FLINK,         struct drm_gem_flink,      0, ioc_gem_flink),
	D(DRM_NR_GEM_OPEN,          struct drm_gem_open,       0, ioc_gem_open),
	D(DRM_NR_GET_CAP,           struct drm_get_cap,        F_RENDER, ioc_get_cap),
	D(DRM_NR_SET_CLIENT_CAP,    struct drm_set_client_cap, 0, ioc_set_client_cap),
	D(DRM_NR_PRIME_HANDLE_TO_FD, struct drm_prime_handle,  F_RENDER, ioc_prime_handle_to_fd),
	D(DRM_NR_PRIME_FD_TO_HANDLE, struct drm_prime_handle,  F_RENDER | F_NOLOCK, ioc_prime_fd_to_handle),
	D(DRM_NR_WAIT_VBLANK,       union drm_wait_vblank,     F_CARD | F_NOLOCK, drm_ioctl_wait_vblank),
	D(DRM_NR_CRTC_GET_SEQUENCE, struct drm_crtc_get_sequence, F_CARD, drm_ioctl_crtc_get_sequence),
	D(DRM_NR_CRTC_QUEUE_SEQUENCE, struct drm_crtc_queue_sequence, F_CARD, drm_ioctl_crtc_queue_sequence),
	D(DRM_NR_MODE_GETRESOURCES, struct drm_mode_card_res,  F_CARD, drm_ioctl_getresources),
	D(DRM_NR_MODE_GETCRTC,      struct drm_mode_crtc,      F_CARD, drm_ioctl_getcrtc),
	D(DRM_NR_MODE_SETCRTC,      struct drm_mode_crtc,      F_CARD | F_MASTER, drm_ioctl_setcrtc),
	D(DRM_NR_MODE_CURSOR,       struct drm_mode_cursor,    F_CARD | F_MASTER, drm_ioctl_cursor),
	D(DRM_NR_MODE_CURSOR2,      struct drm_mode_cursor2,   F_CARD | F_MASTER, drm_ioctl_cursor2),
	D(DRM_NR_MODE_GETGAMMA,     struct drm_mode_crtc_lut,  F_CARD, drm_ioctl_getgamma),
	D(DRM_NR_MODE_SETGAMMA,     struct drm_mode_crtc_lut,  F_CARD | F_MASTER, drm_ioctl_setgamma),
	D(DRM_NR_MODE_GETENCODER,   struct drm_mode_get_encoder, F_CARD, drm_ioctl_getencoder),
	D(DRM_NR_MODE_GETCONNECTOR, struct drm_mode_get_connector, F_CARD, drm_ioctl_getconnector),
	D(DRM_NR_MODE_GETPROPERTY,  struct drm_mode_get_property, F_CARD, drm_ioctl_getproperty),
	D(DRM_NR_MODE_SETPROPERTY,  struct drm_mode_connector_set_property, F_CARD | F_MASTER, drm_ioctl_setproperty),
	D(DRM_NR_MODE_GETPROPBLOB,  struct drm_mode_get_blob,  F_CARD, drm_ioctl_getpropblob),
	D(DRM_NR_MODE_GETFB,        struct drm_mode_fb_cmd,    F_CARD, drm_ioctl_getfb),
	D(DRM_NR_MODE_GETFB2,       struct drm_mode_fb_cmd2,   F_CARD, drm_ioctl_getfb2),
	D(DRM_NR_MODE_ADDFB,        struct drm_mode_fb_cmd,    F_CARD, drm_ioctl_addfb),
	D(DRM_NR_MODE_ADDFB2,       struct drm_mode_fb_cmd2,   F_CARD, drm_ioctl_addfb2),
	D(DRM_NR_MODE_RMFB,         uint32_t,                  F_CARD, drm_ioctl_rmfb),
	D(DRM_NR_MODE_CLOSEFB,      struct drm_mode_closefb,   F_CARD, drm_ioctl_closefb),
	D(DRM_NR_MODE_PAGE_FLIP,    struct drm_mode_crtc_page_flip, F_CARD | F_MASTER, drm_ioctl_page_flip),
	D(DRM_NR_MODE_DIRTYFB,      struct drm_mode_fb_dirty_cmd, F_CARD, drm_ioctl_dirtyfb),
	D(DRM_NR_MODE_CREATE_DUMB,  struct drm_mode_create_dumb, F_CARD, ioc_create_dumb),
	D(DRM_NR_MODE_MAP_DUMB,     struct drm_mode_map_dumb,  F_CARD, ioc_map_dumb),
	D(DRM_NR_MODE_DESTROY_DUMB, struct drm_mode_destroy_dumb, F_CARD, ioc_destroy_dumb),
	D(DRM_NR_MODE_GETPLANERESOURCES, struct drm_mode_get_plane_res, F_CARD, drm_ioctl_getplaneresources),
	D(DRM_NR_MODE_GETPLANE,     struct drm_mode_get_plane, F_CARD, drm_ioctl_getplane),
	D(DRM_NR_MODE_SETPLANE,     struct drm_mode_set_plane, F_CARD | F_MASTER, drm_ioctl_setplane),
	D(DRM_NR_MODE_OBJ_GETPROPERTIES, struct drm_mode_obj_get_properties, F_CARD, drm_ioctl_obj_getproperties),
	D(DRM_NR_MODE_OBJ_SETPROPERTY, struct drm_mode_obj_set_property, F_CARD | F_MASTER, drm_ioctl_obj_setproperty),
	D(DRM_NR_MODE_ATOMIC,       uint64_t,                  F_CARD, ioc_atomic),
	D(DRM_NR_MODE_CREATEPROPBLOB, struct drm_mode_create_blob, F_CARD, drm_ioctl_createpropblob),
	D(DRM_NR_MODE_DESTROYPROPBLOB, struct drm_mode_destroy_blob, F_CARD, drm_ioctl_destroypropblob),
	D(DRM_NR_SYNCOBJ_CREATE,    struct drm_syncobj_create,  F_RENDER, drm_ioctl_syncobj_create),
	D(DRM_NR_SYNCOBJ_DESTROY,   struct drm_syncobj_destroy, F_RENDER, drm_ioctl_syncobj_destroy),
	D(DRM_NR_SYNCOBJ_HANDLE_TO_FD, struct drm_syncobj_handle, F_RENDER, drm_ioctl_syncobj_handle_to_fd),
	D(DRM_NR_SYNCOBJ_FD_TO_HANDLE, struct drm_syncobj_handle, F_RENDER | F_NOLOCK, drm_ioctl_syncobj_fd_to_handle),
	D(DRM_NR_SYNCOBJ_WAIT,      struct drm_syncobj_wait,    F_RENDER | F_NOLOCK, drm_ioctl_syncobj_wait),
	D(DRM_NR_SYNCOBJ_RESET,     struct drm_syncobj_array,   F_RENDER, drm_ioctl_syncobj_reset),
	D(DRM_NR_SYNCOBJ_SIGNAL,    struct drm_syncobj_array,   F_RENDER, drm_ioctl_syncobj_signal),
	D(DRM_NR_SYNCOBJ_TIMELINE_WAIT, struct drm_syncobj_timeline_wait, F_RENDER | F_NOLOCK, drm_ioctl_syncobj_timeline_wait),
	D(DRM_NR_SYNCOBJ_QUERY,     struct drm_syncobj_timeline_array, F_RENDER, drm_ioctl_syncobj_query),
	D(DRM_NR_SYNCOBJ_TRANSFER,  struct drm_syncobj_transfer, F_RENDER, drm_ioctl_syncobj_transfer),
	D(DRM_NR_SYNCOBJ_TIMELINE_SIGNAL, struct drm_syncobj_timeline_array, F_RENDER, drm_ioctl_syncobj_timeline_signal),
};

static int drm_ioctl(vfs_file_t *f, uint32_t cmd, uint64_t arg)
{
	drm_filep_t *fp = f->priv;
	if (!fp) return -EBADF_;
	if (DRM_IOC_TYPE(cmd) != DRM_IOCTL_BASE) return -ENOTTY_;
	uint32_t nr = DRM_IOC_NR(cmd);
	const drm_ioctl_desc_t *dsc;
	if (nr >= DRM_COMMAND_BASE && nr < DRM_COMMAND_END) {
		const drm_driver_t *v = driver_of(fp->card);
		if (!v || nr - DRM_COMMAND_BASE >= v->nioctls) return -EINVAL_;
		dsc = &v->ioctls[nr - DRM_COMMAND_BASE];
	} else dsc = &drm_ioctls[nr];
	if (!dsc->fn) return -EINVAL_;
	if (fp->render && !(dsc->flags & F_RENDER)) return -EACCES_;
	int empty = 0;
	if (fp->card && (dsc->flags & F_CARD) && nr != DRM_NR_MODE_CREATE_DUMB && nr != DRM_NR_MODE_MAP_DUMB && nr != DRM_NR_MODE_DESTROY_DUMB) empty = 1;
	if (fp->card && (dsc->flags & F_CARD) && !has_heads(fp)) return -EOPNOTSUPP_;   /* no screen */

	uint8_t kbuf[256] __attribute__((aligned(8)));
	uint32_t usize = DRM_IOC_SIZE(cmd), dir = DRM_IOC_DIR(cmd);
	uint32_t n = usize < dsc->size ? usize : dsc->size;
	if (dsc->size > sizeof(kbuf)) return -EINVAL_;
	memset(kbuf, 0, sizeof(kbuf));           /* an older, shorter struct reads as zeros past its end */
	if ((dir & DRM_IOC_WRITE) && n && copy_from_user(kbuf, (void *)(uintptr_t)arg, n)) return -EFAULT_;

	int r;
	if (empty) {
		r = dark_kms(fp, nr, kbuf);
	} else if (dsc->flags & F_NOLOCK) {
		r = dsc->fn(fp, kbuf);
	} else {
		if (mutex_lock_killable(&drm_lock)) return -EINTR_;
		drm_filep_t **m = master_of(fp);
		if ((dsc->flags & F_MASTER) && *m != fp) {
			/* nobody holds the card: whoever modesets now becomes master, as on Linux
			 * when the previous master has closed */
			if (!*m) *m = fp;
		}
		r = ((dsc->flags & F_MASTER) && *m != fp) ? -EACCES_ : dsc->fn(fp, kbuf);
		give_t *g = gives;
		gives = NULL;
		mutex_unlock(&drm_lock);
		r = gives_out(g, r);
	}
	if ((dir & DRM_IOC_READ) && n && copy_to_user((void *)(uintptr_t)arg, kbuf, n)) return -EFAULT_;
	return r;
}

static vfs_fops_t drm_fops = {
	.open      = drm_open,
	.close     = drm_close,
	.read      = drm_read,
	.poll      = drm_poll,
	.poll_src  = drm_poll_src,
	.ioctl     = drm_ioctl,
	.mmap_file = drm_mmap_file,
	.mmap_page = drm_mmap_page,
};

/* ── init ────────────────────────────────────────────────────── */

void drm_init(void)
{
	uint8_t b, dv, fn;
	if (pci_find_class(0x03, 0x00, 0x00, &b, &dv, &fn) == 0) {
		drm_pci_found = 1;
		drm_pci_bus = b; drm_pci_dev = dv; drm_pci_fn = fn;
	}
	if (drm_kms_init() != 0) return;          /* no display we can drive */
	const drm_display_t *hw = drm_display();
	if (hw) {
		strcpy(drm_driver_name, hw->name);
		if (hw->driver) drm_drv = hw->driver();   /* GEM/execbuffer ioctls; the GPU itself starts on first use */
		/* a driver of the PCI function says so there (sysfs driver link, DRIVER=) */
		if (drm_pci_found && hw->sysfs_driver && strncmp(hw->sysfs_driver, "pci/drivers/", 12) == 0)
			pci_set_driver(drm_pci_bus, drm_pci_dev, drm_pci_fn, hw->sysfs_driver + 12);   /* a probe may have found another than b:dv.fn */
	}
#if IS_ENABLED(CONFIG_DRM_I915_MOCK)
	strcpy(drm_driver_name, "i915");
	drm_drv = ranix_i915_mock();
#endif
	drm_kms_start();
	drm_ready = 1;
	devfs_register_device_gid("dri/card0", S_IFCHR | 0660, DEVFS_GID_VIDEO, (DRM_MAJOR << 8) | 0, &drm_fops);
	if (drm_renders()) devfs_register_device_gid("dri/renderD128", S_IFCHR | 0660, DEVFS_GID_VIDEO, (DRM_MAJOR << 8) | DRM_MINOR_RENDER, &drm_fops);
	tick_register(drm_kms_tick);
	kprintf("drm: %s on /dev/dri/card0%s\n", drm_driver_name, drm_renders() ? " and renderD128" : ", which shows and does not draw");
}

int drm_is_ready(void) { return drm_ready; }

/* Does the card with the screen draw? A driver that does takes work by calls of its own.
 * Only then is there a render node (Linux: DRIVER_RENDER): a program that finds one
 * expects to draw with it. Mesa took a display's for a GPU and asked it for buffers it
 * may not give, and KWin's overview stayed empty. */
int drm_renders(void) { return drm_drv && drm_drv->nioctls; }

static void card_release(device_t *d) { (void)d; }   /* cards stay */

int drm_card_add(drm_card_t *c)
{
	int n = 0;
	mutex_lock(&drm_lock);
	while (n < CARDS && cards[n]) n++;
	int e = n == CARDS ? -ENOSPC_ :
	        sysfs_pci_devpath(c->bus << 8 | c->dev << 3 | c->fn, c->base, sizeof(c->base)) < 0 ? -ENODEV_ : 0;
	if (!e) {
		if (!n) workq_start(&imports, "drm_import", 1);
		c->minor = n + 1;
		cards[n] = c;                    /* its nodes can be opened from here on */
	}
	mutex_unlock(&drm_lock);
	if (e) return e;
	for (int i = 0; i < 2; i++) {            /* the card, its render node */
		device_t *d = &c->node[i];
		int m = c->minor + (i ? DRM_MINOR_RENDER : 0);
		ksnprintf(c->devname[i], sizeof(c->devname[i]), i ? "dri/renderD%d" : "dri/card%d", m);
		ksnprintf(d->name, sizeof(d->name), "%s", c->devname[i] + 4);
		d->base = c->base;
		d->cls = "drm";
		d->type = "drm_minor";
		d->devt = device_mkdev(DRM_MAJOR, (unsigned)m);
		d->devt_valid = 1;
		d->devname = c->devname[i];
		d->devmode = c->mode;
		d->devgid = DEVFS_GID_VIDEO;
		d->fops = &drm_fops;
		d->release = card_release;
		device_init(d);
		e = device_add(d);
		if (e) return e;
	}
	kprintf("drm: %s on /dev/%s and %s\n", c->name, c->devname[0], c->devname[1]);
	return 0;
}
EXPORT(drm_card_add);
EXPORT(drm_gem_lookup);
EXPORT(drm_gem_get);
EXPORT(drm_gem_put);
EXPORT(drm_gem_free_pages);
EXPORT(drm_gem_handle_new);
EXPORT(drm_gem_mmap_offset);
EXPORT(drm_lock);

/* for a card's module */
EXPORT(drm_gem_use_reserve);
EXPORT(drm_gem_use);
