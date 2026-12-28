/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * sync.c: locks that never enter the kernel without contention: critical
 * sections, SRW locks, condition variables, WaitOnAddress, one-time init,
 * lock-free lists. They sleep on the Linux futex call. Also the clock (vDSO).
 */
#include "ntdll.h"

#define WAIT_BITSET 9
#define WAKE_BITSET 10
#define PRIVATE 128

static LONG_PTR fwait(volatile void *w, LONG val, const struct lx_timespec *abs, ULONG bits)
{
	return lx(LX_futex, w, WAIT_BITSET | PRIVATE, val, abs, 0, bits);
}

static LONG fwake(volatile void *w, LONG n, ULONG bits) { return (LONG)lx(LX_futex, w, WAKE_BITSET | PRIVATE, n, 0, 0, bits); }

void futex_wait(volatile LONG *w, LONG val, const struct lx_timespec *abs) { fwait(w, val, abs, ~0u); }
void futex_wake(volatile LONG *w, LONG n) { fwake(w, n, ~0u); }

/* ---- time: clock_gettime of the vDSO, found once -------------------------------- */

static __attribute__((sysv_abi)) int (*vdso_time)(int, struct lx_timespec *);

struct elfdyn { LONG64 tag; ULONG64 val; };
struct elfsym { ULONG name; BYTE info, other; USHORT shndx; ULONG64 value, size; };

void time_init(void)
{
	const BYTE *b = NULL;
	for (ULONG64 *a = g_start ? g_start->auxv : NULL; a && a[0]; a += 2) if (a[0] == 33) b = (const BYTE *)a[1];
	if (!b) return;
	const BYTE *ph = b + *(const ULONG64 *)(b + 32);
	int n = *(const USHORT *)(b + 56);
	const struct elfdyn *dyn = NULL;
	ULONG64 load = 0;
	BOOL got = FALSE;
	for (int i = 0; i < n; i++, ph += 56) {
		ULONG type = *(const ULONG *)ph;
		if (type == 1 && !got) { load = (ULONG64)b + *(const ULONG64 *)(ph + 8) - *(const ULONG64 *)(ph + 16); got = TRUE; }
		if (type == 2) dyn = (const struct elfdyn *)(b + *(const ULONG64 *)(ph + 8));
	}
	const struct elfsym *sym = NULL;
	const char *str = NULL;
	const ULONG *hash = NULL, *gnu = NULL;
	for (; dyn && dyn->tag; dyn++) {
		ULONG64 p = dyn->val < load ? dyn->val + load : dyn->val;
		if (dyn->tag == 5) str = (const char *)p;
		else if (dyn->tag == 6) sym = (const struct elfsym *)p;
		else if (dyn->tag == 4) hash = (const ULONG *)p;
		else if (dyn->tag == 0x6ffffef5) gnu = (const ULONG *)p;
	}
	if (!sym || !str) return;
	ULONG count = hash ? hash[1] : 0;
	if (!hash && gnu) {
		const ULONG *bucket = gnu + 4 + gnu[2] * 2, *chain = bucket + gnu[0];
		for (ULONG i = 0; i < gnu[0]; i++) if (bucket[i] > count) count = bucket[i];
		if (count >= gnu[1]) { while (!(chain[count - gnu[1]] & 1)) count++; count++; }
	}
	for (ULONG i = 0; i < count; i++) {
		const char *s = str + sym[i].name;
		if (!strcmp(s, "__vdso_clock_gettime") || !strcmp(s, "clock_gettime")) { vdso_time = (void *)(load + sym[i].value); return; }
	}
}

static LONG64 clock(int id)
{
	struct lx_timespec t;
	if (!vdso_time || vdso_time(id, &t)) lx(LX_clock_gettime, id, &t);
	return t.sec * 10000000 + t.nsec / 100;
}

LONG64 mono_100ns(void) { return clock(1); }
LONG64 real_100ns(void) { return clock(0) + 116444736000000000ll; }

