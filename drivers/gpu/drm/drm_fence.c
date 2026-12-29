/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Ranix DRM: fences, timelines and sync_file (drm_fence.h says how drivers use
 * them).
 *
 * A fence is a flag that goes up once, with a list of callbacks for that moment.
 * Everything else here is made of that: a wait is a callback that wakes a
 * sleeper, a set of fences counts its parts' callbacks, a sync_file's poll is a
 * callback that wakes pollers.
 *
 * Locks: a fence's own spinlock is held while its callbacks run. A set's lock is
 * taken inside a part's, never the other way round, and a set never has a set as
 * a part, so the nesting is one deep. A timeline's lock covers its list only: the
 * fences are signaled after it is released.
 */
#include <kernel/export.h>
#include <kernel/vfs.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/vm.h>
#include <kernel/lib/string.h>
#include <kernel/lib/uidcount.h>
#include <kernel/proc.h>
#include <kernel/hal.h>
#include <kernel/kout.h>
#include <kernel/sync.h>
#include <kernel/poll.h>
#include "drm_priv.h"

/* ── one fence ───────────────────────────────────────────────── */

static volatile uint64_t last_ctx;

static uint64_t ctx_new(void) { return atomic_fetch_add64(&last_ctx, 1) + 1; }

/* on no timeline yet: one of its own, so that it never counts as part of another */
void drm_fence_init(drm_fence_t *f, const drm_fence_ops_t *ops)
{
	*f = (drm_fence_t){ .refs = 1, .ops = ops, .ctx = ctx_new(), .lock = SPINLOCK_INIT };
}

drm_fence_t *drm_fence_new(const drm_fence_ops_t *ops)
{
	drm_fence_t *f = kmalloc(sizeof(*f));
	if (f) drm_fence_init(f, ops);
	return f;
}

drm_fence_t *drm_fence_get(drm_fence_t *f)
{
	if (f) atomic_fetch_add32(&f->refs, 1);
	return f;
}

void drm_fence_put(drm_fence_t *f)
{
	if (!f || atomic_sub_fetch32(&f->refs, 1)) return;
	if (f->ops->free) f->ops->free(f);
	else kfree(f);
}

void drm_fence_signal(drm_fence_t *f, int err)
{
	uint64_t fl = spin_lock_irq(&f->lock);
	if (!f->status) {
		f->done_ns = drm_now_ns();
		__atomic_store_n(&f->status, err < 0 ? err : 1, __ATOMIC_RELEASE);
		for (drm_fence_cb_t *cb; (cb = f->cbs); ) {
			f->cbs = cb->next;
			if (cb->next) cb->next->pprev = &f->cbs;
			cb->next = NULL;
			cb->pprev = NULL;
			cb->fn(f, cb);                 /* cb may be gone after this */
		}
	}
	spin_unlock_irq(&f->lock, fl);
}

void drm_fence_want(drm_fence_t *f)
{
	if (!drm_fence_done(f) && f->ops->want) f->ops->want(f);
}

int drm_fence_add_cb(drm_fence_t *f, drm_fence_cb_t *cb, void (*fn)(drm_fence_t *, drm_fence_cb_t *))
{
	*cb = (drm_fence_cb_t){ .fn = fn };
	uint64_t fl = spin_lock_irq(&f->lock);
	int done = f->status != 0;
	if (!done) {
		cb->next = f->cbs;
		if (cb->next) cb->next->pprev = &cb->next;
		cb->pprev = &f->cbs;
		f->cbs = cb;
	}
	spin_unlock_irq(&f->lock, fl);
	return done;
}

int drm_fence_del_cb(drm_fence_t *f, drm_fence_cb_t *cb)
{
	uint64_t fl = spin_lock_irq(&f->lock);     /* a running fn holds it: it is over once we have it */
	int there = cb->pprev != NULL;
	if (there) {
		*cb->pprev = cb->next;
		if (cb->next) cb->next->pprev = cb->pprev;
		cb->next = NULL;
		cb->pprev = NULL;
	}
	spin_unlock_irq(&f->lock, fl);
	return there;
}

