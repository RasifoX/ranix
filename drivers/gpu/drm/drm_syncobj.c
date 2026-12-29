/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Ranix DRM: syncobj, a place in a file's handle table that holds a fence, and
 * which another submission replaces. Vulkan's semaphores and fences, and Mesa's
 * between processes, are these.
 *
 * Binary: the last fence put in, or none. Timeline: that fence is a point
 * (drm_fence_point), which leads to those before it that have not ended. A point
 * covers the ones before it too, so waiting for p is waiting for the first point at
 * or after p. As on Linux the timeline is the fence's, not the syncobj's: a plain
 * one put in its place (SIGNAL, RESET, a binary import) ends it, and one taken from
 * another timeline (TRANSFER, a sync_file) goes on from its place there.
 *
 * Everything here runs in task context under drm_lock; only fences are touched
 * from interrupts.
 */
#include <kernel/export.h>
#include <kernel/vfs.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/vm.h>
#include <kernel/lib/string.h>
#include <kernel/proc.h>
#include <kernel/hal.h>
#include <kernel/sync.h>
#include "drm_priv.h"

#define SYNCOBJ_MAX 4096                   /* handles in one array call; Linux takes what there is memory for */

struct drm_syncobj {
	uint32_t     refs;
	drm_fence_t *fence;                /* the last one put in, NULL: none */
	drm_fence_t *coming;               /* goes up at the next submission: for who waits for one */
};

static const drm_fence_ops_t coming_ops = { .driver = "drm", .timeline = "submit" };

static drm_syncobj_t *lookup(drm_filep_t *fp, uint32_t h)
{
	return h && h <= fp->nsyncobjs ? fp->syncobjs[h - 1] : NULL;
}

/* takes f's reference; tells who waits for a submission */
static void put_in(drm_syncobj_t *s, drm_fence_t *f)
{
	drm_fence_put(s->fence);
	s->fence = f;
	if (!f || !s->coming) return;
	drm_fence_signal(s->coming, 0);
	drm_fence_put(s->coming);
	s->coming = NULL;
}

static void put(drm_syncobj_t *s)
{
	if (!s || --s->refs) return;
	drm_fence_put(s->fence);
	if (s->coming) { drm_fence_signal(s->coming, 0); drm_fence_put(s->coming); }
	kfree(s);
}

/* f and all that is there already, at point: s is a timeline from now on */
static int add_point(drm_syncobj_t *s, uint64_t point, drm_fence_t *f)
{
	drm_fence_t *p = drm_fence_point(f, s->fence, point);
	if (!p) return -ENOMEM_;
	put_in(s, p);
	return 0;
}

/* f (its own reference is taken) at point; 0: in place of what is there. NULL f empties it. */
static int attach(drm_syncobj_t *s, uint64_t point, drm_fence_t *f)
{
	if (point && f) return add_point(s, point, f);
	put_in(s, drm_fence_get(f));
	return 0;
}

/* a reference to the fence of point (0: all there is), NULL when not submitted yet */
static drm_fence_t *fence_at(drm_syncobj_t *s, uint64_t point)
{
	drm_fence_t *f = s->fence;
	if (!point) return drm_fence_get(f);
	drm_place_t *p = drm_fence_place(f);
	if (!p || point > p->at) return NULL;
	while (p && point <= p->before) p = drm_fence_place(f = p->prev);      /* an earlier one covers it */
	return p ? drm_fence_get(f) : drm_fence_none();
}

/* how far its timeline has come, 0: it is none */
static uint64_t passed(drm_syncobj_t *s)
{
	drm_fence_t *f = s->fence;
	drm_place_t *p = drm_fence_place(f);
	while (p && p->prev) p = drm_fence_place(f = p->prev);
	return !p ? 0 : drm_fence_done(f) ? p->at : p->before;
}

/* for drivers (drm_priv.h) */
drm_syncobj_t *drm_syncobj_find(drm_filep_t *fp, uint32_t h) { return lookup(fp, h); }
int drm_syncobj_attach(drm_syncobj_t *s, uint64_t point, drm_fence_t *f) { return attach(s, point, f); }
drm_fence_t *drm_syncobj_fence(drm_syncobj_t *s, uint64_t point) { return fence_at(s, point); }

