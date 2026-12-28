/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * pool.c: the thread pool (Tp*).
 *
 * Work is queued in user space; a sleeping worker is woken with a futex, a busy
 * pool takes the next item without any system call. Up to one worker per
 * processor starts at once. Beyond that another one comes only when the queue
 * has not moved for a moment, so that blocked callbacks do not stop the pool and
 * a burst of short ones does not start hundreds of threads. One service thread
 * keeps the timers and waits for up to 63 handles; more handles, more threads.
 */
#include "ntdll.h"

typedef ULONG LOGICAL;

#define IDLE_100NS 200000000ll          /* a worker without work goes after 20 seconds */
#define STALL_100NS 5000                /* half a millisecond without progress = the workers are stuck */

enum kind { WORK, TIMER, WAIT, IO, SIMPLE };

struct group;
struct done { struct done *next; void *ov; NTSTATUS status; ULONG_PTR n; IO_STATUS_BLOCK io; };       /* a finished transfer */

struct obj {
	enum kind kind;
	volatile LONG refs, busy;       /* busy: callbacks queued or running */
	LONG queued;                    /* not started yet; under the lock of the pool */
	BOOL linked, member, longrun, win32;
	struct obj *next, **prev;       /* in the queue */
	struct pool *pool;
	struct group *group;
	struct obj *gnext, **gprev;
	void *fn, *ctx, *final, *race;
	ULONG prio;
	/* timer */
	LONG64 due, period;
	ULONG heap;                     /* place in the heap + 1 */
	/* wait */
	HANDLE handle;
	struct waiter *waiter;
	ULONG result;
	/* i/o */
	HANDLE file;
	struct done *first, **last;
};

struct pool {
	volatile LONG refs;
	RTL_SRWLOCK lock;
	struct obj *first[3], **last[3];
	LONG nqueue, threads, min, max, extra;
	LONG idle, woken;               /* asleep; and how many of those that were asleep have been called */
	volatile LONG tick;             /* futex of the sleeping workers */
	volatile LONG moved;            /* items taken so far */
	LONG64 stalled;                 /* when the queue was seen without progress */
	SIZE_T reserve, commit;
	HANDLE port;
};

struct group { volatile LONG refs; RTL_SRWLOCK lock; struct obj *members; };

/* TP_CALLBACK_INSTANCE: what must happen when the callback returns */
struct call { struct pool *pool; struct obj *obj; RTL_CRITICAL_SECTION *cs; HANDLE mutex, sem, event; ULONG count; void *dll; BOOL apart, longrun; };

static struct pool *common;

static struct pool *pool_new(void)
{
	struct pool *p = rx_alloc(sizeof *p);
	for (int i = 0; i < 3; i++) p->last[i] = &p->first[i];
	p->refs = 1;
	p->max = 512;
	return p;
}
static void pool_drop(struct pool *p) { if (!InterlockedDecrement(&p->refs)) { if (p->port) NtClose(p->port); rx_free(p); } }
static struct pool *pool_of(const TP_CALLBACK_ENVIRON *e)
{
	struct pool *p = e ? (struct pool *)e->Pool : NULL;
	if (p) return p;
	if (!common) { p = pool_new(); if (InterlockedCompareExchangePointer((void **)&common, p, NULL)) rx_free(p); }
	return common;
}

static void obj_drop(struct obj *o)
{
	if (InterlockedDecrement(&o->refs)) return;
	pool_drop(o->pool);
	rx_free(o);
}

static void group_leave(struct obj *o)
{
	struct group *g = o->group;
	if (!g) return;
	RtlAcquireSRWLockExclusive(&g->lock);
	if (o->member) { if ((*o->gprev = o->gnext)) o->gnext->gprev = o->gprev; o->member = FALSE; }
	RtlReleaseSRWLockExclusive(&g->lock);
}