/* done since boot; its first reference is never given back. The names are what programs see on Linux. */
static const drm_fence_ops_t none_ops = { .driver = "stub", .timeline = "stub" };
static drm_fence_t none = { .refs = 1, .status = 1, .done_ns = 1, .ops = &none_ops, .lock = SPINLOCK_INIT };

drm_fence_t *drm_fence_none(void) { return drm_fence_get(&none); }

drm_fence_t *drm_fence_now(void)
{
	drm_fence_t *f = kmalloc(sizeof(*f));
	if (f) *f = (drm_fence_t){ .refs = 1, .status = 1, .done_ns = drm_now_ns(), .ops = &none_ops, .lock = SPINLOCK_INIT };
	return f;
}

/* ── timelines ───────────────────────────────────────────────── */

void drm_timeline_init(drm_timeline_t *t)
{
	*t = (drm_timeline_t){ .lock = SPINLOCK_INIT, .ctx = ctx_new() };
	t->tail = &t->first;
}

void drm_timeline_add(drm_timeline_t *t, drm_fence_t *f)
{
	drm_fence_get(f);                          /* the list's */
	uint64_t fl = spin_lock_irq(&t->lock);
	__atomic_store_n(&f->seq, t->last + 1, __ATOMIC_RELAXED);
	__atomic_store_n(&f->ctx, t->ctx, __ATOMIC_RELEASE);     /* after seq: who sees the timeline sees the place on it */
	f->next = NULL;
	*t->tail = f;
	t->tail = &f->next;
	__atomic_store_n(&t->last, f->seq, __ATOMIC_RELEASE);
	spin_unlock_irq(&t->lock, fl);
}

void drm_timeline_done(drm_timeline_t *t, uint64_t seq, int err)
{
	uint64_t fl = spin_lock_irq(&t->lock);
	if (seq > t->last) seq = t->last;          /* a number the device made up */
	drm_fence_t *f = t->first, **pp = &t->first;
	/* also those signaled on their own (one the device refused), once they are next */
	while (*pp && ((*pp)->seq <= seq || drm_fence_done(*pp))) {
		if ((*pp)->seq > seq) seq = (*pp)->seq;
		pp = &(*pp)->next;
	}
	if (pp == &t->first) f = NULL;
	else {
		t->first = *pp;
		*pp = NULL;                        /* f: the ended ones, on their own */
		if (!t->first) t->tail = &t->first;
	}
	if (seq > t->done) t->done = seq;
	spin_unlock_irq(&t->lock, fl);
	while (f) {
		drm_fence_t *n = f->next;
		f->next = NULL;
		drm_fence_signal(f, err);
		drm_fence_put(f);
		f = n;
	}
}

/* ── a set: done when all its parts are ──────────────────────── */

typedef struct fence_set {
	drm_fence_t base;
	volatile uint32_t left;            /* parts not done yet, and one while it is being built */
	volatile uint32_t err;             /* the first part's error */
	uint32_t n;                        /* never 0 */
	uid_count_t *user;                 /* it waits, and counts as this user's */
	drm_place_t place;                 /* of a point */
	struct set_part { drm_fence_cb_t cb; struct fence_set *set; drm_fence_t *f; } part[];
} fence_set_t;

/* A set that waits stays in memory until its parts have ended, also when nothing holds
 * it any more. So they are counted by user, and not by open file: closing one frees none. */
#define SETS_WAITING 4096
static uid_counts_t set_users = UID_COUNTS_INIT;

static void set_uncount(fence_set_t *s)
{
	if (!s->user) return;
	uid_count_add(s->user, -1);
	uid_count_put(&set_users, s->user);
	s->user = NULL;
}

static void set_want(drm_fence_t *f)
{
	fence_set_t *s = (fence_set_t *)f;
	for (uint32_t i = 0; i < s->n; i++) drm_fence_want(s->part[i].f);
}