EXPORT BOOLEAN NTAPI RtlQueryPerformanceCounter(PLARGE_INTEGER c) { c->QuadPart = clock(1); return TRUE; }
EXPORT BOOLEAN NTAPI RtlQueryPerformanceFrequency(PLARGE_INTEGER c) { c->QuadPart = 10000000; return TRUE; }
EXPORT LARGE_INTEGER NTAPI RtlGetSystemTimePrecise(void) { LARGE_INTEGER l; l.QuadPart = real_100ns(); return l; }
EXPORT ULONGLONG NTAPI RtlGetInterruptTimePrecise(PLARGE_INTEGER c) { LONG64 t = clock(1); if (c) c->QuadPart = t; return t; }
/* the coarse clock moves with the timer tick, as GetTickCount does, and costs less */
EXPORT ULONGLONG NTAPI RtxTickCount64(void) { return clock(1) / 10000; }

/* a Windows timeout (100 ns, negative = from now) as an absolute monotonic time; NULL = forever */
static struct lx_timespec *deadline(const LARGE_INTEGER *t, struct lx_timespec *out)
{
	if (!t || t->QuadPart == LLONG_MIN) return NULL;
	LONG64 end = t->QuadPart <= 0 ? mono_100ns() - t->QuadPart : mono_100ns() + t->QuadPart - real_100ns();
	out->sec = end / 10000000;
	out->nsec = end % 10000000 * 100;
	return out;
}

/* ---- critical sections: LockCount -1 = free, 0 = held, 1 = held and somebody sleeps -- */

EXPORT NTSTATUS NTAPI RtlInitializeCriticalSectionEx(RTL_CRITICAL_SECTION *s, ULONG spin, ULONG flags)
{
	(void)flags;
	memset(s, 0, sizeof *s);
	s->LockCount = -1;
	s->DebugInfo = (void *)(LONG_PTR)-1;    /* "no debug information", as Windows writes it */
	s->SpinCount = rx_peb()->NumberOfProcessors > 1 ? (spin & 0xffffff) ? (spin & 0xffffff) : 200 : 0;
	return STATUS_SUCCESS;
}

EXPORT NTSTATUS NTAPI RtlInitializeCriticalSection(RTL_CRITICAL_SECTION *s) { return RtlInitializeCriticalSectionEx(s, 0, 0); }
EXPORT NTSTATUS NTAPI RtlInitializeCriticalSectionAndSpinCount(RTL_CRITICAL_SECTION *s, ULONG spin) { return RtlInitializeCriticalSectionEx(s, spin, 0); }

EXPORT NTSTATUS NTAPI RtlDeleteCriticalSection(RTL_CRITICAL_SECTION *s)
{
	memset(s, 0, sizeof *s);
	s->LockCount = -1;
	return STATUS_SUCCESS;
}

static void crit_slow(RTL_CRITICAL_SECTION *s)
{
	ULONG spin = s->SpinCount > 4000 ? 4000 : s->SpinCount;
	for (; spin; spin--) {
		if (s->LockCount == -1 && InterlockedCompareExchange(&s->LockCount, 0, -1) == -1) return;
		if (s->LockCount > 0) break;            /* others sleep already: queue up */
		_mm_pause();
	}
	/* at process end other threads are gone; what they held is never released */
	while (InterlockedExchange(&s->LockCount, 1) != -1) {
		if (process_ending()) NtTerminateProcess(NtCurrentProcess(), 0);
		fwait(&s->LockCount, 1, NULL, ~0u);
	}
}

EXPORT NTSTATUS NTAPI RtlEnterCriticalSection(RTL_CRITICAL_SECTION *s)
{
	HANDLE me = rx_teb()->ClientId.UniqueThread;
	if (InterlockedCompareExchange(&s->LockCount, 0, -1) != -1) {
		if (s->OwningThread == me) { s->RecursionCount++; return STATUS_SUCCESS; }
		crit_slow(s);
	}
	s->OwningThread = me;
	s->RecursionCount = 1;
	return STATUS_SUCCESS;
}

EXPORT BOOLEAN NTAPI RtlTryEnterCriticalSection(RTL_CRITICAL_SECTION *s)
{
	HANDLE me = rx_teb()->ClientId.UniqueThread;
	if (InterlockedCompareExchange(&s->LockCount, 0, -1) != -1) {
		if (s->OwningThread != me) return FALSE;
		s->RecursionCount++;
		return TRUE;
	}
	s->OwningThread = me;
	s->RecursionCount = 1;
	return TRUE;
}