static NTSTATUS obj_new(enum kind k, void *fn, void *ctx, const TP_CALLBACK_ENVIRON *e, struct obj **out)
{
	struct obj *o = rx_alloc(sizeof *o);
	if (!o) return STATUS_NO_MEMORY;
	o->kind = k;
	o->refs = 1;
	o->fn = fn;
	o->ctx = ctx;
	o->pool = pool_of(e);
	o->last = &o->first;
	o->prio = 1;
	InterlockedIncrement(&o->pool->refs);
	if (e) {
		o->longrun = e->u.s.LongFunction;
		o->final = (void *)e->FinalizationCallback;
		o->race = e->RaceDll;
		if (e->Version >= 3 && (ULONG)e->CallbackPriority < 3) o->prio = e->CallbackPriority;
		struct group *g = (struct group *)e->CleanupGroup;
		if (g) {
			o->group = g;
			o->member = TRUE;
			RtlAcquireSRWLockExclusive(&g->lock);
			o->gnext = g->members;
			o->gprev = &g->members;
			if (o->gnext) o->gnext->gprev = &o->gnext;
			g->members = o;
			RtlReleaseSRWLockExclusive(&g->lock);
		}
	}
	*out = o;
	return STATUS_SUCCESS;
}

/* ---- workers --------------------------------------------------------------------------------- */

static DWORD WINAPI worker(void *);
static void watch(struct pool *);

static void enqueue(struct pool *p, struct obj *o)
{
	o->linked = TRUE;
	o->next = NULL;
	o->prev = p->last[o->prio];
	*p->last[o->prio] = o;
	p->last[o->prio] = &o->next;
	p->nqueue++;
}
static void unqueue(struct pool *p, struct obj *o)
{
	if ((*o->prev = o->next)) o->next->prev = o->prev; else p->last[o->prio] = o->prev;
	o->linked = FALSE;
	p->nqueue--;
}

static BOOL start_worker(struct pool *p)
{
	HANDLE h;
	CLIENT_ID id;
	InterlockedIncrement(&p->refs);
	if (!NT_SUCCESS(RtxCreateThread(&h, &id, (void *)worker, p, FALSE, p->reserve, p->commit, FALSE))) { InterlockedDecrement(&p->refs); return FALSE; }
	NtClose(h);
	return TRUE;
}

/* one more callback of o; d = its transfer for I/O */
static void post(struct obj *o, struct done *d)
{
	struct pool *p = o->pool;
	BOOL start = FALSE, wake = FALSE, look = FALSE;
	InterlockedIncrement(&o->refs);
	InterlockedIncrement(&o->busy);
	RtlAcquireSRWLockExclusive(&p->lock);
	if (d) { *o->last = d; o->last = &d->next; }
	o->queued++;
	if (!o->linked) enqueue(p, o);
	if (p->idle > 0) { p->idle--; p->woken++; p->tick++; wake = TRUE; }
	else if (p->threads < p->max && (p->threads < (LONG)rx_peb()->NumberOfProcessors + p->extra || p->threads < p->min)) { p->threads++; start = TRUE; }
	else if (p->threads < p->max && !p->stalled) { p->stalled = mono_100ns(); look = TRUE; }
	RtlReleaseSRWLockExclusive(&p->lock);
	if (wake) futex_wake(&p->tick, 1);
	if (start && !start_worker(p)) { RtlAcquireSRWLockExclusive(&p->lock); p->threads--; RtlReleaseSRWLockExclusive(&p->lock); }
	if (look) watch(p);
}

static void finished(struct obj *o, LONG n)
{
	if (InterlockedExchangeAdd(&o->busy, -n) == n) futex_wake(&o->busy, MAXLONG);
	while (n--) obj_drop(o);
}

static void after(struct call *c)
{
	if (c->cs) RtlLeaveCriticalSection(c->cs);
	if (c->mutex) NtReleaseMutant(c->mutex, NULL);
	if (c->sem) NtReleaseSemaphore(c->sem, c->count, NULL);
	if (c->event) NtSetEvent(c->event, NULL);
}