static void set_free(drm_fence_t *f)
{
	while (f) {                                /* a point can be the last to hold the one before it, and so on */
		fence_set_t *s = (fence_set_t *)f;
		for (uint32_t i = 0; i < s->n; i++) drm_fence_put(s->part[i].f);
		f = s->place.prev;
		kfree(s);
		if (f && atomic_sub_fetch32(&f->refs, 1)) f = NULL;
	}
}

static const drm_fence_ops_t set_ops = { .driver = "drm", .timeline = "set", .want = set_want, .free = set_free };
static const drm_fence_ops_t point_ops = { .driver = "dma_fence_chain", .timeline = "unbound", .want = set_want, .free = set_free };

static int is_set(const drm_fence_t *f) { return f->ops == &set_ops || f->ops == &point_ops; }

static void set_count(fence_set_t *s, const drm_fence_t *part)
{
	if (part && part->status < 0) atomic_cmpxchg32(&s->err, 0, (uint32_t)part->status);
	if (atomic_sub_fetch32(&s->left, 1)) return;
	set_uncount(s);
	drm_fence_signal(&s->base, (int)s->err);
}

/* A part is done. Each armed callback holds the set, so it cannot go away under
 * one; the part itself is held by whoever signals it. */
static void set_part_done(drm_fence_t *f, drm_fence_cb_t *cb)
{
	fence_set_t *s = ((struct set_part *)cb)->set;
	set_count(s, f);
	drm_fence_put(&s->base);
}

/* put f into s, unless a later one of its timeline is there or it is done well */
static void set_take(fence_set_t *s, drm_fence_t *f)
{
	uint64_t ctx = drm_fence_ctx(f);
	for (uint32_t i = 0; i < s->n; i++) {
		drm_fence_t *o = s->part[i].f;
		if (drm_fence_ctx(o) != ctx) continue;
		if (drm_fence_later(f, o)) { s->part[i].f = drm_fence_get(f); drm_fence_put(o); }
		return;
	}
	s->part[s->n].set = s;
	s->part[s->n++].f = drm_fence_get(f);
}

static uint32_t parts_of(const drm_fence_t *f) { return is_set(f) ? ((const fence_set_t *)f)->n : 1; }
static drm_fence_t *part_of(drm_fence_t *f, uint32_t i) { return is_set(f) ? ((fence_set_t *)f)->part[i].f : f; }

/* what is still to be waited for in all n; nothing: the one that ended last. NULL: no memory. */
static fence_set_t *set_new(const drm_fence_ops_t *ops, drm_fence_t *const *f, uint32_t n)
{
	uint64_t cap = 0;
	for (uint32_t i = 0; i < n; i++) cap += parts_of(f[i]);
	fence_set_t *s = kmalloc(sizeof(*s) + cap * sizeof(s->part[0]));
	if (!s) return NULL;
	memset(s, 0, sizeof(*s) + cap * sizeof(s->part[0]));
	drm_fence_init(&s->base, ops);
	drm_fence_t *ended = NULL;
	for (uint32_t i = 0; i < n; i++)
		for (uint32_t j = 0; j < parts_of(f[i]); j++) {
			drm_fence_t *p = part_of(f[i], j);
			if (__atomic_load_n(&p->status, __ATOMIC_ACQUIRE) <= 0) set_take(s, p);
			else if (!ended || p->done_ns > ended->done_ns) ended = p;
		}
	if (!s->n) set_take(s, ended);
	return s;
}

/* s and its place are let go of when its user has too many that wait: NULL */
static drm_fence_t *set_start(fence_set_t *s)
{
	int waits = 0;
	for (uint32_t i = 0; i < s->n; i++) waits |= !drm_fence_done(s->part[i].f);
	if (waits && (!(s->user = uid_count_get(&set_users, task_current()->uid)) || uid_count_add(s->user, 1) > SETS_WAITING)) {
		set_uncount(s);
		set_free(&s->base);
		return NULL;
	}
	s->left = s->n + 1;
	for (uint32_t i = 0; i < s->n; i++) {
		drm_fence_get(&s->base);
		if (drm_fence_add_cb(s->part[i].f, &s->part[i].cb, set_part_done)) {
			set_count(s, s->part[i].f);
			drm_fence_put(&s->base);
		}
	}
	set_count(s, NULL);
	return &s->base;
}