void drm_syncobj_file_close(drm_filep_t *fp)
{
	for (uint32_t i = 0; i < fp->nsyncobjs; i++) put(fp->syncobjs[i]);
	kfree(fp->syncobjs);
}

/* ── handles and fds ─────────────────────────────────────────── */

static int handle_new(drm_filep_t *fp, drm_syncobj_t *s, uint32_t *h)
{
	for (;;) {
		for (uint32_t i = 0; i < fp->nsyncobjs; i++)
			if (!fp->syncobjs[i]) { fp->syncobjs[i] = s; s->refs++; *h = i + 1; return 0; }
		int e = drm_slot_grow((void ***)&fp->syncobjs, &fp->nsyncobjs);
		if (e) return e;
	}
}

int drm_ioctl_syncobj_create(drm_filep_t *fp, void *d)
{
	struct drm_syncobj_create *c = d;
	if (c->flags & ~(uint32_t)DRM_SYNCOBJ_CREATE_SIGNALED) return -EINVAL_;
	drm_syncobj_t *s = kmalloc(sizeof(*s));
	if (!s) return -ENOMEM_;
	memset(s, 0, sizeof(*s));
	if (c->flags & DRM_SYNCOBJ_CREATE_SIGNALED) s->fence = drm_fence_none();
	s->refs = 1;
	int e = handle_new(fp, s, &c->handle);
	put(s);                                    /* the handle has its own */
	return e;
}

int drm_ioctl_syncobj_destroy(drm_filep_t *fp, void *d)
{
	struct drm_syncobj_destroy *c = d;
	drm_syncobj_t *s = lookup(fp, c->handle);
	if (!s || c->pad) return -EINVAL_;
	fp->syncobjs[c->handle - 1] = NULL;
	put(s);
	return 0;
}

static int syncobjfd_close(vfs_file_t *f)
{
	mutex_lock(&drm_lock);
	put(f->inode->priv);
	f->inode->priv = NULL;
	mutex_unlock(&drm_lock);
	return 0;
}

static vfs_fops_t syncobj_fops = { .no_poll = 1, .close = syncobjfd_close };

int drm_ioctl_syncobj_handle_to_fd(drm_filep_t *fp, void *d)
{
	struct drm_syncobj_handle *a = d;
	if (a->pad || (a->flags & ~(uint32_t)DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE)) return -EINVAL_;
	drm_syncobj_t *s = lookup(fp, a->handle);
	if (!s) return -ENOENT_;
	int fd;
	if (a->flags & DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE) {
		if (!s->fence) return -EINVAL_;    /* nothing submitted: no fence to export */
		fd = drm_fence_fd(s->fence);
	} else {
		s->refs++;
		fd = drm_anon_fd(&syncobj_fops, s, 0x5e000000ULL + (uint64_t)(uintptr_t)s / 64, DRM_CLOEXEC | DRM_RDWR);
		if (fd < 0) s->refs--;
	}
	if (fd < 0) return fd;
	a->fd = fd;
	return 0;
}

/* without drm_lock: the fput at its end may be the last and close a syncobj fd */
int drm_ioctl_syncobj_fd_to_handle(drm_filep_t *fp, void *d)
{
	struct drm_syncobj_handle *a = d;
	if (a->pad || (a->flags & ~(uint32_t)DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE)) return -EINVAL_;
	int e = -EINVAL_;
	if (a->flags & DRM_SYNCOBJ_FD_TO_HANDLE_FLAGS_IMPORT_SYNC_FILE) {
		drm_fence_t *in = drm_fence_from_fd(a->fd);
		if (!in) return -EINVAL_;
		if (mutex_lock_killable(&drm_lock)) { drm_fence_put(in); return -EINTR_; }
		drm_syncobj_t *s = lookup(fp, a->handle);
		e = s ? attach(s, 0, in) : -ENOENT_;
		mutex_unlock(&drm_lock);
		drm_fence_put(in);
		return e;
	}
	vfs_file_t *f = fget(task_current()->fds, a->fd);
	if (!f) return -EINVAL_;
	if (mutex_lock_killable(&drm_lock)) e = -EINTR_;
	else {
		if (f->inode->fops == &syncobj_fops && f->inode->priv) e = handle_new(fp, f->inode->priv, &a->handle);
		mutex_unlock(&drm_lock);
	}
	fput(f);
	return e;
}

