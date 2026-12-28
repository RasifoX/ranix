/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * heap.c: the heap every malloc, HeapAlloc and new of a program ends in.
 *
 * Small blocks (up to 32 KB) come from spans of one size class. Each thread
 * keeps free blocks of the process heap in its own lists, so the usual call
 * takes no lock and no atomic instruction; whole batches move between a thread
 * and the span lists of the heap. Middle blocks take whole 64 KB units of a
 * 4 MB segment; large ones their own memory.
 *
 * In front of every block stand 8 bytes with the exact size asked for (HeapSize
 * must return it), the class and a state byte that catches double frees.
 */
#include "ntdll.h"

#define UNIT 0x10000u                   /* 64 KB */
#define SEGMENT (64u * UNIT)            /* 4 MB: one bit per unit in a 64-bit word */
#define SMALL_MAX 32760u
#define NCLASS 64
#define LARGE_CLASS 0xff
#define MIDDLE_CLASS 0xfe
#define USED 0xA5
#define FREED 0x5A
#define HEAP_MAGIC 0x50414548u          /* "HEAP" */

struct head {                           /* 8 bytes before the user pointer */
	ULONG size;                     /* asked for; large blocks keep it in struct large */
	USHORT span;                    /* small: distance to the span header in 16-byte steps */
	BYTE cls, state;
};
_Static_assert(sizeof(struct head) == 8, "head");

struct fblock { struct fblock *next; };

struct span {
	struct span *next, *prev;       /* spans of the class with free blocks */
	struct fblock *free;
	struct segment *seg;
	USHORT cls, nfree, total, used; /* used: blocks ever handed out from the untouched rest */
	BOOLEAN listed;
};

struct segment {
	struct segment *next;
	struct heap *heap;
	ULONG64 busy;                   /* one bit per unit; unit 0 holds this header */
	BYTE nunits[64];                /* length of a middle block that starts at this unit */
	ULONG64 pad[4];
};

struct large {
	struct large *next, *prev;
	struct heap *heap;
	SIZE_T size, mapped;
	ULONG64 pad[2];
	struct head h;                  /* last: the user pointer follows */
};
_Static_assert(sizeof(struct large) % 16 == 0, "large");

struct heap {
	ULONG magic, flags;
	RTL_SRWLOCK lock;
	struct segment *segs;
	struct span *spans[NCLASS];
	struct large *large;
	struct heap *next;
	RTL_CRITICAL_SECTION user;      /* HeapLock */
	SIZE_T bytes;
};

struct tcache { struct { struct fblock *head; ULONG n; } c[NCLASS]; };

static USHORT clsize[NCLASS];           /* block size with its head */
static BYTE clsof[SMALL_MAX / 16 + 2];  /* (size + 8 + 15) / 16 -> class */
static USHORT clbatch[NCLASS];
static struct heap *heaps, *process_heap;
static RTL_SRWLOCK heaps_lock;

static inline struct head *head_of(void *p) { return (struct head *)p - 1; }

static void classes_init(void)
{
	int n = 0;
	for (ULONG s = 16; s <= 32768 && n < NCLASS; n++) {
		clsize[n] = s == 32768 ? 32768 : s;
		ULONG step = s < 256 ? 16 : 1u << (29 - __builtin_clz(s));      /* 4 steps per doubling */
		clbatch[n] = s <= 256 ? 32 : s <= 1024 ? 16 : s <= 4096 ? 8 : 2;
		s += step;
	}
	for (ULONG i = 0, c = 0; i < COUNT(clsof); i++) {
		while (c + 1 < NCLASS && clsize[c] && clsize[c] < i * 16) c++;
		clsof[i] = c;
	}
}

static void *raw(SIZE_T n)
{
	void *p = NULL;
	return NT_SUCCESS(NtAllocateVirtualMemory(NtCurrentProcess(), &p, 0, &n, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)) ? p : NULL;
}

static void unraw(void *p)
{
	SIZE_T n = 0;
	NtFreeVirtualMemory(NtCurrentProcess(), &p, &n, MEM_RELEASE);
}

/* ---- units of a segment (heap lock held) ------------------------------------- */