drm_fence_t *drm_fence_all(drm_fence_t *const *f, uint32_t n)
{
	if (n == 1) return drm_fence_get(f[0]);
	fence_set_t *s = set_new(&set_ops, f, n);
	if (!s || s->n > 1) return s ? set_start(s) : NULL;
	drm_fence_t *one = drm_fence_get(s->part[0].f);          /* it stands for all */
	set_free(&s->base);
	return one;
}

/* ── a point of a syncobj's timeline: a set that knows its place ─ */

drm_place_t *drm_fence_place(drm_fence_t *f)
{
	if (!f || f->ops != &point_ops) return NULL;
	drm_place_t *p = &((fence_set_t *)f)->place;
	for (drm_fence_t *o; (o = p->prev) && drm_fence_done(o); drm_fence_put(o))
		p->prev = drm_fence_get(((fence_set_t *)o)->place.prev);
	return p;
}

drm_fence_t *drm_fence_point(drm_fence_t *f, drm_fence_t *prev, uint64_t at)
{
	drm_fence_t *both[2] = { f, prev };
	fence_set_t *s = set_new(&point_ops, both, prev ? 2 : 1);
	if (!s) return NULL;
	drm_place_t *b = drm_fence_place(prev);
	s->place.at = at;
	if (b && b->at >= at) s->place.at = b->at;               /* behind the last one: counts as it, as on Linux */
	else if (b) {
		s->place.before = b->at;
		s->place.prev = drm_fence_get(prev);
		s->base.ctx = prev->ctx;
	}
	s->base.seq = s->place.at;
	return set_start(s);
}

int drm_fence_on(const drm_fence_t *f, uint64_t ctx)
{
	if (!is_set(f)) return drm_fence_ctx(f) == ctx || drm_fence_done(f);
	const fence_set_t *s = (const fence_set_t *)f;
	for (uint32_t i = 0; i < s->n; i++)
		if (drm_fence_ctx(s->part[i].f) != ctx && !drm_fence_done(s->part[i].f)) return 0;
	return 1;
}

/* ── waiting ─────────────────────────────────────────────────── */

typedef struct { spinlock_t lock; wait_queue_t wq; uint32_t done; } waiter_t;
typedef struct { drm_fence_cb_t cb; waiter_t *w; int armed; } wait_cb_t;

static void wait_wake(drm_fence_t *f, drm_fence_cb_t *cb)
{
	(void)f;
	waiter_t *w = ((wait_cb_t *)cb)->w;        /* on the sleeper's stack: it takes f's lock (del_cb) before it returns */
	uint64_t fl = spin_lock_irq(&w->lock);
	w->done++;
	spin_unlock_irq(&w->lock, fl);
	wake_up(&w->wq);
}

static uint32_t count_done(drm_fence_t *const *f, uint32_t n, uint32_t *first)
{
	uint32_t done = 0;
	for (uint32_t i = 0; i < n; i++)
		if (drm_fence_done(f[i]) && !done++ && first) *first = i;
	return done;
}