/* ── arrays: reset, signal, query, transfer ──────────────────── */

static int find_all(drm_filep_t *fp, const uint32_t *h, uint32_t n, drm_syncobj_t **out)
{
	for (uint32_t i = 0; i < n; i++) if (!(out[i] = lookup(fp, h[i]))) return -ENOENT_;
	return 0;
}

/* the caller's n handles, and their points if it gave any (upts), else 0; free it with kfree */
typedef struct { drm_syncobj_t **s; uint64_t *pt; uint32_t *h; } array_t;

static int array(drm_filep_t *fp, uint64_t uh, uint64_t upts, uint32_t n, array_t **out)
{
	*out = NULL;
	if (!n || n > SYNCOBJ_MAX) return -EINVAL_;
	array_t *a = kmalloc(sizeof(*a) + n * (sizeof(*a->s) + sizeof(*a->pt) + sizeof(*a->h)));
	if (!a) return -ENOMEM_;
	a->s = (drm_syncobj_t **)(a + 1);
	a->pt = (uint64_t *)(a->s + n);
	a->h = (uint32_t *)(a->pt + n);
	*out = a;
	int e = drm_fetch(a->h, uh, n * sizeof(*a->h));
	if (!upts) memset(a->pt, 0, n * sizeof(*a->pt));
	else if (!e) e = drm_fetch(a->pt, upts, n * sizeof(*a->pt));
	return e ? e : find_all(fp, a->h, n, a->s);
}

static int put_all(drm_filep_t *fp, struct drm_syncobj_array *a, drm_fence_t *f)
{
	if (a->pad) return -EINVAL_;
	array_t *o;
	int e = array(fp, a->handles, 0, a->count_handles, &o);
	for (uint32_t i = 0; !e && i < a->count_handles; i++) e = attach(o->s[i], 0, f);
	kfree(o);
	return e;
}

int drm_ioctl_syncobj_reset(drm_filep_t *fp, void *d) { return put_all(fp, d, NULL); }

int drm_ioctl_syncobj_signal(drm_filep_t *fp, void *d)
{
	drm_fence_t *now = drm_fence_now();
	int e = now ? put_all(fp, d, now) : -ENOMEM_;
	drm_fence_put(now);
	return e;
}

int drm_ioctl_syncobj_timeline_signal(drm_filep_t *fp, void *d)
{
	struct drm_syncobj_timeline_array *a = d;
	if (a->flags) return -EINVAL_;
	array_t *o;
	int e = array(fp, a->handles, a->points, a->count_handles, &o);
	drm_fence_t *none = drm_fence_none();
	for (uint32_t i = 0; !e && i < a->count_handles; i++) e = add_point(o->s[i], o->pt[i], none);
	drm_fence_put(none);
	kfree(o);
	return e;
}

int drm_ioctl_syncobj_query(drm_filep_t *fp, void *d)
{
	struct drm_syncobj_timeline_array *a = d;
	if (a->flags & ~(uint32_t)DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) return -EINVAL_;
	array_t *o;
	int e = array(fp, a->handles, 0, a->count_handles, &o);
	for (uint32_t i = 0; !e && i < a->count_handles; i++) {
		drm_place_t *p = drm_fence_place(o->s[i]->fence);
		o->pt[i] = !(a->flags & DRM_SYNCOBJ_QUERY_FLAGS_LAST_SUBMITTED) ? passed(o->s[i]) : p ? p->at : 0;
	}
	if (!e) e = drm_give(a->points, o->pt, a->count_handles * sizeof(*o->pt));
	kfree(o);
	return e;
}

int drm_ioctl_syncobj_transfer(drm_filep_t *fp, void *d)
{
	struct drm_syncobj_transfer *t = d;
	if (t->pad) return -EINVAL_;
	drm_syncobj_t *src = lookup(fp, t->src_handle), *dst = lookup(fp, t->dst_handle);
	if (!src || !dst) return -ENOENT_;
	drm_fence_t *f = fence_at(src, t->src_point);
	if (!f) return -EINVAL_;
	int e = attach(dst, t->dst_point, f);
	drm_fence_put(f);
	return e;
}