static void *units_get(struct heap *h, ULONG n, struct segment **seg)
{
	for (struct segment *s = h->segs; ; s = s->next) {
		if (!s) {
			if (!(s = raw(SEGMENT))) return NULL;
			s->heap = h;
			s->busy = 1;
			s->next = h->segs;
			h->segs = s;
		}
		/* f: bit i is set when units i .. i+n-1 are free */
		ULONG64 f = ~s->busy;
		for (ULONG k = 1; k < n && f; ) { ULONG m = k > n - k ? n - k : k; f &= f >> m; k += m; }
		if (n > 1) f &= (1ull << (65 - n)) - 1;
		if (!f) continue;
		int i = __builtin_ctzll(f);
		s->busy |= (n == 64 ? ~0ull : (1ull << n) - 1) << i;
		s->nunits[i] = n;
		*seg = s;
		return (BYTE *)s + i * UNIT;
	}
}

static void units_put(struct segment *s, void *p)
{
	int i = ((BYTE *)p - (BYTE *)s) / UNIT, n = s->nunits[i];
	s->busy &= ~(((1ull << n) - 1) << i);
	/* give the pages back, but keep small spans warm: they are reused at once */
	if (n > 4) lx(LX_madvise, p, (SIZE_T)n * UNIT, 4 /* MADV_DONTNEED */);
}

/* ---- spans (heap lock held) ---------------------------------------------------- */

static void span_list(struct heap *h, struct span *s)
{
	s->next = h->spans[s->cls];
	s->prev = NULL;
	if (s->next) s->next->prev = s;
	h->spans[s->cls] = s;
	s->listed = TRUE;
}

static void span_unlist(struct heap *h, struct span *s)
{
	if (s->prev) s->prev->next = s->next;
	else h->spans[s->cls] = s->next;
	if (s->next) s->next->prev = s->prev;
	s->listed = FALSE;
}

static struct span *span_new(struct heap *h, ULONG cls)
{
	struct segment *seg;
	struct span *s = units_get(h, 1, &seg);
	if (!s) return NULL;
	ULONG first = UP(sizeof *s + 8, 16) - 8;
	*s = (struct span){ .seg = seg, .cls = cls, .total = (UNIT - first) / clsize[cls] };
	span_list(h, s);
	return s;
}

/* one block with its head filled in except size and state */
static struct fblock *span_take(struct heap *h, struct span *s)
{
	struct fblock *b = s->free;
	if (b) { s->free = b->next; s->nfree--; }
	else {
		ULONG at = UP(sizeof *s + 8, 16) - 8 + s->used++ * clsize[s->cls];
		struct head *k = (struct head *)((BYTE *)s + at);
		k->span = (at + 8) / 16;
		k->cls = s->cls;
		b = (struct fblock *)(k + 1);
	}
	if (!s->free && s->used == s->total) span_unlist(h, s);
	return b;
}

static void span_give(struct heap *h, struct fblock *b)
{
	struct head *k = head_of(b);
	struct span *s = (struct span *)((BYTE *)b - k->span * 16);
	b->next = s->free;
	s->free = b;
	s->nfree++;
	if (!s->listed) span_list(h, s);
	/* a span nobody uses goes back, unless it is the only one of its class */
	if (s->nfree == s->used && (s->next || s->prev)) { span_unlist(h, s); units_put(s->seg, s); }
}

static struct fblock *small_get(struct heap *h, ULONG cls, struct tcache *t)
{
	struct fblock *b = NULL;
	RtlAcquireSRWLockExclusive(&h->lock);
	struct span *s = h->spans[cls];
	if (s || (s = span_new(h, cls))) {
		b = span_take(h, s);
		if (t) for (ULONG i = 1; i < clbatch[cls]; i++) {
			if (!(s = h->spans[cls])) break;
			struct fblock *c = span_take(h, s);
			c->next = t->c[cls].head;
			t->c[cls].head = c;
			t->c[cls].n++;
		}
	}
	RtlReleaseSRWLockExclusive(&h->lock);
	return b;
}