int drm_fence_wait_many(drm_fence_t *const *f, uint32_t n, int all, uint64_t end_ns, uint32_t *first)
{
	uint32_t need = all ? n : 1;
	if (count_done(f, n, first) >= need) return 0;
	if (end_ns != DRM_FENCE_FOREVER && end_ns <= drm_now_ns()) return -ETIME_;
	waiter_t w = { .lock = SPINLOCK_INIT, .wq = WAIT_QUEUE_INIT };
	wait_cb_t one, *c = n == 1 ? &one : kmalloc(n * sizeof(*c));
	if (!c) return -ENOMEM_;
	uint32_t done = 0;
	for (uint32_t i = 0; i < n; i++) {
		c[i].w = &w;
		c[i].armed = !drm_fence_add_cb(f[i], &c[i].cb, wait_wake);
		if (c[i].armed) drm_fence_want(f[i]);
		else done++;
	}
	int r = 0;
	uint64_t fl = spin_lock_irq(&w.lock);
	w.done += done;
	while (w.done < need) {
		if (end_ns != DRM_FENCE_FOREVER && end_ns <= drm_now_ns()) { r = -ETIME_; break; }
		if (task_has_actionable_signal()) { r = -EINTR_; break; }
		if (end_ns == DRM_FENCE_FOREVER) sleep_on_locked(&w.wq, &w.lock, fl);
		else sleep_on_locked_until_ns(&w.wq, &w.lock, fl, end_ns);
		fl = spin_lock_irq(&w.lock);
	}
	spin_unlock_irq(&w.lock, fl);
	for (uint32_t i = 0; i < n; i++)
		if (c[i].armed) drm_fence_del_cb(f[i], &c[i].cb);
	if (c != &one) kfree(c);
	if (!r) count_done(f, n, first);
	return r;
}

int drm_fence_wait(drm_fence_t *f, uint64_t end_ns) { return drm_fence_wait_many(&f, 1, 1, end_ns, NULL); }

/* ── sync_file ───────────────────────────────────────────────── */

typedef struct {
	drm_fence_t *f;
	volatile uint32_t polled;          /* cb is, or was, on f */
	drm_fence_cb_t cb;                 /* wakes pollers */
	struct poll_src src;
	char name[32];                     /* given by SYNC_IOC_MERGE, else empty */
} sync_file_t;

typedef struct { char name[32]; int32_t status; uint32_t flags, num_fences, pad; uint64_t info; } file_info_t;
typedef struct { char obj_name[32], driver_name[32]; int32_t status; uint32_t flags; uint64_t timestamp_ns; } fence_info_t;
typedef struct { char name[32]; int32_t fd2, fence; uint32_t flags, pad; } merge_t;
_Static_assert(sizeof(file_info_t) == 56 && sizeof(fence_info_t) == 80 && sizeof(merge_t) == 48, "sync_file uAPI sizes");

static vfs_fops_t syncfile_fops;

static int fence_fd_named(drm_fence_t *f, const char *name)
{
	static volatile uint64_t ino = 0x5f000000ULL;
	sync_file_t *s = kmalloc(sizeof(*s));
	if (!s) return -ENOMEM_;
	memset(s, 0, sizeof(*s));
	s->f = drm_fence_get(f);
	poll_src_init(&s->src);
	if (name) memcpy(s->name, name, sizeof(s->name) - 1);
	int fd = drm_anon_fd(&syncfile_fops, s, atomic_fetch_add64(&ino, 1), DRM_CLOEXEC);
	if (fd < 0) { drm_fence_put(f); kfree(s); }
	return fd;
}

int drm_fence_fd(drm_fence_t *f) { return fence_fd_named(f, NULL); }

drm_fence_t *drm_fence_from_fd(int fd)
{
	vfs_file_t *f = fget(task_current()->fds, fd);
	if (!f) return NULL;
	drm_fence_t *r = f->inode && f->inode->fops == &syncfile_fops ? drm_fence_get(((sync_file_t *)f->inode->priv)->f) : NULL;
	fput(f);
	return r;
}

static void syncfile_wake(drm_fence_t *f, drm_fence_cb_t *cb)
{
	(void)f;
	poll_src_wake(&((sync_file_t *)((char *)cb - __builtin_offsetof(sync_file_t, cb)))->src, POLLIN);
}

static int syncfile_poll(vfs_file_t *file)
{
	sync_file_t *s = file->inode->priv;
	if (!drm_fence_done(s->f) && atomic_cmpxchg32(&s->polled, 0, 1) == 0) {
		if (drm_fence_add_cb(s->f, &s->cb, syncfile_wake)) poll_src_wake(&s->src, POLLIN);   /* one who saw polled set sleeps on it */
		else drm_fence_want(s->f);
	}
	return drm_fence_done(s->f) ? POLLIN : 0;
}