/* ── WAIT and TIMELINE_WAIT ──────────────────────────────────── */

/* under drm_lock: what to wait on for one entry. *there: its fence is submitted,
 * else the reference is to one that goes up at the next submission. */
static drm_fence_t *entry(drm_syncobj_t *s, uint64_t point, int available, int *there)
{
	drm_fence_t *f = fence_at(s, point);
	*there = f != NULL;
	if (f && available) { drm_fence_put(f); return drm_fence_none(); }
	if (f) return f;
	if (!s->coming) s->coming = drm_fence_new(&coming_ops);
	return drm_fence_get(s->coming);
}

/* without drm_lock */
static int wait_common(drm_filep_t *fp, uint64_t uh, uint64_t upts, uint32_t n, int64_t timeout, uint32_t flags, uint32_t *first)
{
	if (n > SYNCOBJ_MAX || (flags & ~0xfu)) return -EINVAL_;
	if (!n) return 0;                          /* as on Linux, where the calls that change something refuse it */
	int all = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) != 0;
	int avail = (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE) != 0;
	int submit = avail || (flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT);
	uint64_t end = timeout > 0 ? (uint64_t)timeout : 0;
	struct slot { drm_syncobj_t *s; uint64_t pt; drm_fence_t *f; int there; } *w;
	drm_fence_t **f;
	uint32_t *h;
	drm_syncobj_t **s = kmalloc(n * (sizeof(*s) + sizeof(*f) + sizeof(*w) + sizeof(*h)));
	if (!s) return -ENOMEM_;
	f = (drm_fence_t **)(s + n);
	w = (struct slot *)(f + n);
	h = (uint32_t *)(w + n);
	memset(w, 0, n * sizeof(*w));
	int e = copy_from_user(h, (void *)(uintptr_t)uh, n * sizeof(*h)) ? -EFAULT_ : 0;
	for (uint32_t i = 0; upts && !e && i < n; i++)
		if (copy_from_user(&w[i].pt, (void *)(uintptr_t)(upts + i * 8ULL), 8)) e = -EFAULT_;
	if (e || mutex_lock_killable(&drm_lock)) { kfree(s); return e ? e : -EINTR_; }
	e = find_all(fp, h, n, s);
	for (uint32_t i = 0; !e && i < n; i++) { w[i].s = s[i]; s[i]->refs++; }
	while (!e) {                               /* once, and again after each submission waited for */
		int missing = 0;
		for (uint32_t i = 0; !e && i < n; i++) {
			if (!w[i].there) {
				drm_fence_put(w[i].f);
				w[i].f = entry(w[i].s, w[i].pt, avail, &w[i].there);
				if (!w[i].f) e = -ENOMEM_;
				else if (!w[i].there && !submit) e = -EINVAL_;   /* no fence, and the caller does not wait for one */
			}
			missing |= !w[i].there;
			f[i] = w[i].f;
		}
		mutex_unlock(&drm_lock);
		uint32_t at = 0;
		if (!e) e = drm_fence_wait_many(f, n, all, end ? end : 1, &at);
		mutex_lock(&drm_lock);
		if (!e && (all ? !missing : w[at].there)) { *first = at; break; }
	}
	for (uint32_t i = 0; i < n; i++) { drm_fence_put(w[i].f); if (w[i].s) put(w[i].s); }
	mutex_unlock(&drm_lock);
	kfree(s);
	return e;
}

int drm_ioctl_syncobj_wait(drm_filep_t *fp, void *d)
{
	struct drm_syncobj_wait *w = d;
	if (w->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_AVAILABLE) return -EINVAL_;     /* TIMELINE_WAIT's */
	return wait_common(fp, w->handles, 0, w->count_handles, w->timeout_nsec, w->flags, &w->first_signaled);
}

int drm_ioctl_syncobj_timeline_wait(drm_filep_t *fp, void *d)
{
	struct drm_syncobj_timeline_wait *w = d;
	return wait_common(fp, w->handles, w->points, w->count_handles, w->timeout_nsec, w->flags, &w->first_signaled);
}

/* for a card's module */
EXPORT(drm_syncobj_find);
EXPORT(drm_syncobj_attach);
EXPORT(drm_syncobj_fence);