static void run(struct pool *p, struct obj *o, struct done *d)
{
	struct call c = { .pool = p, .obj = o };
	PTP_CALLBACK_INSTANCE i = (void *)&c;
	switch (o->kind) {
	case WORK: ((PTP_WORK_CALLBACK)o->fn)(i, o->ctx, (void *)o); break;
	case SIMPLE: ((PTP_SIMPLE_CALLBACK)o->fn)(i, o->ctx); break;
	case TIMER: ((PTP_TIMER_CALLBACK)o->fn)(i, o->ctx, (void *)o); break;
	case WAIT: ((PTP_WAIT_CALLBACK)o->fn)(i, o->ctx, (void *)o, o->result); break;
	case IO:
		if (o->win32) ((PTP_WIN32_IO_CALLBACK)o->fn)(i, o->ctx, d->ov, NT_SUCCESS(d->status) ? 0 : RtlNtStatusToDosError(d->status), d->n, (void *)o);
		else ((void (NTAPI *)(void *, void *, void *, IO_STATUS_BLOCK *, void *))o->fn)(i, o->ctx, d->ov, &d->io, (void *)o);
		rx_free(d);
		break;
	}
	if (o->final) ((void (NTAPI *)(void *, void *))o->final)(i, o->ctx);
	after(&c);
	if (c.longrun) { RtlAcquireSRWLockExclusive(&p->lock); p->extra--; RtlReleaseSRWLockExclusive(&p->lock); }
	if (o->kind == SIMPLE) { group_leave(o); obj_drop(o); }
	if (!c.apart) finished(o, 1); else obj_drop(o);
	if (c.dll) LdrUnloadDll(c.dll);
}

static DWORD WINAPI worker(void *arg)
{
	struct pool *p = arg;
	RtlAcquireSRWLockExclusive(&p->lock);
	for (;;) {
		struct obj *o = NULL;
		for (int i = 0; i < 3 && !o; i++) o = p->first[i];
		if (o) {
			struct done *d = NULL;
			unqueue(p, o);
			if (--o->queued) enqueue(p, o);
			if (o->kind == IO) { d = o->first; o->first = d->next; if (!o->first) o->last = &o->first; }
			p->moved++;
			RtlReleaseSRWLockExclusive(&p->lock);
			run(p, o, d);
			RtlAcquireSRWLockExclusive(&p->lock);
			continue;
		}
		LONG64 end = mono_100ns() + IDLE_100NS, left = IDLE_100NS;
		BOOL called = FALSE;
		p->idle++;
		while (!called && left > 0) {
			LONG t = p->tick;
			struct lx_timespec wait = { left / 10000000, left % 10000000 * 100 };
			RtlReleaseSRWLockExclusive(&p->lock);
			futex_wait(&p->tick, t, &wait);
			RtlAcquireSRWLockExclusive(&p->lock);
			if (p->woken) { p->woken--; called = TRUE; }
			left = end - mono_100ns();
		}
		if (called) continue;
		p->idle--;
		if (p->threads > p->min || p->refs <= p->threads) break;        /* the second: only its workers know the pool */
	}
	p->threads--;
	RtlReleaseSRWLockExclusive(&p->lock);
	pool_drop(p);
	return 0;
}

static void cancel_queued(struct obj *o)
{
	struct pool *p = o->pool;
	struct done *d;
	RtlAcquireSRWLockExclusive(&p->lock);
	LONG n = o->queued;
	if (o->linked) unqueue(p, o);
	o->queued = 0;
	d = o->first;
	o->first = NULL;
	o->last = &o->first;
	RtlReleaseSRWLockExclusive(&p->lock);
	while (d) { struct done *x = d->next; rx_free(d); d = x; }
	if (n) finished(o, n);
}
static void wait_for(struct obj *o, BOOL cancel)
{
	LONG b;
	if (cancel) cancel_queued(o);
	while ((b = o->busy) > 0) futex_wait(&o->busy, b, NULL);
}

/* ---- timers and waits: the service threads ------------------------------------------------------ */

#define PER_THREAD (MAXIMUM_WAIT_OBJECTS - 1)
struct waiter { HANDLE wake; ULONG tid; struct obj *obj[PER_THREAD]; ULONG n; volatile LONG gen, seen; };

static RTL_SRWLOCK slock;               /* timers, waiters, pools under watch */
static struct waiter *waiters[256];
static ULONG nwaiters;
static struct obj **heap;               /* by due time, smallest first */
static ULONG nheap, cheap;
static struct pool *watched[16];