static void small_flush(struct heap *h, struct tcache *t, ULONG cls, ULONG keep)
{
	RtlAcquireSRWLockExclusive(&h->lock);
	while (t->c[cls].n > keep) {
		struct fblock *b = t->c[cls].head;
		t->c[cls].head = b->next;
		t->c[cls].n--;
		span_give(h, b);
	}
	RtlReleaseSRWLockExclusive(&h->lock);
}

static struct tcache *cache(void)
{
	PTEB teb = rx_teb();
	if (!teb->HeapData) teb->HeapData = raw(sizeof(struct tcache));
	return teb->HeapData;
}

void heap_thread_exit(void)
{
	PTEB teb = rx_teb();
	struct tcache *t = teb->HeapData;
	if (!t) return;
	for (int c = 0; c < NCLASS; c++) if (t->c[c].n) small_flush(process_heap, t, c, 0);
	teb->HeapData = NULL;
	unraw(t);
}

/* ---- middle and large ------------------------------------------------------------- */

static void *middle_get(struct heap *h, SIZE_T n)
{
	struct segment *seg;
	RtlAcquireSRWLockExclusive(&h->lock);
	BYTE *p = units_get(h, (n + 16 + UNIT - 1) / UNIT, &seg);
	RtlReleaseSRWLockExclusive(&h->lock);
	if (!p) return NULL;
	*(struct segment **)p = seg;
	struct head *k = (struct head *)(p + 8);
	*k = (struct head){ n, 0, MIDDLE_CLASS, USED };
	return k + 1;
}

static void *large_get(struct heap *h, SIZE_T n)
{
	SIZE_T all = n + sizeof(struct large);
	struct large *l = all < n ? NULL : raw(all);
	if (!l) return NULL;
	l->heap = h;
	l->size = n;
	l->mapped = UP(all, 4096);
	l->h = (struct head){ 0, 0, LARGE_CLASS, USED };
	RtlAcquireSRWLockExclusive(&h->lock);
	l->next = h->large;
	if (l->next) l->next->prev = l;
	h->large = l;
	RtlReleaseSRWLockExclusive(&h->lock);
	return l + 1;
}

static void large_put(struct large *l)
{
	struct heap *h = l->heap;
	RtlAcquireSRWLockExclusive(&h->lock);
	if (l->prev) l->prev->next = l->next; else h->large = l->next;
	if (l->next) l->next->prev = l->prev;
	RtlReleaseSRWLockExclusive(&h->lock);
	unraw(l);
}

/* ---- the calls ---------------------------------------------------------------------- */

static void bad_block(const char *what, void *p)
{
	RtxLog("heap: %s: block %p", what, p);
	EXCEPTION_RECORD r = { .ExceptionCode = STATUS_HEAP_CORRUPTION, .ExceptionFlags = EXCEPTION_NONCONTINUABLE, .NumberParameters = 1, .ExceptionInformation = { (ULONG_PTR)p } };
	RtlRaiseException(&r);
}

static void *no_memory(struct heap *h, ULONG flags, SIZE_T n)
{
	rx_teb()->LastErrorValue = ERROR_NOT_ENOUGH_MEMORY;
	rx_teb()->LastStatusValue = STATUS_NO_MEMORY;
	if ((flags | h->flags) & HEAP_GENERATE_EXCEPTIONS) {
		EXCEPTION_RECORD r = { .ExceptionCode = STATUS_NO_MEMORY, .NumberParameters = 1, .ExceptionInformation = { n } };
		RtlRaiseException(&r);
	}
	return NULL;
}

EXPORT PVOID NTAPI RtlAllocateHeap(PVOID heap, ULONG flags, SIZE_T n)
{
	struct heap *h = heap;
	void *p;
	if (n <= SMALL_MAX) {
		ULONG c = clsof[(n + 8 + 15) / 16];
		struct tcache *t = h == process_heap ? rx_teb()->HeapData : NULL;
		struct fblock *b;
		if (t && (b = t->c[c].head)) { t->c[c].head = b->next; t->c[c].n--; }
		else if (!(b = small_get(h, c, h == process_heap ? cache() : NULL))) return no_memory(h, flags, n);
		struct head *k = head_of(b);
		k->size = n;
		k->state = USED;
		if ((flags | h->flags) & HEAP_ZERO_MEMORY) memset(b, 0, n);
		return b;
	}
	/* fresh large memory is zero already; units may be used ones */
	if (n <= SEGMENT / 8) { p = middle_get(h, n); if (p && ((flags | h->flags) & HEAP_ZERO_MEMORY)) memset(p, 0, n); }
	else p = large_get(h, n);
	return p ? p : no_memory(h, flags, n);
}