EXPORT NTSTATUS NTAPI RtlLeaveCriticalSection(RTL_CRITICAL_SECTION *s)
{
	if (--s->RecursionCount > 0) return STATUS_SUCCESS;
	s->RecursionCount = 0;
	s->OwningThread = NULL;
	if (InterlockedExchange(&s->LockCount, -1) > 0) fwake(&s->LockCount, 1, ~0u);
	return STATUS_SUCCESS;
}

EXPORT ULONG NTAPI RtlSetCriticalSectionSpinCount(RTL_CRITICAL_SECTION *s, ULONG n) { ULONG o = s->SpinCount; s->SpinCount = n; return o; }
EXPORT ULONG NTAPI RtlIsCriticalSectionLockedByThread(RTL_CRITICAL_SECTION *s) { return s->OwningThread == rx_teb()->ClientId.UniqueThread && s->RecursionCount; }
EXPORT ULONG NTAPI RtlIsCriticalSectionLocked(RTL_CRITICAL_SECTION *s) { return s->RecursionCount != 0; }

/* ---- SRW locks: bit 31 = exclusive, bit 30 = somebody sleeps, below = readers ----------- */

#define EXCL 0x80000000u
#define WAITERS 0x40000000u
#define READERS 0x3fffffffu
#define BIT_READ 1u
#define BIT_WRITE 2u

static inline volatile LONG *srw(RTL_SRWLOCK *l) { return (volatile LONG *)&l->Ptr; }

EXPORT VOID NTAPI RtlInitializeSRWLock(RTL_SRWLOCK *l) { l->Ptr = NULL; }

EXPORT VOID NTAPI RtlAcquireSRWLockExclusive(RTL_SRWLOCK *l)
{
	volatile LONG *w = srw(l);
	if (!InterlockedCompareExchange(w, EXCL, 0)) return;
	ULONG slept = 0;
	for (int spin = 200; ; ) {
		ULONG s = *w;
		if (!(s & ~WAITERS)) {
			/* whoever slept keeps the flag: others may still sleep */
			if ((ULONG)InterlockedCompareExchange(w, EXCL | s | slept, s) == s) return;
			continue;
		}
		if (spin > 0 && !(s & WAITERS)) { spin--; _mm_pause(); continue; }
		if (!(s & WAITERS) && (ULONG)InterlockedCompareExchange(w, s | WAITERS, s) != s) continue;
		if (process_ending()) NtTerminateProcess(NtCurrentProcess(), 0);
		fwait(w, s | WAITERS, NULL, BIT_WRITE);
		slept = WAITERS;
	}
}

EXPORT BOOLEAN NTAPI RtlTryAcquireSRWLockExclusive(RTL_SRWLOCK *l)
{
	volatile LONG *w = srw(l);
	ULONG s = *w;
	return !(s & ~WAITERS) && (ULONG)InterlockedCompareExchange(w, s | EXCL, s) == s;
}

static void srw_wake(volatile LONG *w)
{
	/* one writer, or if none sleeps all readers */
	if (!fwake(w, 1, BIT_WRITE)) fwake(w, MAXLONG, BIT_READ);
}

EXPORT VOID NTAPI RtlReleaseSRWLockExclusive(RTL_SRWLOCK *l)
{
	volatile LONG *w = srw(l);
	if ((ULONG)InterlockedExchange(w, 0) & WAITERS) srw_wake(w);
}

EXPORT VOID NTAPI RtlAcquireSRWLockShared(RTL_SRWLOCK *l)
{
	volatile LONG *w = srw(l);
	for (int spin = 200; ; ) {
		ULONG s = *w;
		if (!(s & EXCL)) { if ((ULONG)InterlockedCompareExchange(w, s + 1, s) == s) return; continue; }
		if (spin > 0 && !(s & WAITERS)) { spin--; _mm_pause(); continue; }
		if (!(s & WAITERS) && (ULONG)InterlockedCompareExchange(w, s | WAITERS, s) != s) continue;
		if (process_ending()) NtTerminateProcess(NtCurrentProcess(), 0);
		fwait(w, s | WAITERS, NULL, BIT_READ);
	}
}