static void heap_put(ULONG i, struct obj *o) { heap[i] = o; o->heap = i + 1; }
static void heap_up(ULONG i) { struct obj *o = heap[i]; while (i && heap[(i - 1) / 2]->due > o->due) { heap_put(i, heap[(i - 1) / 2]); i = (i - 1) / 2; } heap_put(i, o); }
static void heap_down(ULONG i)
{
	struct obj *o = heap[i];
	for (ULONG c; (c = i * 2 + 1) < nheap; i = c) {
		if (c + 1 < nheap && heap[c + 1]->due < heap[c]->due) c++;
		if (heap[c]->due >= o->due) break;
		heap_put(i, heap[c]);
	}
	heap_put(i, o);
}
static void heap_del(struct obj *o)
{
	if (!o->heap) return;
	ULONG i = o->heap - 1;
	o->heap = 0;
	struct obj *l = heap[--nheap];
	if (l == o) return;
	heap_put(i, l);
	heap_up(i);
	heap_down(l->heap - 1);
}
static void heap_add(struct obj *o)
{
	if (nheap == cheap) {
		struct obj **h = rx_alloc((cheap ? cheap * 2 : 64) * sizeof *h);
		memcpy(h, heap, nheap * sizeof *h);
		rx_free(heap);
		heap = h;
		cheap = cheap ? cheap * 2 : 64;
	}
	heap[nheap] = o;
	heap_up(nheap++);
}

static DWORD WINAPI service(void *arg)
{
	struct waiter *w = arg;
	HANDLE h[MAXIMUM_WAIT_OBJECTS];
	struct obj *o[MAXIMUM_WAIT_OBJECTS];
	BOOL timers = w == waiters[0];
	for (;;) {
		LONG64 now = mono_100ns(), next = 0x7fffffffffffffffll;
		RtlAcquireSRWLockExclusive(&slock);
		while (timers && nheap && heap[0]->due <= now) {
			struct obj *t = heap[0];
			if (t->period) { t->due += t->period; if (t->due <= now) t->due = now + t->period; heap_down(0); } else heap_del(t);
			post(t, NULL);
		}
		if (timers && nheap) next = heap[0]->due;
		for (ULONG i = 0; timers && i < COUNT(watched); i++) {
			struct pool *p = watched[i];
			static LONG moved[COUNT(watched)];
			if (!p) continue;
			BOOL start = FALSE, keep = FALSE;
			RtlAcquireSRWLockExclusive(&p->lock);
			if (p->nqueue && p->threads < p->max) {
				keep = TRUE;
				if (p->moved != moved[i]) { moved[i] = p->moved; p->stalled = now; }
				else if (now - p->stalled >= STALL_100NS) { p->threads++; start = TRUE; p->stalled = now; }
			} else p->stalled = 0;
			RtlReleaseSRWLockExclusive(&p->lock);
			if (start && !start_worker(p)) { RtlAcquireSRWLockExclusive(&p->lock); p->threads--; RtlReleaseSRWLockExclusive(&p->lock); }
			if (keep) { if (next > now + STALL_100NS) next = now + STALL_100NS; } else { watched[i] = NULL; pool_drop(p); }
		}
		ULONG n = 0;
		h[n] = w->wake; o[n++] = NULL;
		for (ULONG i = 0; i < w->n; ) {
			struct obj *x = w->obj[i];
			if (x->due <= now) { w->obj[i] = w->obj[--w->n]; x->waiter = NULL; x->result = WAIT_TIMEOUT; post(x, NULL); obj_drop(x); continue; }
			if (x->due < next) next = x->due;
			h[n] = x->handle; o[n++] = x;
			i++;
		}
		if (w->seen != w->gen) { w->seen = w->gen; futex_wake(&w->seen, MAXLONG); }
		RtlReleaseSRWLockExclusive(&slock);
		LARGE_INTEGER t = { .QuadPart = next > now ? now - next : 0 };
		NTSTATUS st = NtWaitForMultipleObjects(n, h, WaitAny, FALSE, next == 0x7fffffffffffffffll ? NULL : &t);
		ULONG k = (ULONG)st - (st >= STATUS_ABANDONED_WAIT_0 && st < STATUS_ABANDONED_WAIT_0 + 64 ? STATUS_ABANDONED_WAIT_0 : 0);
		if (!NT_SUCCESS(st)) {          /* a handle was closed while we waited for it: find it, its wait never ends */
			LARGE_INTEGER zero = { .QuadPart = 0 };
			for (ULONG i = 1; i < n; i++) {
				if (NT_SUCCESS(NtWaitForMultipleObjects(1, &h[i], WaitAny, FALSE, &zero))) continue;
				RtlAcquireSRWLockExclusive(&slock);
				for (ULONG j = 0; j < w->n; j++) if (w->obj[j] == o[i] && o[i]->handle == h[i]) { w->obj[j] = w->obj[--w->n]; o[i]->waiter = NULL; obj_drop(o[i]); break; }
				RtlReleaseSRWLockExclusive(&slock);
			}
			continue;
		}
		if (!k || k >= n || st == STATUS_TIMEOUT) continue;
		RtlAcquireSRWLockExclusive(&slock);
		for (ULONG j = 0; j < w->n; j++) if (w->obj[j] == o[k]) {
			w->obj[j] = w->obj[--w->n];
			o[k]->waiter = NULL;
			o[k]->result = st >= STATUS_ABANDONED_WAIT_0 ? WAIT_ABANDONED : WAIT_OBJECT_0;
			post(o[k], NULL);
			obj_drop(o[k]);
			break;
		}
		RtlReleaseSRWLockExclusive(&slock);
	}
	return 0;
}

