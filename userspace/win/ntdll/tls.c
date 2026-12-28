/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * tls.c: what belongs to one thread: the static TLS blocks of the images
 * (__declspec(thread)) and fiber-local storage. All threads are in one list,
 * because a DLL loaded later needs a block in each of them, and FlsFree calls
 * back for every thread.
 */
#include "ntdll.h"
#include "loader.h"

#define FLS_MAX 4080
#define FLS_CHUNK 255

struct thr {
	struct thr *next, *prev;
	PTEB teb;
	ULONG cap;                      /* entries in the TLS array */
	void **old[8];                  /* outgrown arrays: compiled code may still be reading them */
	ULONG nold;
	void **fls[FLS_MAX / FLS_CHUNK];
};

static struct thr *thrs;
static RTL_SRWLOCK tlock;               /* the list, tls_mods, FLS callbacks */
static struct module *tls_mods[512];
static ULONG ntls;
static PFLS_CALLBACK_FUNCTION fls_fn[FLS_MAX];
static BYTE fls_used[FLS_MAX];
static ULONG fls_high;

static struct thr *me(void) { return rx_teb()->RxTls[RXTLS_NTDLL]; }

/* ---- static TLS ----------------------------------------------------------------------- */

static void *block_new(const struct module *m)
{
	const IMAGE_TLS_DIRECTORY *t = m->tls;
	SIZE_T n = t->EndAddressOfRawData - t->StartAddressOfRawData, all = n + t->SizeOfZeroFill;
	/* the alignment asked for in the characteristics; at least 16. The real start is kept in front. */
	ULONG a = (t->Characteristics >> 20) & 15, align = a ? 1u << (a - 1) : 16;
	if (align < 16) align = 16;
	BYTE *raw = rx_alloc(all + align + 16), *p;
	if (!raw) return NULL;
	p = (BYTE *)UP((ULONG_PTR)raw + 8, align);
	((void **)p)[-1] = raw;
	memcpy(p, (void *)t->StartAddressOfRawData, n);
	return p;
}

static void block_free(void *p) { if (p) rx_free(((void **)p)[-1]); }

static void slot_set(struct thr *t, ULONG i, void *block)
{
	void **a = t->teb->ThreadLocalStoragePointer;
	if (i >= t->cap) {
		ULONG cap = t->cap ? t->cap * 2 : 32;
		while (cap <= i) cap *= 2;
		void **n = rx_alloc(cap * sizeof *n);
		memcpy(n, a, t->cap * sizeof *n);
		n[i] = block;
		*(void **volatile *)&t->teb->ThreadLocalStoragePointer = n;
		if (a && t->nold < COUNT(t->old)) t->old[t->nold++] = a;
		t->cap = cap;
		return;
	}
	a[i] = block;
}

/* a module with a TLS directory gets the next index and a block in every thread */
NTSTATUS tls_add(struct module *m)
{
	ULONG i;
	RtlAcquireSRWLockExclusive(&tlock);
	for (i = 0; i < ntls && tls_mods[i]; i++) ;
	if (i == COUNT(tls_mods)) { RtlReleaseSRWLockExclusive(&tlock); return STATUS_NO_MEMORY; }
	if (i == ntls) ntls++;
	tls_mods[i] = m;
	m->tlsindex = i;
	m->e.TlsIndex = 0xffff;
	*(ULONG *)m->tls->AddressOfIndex = i;
	for (struct thr *t = thrs; t; t = t->next) slot_set(t, i, block_new(m));
	RtlReleaseSRWLockExclusive(&tlock);
	return STATUS_SUCCESS;
}

void tls_del(struct module *m)
{
	if (!m->tls || tls_mods[m->tlsindex] != m) return;
	RtlAcquireSRWLockExclusive(&tlock);
	for (struct thr *t = thrs; t; t = t->next) {
		void **a = t->teb->ThreadLocalStoragePointer;
		if (m->tlsindex < t->cap) { block_free(a[m->tlsindex]); a[m->tlsindex] = NULL; }
	}
	tls_mods[m->tlsindex] = NULL;
	RtlReleaseSRWLockExclusive(&tlock);
}

void tls_callbacks(struct module *m, ULONG reason, void *reserved)
{
	if (!m->tls || !m->tls->AddressOfCallBacks) return;
	for (PIMAGE_TLS_CALLBACK *f = (void *)m->tls->AddressOfCallBacks; *f; f++) (*f)(m->e.DllBase, reason, reserved);
}

void tls_thread_init(void)
{
	PTEB teb = rx_teb();
	if (teb->RxTls[RXTLS_NTDLL]) return;
	struct thr *t = rx_alloc(sizeof *t);
	t->teb = teb;
	teb->RxTls[RXTLS_NTDLL] = t;
	teb->FlsData = t;
	RtlAcquireSRWLockExclusive(&tlock);
	for (ULONG i = 0; i < ntls; i++) if (tls_mods[i]) slot_set(t, i, block_new(tls_mods[i]));
	if (!teb->ThreadLocalStoragePointer) { teb->ThreadLocalStoragePointer = rx_alloc(32 * sizeof(void *)); t->cap = 32; }
	if ((t->next = thrs)) thrs->prev = t;
	thrs = t;
	RtlReleaseSRWLockExclusive(&tlock);
	unixside_thread();
}

void tls_each_thread(void (*fn)(PTEB))
{
	RtlAcquireSRWLockExclusive(&tlock);
	for (struct thr *t = thrs; t; t = t->next) fn(t->teb);
	RtlReleaseSRWLockExclusive(&tlock);
}