EXPORT BOOLEAN NTAPI RtlTryAcquireSRWLockShared(RTL_SRWLOCK *l)
{
	volatile LONG *w = srw(l);
	for (;;) {
		ULONG s = *w;
		if (s & EXCL) return FALSE;
		if ((ULONG)InterlockedCompareExchange(w, s + 1, s) == s) return TRUE;
	}
}

EXPORT VOID NTAPI RtlReleaseSRWLockShared(RTL_SRWLOCK *l)
{
	volatile LONG *w = srw(l);
	for (;;) {
		ULONG s = *w, n = s - 1;
		if (!(n & READERS)) n = 0;
		if ((ULONG)InterlockedCompareExchange(w, n, s) != s) continue;
		if (!n && (s & WAITERS)) srw_wake(w);
		return;
	}
}

/* ---- condition variables: low half a sequence, high half the number of sleepers -------------- */

EXPORT VOID NTAPI RtlInitializeConditionVariable(RTL_CONDITION_VARIABLE *c) { c->Ptr = NULL; }

static void cv_wake(RTL_CONDITION_VARIABLE *c, LONG n)
{
	volatile LONG *w = (volatile LONG *)&c->Ptr;
	if (!w[1]) return;
	InterlockedIncrement(w);
	fwake(w, n, ~0u);
}

EXPORT VOID NTAPI RtlWakeConditionVariable(RTL_CONDITION_VARIABLE *c) { MemoryBarrier(); cv_wake(c, 1); }
EXPORT VOID NTAPI RtlWakeAllConditionVariable(RTL_CONDITION_VARIABLE *c) { MemoryBarrier(); cv_wake(c, MAXLONG); }

static NTSTATUS cv_sleep(volatile LONG *w, LONG seq, const LARGE_INTEGER *timeout)
{
	struct lx_timespec ts;
	LONG_PTR r = fwait(w, seq, deadline(timeout, &ts), ~0u);
	InterlockedDecrement(w + 1);
	return r == -110 ? STATUS_TIMEOUT : STATUS_SUCCESS;
}

EXPORT NTSTATUS NTAPI RtlSleepConditionVariableCS(RTL_CONDITION_VARIABLE *c, RTL_CRITICAL_SECTION *s, const LARGE_INTEGER *timeout)
{
	volatile LONG *w = (volatile LONG *)&c->Ptr;
	InterlockedIncrement(w + 1);
	LONG seq = *w;
	RtlLeaveCriticalSection(s);
	NTSTATUS st = cv_sleep(w, seq, timeout);
	RtlEnterCriticalSection(s);
	return st;
}

EXPORT NTSTATUS NTAPI RtlSleepConditionVariableSRW(RTL_CONDITION_VARIABLE *c, RTL_SRWLOCK *l, const LARGE_INTEGER *timeout, ULONG flags)
{
	volatile LONG *w = (volatile LONG *)&c->Ptr;
	InterlockedIncrement(w + 1);
	LONG seq = *w;
	if (flags & 1) RtlReleaseSRWLockShared(l); else RtlReleaseSRWLockExclusive(l);
	NTSTATUS st = cv_sleep(w, seq, timeout);
	if (flags & 1) RtlAcquireSRWLockShared(l); else RtlAcquireSRWLockExclusive(l);
	return st;
}

/* ---- WaitOnAddress: sleepers by address in hashed lists ------------------------------------------ */

struct sleeper { struct sleeper *next, *prev; const volatile void *addr; volatile LONG go; };
struct bucket { RTL_SRWLOCK lock; volatile LONG n; struct sleeper *head, *tail; ULONG64 pad[3]; };
static struct bucket buckets[256] __attribute__((aligned(64)));

static struct bucket *bucket_of(const volatile void *a) { ULONG64 x = (ULONG64)a >> 2; return &buckets[(x ^ x >> 8 ^ x >> 16) & 255]; }

