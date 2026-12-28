/* SPDX-License-Identifier: EUPL-1.2 */
/* pool.c: the thread pool under its kernel32 names (most are forwarders), registered waits, timer queues */
#include "k32.h"

NTDLL NTSTATUS NTAPI TpAllocPool(PTP_POOL *, PVOID);
NTDLL VOID NTAPI TpReleasePool(PTP_POOL);
NTDLL NTSTATUS NTAPI TpSetPoolMinThreads(PTP_POOL, LONG);
NTDLL NTSTATUS NTAPI TpSetPoolStackInformation(PTP_POOL, PTP_POOL_STACK_INFORMATION);
NTDLL NTSTATUS NTAPI TpQueryPoolStackInformation(PTP_POOL, PTP_POOL_STACK_INFORMATION);
NTDLL NTSTATUS NTAPI TpAllocWork(PTP_WORK *, PTP_WORK_CALLBACK, PVOID, PTP_CALLBACK_ENVIRON);
NTDLL NTSTATUS NTAPI TpSimpleTryPost(PTP_SIMPLE_CALLBACK, PVOID, PTP_CALLBACK_ENVIRON);
NTDLL NTSTATUS NTAPI TpAllocTimer(PTP_TIMER *, PTP_TIMER_CALLBACK, PVOID, PTP_CALLBACK_ENVIRON);
NTDLL VOID NTAPI TpSetTimer(PTP_TIMER, PLARGE_INTEGER, DWORD, DWORD);
NTDLL VOID NTAPI TpWaitForTimer(PTP_TIMER, ULONG);
NTDLL VOID NTAPI TpReleaseTimer(PTP_TIMER);
NTDLL ULONG NTAPI TpIsTimerSet(PTP_TIMER);
NTDLL NTSTATUS NTAPI TpAllocWait(PTP_WAIT *, PTP_WAIT_CALLBACK, PVOID, PTP_CALLBACK_ENVIRON);
NTDLL VOID NTAPI TpSetWait(PTP_WAIT, HANDLE, PLARGE_INTEGER);
NTDLL VOID NTAPI TpWaitForWait(PTP_WAIT, ULONG);
NTDLL VOID NTAPI TpReleaseWait(PTP_WAIT);
NTDLL NTSTATUS NTAPI TpAllocCleanupGroup(PTP_CLEANUP_GROUP *);
NTDLL NTSTATUS NTAPI RtxAllocWin32Io(PTP_IO *, HANDLE, PVOID, PVOID, PTP_CALLBACK_ENVIRON);

EXPORT PTP_POOL WINAPI CreateThreadpool(PVOID r) { PTP_POOL p; return good(TpAllocPool(&p, r)) ? p : NULL; }
EXPORT WINBOOL WINAPI SetThreadpoolThreadMinimum(PTP_POOL p, DWORD n) { return good(TpSetPoolMinThreads(p, n)); }
EXPORT WINBOOL WINAPI SetThreadpoolStackInformation(PTP_POOL p, PTP_POOL_STACK_INFORMATION i) { return good(TpSetPoolStackInformation(p, i)); }
EXPORT WINBOOL WINAPI QueryThreadpoolStackInformation(PTP_POOL p, PTP_POOL_STACK_INFORMATION i) { return good(TpQueryPoolStackInformation(p, i)); }
EXPORT PTP_WORK WINAPI CreateThreadpoolWork(PTP_WORK_CALLBACK f, PVOID c, PTP_CALLBACK_ENVIRON e) { PTP_WORK w; return good(TpAllocWork(&w, f, c, e)) ? w : NULL; }
EXPORT PTP_TIMER WINAPI CreateThreadpoolTimer(PTP_TIMER_CALLBACK f, PVOID c, PTP_CALLBACK_ENVIRON e) { PTP_TIMER t; return good(TpAllocTimer(&t, f, c, e)) ? t : NULL; }
EXPORT PTP_WAIT WINAPI CreateThreadpoolWait(PTP_WAIT_CALLBACK f, PVOID c, PTP_CALLBACK_ENVIRON e) { PTP_WAIT w; return good(TpAllocWait(&w, f, c, e)) ? w : NULL; }
EXPORT PTP_IO WINAPI CreateThreadpoolIo(HANDLE h, PTP_WIN32_IO_CALLBACK f, PVOID c, PTP_CALLBACK_ENVIRON e) { PTP_IO i; return good(RtxAllocWin32Io(&i, h, (void *)f, c, e)) ? i : NULL; }
EXPORT PTP_CLEANUP_GROUP WINAPI CreateThreadpoolCleanupGroup(void) { PTP_CLEANUP_GROUP g; return good(TpAllocCleanupGroup(&g)) ? g : NULL; }
EXPORT WINBOOL WINAPI IsThreadpoolTimerSet(PTP_TIMER t) { return TpIsTimerSet(t); }
EXPORT WINBOOL WINAPI TrySubmitThreadpoolCallback(PTP_SIMPLE_CALLBACK f, PVOID c, PTP_CALLBACK_ENVIRON e) { return good(TpSimpleTryPost(f, c, e)); }