/* a service thread with room; under slock */
static struct waiter *waiter_with_room(void)
{
	for (ULONG i = 0; i < nwaiters; i++) if (waiters[i]->n < PER_THREAD) return waiters[i];
	if (nwaiters == COUNT(waiters)) return NULL;
	struct waiter *w = rx_alloc(sizeof *w);
	HANDLE h;
	CLIENT_ID id;
	if (!NT_SUCCESS(NtCreateEvent(&w->wake, EVENT_ALL_ACCESS, NULL, SynchronizationEvent, FALSE))) { rx_free(w); return NULL; }
	waiters[nwaiters++] = w;
	if (!NT_SUCCESS(RtxCreateThread(&h, &id, (void *)service, w, FALSE, 0x40000, 0, FALSE))) { nwaiters--; NtClose(w->wake); rx_free(w); return NULL; }
	w->tid = (ULONG)(ULONG_PTR)id.UniqueThread;
	NtClose(h);
	return w;
}

static void watch(struct pool *p)
{
	RtlAcquireSRWLockExclusive(&slock);
	struct waiter *w = nwaiters ? waiters[0] : waiter_with_room();
	int free = -1;
	for (int i = 0; i < (int)COUNT(watched); i++) { if (watched[i] == p) { free = -2; break; } if (!watched[i]) free = i; }
	if (free >= 0) { InterlockedIncrement(&p->refs); watched[free] = p; }
	RtlReleaseSRWLockExclusive(&slock);
	if (w && free >= 0) NtSetEvent(w->wake, NULL);
}

/* FILETIME: negative = from now, positive = a date, NULL = never */
static LONG64 due_of(const LARGE_INTEGER *t)
{
	if (!t) return 0x7fffffffffffffffll;
	if (t->QuadPart <= 0) return mono_100ns() - t->QuadPart;
	return mono_100ns() + (t->QuadPart - real_100ns());
}

/* ---- the calls ------------------------------------------------------------------------------------------ */

EXPORT NTSTATUS NTAPI TpAllocPool(PTP_POOL *out, PVOID r) { (void)r; *out = (void *)pool_new(); return STATUS_SUCCESS; }
EXPORT VOID NTAPI TpReleasePool(PTP_POOL p) { ((struct pool *)p)->min = 0; pool_drop((struct pool *)p); }         /* its workers go when they have nothing to do */
EXPORT VOID NTAPI TpSetPoolMaxThreads(PTP_POOL p, LONG n) { struct pool *x = (void *)p; x->max = n < 1 ? 1 : n; if (x->min > x->max) x->min = x->max; }
EXPORT NTSTATUS NTAPI TpSetPoolMinThreads(PTP_POOL p, LONG n)
{
	struct pool *x = (void *)p;
	x->min = n;
	if (x->max < n) x->max = n;
	for (;;) {
		RtlAcquireSRWLockExclusive(&x->lock);
		BOOL more = x->threads < n;
		if (more) x->threads++;
		RtlReleaseSRWLockExclusive(&x->lock);
		if (!more) return STATUS_SUCCESS;
		if (!start_worker(x)) { RtlAcquireSRWLockExclusive(&x->lock); x->threads--; RtlReleaseSRWLockExclusive(&x->lock); return STATUS_INSUFFICIENT_RESOURCES; }
	}
}
EXPORT NTSTATUS NTAPI TpSetPoolStackInformation(PTP_POOL p, SIZE_T *i) { struct pool *x = (void *)p; x->reserve = i[0]; x->commit = i[1]; return STATUS_SUCCESS; }
EXPORT NTSTATUS NTAPI TpQueryPoolStackInformation(PTP_POOL p, SIZE_T *i) { struct pool *x = (void *)p; i[0] = x->reserve; i[1] = x->commit; return STATUS_SUCCESS; }

