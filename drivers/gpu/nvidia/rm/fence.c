/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Fences of an NVIDIA card. The card has no order of its own between the programs that use a
 * buffer: each writes a rising number into a semaphore of its when a piece of work is done,
 * and a compositor that shows the buffer before that shows half a picture. Here such a
 * semaphore becomes what the rest of the system waits on (drivers/gpu/drm/drm_fence.h): a
 * sync_file, a point of a syncobj, the use of a buffer; and one of those, awaited, becomes a
 * number written into a semaphore. The calls are those of nvidia-drm (nv_drm_common_ioctl.h),
 * the semaphores the modeset core's (nvkms-kapi.h).
 *
 * One thread does all that the core is asked (nv_fence); at most one wake-up is ordered from
 * it for a semaphore, for the lowest number somebody waits for.
 */
#include "glue.h"
#include "fence.h"
#include <kernel/errno.h>
#include <kernel/kprintf.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/hal.h>
#include <kernel/proc.h>
#include <kernel/time.h>

#define LONGEST_NS (5000ull * 1000000)      /* no fence lives longer, as nvidia-drm has it: a program that dies mid-frame */

#define WAITING_MAX 8192                   /* of all, points and waits: they outlive the handles and files they came by */
#define POINTS_MAX  1024                   /* of one semaphore: each new one looks at them all */
static volatile uint32_t waiting;

typedef struct point {
	drm_fence_t   f;                    /* first */
	struct point *next;                 /* in order of value */
	uint64_t      value, end_ns;
} point_t;

struct nvk_sem {
	const struct NvKmsKapiFunctionsTable *kms;
	struct NvKmsKapiDevice *dev;
	struct NvKmsKapiSemaphoreSurface *surface;
	const volatile uint64_t *now, *sent;   /* sent: the core's note of the last number, where the semaphore has 32 bits */
	uint64_t   index;
	spinlock_t lock;
	uint32_t   refs;                    /* the handle, each ordered wake-up, each wait_t */
	int        closed;                  /* what is still waited for ends with an error */
	point_t   *points;
	uint32_t   npoints;
	uint64_t   armed;                   /* the number a wake-up is ordered for, 0: none */
	struct NvKmsKapiSemaphoreSurfaceCallback *order;    /* the thread's own */
	work_t     look, late, shut, end;
};

static workq_t queue = WORKQ_INIT(queue);

static void point_free(drm_fence_t *f) { kfree(f); }
static const drm_fence_ops_t point_ops = { .driver = "nvidia-drm", .timeline = "nvidia.semaphore_surface", .free = point_free };

static void put(nvk_sem_t *s)
{
	uint64_t f = spin_lock_irq(&s->lock);
	int last = !--s->refs;
	spin_unlock_irq(&s->lock, f);
	if (last) work_queue(&queue, &s->end);
}

static uint64_t reached(const nvk_sem_t *s)
{
	if (!s->sent) return __atomic_load_n(s->now, __ATOMIC_ACQUIRE);
	/* in this order: a number is noted before it is reached, so sent is not behind low */
	uint32_t low = __atomic_load_n((const volatile uint32_t *)s->now, __ATOMIC_ACQUIRE);
	uint64_t sent = __atomic_load_n(s->sent, __ATOMIC_ACQUIRE);
	if ((uint32_t)sent < low) sent -= 1ull << 32;
	return (sent & ~0xffffffffull) | low;
}

/* Ends what is done, and what waited too long; all of it when the semaphore is closed.
 * Returns the lowest number still waited for, 0: none, and when the first gives up. Any context. */
static uint64_t finish(nvk_sem_t *s, uint64_t *end_ns)
{
	point_t *over = NULL, **tail = &over, **at = &s->points;
	uint64_t now = mono_ns(), first = 0, f = spin_lock_irq(&s->lock), have = reached(s);
	*end_ns = ~0ull;
	while (*at) {
		point_t *p = *at;
		if (p->value > have && p->end_ns > now && !s->closed) {
			if (!first) first = p->value;
			if (p->end_ns < *end_ns) *end_ns = p->end_ns;
			at = &p->next;
			continue;
		}
		*at = p->next;
		s->npoints--;
		p->next = NULL;
		*tail = p;
		tail = &p->next;
	}
	spin_unlock_irq(&s->lock, f);
	while (over) {
		point_t *p = over;
		over = p->next;
		drm_fence_signal(&p->f, p->value <= have ? 0 : -ETIMEDOUT);
		drm_fence_put(&p->f);
		__atomic_fetch_sub(&waiting, 1, __ATOMIC_RELAXED);
	}
	return first;
}

/* the core: a number that was waited for is there. In its own context, on its stack */
static void woken(void *arg)
{
	nvk_sem_t *s = arg;
	uint64_t end, f = spin_lock_irq(&s->lock);
	s->armed = 0;
	spin_unlock_irq(&s->lock, f);
	finish(s, &end);
	work_queue(&queue, &s->look);
	put(s);
}