static void bucket_del(struct bucket *b, struct sleeper *s)
{
	if (s->prev) s->prev->next = s->next; else b->head = s->next;
	if (s->next) s->next->prev = s->prev; else b->tail = s->prev;
	b->n--;
}

static BOOL still_equal(const volatile void *a, const void *cmp, SIZE_T n)
{
	switch (n) {
	case 1: return *(const volatile BYTE *)a == *(const BYTE *)cmp;
	case 2: return *(const volatile USHORT *)a == *(const USHORT *)cmp;
	case 4: return *(const volatile ULONG *)a == *(const ULONG *)cmp;
	default: return *(const volatile ULONG64 *)a == *(const ULONG64 *)cmp;
	}
}

EXPORT NTSTATUS NTAPI RtlWaitOnAddress(const volatile void *addr, PVOID cmp, SIZE_T n, const LARGE_INTEGER *timeout)
{
	struct bucket *b = bucket_of(addr);
	struct sleeper s = { .addr = addr };
	struct lx_timespec ts, *end;
	if (n != 1 && n != 2 && n != 4 && n != 8) return STATUS_INVALID_PARAMETER;
	if (!still_equal(addr, cmp, n)) return STATUS_SUCCESS;
	end = deadline(timeout, &ts);
	RtlAcquireSRWLockExclusive(&b->lock);
	s.prev = b->tail;
	if (b->tail) b->tail->next = &s; else b->head = &s;
	b->tail = &s;
	InterlockedIncrement(&b->n);            /* a waker looks at n after it changed the value */
	if (!still_equal(addr, cmp, n)) {
		bucket_del(b, &s);
		RtlReleaseSRWLockExclusive(&b->lock);
		return STATUS_SUCCESS;
	}
	RtlReleaseSRWLockExclusive(&b->lock);
	while (!s.go) {
		if (fwait(&s.go, 0, end, ~0u) != -110) continue;
		RtlAcquireSRWLockExclusive(&b->lock);
		BOOL woken = s.go;
		if (!woken) bucket_del(b, &s);
		RtlReleaseSRWLockExclusive(&b->lock);
		return woken ? STATUS_SUCCESS : STATUS_TIMEOUT;
	}
	return STATUS_SUCCESS;
}

static void wake_address(const void *addr, BOOL all)
{
	struct bucket *b = bucket_of(addr);
	MemoryBarrier();
	if (!b->n) return;
	RtlAcquireSRWLockExclusive(&b->lock);
	for (struct sleeper *s = b->head, *next; s; s = next) {
		next = s->next;
		if (s->addr != addr) continue;
		bucket_del(b, s);
		/* once go is set the sleeper may leave and its frame is gone: only its address is used after that */
		volatile LONG *go = &s->go;
		InterlockedExchange(go, 1);
		fwake(go, 1, ~0u);
		if (!all) break;
	}
	RtlReleaseSRWLockExclusive(&b->lock);
}

EXPORT VOID NTAPI RtlWakeAddressAll(PVOID a) { wake_address(a, TRUE); }
EXPORT VOID NTAPI RtlWakeAddressSingle(PVOID a) { wake_address(a, FALSE); }

/* ---- one-time initialisation: 0 new, 1 running, 3 running asynchronously, context | 2 done -------- */

EXPORT VOID NTAPI RtlRunOnceInitialize(RTL_RUN_ONCE *o) { o->Ptr = NULL; }

EXPORT DWORD NTAPI RtlRunOnceBeginInitialize(PRTL_RUN_ONCE o, DWORD flags, PVOID *ctx)
{
	volatile LONG *w = (volatile LONG *)&o->Ptr;
	for (;;) {
		ULONG_PTR v = (ULONG_PTR)*(PVOID volatile *)&o->Ptr;
		if ((v & 3) == 2) { if (ctx) *ctx = (void *)(v & ~3ull); return STATUS_SUCCESS; }
		if (flags & RTL_RUN_ONCE_CHECK_ONLY) return STATUS_UNSUCCESSFUL;
		ULONG_PTR want = flags & RTL_RUN_ONCE_ASYNC ? 3 : 1;
		if (!v) { if (!InterlockedCompareExchangePointer(&o->Ptr, (void *)want, NULL)) return STATUS_PENDING; continue; }
		if ((v & 3) == 3) return flags & RTL_RUN_ONCE_ASYNC ? STATUS_PENDING : STATUS_INVALID_PARAMETER;
		if (flags & RTL_RUN_ONCE_ASYNC) return STATUS_INVALID_PARAMETER;
		fwait(w, (LONG)v, NULL, ~0u);
	}
}