EXPORT BOOLEAN NTAPI RtlFreeHeap(PVOID heap, ULONG flags, PVOID p)
{
	struct heap *h = heap;
	(void)flags;
	if (!p) return TRUE;
	struct head *k = head_of(p);
	if (((ULONG_PTR)p & 15) || k->state != USED) { bad_block(k->state == FREED ? "freed twice" : "not a heap block", p); return FALSE; }
	k->state = FREED;
	if (k->cls < NCLASS) {
		struct fblock *b = p;
		struct tcache *t = h == process_heap ? cache() : NULL;
		if (t) {
			b->next = t->c[k->cls].head;
			t->c[k->cls].head = b;
			if (++t->c[k->cls].n > clbatch[k->cls] * 4u) small_flush(h, t, k->cls, clbatch[k->cls] * 2);
			return TRUE;
		}
		RtlAcquireSRWLockExclusive(&h->lock);
		span_give(h, b);
		RtlReleaseSRWLockExclusive(&h->lock);
	} else if (k->cls == MIDDLE_CLASS) {
		struct segment *s = *(struct segment **)((BYTE *)p - 16);
		h = s->heap;
		RtlAcquireSRWLockExclusive(&h->lock);
		units_put(s, (BYTE *)p - 16);
		RtlReleaseSRWLockExclusive(&h->lock);
	} else large_put((struct large *)p - 1);
	return TRUE;
}

EXPORT SIZE_T NTAPI RtlSizeHeap(PVOID heap, ULONG flags, PVOID p)
{
	(void)heap; (void)flags;
	struct head *k = head_of(p);
	if (!p || k->state != USED) return (SIZE_T)-1;
	return k->cls == LARGE_CLASS ? ((struct large *)p - 1)->size : k->size;
}

/* the most a block can hold where it is */
static SIZE_T room(void *p)
{
	struct head *k = head_of(p);
	if (k->cls < NCLASS) return clsize[k->cls] - 8;
	if (k->cls == LARGE_CLASS) return ((struct large *)p - 1)->mapped - sizeof(struct large);
	struct segment *s = *(struct segment **)((BYTE *)p - 16);
	return (SIZE_T)s->nunits[((BYTE *)p - (BYTE *)s) / UNIT] * UNIT - 16;
}

EXPORT PVOID NTAPI RtlReAllocateHeap(PVOID heap, ULONG flags, PVOID p, SIZE_T n)
{
	if (!p) return NULL;
	struct head *k = head_of(p);
	if (k->state != USED) { bad_block("realloc of no heap block", p); return NULL; }
	SIZE_T old = RtlSizeHeap(heap, 0, p), max = room(p);
	/* stay when it fits, and when not much would be won by moving to a smaller place */
	if (n <= max && (n >= max / 2 || max <= 64 || (flags & HEAP_REALLOC_IN_PLACE_ONLY))) {
		if (k->cls == LARGE_CLASS) ((struct large *)p - 1)->size = n;
		else k->size = n;
		if (n > old && (flags & HEAP_ZERO_MEMORY)) memset((BYTE *)p + old, 0, n - old);
		return p;
	}
	if (flags & HEAP_REALLOC_IN_PLACE_ONLY) return NULL;
	BYTE *q = RtlAllocateHeap(heap, flags & ~HEAP_ZERO_MEMORY, n);
	if (!q) return NULL;
	memcpy(q, p, old < n ? old : n);
	if (n > old && (flags & HEAP_ZERO_MEMORY)) memset(q + old, 0, n - old);
	RtlFreeHeap(heap, 0, p);
	return q;
}