EXPORT NTSTATUS NTAPI TpAllocWork(PTP_WORK *out, PTP_WORK_CALLBACK fn, PVOID ctx, PTP_CALLBACK_ENVIRON e) { return obj_new(WORK, (void *)fn, ctx, e, (struct obj **)out); }
EXPORT VOID NTAPI TpPostWork(PTP_WORK w) { post((struct obj *)w, NULL); }
EXPORT VOID NTAPI TpWaitForWork(PTP_WORK w, LOGICAL cancel) { wait_for((struct obj *)w, cancel); }
EXPORT VOID NTAPI TpReleaseWork(PTP_WORK w) { group_leave((struct obj *)w); obj_drop((struct obj *)w); }
EXPORT NTSTATUS NTAPI TpSimpleTryPost(PTP_SIMPLE_CALLBACK fn, PVOID ctx, PTP_CALLBACK_ENVIRON e)
{
	struct obj *o;
	NTSTATUS st = obj_new(SIMPLE, (void *)fn, ctx, e, &o);
	if (NT_SUCCESS(st)) post(o, NULL);
	return st;
}

EXPORT NTSTATUS NTAPI TpAllocTimer(PTP_TIMER *out, PTP_TIMER_CALLBACK fn, PVOID ctx, PTP_CALLBACK_ENVIRON e) { return obj_new(TIMER, (void *)fn, ctx, e, (struct obj **)out); }
EXPORT BOOL NTAPI TpSetTimerEx(PTP_TIMER t, PLARGE_INTEGER due, DWORD period, DWORD window)
{
	struct obj *o = (void *)t;
	BOOL was, wake = FALSE;
	struct waiter *w;
	(void)window;
	RtlAcquireSRWLockExclusive(&slock);
	was = o->heap != 0;
	heap_del(o);
	if (due) {
		o->due = due_of(due);
		o->period = (LONG64)period * 10000;
		heap_add(o);
		wake = heap[0] == o;
	}
	w = due ? nwaiters ? waiters[0] : waiter_with_room() : NULL;
	RtlReleaseSRWLockExclusive(&slock);
	if (w && wake && w->tid != (ULONG)(ULONG_PTR)rx_teb()->ClientId.UniqueThread) NtSetEvent(w->wake, NULL);
	return was;
}
EXPORT VOID NTAPI TpSetTimer(PTP_TIMER t, PLARGE_INTEGER due, DWORD period, DWORD window) { TpSetTimerEx(t, due, period, window); }
EXPORT LOGICAL NTAPI TpIsTimerSet(PTP_TIMER t) { return ((struct obj *)t)->heap != 0; }
EXPORT VOID NTAPI TpWaitForTimer(PTP_TIMER t, LOGICAL cancel) { wait_for((struct obj *)t, cancel); }
EXPORT VOID NTAPI TpReleaseTimer(PTP_TIMER t) { TpSetTimerEx(t, NULL, 0, 0); group_leave((struct obj *)t); obj_drop((struct obj *)t); }

