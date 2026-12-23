/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Fences: "this piece of GPU work has ended". Every driver uses the same ones, and
 * everything that waits for the GPU waits on them: a buffer's WAIT, a sync_file,
 * a syncobj (binary or timeline), a dma-buf's poll, another submission.
 *
 * A submission, in a driver (the ioctl returns without waiting for the work):
 *
 *   lock drm_lock
 *   look up the buffers; drm_gem_use_reserve() for each          may fail
 *   collect what it has to wait for: drm_gem_fence(buffer),      may fail
 *     drm_fence_from_fd(in fd), drm_syncobj_fence(syncobj, point);
 *     drm_fence_all() makes one of them; drm_fence_on(it, my timeline) says
 *     that the queue's own order already covers it
 *   f = drm_fence_new(&ops)                                      may fail
 *   hand f out: drm_fence_fd(f), drm_syncobj_attach(syncobj,     may fail
 *     point, f)
 *   put the work into the device's queue and, under the same lock that decides
 *     the order there, drm_timeline_add(&timeline, f)
 *   drm_gem_use(buffer, f, writes) for each; unlock; drm_fence_put(f)
 *
 * A step that fails before the work is queued ends f with drm_fence_signal(f,
 * -errno), so that whoever got it already is not left waiting. Nothing after the
 * queueing can fail. Work that must wait for other fences is queued from a
 * callback on them (drm_fence_add_cb), or the caller sleeps first
 * (drm_fence_wait, without drm_lock).
 *
 * The end of the work: the device's interrupt (or the tick, where there is none)
 * calls drm_timeline_done(&timeline, seq, 0), which ends every fence up to seq.
 *
 * Lifetime. drm_fence_new gives the caller one reference; whoever keeps a fence
 * takes its own (each function here that keeps one does) and puts it back. The
 * timeline holds those that have not ended. The last put frees it, in any context.
 *
 * Who signals. The driver that made it, once; a later signal changes nothing.
 * Signaling is allowed in interrupt context and with interrupts off. The caller
 * holds a reference, and no lock that ops->want, ops->free or a callback takes.
 *
 * Errors. The status is 1 for work that ended well and -errno for work that
 * failed (-EIO: lost in a reset). Waits return 0 for both, as Linux's: who cares
 * looks at the status. A set has the first error of its parts, a sync_file shows
 * it in SYNC_IOC_FILE_INFO.
 *
 * A reset. Every fence handed out must still end: drm_timeline_done(&timeline,
 * timeline.last, -EIO) fails all that are left; the timeline then goes on with
 * the next number. Work the driver runs again after the reset keeps its fence.
 *
 * Waiting. Tasks sleep; end times are CLOCK_MONOTONIC in ns, as the ioctls have
 * them. ops->want(f) tells the driver that someone waits from now on: the place
 * to have the device's interrupt on.
 */
#ifndef RANIX_DRM_FENCE_H
#define RANIX_DRM_FENCE_H

#include <uapi/types.h>
#include <kernel/sync.h>

typedef struct drm_fence drm_fence_t;

typedef struct drm_fence_cb {
	struct drm_fence_cb *next, **pprev;
	void (*fn)(drm_fence_t *f, struct drm_fence_cb *cb);
} drm_fence_cb_t;

typedef struct {
	const char *driver, *timeline;    /* names for SYNC_IOC_FILE_INFO, up to 31 characters */
	void (*want)(drm_fence_t *f);     /* someone waits for f. May be NULL. May come more than once, late, or for one
	                                   * that is not queued yet; task context, drm_lock may be held, no spinlock is */
	void (*free)(drm_fence_t *f);     /* instead of kfree, for a fence inside the driver's own request; any context */
} drm_fence_ops_t;

struct drm_fence {
	volatile uint32_t refs;
	volatile int      status;         /* 0: not ended, 1: ended well, -errno: failed */
	uint64_t ctx, seq;                /* its timeline (drm_fence_ctx) and its place there: when a later one has ended, so has this one */
	uint64_t done_ns;                 /* when it was signaled */
	const drm_fence_ops_t *ops;
	spinlock_t      lock;             /* callbacks */
	drm_fence_cb_t *cbs;
	drm_fence_t    *next;             /* in the timeline, behind this one */
};

/* ── making and ending them ── */

drm_fence_t *drm_fence_new(const drm_fence_ops_t *ops);            /* NULL: no memory */
void         drm_fence_init(drm_fence_t *f, const drm_fence_ops_t *ops);   /* one inside a driver's own struct */
drm_fence_t *drm_fence_get(drm_fence_t *f);                        /* any context; NULL stays NULL, here and in put */
void         drm_fence_put(drm_fence_t *f);
void         drm_fence_signal(drm_fence_t *f, int err);            /* this one alone; err 0 or -errno */