EXPORT DWORD NTAPI RtlRunOnceComplete(PRTL_RUN_ONCE o, DWORD flags, PVOID ctx)
{
	ULONG_PTR v = (ULONG_PTR)o->Ptr, n = flags & RTL_RUN_ONCE_INIT_FAILED ? 0 : (ULONG_PTR)ctx | 2;
	if ((v & 3) != 1 && (v & 3) != 3) return STATUS_UNSUCCESSFUL;
	if (InterlockedCompareExchangePointer(&o->Ptr, (void *)n, (void *)v) != (void *)v) return STATUS_OBJECT_NAME_COLLISION;
	fwake((volatile LONG *)&o->Ptr, MAXLONG, ~0u);
	return STATUS_SUCCESS;
}

EXPORT DWORD NTAPI RtlRunOnceExecuteOnce(PRTL_RUN_ONCE o, PRTL_RUN_ONCE_INIT_FN fn, PVOID arg, PVOID *ctx)
{
	void *c = NULL;
	NTSTATUS st = RtlRunOnceBeginInitialize(o, 0, ctx);
	if (st != STATUS_PENDING) return st;
	if (!fn(o, arg, &c)) { RtlRunOnceComplete(o, RTL_RUN_ONCE_INIT_FAILED, NULL); return STATUS_UNSUCCESSFUL; }
	RtlRunOnceComplete(o, 0, c);
	if (ctx) *ctx = c;
	return STATUS_SUCCESS;
}

#ifdef _WIN64
/* ---- lock-free lists: 16-byte head {depth:16 sequence:48, first} changed with cmpxchg16b ----------------- */

typedef struct { ULONG64 a, b; } slhead;

static BOOL cas16(PSLIST_HEADER h, slhead *old, slhead new)
{
	BOOLEAN ok;
	__asm__ volatile("lock cmpxchg16b %1; sete %0" : "=q"(ok), "+m"(*h), "+a"(old->a), "+d"(old->b) : "b"(new.a), "c"(new.b) : "cc", "memory");
	return ok;
}

static slhead slread(PSLIST_HEADER h) { slhead v = { ((volatile ULONG64 *)h)[0], ((volatile ULONG64 *)h)[1] }; return v; }

EXPORT VOID NTAPI RtlInitializeSListHead(PSLIST_HEADER h) { ((ULONG64 *)h)[0] = ((ULONG64 *)h)[1] = 0; }
EXPORT PSLIST_ENTRY NTAPI RtlFirstEntrySList(const SLIST_HEADER *h) { return (PSLIST_ENTRY)(slread((PSLIST_HEADER)h).b & ~15ull); }
EXPORT WORD NTAPI RtlQueryDepthSList(PSLIST_HEADER h) { return (WORD)slread(h).a; }

EXPORT PSLIST_ENTRY NTAPI RtlInterlockedPushListSListEx(PSLIST_HEADER h, PSLIST_ENTRY first, PSLIST_ENTRY last, DWORD n)
{
	slhead o = slread(h), v;
	do {
		last->Next = (PSLIST_ENTRY)(o.b & ~15ull);
		v.a = ((o.a & ~0xffffull) + 0x10000) | ((o.a + n) & 0xffff);
		v.b = (ULONG64)first;
	} while (!cas16(h, &o, v));
	return (PSLIST_ENTRY)(o.b & ~15ull);
}

EXPORT PSLIST_ENTRY NTAPI RtlInterlockedPushEntrySList(PSLIST_HEADER h, PSLIST_ENTRY e) { return RtlInterlockedPushListSListEx(h, e, e, 1); }