EXPORT NTSTATUS NTAPI TpAllocWait(PTP_WAIT *out, PTP_WAIT_CALLBACK fn, PVOID ctx, PTP_CALLBACK_ENVIRON e) { return obj_new(WAIT, (void *)fn, ctx, e, (struct obj **)out); }
EXPORT BOOL NTAPI TpSetWaitEx(PTP_WAIT t, HANDLE h, PLARGE_INTEGER timeout, PVOID r)
{
	struct obj *o = (void *)t;
	struct waiter *old, *w = NULL;
	LONG gen = 0;
	ULONG me = (ULONG)(ULONG_PTR)rx_teb()->ClientId.UniqueThread;
	(void)r;
	RtlAcquireSRWLockExclusive(&slock);
	old = o->waiter;
	if (old) {
		for (ULONG i = 0; i < old->n; i++) if (old->obj[i] == o) { old->obj[i] = old->obj[--old->n]; break; }
		o->waiter = NULL;
		gen = ++old->gen;
		obj_drop(o);
	}
	if (h && (w = waiter_with_room())) {
		o->handle = h;
		o->due = due_of(timeout);
		o->waiter = w;
		InterlockedIncrement(&o->refs);
		w->obj[w->n++] = o;
	}
	RtlReleaseSRWLockExclusive(&slock);
	if (old) NtSetEvent(old->wake, NULL);
	if (w && w != old && w->tid != me) NtSetEvent(w->wake, NULL);
	/* the old handle must not be waited for any more when we return: its signal would be lost */
	if (old && old->tid != me) for (LONG s; (s = old->seen) - gen < 0; ) futex_wait(&old->seen, s, NULL);
	return old != NULL;
}
EXPORT VOID NTAPI TpSetWait(PTP_WAIT t, HANDLE h, PLARGE_INTEGER timeout) { TpSetWaitEx(t, h, timeout, NULL); }
EXPORT VOID NTAPI TpWaitForWait(PTP_WAIT t, LOGICAL cancel) { wait_for((struct obj *)t, cancel); }
EXPORT VOID NTAPI TpReleaseWait(PTP_WAIT t) { TpSetWaitEx(t, NULL, NULL, NULL); group_leave((struct obj *)t); obj_drop((struct obj *)t); }

/* ---- i/o: a thread takes completions from the port of the pool and queues their callbacks ------------------------- */

static DWORD WINAPI collector(void *arg)
{
	HANDLE port = arg;
	for (;;) {
		void *key, *ov;
		IO_STATUS_BLOCK io;
		NTSTATUS st = NtRemoveIoCompletion(port, &key, &ov, &io, NULL);
		if (!NT_SUCCESS(st)) return 0;
		struct obj *o = key;
		struct done *d = rx_alloc(sizeof *d);
		d->ov = ov;
		d->status = io.Status;
		d->n = io.Information;
		d->io = io;
		post(o, d);
		finished(o, 1);                 /* what TpStartAsyncIoOperation counted */
	}
}
static NTSTATUS io_new(PTP_IO *out, HANDLE file, void *fn, PVOID ctx, PTP_CALLBACK_ENVIRON e, BOOL win32)
{
	struct obj *o;
	IO_STATUS_BLOCK io;
	NTSTATUS st = obj_new(IO, fn, ctx, e, &o);
	if (!NT_SUCCESS(st)) return st;
	struct pool *p = o->pool;
	RtlAcquireSRWLockExclusive(&p->lock);
	if (!p->port && NT_SUCCESS(st = NtCreateIoCompletion(&p->port, IO_COMPLETION_ALL_ACCESS, NULL, 0))) {
		HANDLE h;
		CLIENT_ID id;
		st = RtxCreateThread(&h, &id, (void *)collector, p->port, FALSE, 0x40000, 0, FALSE);
		if (NT_SUCCESS(st)) NtClose(h);
	}
	RtlReleaseSRWLockExclusive(&p->lock);
	o->win32 = win32;
	o->file = file;
	if (NT_SUCCESS(st)) { FILE_COMPLETION_INFORMATION c = { p->port, o }; st = NtSetInformationFile(file, &io, &c, sizeof c, FileCompletionInformation); }
	if (!NT_SUCCESS(st)) { group_leave(o); obj_drop(o); return st; }
	*out = (void *)o;
	return st;
}
EXPORT NTSTATUS NTAPI TpAllocIoCompletion(PTP_IO *out, HANDLE file, PVOID fn, PVOID ctx, PTP_CALLBACK_ENVIRON e) { return io_new(out, file, fn, ctx, e, FALSE); }
EXPORT NTSTATUS NTAPI RtxAllocWin32Io(PTP_IO *out, HANDLE file, PVOID fn, PVOID ctx, PTP_CALLBACK_ENVIRON e) { return io_new(out, file, fn, ctx, e, TRUE); }
EXPORT VOID NTAPI TpStartAsyncIoOperation(PTP_IO i) { struct obj *o = (void *)i; InterlockedIncrement(&o->refs); InterlockedIncrement(&o->busy); }
EXPORT VOID NTAPI TpCancelAsyncIoOperation(PTP_IO i) { finished((struct obj *)i, 1); }
EXPORT VOID NTAPI TpWaitForIoCompletion(PTP_IO i, LOGICAL cancel) { wait_for((struct obj *)i, cancel); }
EXPORT VOID NTAPI TpReleaseIoCompletion(PTP_IO i) { group_leave((struct obj *)i); obj_drop((struct obj *)i); }