/* ---- QueueUserWorkItem, BindIoCompletionCallback -------------------------------------------- */

struct item { LPTHREAD_START_ROUTINE fn; PVOID arg; };
static VOID CALLBACK run_item(PTP_CALLBACK_INSTANCE i, PVOID p)
{
	struct item it = *(struct item *)p;
	(void)i;
	mem_put(p);
	it.fn(it.arg);
}
EXPORT WINBOOL WINAPI QueueUserWorkItem(LPTHREAD_START_ROUTINE fn, PVOID arg, ULONG flags)
{
	struct item *it = mem_get(sizeof *it);
	TP_CALLBACK_ENVIRON e = { .Version = 1 };
	e.u.s.LongFunction = !!(flags & WT_EXECUTELONGFUNCTION);
	it->fn = fn;
	it->arg = arg;
	if (good(TpSimpleTryPost(run_item, it, &e))) return TRUE;
	mem_put(it);
	return FALSE;
}

static VOID CALLBACK bound(PTP_CALLBACK_INSTANCE i, PVOID ctx, PVOID ov, ULONG err, ULONG_PTR n, PTP_IO io)
{
	(void)i; (void)io;
	((LPOVERLAPPED_COMPLETION_ROUTINE)ctx)(err, n, ov);
}
NTDLL VOID NTAPI TpStartAsyncIoOperation(PTP_IO);
EXPORT WINBOOL WINAPI BindIoCompletionCallback(HANDLE h, LPOVERLAPPED_COMPLETION_ROUTINE fn, ULONG flags)
{
	PTP_IO io;
	(void)flags;
	if (!good(RtxAllocWin32Io(&io, h, (void *)bound, (void *)fn, NULL))) return FALSE;
	/* no call announces the transfers here: the object lives as long as the process, and its count never gets to 0 */
	for (int i = 0; i < 1000; i++) TpStartAsyncIoOperation(io);
	return TRUE;
}

/* ---- registered waits ------------------------------------------------------------------------------ */

struct reg { PTP_WAIT wait; HANDLE h; WAITORTIMERCALLBACK fn; PVOID arg; DWORD ms; ULONG flags; volatile LONG gone; };