/* One queue the device works through in order: a ring, a hardware context. */
typedef struct {
	spinlock_t    lock;
	uint64_t      ctx;                /* unique, for drm_fence_on */
	uint64_t      last, done;         /* the last number handed out, the last one ended */
	drm_fence_t  *first, **tail;      /* the ones between, in order */
} drm_timeline_t;

void drm_timeline_init(drm_timeline_t *t);
void drm_timeline_add(drm_timeline_t *t, drm_fence_t *f);          /* f->seq = ++last; what the device writes back when it is done */
void drm_timeline_done(drm_timeline_t *t, uint64_t seq, int err);  /* all up to seq have ended; a number seen before is ignored.
                                                                    * One that failed alone: drm_fence_signal it, then this with 0 */
/* the full number behind the low 32 bits that a device writes */
static inline uint64_t drm_timeline_seq(const drm_timeline_t *t, uint32_t hw)
{
	uint64_t last = __atomic_load_n(&t->last, __ATOMIC_ACQUIRE);
	return last - (uint32_t)((uint32_t)last - hw);
}

/* The timeline f is on by now: until drm_timeline_add, one of its own, and that may
 * run at the same time. Read it before f->seq, which is this timeline's then. */
static inline uint64_t drm_fence_ctx(const drm_fence_t *f) { return __atomic_load_n(&f->ctx, __ATOMIC_ACQUIRE); }
static inline int drm_fence_later(const drm_fence_t *a, const drm_fence_t *b)     /* both on one timeline */
{
	return (int64_t)(__atomic_load_n(&a->seq, __ATOMIC_RELAXED) - __atomic_load_n(&b->seq, __ATOMIC_RELAXED)) > 0;
}

/* ── putting them together ── */

drm_fence_t *drm_fence_none(void);                 /* a reference to one that has ended: "nothing to wait for" */
drm_fence_t *drm_fence_now(void);                  /* one that ends at this moment, for who asks a sync_file when. NULL: no memory */
/* one that ends when all n have; takes its own references. NULL: no memory, or the user has 4096 that wait (points count too). */
drm_fence_t *drm_fence_all(drm_fence_t *const *f, uint32_t n);
int          drm_fence_on(const drm_fence_t *f, uint64_t ctx);     /* nothing in f is off that timeline: work queued there after it needs no wait */

/* A point of a syncobj's timeline: ends when f and all of prev (NULL: none) have, and
 * knows its place. It takes the place along into a sync_file and into another
 * syncobj. NULL: as drm_fence_all. Points and their places are used under drm_lock. */
typedef struct {
	uint64_t at, before;              /* its number, and that of the point before it, 0: the first */
	drm_fence_t *prev;                /* the point before it, NULL: it has ended */
} drm_place_t;
drm_fence_t *drm_fence_point(drm_fence_t *f, drm_fence_t *prev, uint64_t at);
drm_place_t *drm_fence_place(drm_fence_t *f);      /* NULL: f is no point, or NULL */

/* ── waiting for them ── */

static inline int drm_fence_done(const drm_fence_t *f)
{
	return __atomic_load_n(&f->status, __ATOMIC_ACQUIRE) != 0;
}

#define DRM_FENCE_FOREVER (~0ULL)
/* 0 when f has ended, -ETIME at end_ns, -EINTR on a signal */
int drm_fence_wait(drm_fence_t *f, uint64_t end_ns);
/* the same for one of n (all: every one), *first the lowest that has ended; also -ENOMEM */
int drm_fence_wait_many(drm_fence_t *const *f, uint32_t n, int all, uint64_t end_ns, uint32_t *first);

/* fn(f, cb) once, when f ends: 0; or 1: it has ended already and fn will not run.
 * fn runs where f is signaled, mostly in an interrupt, with interrupts off and
 * f's lock held: it may wake, signal another fence, queue work, take a driver's
 * spinlock that is not held while signaling; not sleep, and not put f's last
 * reference. del: 1 when fn has not run and will not, 0 when it has; it is not
 * running any more either way. */
int  drm_fence_add_cb(drm_fence_t *f, drm_fence_cb_t *cb, void (*fn)(drm_fence_t *, drm_fence_cb_t *));
int  drm_fence_del_cb(drm_fence_t *f, drm_fence_cb_t *cb);
void drm_fence_want(drm_fence_t *f);               /* for who waits with a callback; the waits above do it */

/* ── as fds: sync_file ── */

int          drm_fence_fd(drm_fence_t *f);         /* a new close-on-exec fd, or -errno */
drm_fence_t *drm_fence_from_fd(int fd);            /* a reference, or NULL: not a sync_file */

/* Syncobjs (drm_syncobj_find, _fence, _attach) and buffers (drm_gem_use, _fence,
 * _wait) are in drm_priv.h. */

#endif