/* ---- groups ---------------------------------------------------------------------------------------------------------- */

EXPORT NTSTATUS NTAPI TpAllocCleanupGroup(PTP_CLEANUP_GROUP *out) { struct group *g = rx_alloc(sizeof *g); g->refs = 1; *out = (void *)g; return STATUS_SUCCESS; }
EXPORT VOID NTAPI TpReleaseCleanupGroup(PTP_CLEANUP_GROUP g) { rx_free(g); }
EXPORT VOID NTAPI TpReleaseCleanupGroupMembers(PTP_CLEANUP_GROUP cg, LOGICAL cancel, PVOID ctx)
{
	struct group *g = (void *)cg;
	(void)ctx;
	for (;;) {
		RtlAcquireSRWLockExclusive(&g->lock);
		struct obj *o = g->members;
		if (o) { if ((g->members = o->gnext)) o->gnext->gprev = &g->members; o->member = FALSE; InterlockedIncrement(&o->refs); }
		RtlReleaseSRWLockExclusive(&g->lock);
		if (!o) return;
		if (o->kind == TIMER) TpSetTimerEx((void *)o, NULL, 0, 0);
		if (o->kind == WAIT) TpSetWaitEx((void *)o, NULL, NULL, NULL);
		wait_for(o, cancel);
		obj_drop(o);
		if (o->kind != SIMPLE) obj_drop(o);
	}
}

/* ---- inside a callback --------------------------------------------------------------------------------------------------- */

EXPORT NTSTATUS NTAPI TpCallbackMayRunLong(PTP_CALLBACK_INSTANCE i)
{
	struct call *c = (void *)i;
	struct pool *p = c->pool;
	if (c->longrun) return STATUS_SUCCESS;
	c->longrun = TRUE;
	RtlAcquireSRWLockExclusive(&p->lock);
	p->extra++;
	BOOL start = p->nqueue && p->threads < p->max;
	if (start) p->threads++;
	RtlReleaseSRWLockExclusive(&p->lock);
	if (start && !start_worker(p)) { RtlAcquireSRWLockExclusive(&p->lock); p->threads--; RtlReleaseSRWLockExclusive(&p->lock); return STATUS_TOO_MANY_THREADS; }
	return STATUS_SUCCESS;
}
EXPORT VOID NTAPI TpDisassociateCallback(PTP_CALLBACK_INSTANCE i)
{
	struct call *c = (void *)i;
	if (c->apart) return;
	c->apart = TRUE;
	if (!InterlockedDecrement(&c->obj->busy)) futex_wake(&c->obj->busy, MAXLONG);
}
EXPORT VOID NTAPI TpCallbackSetEventOnCompletion(PTP_CALLBACK_INSTANCE i, HANDLE h) { ((struct call *)i)->event = h; }
EXPORT VOID NTAPI TpCallbackReleaseSemaphoreOnCompletion(PTP_CALLBACK_INSTANCE i, HANDLE h, DWORD n) { ((struct call *)i)->sem = h; ((struct call *)i)->count = n; }
EXPORT VOID NTAPI TpCallbackReleaseMutexOnCompletion(PTP_CALLBACK_INSTANCE i, HANDLE h) { ((struct call *)i)->mutex = h; }
EXPORT VOID NTAPI TpCallbackLeaveCriticalSectionOnCompletion(PTP_CALLBACK_INSTANCE i, PRTL_CRITICAL_SECTION s) { ((struct call *)i)->cs = s; }
EXPORT VOID NTAPI TpCallbackUnloadDllOnCompletion(PTP_CALLBACK_INSTANCE i, HMODULE m) { ((struct call *)i)->dll = m; }