static struct poll_src *syncfile_poll_src(vfs_file_t *file) { return &((sync_file_t *)file->inode->priv)->src; }

static int syncfile_close(vfs_file_t *file)
{
	sync_file_t *s = file->inode->priv;
	file->inode->priv = NULL;
	if (s->polled) drm_fence_del_cb(s->f, &s->cb);
	drm_fence_put(s->f);
	kfree(s);
	return 0;
}

static void fence_name(char *o, size_t max, const drm_fence_t *f)
{
	kout_t k;
	kout_init(&k, o, max);
	kout_s(&k, f->ops->driver); kout_c(&k, '-'); kout_s(&k, f->ops->timeline); kout_u(&k, f->ctx);
	kout_c(&k, '-'); kout_u(&k, f->seq);
}

static void put_name(char o[32], const char *s)
{
	size_t n = strlen(s);
	memcpy(o, s, n < 31 ? n : 31);
}

static int syncfile_info(sync_file_t *s, uint64_t arg)
{
	file_info_t in;
	if (copy_from_user(&in, (void *)(uintptr_t)arg, sizeof(in))) return -EFAULT_;
	if (in.flags || in.pad) return -EINVAL_;
	uint32_t n = parts_of(s->f);
	in.status = s->f->status;
	if (in.num_fences) {
		if (in.num_fences < n) return -EINVAL_;
		for (uint32_t i = 0; i < n; i++) {
			drm_fence_t *p = part_of(s->f, i);
			fence_info_t e;
			memset(&e, 0, sizeof(e));
			put_name(e.obj_name, p->ops->timeline);
			put_name(e.driver_name, p->ops->driver);
			e.status = p->status;
			e.timestamp_ns = p->status ? p->done_ns : 0;
			if (copy_to_user((void *)(uintptr_t)(in.info + (uint64_t)i * sizeof(e)), &e, sizeof(e))) return -EFAULT_;
		}
	}
	in.num_fences = n;
	memset(in.name, 0, sizeof(in.name));
	if (s->name[0]) memcpy(in.name, s->name, sizeof(in.name));
	else fence_name(in.name, sizeof(in.name), s->f);
	return copy_to_user((void *)(uintptr_t)arg, &in, sizeof(in)) ? -EFAULT_ : 0;
}

static int syncfile_merge(sync_file_t *s, uint64_t arg)
{
	merge_t m;
	if (copy_from_user(&m, (void *)(uintptr_t)arg, sizeof(m))) return -EFAULT_;
	if (m.flags || m.pad) return -EINVAL_;
	drm_fence_t *two[2] = { s->f, drm_fence_from_fd(m.fd2) };
	if (!two[1]) return -ENOENT_;
	drm_fence_t *both = drm_fence_all(two, 2);
	drm_fence_put(two[1]);
	if (!both) return -ENOMEM_;
	m.name[sizeof(m.name) - 1] = 0;
	int fd = fence_fd_named(both, m.name);
	drm_fence_put(both);
	if (fd < 0) return fd;
	m.fence = fd;
	return copy_to_user((void *)(uintptr_t)arg, &m, sizeof(m)) ? -EFAULT_ : 0;
}

static int syncfile_ioctl(vfs_file_t *file, uint32_t cmd, uint64_t arg)
{
	sync_file_t *s = file->inode->priv;
	if (cmd == SYNC_IOC_FILE_INFO) return syncfile_info(s, arg);
	if (cmd == SYNC_IOC_MERGE) return syncfile_merge(s, arg);
	return -ENOTTY_;
}

static vfs_fops_t syncfile_fops = {
	.poll  = syncfile_poll,
	.poll_src = syncfile_poll_src,
	.ioctl = syncfile_ioctl,
	.close = syncfile_close,
};

/* for a card's module */
EXPORT(drm_fence_init);
EXPORT(drm_fence_get);
EXPORT(drm_fence_put);
EXPORT(drm_fence_signal);
EXPORT(drm_fence_fd);
EXPORT(drm_fence_from_fd);
EXPORT(drm_fence_add_cb);
EXPORT(drm_fence_want);