void tls_thread_free(void)
{
	struct thr *t = me();
	if (!t) return;
	RtlAcquireSRWLockExclusive(&tlock);
	if (t->prev) t->prev->next = t->next; else thrs = t->next;
	if (t->next) t->next->prev = t->prev;
	RtlReleaseSRWLockExclusive(&tlock);
	void **a = t->teb->ThreadLocalStoragePointer;
	for (ULONG i = 0; i < t->cap; i++) block_free(a[i]);
	t->teb->ThreadLocalStoragePointer = NULL;
	rx_free(a);
	for (ULONG i = 0; i < t->nold; i++) rx_free(t->old[i]);
	for (ULONG i = 0; i < COUNT(t->fls); i++) rx_free(t->fls[i]);
	rx_free(t->teb->TlsExpansionSlots);
	t->teb->TlsExpansionSlots = NULL;
	t->teb->RxTls[RXTLS_NTDLL] = t->teb->FlsData = NULL;
	rx_free(t);
}

/* TlsFree and TlsAlloc: the slot must read 0 in every thread */
EXPORT VOID NTAPI RtxZeroTlsSlot(ULONG i)
{
	RtlAcquireSRWLockExclusive(&tlock);
	for (struct thr *t = thrs; t; t = t->next) {
		if (i < 64) t->teb->TlsSlots[i] = NULL;
		else if (t->teb->TlsExpansionSlots) t->teb->TlsExpansionSlots[i - 64] = NULL;
	}
	RtlReleaseSRWLockExclusive(&tlock);
}

/* ---- fiber-local storage. Fibers are switched in kernel32, which exchanges TEB.FlsData -------- */

static void **fls_slot(struct thr *t, ULONG i, BOOL make)
{
	void ***c = &t->fls[i / FLS_CHUNK];
	if (!*c && make) *c = rx_alloc(FLS_CHUNK * sizeof(void *));
	return *c ? *c + i % FLS_CHUNK : NULL;
}

EXPORT LONG NTAPI RtlFlsAlloc(PFLS_CALLBACK_FUNCTION fn, PULONG index)
{
	RtlAcquireSRWLockExclusive(&tlock);
	ULONG i = 1;                    /* 0 is never handed out: programs take it for "none" */
	while (i < FLS_MAX && fls_used[i]) i++;
	if (i < FLS_MAX) { fls_used[i] = 1; fls_fn[i] = fn; if (i >= fls_high) fls_high = i + 1; }
	RtlReleaseSRWLockExclusive(&tlock);
	*index = i < FLS_MAX ? i : FLS_OUT_OF_INDEXES;
	return i < FLS_MAX ? STATUS_SUCCESS : STATUS_NO_MEMORY;
}

EXPORT NTSTATUS NTAPI RtlFlsFree(ULONG i)
{
	if (!i || i >= FLS_MAX || !fls_used[i]) return STATUS_INVALID_PARAMETER;
	for (;;) {
		void *v = NULL;
		PFLS_CALLBACK_FUNCTION fn = fls_fn[i];
		RtlAcquireSRWLockExclusive(&tlock);
		for (struct thr *t = thrs; t && !v; t = t->next) { void **s = fls_slot(t, i, FALSE); if (s) { v = *s; *s = NULL; } }
		if (!v) { fls_used[i] = 0; fls_fn[i] = NULL; }
		RtlReleaseSRWLockExclusive(&tlock);
		if (!v) return STATUS_SUCCESS;
		if (fn) fn(v);
	}
}

EXPORT NTSTATUS NTAPI RtlFlsGetValue(ULONG i, PVOID *v)
{
	struct thr *t = rx_teb()->FlsData;
	*v = NULL;
	if (!i || i >= FLS_MAX || !fls_used[i] || !t) return STATUS_INVALID_PARAMETER;
	void **s = fls_slot(t, i, FALSE);
	if (s) *v = *s;
	return STATUS_SUCCESS;
}

EXPORT NTSTATUS NTAPI RtlFlsSetValue(ULONG i, PVOID v)
{
	struct thr *t = rx_teb()->FlsData;
	if (!i || i >= FLS_MAX || !fls_used[i] || !t) return STATUS_INVALID_PARAMETER;
	void **s = fls_slot(t, i, TRUE);
	if (!s) return STATUS_NO_MEMORY;
	*s = v;
	return STATUS_SUCCESS;
}

static void fls_run(struct thr *t)
{
	for (ULONG i = 1; i < fls_high; i++) {
		void **s = fls_slot(t, i, FALSE);
		if (!s || !*s) continue;
		void *v = *s;
		PFLS_CALLBACK_FUNCTION fn = fls_fn[i];
		*s = NULL;
		if (fls_used[i] && fn) fn(v);
	}
}

void fls_thread_exit(void) { if (rx_teb()->FlsData) fls_run(rx_teb()->FlsData); }

/* storage of a new fiber, and its end */
EXPORT PVOID NTAPI RtxFlsNew(void)
{
	struct thr *t = rx_alloc(sizeof *t);
	t->teb = rx_teb();
	return t;
}

EXPORT VOID NTAPI RtxFlsDelete(PVOID p)
{
	struct thr *t = p;
	if (!t || t == me()) return;
	fls_run(t);
	for (ULONG i = 0; i < COUNT(t->fls); i++) rx_free(t->fls[i]);
	rx_free(t);
}