EXPORT PVOID NTAPI RtlCreateHeap(ULONG flags, PVOID base, SIZE_T reserve, SIZE_T commit, PVOID lock, PVOID params)
{
	(void)base; (void)reserve; (void)commit; (void)lock; (void)params;
	struct heap *h = raw(sizeof *h);
	if (!h) return NULL;
	h->magic = HEAP_MAGIC;
	h->flags = flags & (HEAP_ZERO_MEMORY | HEAP_GENERATE_EXCEPTIONS | HEAP_NO_SERIALIZE | HEAP_CREATE_ENABLE_EXECUTE);
	RtlInitializeCriticalSection(&h->user);
	RtlAcquireSRWLockExclusive(&heaps_lock);
	h->next = heaps;
	heaps = h;
	RtlReleaseSRWLockExclusive(&heaps_lock);
	return h;
}

EXPORT PVOID NTAPI RtlDestroyHeap(PVOID heap)
{
	struct heap *h = heap;
	if (!h || h == process_heap || h->magic != HEAP_MAGIC) return heap;
	RtlAcquireSRWLockExclusive(&heaps_lock);
	for (struct heap **p = &heaps; *p; p = &(*p)->next) if (*p == h) { *p = h->next; break; }
	RtlReleaseSRWLockExclusive(&heaps_lock);
	h->magic = 0;
	for (struct large *l = h->large, *n; l; l = n) { n = l->next; unraw(l); }
	for (struct segment *s = h->segs, *n; s; s = n) { n = s->next; unraw(s); }
	unraw(h);
	return NULL;
}

EXPORT BOOLEAN NTAPI RtlValidateHeap(PVOID heap, ULONG flags, PVOID p)
{
	struct heap *h = heap;
	(void)flags;
	if (!h || h->magic != HEAP_MAGIC) return FALSE;
	return !p || (!((ULONG_PTR)p & 15) && head_of(p)->state == USED);
}

EXPORT ULONG NTAPI RtlGetProcessHeaps(ULONG n, PVOID *out)
{
	ULONG i = 0;
	RtlAcquireSRWLockExclusive(&heaps_lock);
	for (struct heap *h = heaps; h; h = h->next, i++) if (i < n) out[i] = h;
	RtlReleaseSRWLockExclusive(&heaps_lock);
	return i;
}

EXPORT BOOLEAN NTAPI RtlLockHeap(PVOID heap) { RtlEnterCriticalSection(&((struct heap *)heap)->user); return TRUE; }
EXPORT BOOLEAN NTAPI RtlUnlockHeap(PVOID heap) { RtlLeaveCriticalSection(&((struct heap *)heap)->user); return TRUE; }
EXPORT SIZE_T NTAPI RtlCompactHeap(PVOID heap, ULONG flags) { (void)heap; (void)flags; return SEGMENT / 8; }
EXPORT DWORD NTAPI RtlSetHeapInformation(PVOID heap, HEAP_INFORMATION_CLASS cls, PVOID p, SIZE_T n) { (void)heap; (void)cls; (void)p; (void)n; return STATUS_SUCCESS; }

EXPORT DWORD NTAPI RtlQueryHeapInformation(PVOID heap, HEAP_INFORMATION_CLASS cls, PVOID p, SIZE_T n, PSIZE_T ret)
{
	(void)heap;
	if (cls) return STATUS_INVALID_PARAMETER;
	if (ret) *ret = 4;
	if (n < 4) return STATUS_BUFFER_TOO_SMALL;
	*(ULONG *)p = 2;                /* low-fragmentation heap: what programs ask about */
	return STATUS_SUCCESS;
}

EXPORT NTSTATUS NTAPI RtlWalkHeap(PVOID heap, PVOID entry) { (void)heap; (void)entry; return STATUS_NO_MORE_ENTRIES; }

void heap_init(void)
{
	classes_init();
	process_heap = RtlCreateHeap(HEAP_GROWABLE, NULL, 0, 0, NULL, NULL);
	if (!process_heap) fatal("no memory for the process heap");
	rx_peb()->ProcessHeap = process_heap;
	rx_peb()->NumberOfHeaps = 1;
}