static long order_deep(long a, long b, long c)
{
	nvk_sem_t *s = (nvk_sem_t *)a;
	(void)c;
	return s->kms->registerSemaphoreSurfaceCallback(s->dev, s->surface, woken, s, s->index, (NvU64)b, 0, &s->order);
}
static long recall_deep(long a, long b, long c)
{
	nvk_sem_t *s = (nvk_sem_t *)a;
	(void)c;
	return s->kms->unregisterSemaphoreSurfaceCallback(s->dev, s->surface, s->index, (NvU64)b, s->order);
}

/* 1: no wake-up is ordered any more; 0: it is on its way, and queues look */
static int recall(nvk_sem_t *s, uint64_t armed)
{
	if (!nvk_enter(recall_deep, (long)s, (long)armed, 0)) return 0;
	uint64_t f = spin_lock_irq(&s->lock);
	s->armed = 0;
	spin_unlock_irq(&s->lock, f);
	put(s);
	return 1;
}

/* on the thread: order the wake-up for the lowest number */
static void look_run(work_t *w)
{
	nvk_sem_t *s = (nvk_sem_t *)((char *)w - __builtin_offsetof(nvk_sem_t, look));
	for (;;) {
		uint64_t end, first = finish(s, &end), f = spin_lock_irq(&s->lock), armed = s->armed;
		spin_unlock_irq(&s->lock, f);
		if (first) { uint64_t now = mono_ns(); work_queue_after(&queue, &s->late, end > now ? end - now : 1); }
		if (armed == first) return;
		if (armed) { if (!recall(s, armed)) return; continue; }
		f = spin_lock_irq(&s->lock);
		s->armed = first;               /* before it is ordered: it can come at once */
		s->refs++;
		spin_unlock_irq(&s->lock, f);
		long r = nvk_enter(order_deep, (long)s, (long)first, 0);
		if (r == NVKMS_KAPI_REG_WAITER_SUCCESS) return;
		f = spin_lock_irq(&s->lock);
		s->armed = 0;
		spin_unlock_irq(&s->lock, f);
		put(s);
		if (r == NVKMS_KAPI_REG_WAITER_ALREADY_SIGNALLED) { work_queue(&queue, &s->look); return; }      /* the others' turn first */
		static int told;
		if (!told++) kprintf(KERN_WARN "nvidia-drm: no wake-up for a semaphore, looking by the clock\n");
		work_queue_after(&queue, &s->late, 2000000);
		return;
	}
}
static void late_run(work_t *w)
{
	nvk_sem_t *s = (nvk_sem_t *)((char *)w - __builtin_offsetof(nvk_sem_t, late));
	look_run(&s->look);
}

/* its handle went */
static void shut_run(work_t *w)
{
	nvk_sem_t *s = (nvk_sem_t *)((char *)w - __builtin_offsetof(nvk_sem_t, shut));
	uint64_t f = spin_lock_irq(&s->lock);
	s->closed = 1;
	spin_unlock_irq(&s->lock, f);
	look_run(&s->look);
	put(s);
}

static long import_deep(long a, long b, long c)
{
	nvk_sem_t *s = (nvk_sem_t *)a;
	const nvk_sem_new_t *p = (const nvk_sem_new_t *)b;
	void *now = NULL, *sent = NULL;
	(void)c;
	s->surface = s->kms->importSemaphoreSurface(s->dev, p->params, p->params_size, &now, &sent);
	s->now = now;
	s->sent = sent;
	return s->surface != NULL;
}
static long free_deep(long a, long b, long c)
{
	nvk_sem_t *s = (nvk_sem_t *)a;
	(void)b; (void)c;
	s->kms->freeSemaphoreSurface(s->dev, s->surface);
	return 0;
}
/* on the thread, nobody holds it: neither the core nor a wait. look and late may be queued still */
static void end_run(work_t *w)
{
	nvk_sem_t *s = (nvk_sem_t *)((char *)w - __builtin_offsetof(nvk_sem_t, end));
	work_cancel_sync(&s->late);
	work_cancel_sync(&s->look);
	nvk_enter(free_deep, (long)s, 0, 0);
	kfree(s);
}

static mutex_t giving = MUTEX_INIT;

