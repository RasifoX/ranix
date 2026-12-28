/* SPDX-License-Identifier: EUPL-1.2 */
/* heap.c: malloc and its family, on the heap of the process */
#include "crt.h"

typedef int (__cdecl *newfn)(SIZE_T);
static newfn g_new;             /* _set_new_handler */
static int g_new_mode;          /* 1: malloc asks it too */

#define HEAP rx_peb()->ProcessHeap

EXPORT int __cdecl _callnewh(SIZE_T n) { newfn f = g_new; return f && f(n) ? 1 : 0; }

/* the slow end of all allocations: again if the handler made room, otherwise ENOMEM */
static BOOL again(SIZE_T n)
{
	if (g_new_mode && _callnewh(n)) return TRUE;
	errno = ENOMEM;
	return FALSE;
}

EXPORT void *__cdecl malloc(SIZE_T n)
{
	for (;;) {
		void *p = RtlAllocateHeap(HEAP, 0, n);
		if (__builtin_expect(p != NULL, 1) || !again(n)) return p;
	}
}

EXPORT void *__cdecl calloc(SIZE_T n, SIZE_T size)
{
	SIZE_T all;
	if (__builtin_mul_overflow(n, size, &all)) { errno = ENOMEM; return NULL; }
	for (;;) {
		void *p = RtlAllocateHeap(HEAP, HEAP_ZERO_MEMORY, all);
		if (__builtin_expect(p != NULL, 1) || !again(all)) return p;
	}
}

EXPORT void __cdecl free(void *p) { if (p) RtlFreeHeap(HEAP, 0, p); }

EXPORT void *__cdecl realloc(void *p, SIZE_T n)
{
	if (!p) return malloc(n);
	if (!n) { free(p); return NULL; }
	for (;;) {
		void *q = RtlReAllocateHeap(HEAP, 0, p, n);
		if (__builtin_expect(q != NULL, 1) || !again(n)) return q;
	}
}

EXPORT SIZE_T __cdecl _msize(void *p) { NEED(p, (SIZE_T)-1); return RtlSizeHeap(HEAP, 0, p); }

EXPORT void *__cdecl _recalloc(void *p, SIZE_T n, SIZE_T size)
{
	SIZE_T all, old = p ? _msize(p) : 0;
	if (__builtin_mul_overflow(n, size, &all)) { errno = ENOMEM; return NULL; }
	char *q = realloc(p, all);
	if (q && old < all) memset(q + old, 0, all - old);
	return q;
}

EXPORT void *__cdecl _expand(void *p, SIZE_T n)
{
	NEED(p, NULL);
	void *q = RtlReAllocateHeap(HEAP, HEAP_REALLOC_IN_PLACE_ONLY, p, n);
	if (!q) errno = ENOMEM;
	return q;
}

/* ---- aligned: the block's own address lies in front of the aligned part -------------------- */

static void *aligned(SIZE_T n, SIZE_T align, SIZE_T off, BOOL zero)
{
	NEED(align && !(align & (align - 1)) && (!off || off < n), NULL);
	if (align < sizeof(void *)) align = sizeof(void *);
	SIZE_T gap = (0 - off) & (sizeof(void *) - 1), more = sizeof(void *) + gap + align - 1;
	if (n + more < n) { errno = ENOMEM; return NULL; }
	char *p = zero ? calloc(1, n + more) : malloc(n + more);
	if (!p) return NULL;
	char *a = (char *)(((ULONG_PTR)p + more + off) & ~(align - 1)) - off;
	((void **)(a - gap))[-1] = p;
	return a;
}
static void *raw_of(void *a, SIZE_T off) { SIZE_T gap = (0 - off) & (sizeof(void *) - 1); return ((void **)((char *)a - gap))[-1]; }

EXPORT void *__cdecl _aligned_offset_malloc(SIZE_T n, SIZE_T align, SIZE_T off) { return aligned(n, align, off, FALSE); }
EXPORT void *__cdecl _aligned_malloc(SIZE_T n, SIZE_T align) { return aligned(n, align, 0, FALSE); }
/* a misaligned pointer value cannot be looked behind: the offset is found from the address itself */
EXPORT void __cdecl _aligned_free(void *p) { if (p) free(((void **)((ULONG_PTR)p & ~(sizeof(void *) - 1)))[-1]); }
EXPORT SIZE_T __cdecl _aligned_msize(void *p, SIZE_T align, SIZE_T off)
{
	(void)align;
	NEED(p, (SIZE_T)-1);
	char *raw = raw_of(p, off);
	return _msize(raw) - ((char *)p - raw);
}

static void *realigned(void *p, SIZE_T n, SIZE_T align, SIZE_T off, BOOL zero)
{
	if (!p) return aligned(n, align, off, zero);
	if (!n) { _aligned_free(p); return NULL; }
	SIZE_T old = _aligned_msize(p, align, off);
	void *q = aligned(n, align, off, zero);
	if (!q) return NULL;
	memcpy(q, p, old < n ? old : n);
	_aligned_free(p);
	return q;
}
EXPORT void *__cdecl _aligned_offset_realloc(void *p, SIZE_T n, SIZE_T align, SIZE_T off) { return realigned(p, n, align, off, FALSE); }
EXPORT void *__cdecl _aligned_realloc(void *p, SIZE_T n, SIZE_T align) { return realigned(p, n, align, 0, FALSE); }
EXPORT void *__cdecl _aligned_offset_recalloc(void *p, SIZE_T n, SIZE_T size, SIZE_T align, SIZE_T off)
{
	SIZE_T all;
	if (__builtin_mul_overflow(n, size, &all)) { errno = ENOMEM; return NULL; }
	return realigned(p, all, align, off, TRUE);
}
EXPORT void *__cdecl _aligned_recalloc(void *p, SIZE_T n, SIZE_T size, SIZE_T align) { return _aligned_offset_recalloc(p, n, size, align, 0); }