static void arm(struct reg *r) { LARGE_INTEGER t; TpSetWait(r->wait, r->h, timeout_of(r->ms, &t)); }
static VOID CALLBACK reg_run(PTP_CALLBACK_INSTANCE i, PVOID p, PTP_WAIT w, TP_WAIT_RESULT res)
{
	struct reg *r = p;
	(void)i; (void)w;
	if (r->gone) return;
	/* armed again before the callback, as documented: a set event comes again and again */
	r->fn(r->arg, res == WAIT_TIMEOUT);
	if (!(r->flags & WT_EXECUTEONLYONCE) && !r->gone) arm(r);
}
EXPORT WINBOOL WINAPI RegisterWaitForSingleObject(PHANDLE out, HANDLE h, WAITORTIMERCALLBACK fn, PVOID arg, ULONG ms, ULONG flags)
{
	struct reg *r = mem_get(sizeof *r);
	TP_CALLBACK_ENVIRON e = { .Version = 1 };
	e.u.s.LongFunction = !!(flags & WT_EXECUTELONGFUNCTION);
	*r = (struct reg){ .h = h, .fn = fn, .arg = arg, .ms = ms, .flags = flags };
	if (!good(TpAllocWait(&r->wait, reg_run, r, &e))) { mem_put(r); return FALSE; }
	*out = r;
	arm(r);
	return TRUE;
}
EXPORT HANDLE WINAPI RegisterWaitForSingleObjectEx(HANDLE h, WAITORTIMERCALLBACK fn, PVOID arg, ULONG ms, ULONG flags) { HANDLE r; return RegisterWaitForSingleObject(&r, h, fn, arg, ms, flags) ? r : NULL; }

static VOID CALLBACK reg_end(PTP_CALLBACK_INSTANCE i, PVOID p)
{
	struct reg *r = ((void **)p)[0];
	HANDLE ev = ((void **)p)[1];
	(void)i;
	TpWaitForWait(r->wait, TRUE);
	TpReleaseWait(r->wait);
	if (ev) NtSetEvent(ev, NULL);
	mem_put(r);
	mem_put(p);
}
EXPORT WINBOOL WINAPI UnregisterWaitEx(HANDLE h, HANDLE ev)
{
	struct reg *r = h;
	if (!r || r->gone) return fail(ERROR_INVALID_HANDLE);
	InterlockedExchange(&r->gone, 1);
	TpSetWait(r->wait, NULL, NULL);
	if (ev == INVALID_HANDLE_VALUE) { TpWaitForWait(r->wait, TRUE); TpReleaseWait(r->wait); mem_put(r); return TRUE; }
	/* somebody has to wait for a running callback, and it may be ours: another worker does it */
	void **p = mem_get(16);
	p[0] = r; p[1] = ev;
	TpSimpleTryPost(reg_end, p, NULL);
	return ev ? TRUE : fail(ERROR_IO_PENDING);
}
EXPORT WINBOOL WINAPI UnregisterWait(HANDLE h) { return UnregisterWaitEx(h, NULL) || last_error() == ERROR_IO_PENDING; }

/* ---- timer queues -------------------------------------------------------------------------------------- */

struct qtimer { struct qtimer *next, **prev; struct tqueue *q; PTP_TIMER t; WAITORTIMERCALLBACK fn; PVOID arg; ULONG flags; volatile LONG gone; };
struct tqueue { CRITICAL_SECTION lock; struct qtimer *first; };
static struct tqueue *default_queue;

static struct tqueue *queue_new(void) { struct tqueue *q = mem_get(sizeof *q); InitializeCriticalSection(&q->lock); return q; }
static struct tqueue *queue_of(HANDLE h)
{
	if (h) return h;
	if (!default_queue) { struct tqueue *q = queue_new(); if (InterlockedCompareExchangePointer((void **)&default_queue, q, NULL)) mem_put(q); }
	return default_queue;
}

static VOID CALLBACK tick(PTP_CALLBACK_INSTANCE i, PVOID p, PTP_TIMER t) { struct qtimer *q = p; (void)i; (void)t; if (!q->gone) q->fn(q->arg, TRUE); }