EXPORT PSLIST_ENTRY NTAPI RtlInterlockedPopEntrySList(PSLIST_HEADER h)
{
	slhead o = slread(h), v;
	for (;;) {
		PSLIST_ENTRY e = (PSLIST_ENTRY)(o.b & ~15ull);
		if (!e) return NULL;
		/* e may be gone already; then the sequence has moved on and the exchange fails. Lists live in memory that stays mapped. */
		v.a = ((o.a & ~0xffffull) + 0x10000) | ((o.a - 1) & 0xffff);
		v.b = (ULONG64)*(PSLIST_ENTRY volatile *)&e->Next;
		if (cas16(h, &o, v)) return e;
	}
}

EXPORT PSLIST_ENTRY NTAPI RtlInterlockedFlushSList(PSLIST_HEADER h)
{
	slhead o = slread(h), v;
	do {
		if (!(o.b & ~15ull)) return NULL;
		v.a = (o.a & ~0xffffull) + 0x10000;
		v.b = 0;
	} while (!cas16(h, &o, v));
	return (PSLIST_ENTRY)(o.b & ~15ull);
}
#else
/* ---- lock-free lists: 8-byte head {first, depth:16 sequence:16} ------------------------------------------- */

#define HEAD(first, count, old) ((ULONG_PTR)(first) | (ULONG64)((((ULONG)((old) >> 32) & 0xffff0000) + 0x10000) | ((count) & 0xffff)) << 32)
static ULONG64 slread(const SLIST_HEADER *h) { return __atomic_load_n((const volatile ULONG64 *)h, __ATOMIC_ACQUIRE); }
static BOOL cas8(PSLIST_HEADER h, ULONG64 *old, ULONG64 new) { return __atomic_compare_exchange_n((volatile ULONG64 *)h, old, new, FALSE, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE); }
#define FIRST(v) ((PSLIST_ENTRY)(ULONG_PTR)(ULONG)(v))
#define DEPTH(v) ((ULONG)((v) >> 32))

EXPORT VOID NTAPI RtlInitializeSListHead(PSLIST_HEADER h) { *(ULONG64 *)h = 0; }
EXPORT PSLIST_ENTRY NTAPI RtlFirstEntrySList(const SLIST_HEADER *h) { return FIRST(slread(h)); }
EXPORT WORD NTAPI RtlQueryDepthSList(PSLIST_HEADER h) { return (WORD)DEPTH(slread(h)); }

EXPORT PSLIST_ENTRY NTAPI RtlInterlockedPushListSListEx(PSLIST_HEADER h, PSLIST_ENTRY first, PSLIST_ENTRY last, DWORD n)
{
	ULONG64 o = slread(h);
	do last->Next = FIRST(o); while (!cas8(h, &o, HEAD(first, DEPTH(o) + n, o)));
	return FIRST(o);
}

EXPORT PSLIST_ENTRY NTAPI RtlInterlockedPushEntrySList(PSLIST_HEADER h, PSLIST_ENTRY e) { return RtlInterlockedPushListSListEx(h, e, e, 1); }

EXPORT PSLIST_ENTRY NTAPI RtlInterlockedPopEntrySList(PSLIST_HEADER h)
{
	ULONG64 o = slread(h);
	/* the first entry may be gone already: as above */
	while (FIRST(o)) if (cas8(h, &o, HEAD(*(PSLIST_ENTRY volatile *)&FIRST(o)->Next, DEPTH(o) - 1, o))) return FIRST(o);
	return NULL;
}

EXPORT PSLIST_ENTRY NTAPI RtlInterlockedFlushSList(PSLIST_HEADER h)
{
	ULONG64 o = slread(h);
	while (FIRST(o)) if (cas8(h, &o, HEAD(0, 0, o))) return FIRST(o);
	return NULL;
}
#endif

/* ---- the PEB lock ------------------------------------------------------------------------------------------ */

static RTL_CRITICAL_SECTION peb_lock;

void locks_init(void)
{
	RtlInitializeCriticalSection(&peb_lock);
	rx_peb()->FastPebLock = &peb_lock;
}

EXPORT VOID NTAPI RtlAcquirePebLock(void) { RtlEnterCriticalSection(&peb_lock); }
EXPORT VOID NTAPI RtlReleasePebLock(void) { RtlLeaveCriticalSection(&peb_lock); }