nvk_sem_t *nvk_sem_new(const struct NvKmsKapiFunctionsTable *kms, struct NvKmsKapiDevice *dev, uint64_t stride, uint64_t sent_at, const nvk_sem_new_t *p)
{
	/* The core maps as many bytes as the program says, and checks no index before we read by it.
	 * So it is checked here, and the core gets the very numbers that were. */
	struct { uint32_t client, surface; uint64_t size; } said;
	if (p->pad || !stride || p->params_size != sizeof(said) || copy_from_user(&said, (const void *)(uintptr_t)p->params, sizeof(said))) return NULL;
	if (sent_at + 8 > stride || p->index >= said.size / stride) return NULL;
	nvk_sem_t *s = kmalloc(sizeof(*s));
	if (!s) return NULL;
	memset(s, 0, sizeof(*s));
	s->kms = kms;
	s->dev = dev;
	s->index = p->index;
	s->refs = 1;
	s->lock = (spinlock_t)SPINLOCK_INIT;
	work_init(&s->look, look_run);
	work_init(&s->late, late_run);
	work_init(&s->shut, shut_run);
	work_init(&s->end, end_run);
	mutex_lock(&giving);
	nvk_given.at = p->params;
	nvk_given.copy = &said;
	nvk_given.n = sizeof(said);
	__atomic_store_n(&nvk_given.task, task_current(), __ATOMIC_RELEASE);
	long ok = nvk_enter(import_deep, (long)s, (long)p, 0);
	__atomic_store_n(&nvk_given.task, NULL, __ATOMIC_RELEASE);
	mutex_unlock(&giving);
	if (!ok) { kfree(s); return NULL; }
	s->now = (const volatile uint64_t *)((const volatile char *)s->now + p->index * stride);
	if (s->sent) s->sent = (const volatile uint64_t *)((const volatile char *)s->sent + p->index * stride + sent_at);
	return s;
}

void nvk_sem_get(nvk_sem_t *s) { uint64_t f = spin_lock_irq(&s->lock); s->refs++; spin_unlock_irq(&s->lock, f); }
void nvk_sem_put(nvk_sem_t *s) { put(s); }
void nvk_sem_close(nvk_sem_t *s) { work_queue(&queue, &s->shut); }

/* one more waits; to be taken back whether there was room or not */
static int room(void) { return __atomic_add_fetch(&waiting, 1, __ATOMIC_RELAXED) <= WAITING_MAX; }

drm_fence_t *nvk_sem_point(nvk_sem_t *s, uint64_t value, uint32_t timeout_ms)
{
	point_t *p = room() ? kmalloc(sizeof(*p)) : NULL;
	if (!p) { __atomic_fetch_sub(&waiting, 1, __ATOMIC_RELAXED); return NULL; }
	memset(p, 0, sizeof(*p));
	drm_fence_init(&p->f, &point_ops);
	drm_fence_get(&p->f);                   /* the list's, and the caller's */
	p->value = value;
	p->end_ns = mono_ns() + (timeout_ms && timeout_ms * 1000000ull < LONGEST_NS ? timeout_ms * 1000000ull : LONGEST_NS);
	uint64_t f = spin_lock_irq(&s->lock);
	if (s->npoints >= POINTS_MAX) {
		spin_unlock_irq(&s->lock, f);
		kfree(p);
		__atomic_fetch_sub(&waiting, 1, __ATOMIC_RELAXED);
		return NULL;
	}
	s->npoints++;
	point_t **at = &s->points;
	while (*at && (*at)->value <= value) at = &(*at)->next;
	p->next = *at;
	*at = p;
	spin_unlock_irq(&s->lock, f);
	uint64_t end;
	if (finish(s, &end)) work_queue(&queue, &s->look);
	return &p->f;
}

/* ---- the other way: a number written when a fence of anybody's ends ---- */

typedef struct { drm_fence_cb_t cb; work_t w; nvk_sem_t *s; drm_fence_t *f; uint64_t from, to; } wait_t;

static long write_deep(long a, long b, long c)
{
	const wait_t *x = (const wait_t *)a;
	(void)b; (void)c;
	return x->s->kms->registerSemaphoreSurfaceCallback(x->s->dev, x->s->surface, NULL, NULL, x->s->index, x->from, x->to, NULL);
}
static void write_run(work_t *w)
{
	wait_t *x = (wait_t *)((char *)w - __builtin_offsetof(wait_t, w));
	static int told;
	if (nvk_enter(write_deep, (long)x, 0, 0) != NVKMS_KAPI_REG_WAITER_SUCCESS && !told++) kprintf(KERN_WARN "nvidia-drm: a semaphore was not written\n");
	__atomic_fetch_sub(&waiting, 1, __ATOMIC_RELAXED);
	drm_fence_put(x->f);
	put(x->s);
	kfree(x);
}
static void ended(drm_fence_t *f, drm_fence_cb_t *cb)
{
	(void)f;
	work_queue(&queue, &((wait_t *)((char *)cb - __builtin_offsetof(wait_t, cb)))->w);
}

int nvk_sem_after(nvk_sem_t *s, drm_fence_t *f, uint64_t from, uint64_t to)
{
	wait_t *x = room() ? kmalloc(sizeof(*x)) : NULL;
	if (!x) { __atomic_fetch_sub(&waiting, 1, __ATOMIC_RELAXED); return -ENOMEM; }
	memset(x, 0, sizeof(*x));
	x->s = s;
	x->f = drm_fence_get(f);
	x->from = from;
	x->to = to;
	work_init(&x->w, write_run);
	nvk_sem_get(s);
	if (drm_fence_add_cb(f, &x->cb, ended)) work_queue(&queue, &x->w);
	else drm_fence_want(f);                 /* x can be gone; f is the caller's */
	return 0;
}

void nvk_sem_start(void) { workq_start(&queue, "nv_fence", 1); }