EXPORT HANDLE WINAPI CreateTimerQueue(void) { return queue_new(); }
EXPORT WINBOOL WINAPI CreateTimerQueueTimer(PHANDLE out, HANDLE queue, WAITORTIMERCALLBACK fn, PVOID arg, DWORD due, DWORD period, ULONG flags)
{
	struct tqueue *q = queue_of(queue);
	struct qtimer *t = mem_get(sizeof *t);
	TP_CALLBACK_ENVIRON e = { .Version = 1 };
	LARGE_INTEGER d = { .QuadPart = (LONG64)due * -10000 };
	e.u.s.LongFunction = !!(flags & WT_EXECUTELONGFUNCTION);
	*t = (struct qtimer){ .q = q, .fn = fn, .arg = arg, .flags = flags };
	if (!good(TpAllocTimer(&t->t, tick, t, &e))) { mem_put(t); return FALSE; }
	EnterCriticalSection(&q->lock);
	t->next = q->first;
	t->prev = &q->first;
	if (t->next) t->next->prev = &t->next;
	q->first = t;
	LeaveCriticalSection(&q->lock);
	*out = t;
	if (due != INFINITE) TpSetTimer(t->t, &d, flags & WT_EXECUTEONLYONCE ? 0 : period, 0);
	return TRUE;
}
EXPORT HANDLE WINAPI SetTimerQueueTimer(HANDLE q, WAITORTIMERCALLBACK fn, PVOID arg, DWORD due, DWORD period, WINBOOL io) { HANDLE h; (void)io; return CreateTimerQueueTimer(&h, q, fn, arg, due, period, 0) ? h : NULL; }
EXPORT WINBOOL WINAPI ChangeTimerQueueTimer(HANDLE q, HANDLE h, ULONG due, ULONG period)
{
	struct qtimer *t = h;
	LARGE_INTEGER d = { .QuadPart = (LONG64)due * -10000 };
	(void)q;
	if (!t || t->gone) return fail(ERROR_INVALID_HANDLE);
	TpSetTimer(t->t, due == INFINITE ? NULL : &d, period, 0);
	return TRUE;
}

static VOID CALLBACK timer_end(PTP_CALLBACK_INSTANCE i, PVOID p)
{
	struct qtimer *t = ((void **)p)[0];
	HANDLE ev = ((void **)p)[1];
	(void)i;
	TpWaitForTimer(t->t, TRUE);
	TpReleaseTimer(t->t);
	if (ev) NtSetEvent(ev, NULL);
	mem_put(t);
	mem_put(p);
}
static BOOL timer_drop(struct qtimer *t, HANDLE ev)
{
	if (InterlockedExchange(&t->gone, 1)) return fail(ERROR_INVALID_HANDLE);
	EnterCriticalSection(&t->q->lock);
	if ((*t->prev = t->next)) t->next->prev = t->prev;
	LeaveCriticalSection(&t->q->lock);
	TpSetTimer(t->t, NULL, 0, 0);
	if (ev == INVALID_HANDLE_VALUE) { TpWaitForTimer(t->t, TRUE); TpReleaseTimer(t->t); mem_put(t); return TRUE; }
	void **p = mem_get(16);
	p[0] = t; p[1] = ev;
	TpSimpleTryPost(timer_end, p, NULL);
	return ev ? TRUE : fail(ERROR_IO_PENDING);
}
EXPORT WINBOOL WINAPI DeleteTimerQueueTimer(HANDLE q, HANDLE h, HANDLE ev) { (void)q; if (!h) return fail(ERROR_INVALID_HANDLE); return timer_drop(h, ev); }
EXPORT WINBOOL WINAPI CancelTimerQueueTimer(HANDLE q, HANDLE h) { return DeleteTimerQueueTimer(q, h, NULL); }
EXPORT WINBOOL WINAPI DeleteTimerQueueEx(HANDLE h, HANDLE ev)
{
	struct tqueue *q = h;
	struct qtimer *t;
	if (!q) return fail(ERROR_INVALID_HANDLE);
	/* the timers of a queue that is going away are waited for here unless the caller does not want to wait */
	while ((t = q->first)) timer_drop(t, ev ? INVALID_HANDLE_VALUE : NULL);
	if (ev && ev != INVALID_HANDLE_VALUE) NtSetEvent(ev, NULL);
	if (ev) { DeleteCriticalSection(&q->lock); mem_put(q); }        /* otherwise a callback may still hold the lock: a few bytes stay */
	return TRUE;
}
EXPORT WINBOOL WINAPI DeleteTimerQueue(HANDLE h) { return DeleteTimerQueueEx(h, NULL); }