/* ---- the heap itself ---------------------------------------------------------------------------- */

#define HEAPEMPTY_   -1
#define HEAPOK_      -2
#define HEAPBADNODE_ -4
#define HEAPEND_     -5
struct heapinfo { int *p; SIZE_T size; int used; };

EXPORT intptr_t __cdecl _get_heap_handle(void) { return (intptr_t)HEAP; }
EXPORT int __cdecl _heapchk(void) { return HeapValidate(HEAP, 0, NULL) ? HEAPOK_ : HEAPBADNODE_; }
EXPORT int __cdecl _heapmin(void) { return HeapCompact(HEAP, 0) || GetLastError() == ERROR_SUCCESS ? 0 : fail(EINVAL); }
EXPORT int __cdecl _heapset(unsigned c) { (void)c; return _heapchk(); }
EXPORT int __cdecl _heapadd(void *p, SIZE_T n) { (void)p; (void)n; return fail(ENOSYS); }
EXPORT SIZE_T __cdecl _heapused(SIZE_T *a, SIZE_T *b) { (void)a; (void)b; errno = ENOSYS; return 0; }
EXPORT SIZE_T __cdecl _get_sbh_threshold(void) { return 0; }
EXPORT int __cdecl _set_sbh_threshold(SIZE_T n) { return n == 0; }
EXPORT int __cdecl _heapwalk(struct heapinfo *i)
{
	PROCESS_HEAP_ENTRY e = { .lpData = NULL };
	NEED(i, HEAPBADNODE_);
	e.lpData = i->p;
	e.wFlags = i->p ? PROCESS_HEAP_ENTRY_BUSY : 0;
	e.cbData = i->size;
	do {
		if (!HeapWalk(HEAP, &e)) return GetLastError() == ERROR_NO_MORE_ITEMS ? HEAPEND_ : HEAPBADNODE_;
	} while (e.wFlags & (PROCESS_HEAP_REGION | PROCESS_HEAP_UNCOMMITTED_RANGE));
	i->p = e.lpData;
	i->size = e.cbData;
	i->used = (e.wFlags & PROCESS_HEAP_ENTRY_BUSY) != 0;    /* _USEDENTRY is 1, _FREEENTRY 0 */
	return HEAPOK_;
}

EXPORT newfn __cdecl _set_new_handler(newfn f) { return InterlockedExchangePointer((void **)&g_new, f); }
EXPORT newfn __cdecl _query_new_handler(void) { return g_new; }
EXPORT int __cdecl _set_new_mode(int m) { NEED(m == 0 || m == 1, -1); int o = g_new_mode; g_new_mode = m; return o; }
EXPORT int __cdecl _query_new_mode(void) { return g_new_mode; }
EXPORT vfn __cdecl set_new_handler_null(vfn f) { (void)f; g_new = NULL; return NULL; }

/* ---- strings on it ---------------------------------------------------------------------------------- */

char *cdup(const char *s)
{
	SIZE_T n = strlen(s) + 1;
	char *d = malloc(n);
	return d ? memcpy(d, s, n) : NULL;
}
WCHAR *wdup(const WCHAR *s)
{
	SIZE_T n = (wcslen(s) + 1) * sizeof(WCHAR);
	WCHAR *d = malloc(n);
	return d ? memcpy(d, s, n) : NULL;
}
EXPORT char *__cdecl _strdup(const char *s) { return s ? cdup(s) : NULL; }
EXPORT WCHAR *__cdecl _wcsdup(const WCHAR *s) { return s ? wdup(s) : NULL; }

/* names of files and variables: the ANSI code page, or UTF-8 when the locale says so */
UINT file_cp(void) { return lc_now()->cp == CP_UTF8 ? CP_UTF8 : CP_ACP; }

void wtmp_set(struct wtmp *t, const char *s)
{
	t->s = NULL;
	if (!s) return;
	int cp = file_cp(), n = MultiByteToWideChar(cp, 0, s, -1, t->b, COUNT(t->b));
	t->s = t->b;
	if (n) return;
	n = MultiByteToWideChar(cp, 0, s, -1, NULL, 0);
	if ((t->s = malloc((n + 1) * sizeof(WCHAR)))) MultiByteToWideChar(cp, 0, s, -1, t->s, n);
}

char *narrow(const WCHAR *s)
{
	int cp = file_cp(), n = WideCharToMultiByte(cp, 0, s, -1, NULL, 0, NULL, NULL);
	char *d = malloc(n + 1);
	if (d) WideCharToMultiByte(cp, 0, s, -1, d, n, NULL, NULL);
	return d;
}

int narrow_to(char *d, SIZE_T max, const WCHAR *s)
{
	if (WideCharToMultiByte(file_cp(), 0, s, -1, d, max > INT_MAX ? INT_MAX : (int)max, NULL, NULL)) return 0;
	if (max) *d = 0;
	return ERANGE;
}

/* operator new of the old runtime: the handler may make room; without one there is no exception, only NULL */
void *op_new(SIZE_T n)
{
	for (;;) {
		void *p = malloc(n);
		if (p || !_callnewh(n)) return p;
	}
}
