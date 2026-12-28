/* SPDX-License-Identifier: EUPL-1.2 */
/* misc.c: sorting, searching, random numbers, integer helpers */
#include "crt.h"

typedef int (__cdecl *cmp)(const void *, const void *);
typedef int (__cdecl *cmp_s)(void *, const void *, const void *);

/* ---- qsort: introsort, median of three, insertion sort for the rest ------------------------------ */

INLINE void swap(char *a, char *b, SIZE_T n)
{
	if (a == b) return;
	for (; n >= 8; n -= 8, a += 8, b += 8) { ULONG64 x, y; memcpy(&x, a, 8); memcpy(&y, b, 8); memcpy(a, &y, 8); memcpy(b, &x, 8); }
	for (; n; n--, a++, b++) { char t = *a; *a = *b; *b = t; }
}

/* the comparison with and without a context, in one body */
#define CMP(a, b) (s ? s(ctx, a, b) : f(a, b))
INLINE void sort(char *base, SIZE_T n, SIZE_T w, cmp f, cmp_s s, void *ctx)
{
	struct { char *lo, *hi; int depth; } stack[64], *top = stack;
	char *lo = base, *hi = base + (n - 1) * w;
	int depth = 0;
	for (SIZE_T k = n; k; k >>= 1) depth += 2;
	for (;;) {
		while ((SIZE_T)(hi - lo) > 12 * w) {
			SIZE_T count = (hi - lo) / w + 1;
			if (!depth) {                   /* bad luck with the pivots: heap sort this part */
				for (SIZE_T i = count / 2; i--; ) for (SIZE_T r = i, c; (c = 2 * r + 1) < count; r = c) {
					if (c + 1 < count && CMP(lo + c * w, lo + (c + 1) * w) < 0) c++;
					if (CMP(lo + r * w, lo + c * w) >= 0) break;
					swap(lo + r * w, lo + c * w, w);
				}
				for (SIZE_T m = count; --m; ) {
					swap(lo, lo + m * w, w);
					for (SIZE_T r = 0, c; (c = 2 * r + 1) < m; r = c) {
						if (c + 1 < m && CMP(lo + c * w, lo + (c + 1) * w) < 0) c++;
						if (CMP(lo + r * w, lo + c * w) >= 0) break;
						swap(lo + r * w, lo + c * w, w);
					}
				}
				hi = lo;
				break;
			}
			depth--;
			char *mid = lo + count / 2 * w, *i = lo, *j = hi;
			if (CMP(lo, mid) > 0) swap(lo, mid, w);
			if (CMP(mid, hi) > 0) { swap(mid, hi, w); if (CMP(lo, mid) > 0) swap(lo, mid, w); }
			char *p = lo + w;               /* the pivot waits here */
			swap(p, mid, w);
			i = p;
			for (;;) {
				do i += w; while (i < hi && CMP(i, p) < 0);
				do j -= w; while (j > p && CMP(j, p) > 0);
				if (i >= j) break;
				swap(i, j, w);
			}
			swap(p, j, w);
			/* the smaller side first: 64 levels are enough for every size */
			char *l1 = lo, *h1 = j - w, *l2 = j + w, *h2 = hi;
			if (j == lo) h1 = lo;
			if (h1 - l1 > h2 - l2) { char *a = l1, *b = h1; l1 = l2; h1 = h2; l2 = a; h2 = b; }
			top->lo = l2; top->hi = h2; top->depth = depth;
			top++;
			lo = l1;
			hi = h1;
		}
		for (char *i = lo + w; i <= hi; i += w) for (char *j = i; j > lo && CMP(j - w, j) > 0; j -= w) swap(j - w, j, w);
		if (top == stack) return;
		top--;
		lo = top->lo; hi = top->hi; depth = top->depth;
	}
}
EXPORT void __cdecl qsort(void *b, SIZE_T n, SIZE_T w, cmp f)
{
	NEED((b || !n) && w && f, );
	if (n > 1) sort(b, n, w, f, NULL, NULL);
}
EXPORT void __cdecl qsort_s(void *b, SIZE_T n, SIZE_T w, cmp_s f, void *ctx)
{
	NEED((b || !n) && w && f, );
	if (n > 1) sort(b, n, w, NULL, f, ctx);
}

INLINE void *search(const void *key, const char *b, SIZE_T n, SIZE_T w, cmp f, cmp_s s, void *ctx)
{
	while (n) {
		const char *mid = b + n / 2 * w;
		int r = CMP(key, mid);
		if (!r) return (void *)mid;
		if (r > 0) { b = mid + w; n -= n / 2 + 1; } else n /= 2;
	}
	return NULL;
}
EXPORT void *__cdecl bsearch(const void *k, const void *b, SIZE_T n, SIZE_T w, cmp f) { NEED((b || !n) && w && f, NULL); return search(k, b, n, w, f, NULL, NULL); }
EXPORT void *__cdecl bsearch_s(const void *k, const void *b, SIZE_T n, SIZE_T w, cmp_s f, void *ctx) { NEED((b || !n) && w && f, NULL); return search(k, b, n, w, NULL, f, ctx); }

INLINE void *linear(const void *key, char *b, unsigned *n, unsigned w, cmp f, cmp_s s, void *ctx, BOOL append)
{
	for (unsigned i = 0; i < *n; i++) if (!CMP(key, b + (SIZE_T)i * w)) return b + (SIZE_T)i * w;
	if (!append) return NULL;
	return memcpy(b + (SIZE_T)(*n)++ * w, key, w);
}
EXPORT void *__cdecl _lfind(const void *k, const void *b, unsigned *n, unsigned w, cmp f) { NEED(k && n && (b || !*n) && w && f, NULL); return linear(k, (char *)b, n, w, f, NULL, NULL, FALSE); }
EXPORT void *__cdecl _lsearch(const void *k, void *b, unsigned *n, unsigned w, cmp f) { NEED(k && n && b && w && f, NULL); return linear(k, b, n, w, f, NULL, NULL, TRUE); }
EXPORT void *__cdecl _lfind_s(const void *k, const void *b, unsigned *n, SIZE_T w, cmp_s f, void *c) { NEED(k && n && (b || !*n) && w && f, NULL); return linear(k, (char *)b, n, (unsigned)w, NULL, f, c, FALSE); }
EXPORT void *__cdecl _lsearch_s(const void *k, void *b, unsigned *n, SIZE_T w, cmp_s f, void *c) { NEED(k && n && b && w && f, NULL); return linear(k, b, n, (unsigned)w, NULL, f, c, TRUE); }

/* ---- random numbers: the sequence every Visual C++ program knows ------------------------------------- */

EXPORT void __cdecl srand(unsigned s) { ptd()->seed = s; }
EXPORT int __cdecl rand(void) { struct ptd *p = ptd(); p->seed = p->seed * 214013 + 2531011; return p->seed >> 16 & 0x7fff; }
EXPORT int __cdecl rand_s(unsigned *v) { NEED(v, EINVAL); *v = 0; return RtxRandom(v, sizeof *v) ? 0 : (errno = ENOMEM); }

/* ---- integers ---------------------------------------------------------------------------------------------- */

EXPORT int __cdecl abs(int v) { return v < 0 ? -v : v; }
EXPORT LONG __cdecl labs(LONG v) { return v < 0 ? -v : v; }
EXPORT LONG64 __cdecl llabs(LONG64 v) { return v < 0 ? -v : v; }
struct div32 { int quot, rem; };
struct div64 { LONG64 quot, rem; };
EXPORT struct div32 __cdecl div(int a, int b) { return (struct div32){ a / b, a % b }; }
EXPORT struct div32 __cdecl ldiv(LONG a, LONG b) { return (struct div32){ a / b, a % b }; }
EXPORT struct div64 __cdecl lldiv(LONG64 a, LONG64 b) { return (struct div64){ a / b, a % b }; }
/* the headers have these names as intrinsics */
#undef _rotl
#undef _rotr
#undef _lrotl
#undef _lrotr
#undef _rotl64
#undef _rotr64
unsigned __cdecl crt_rotl(unsigned v, int n) { return v << (n & 31) | v >> (-n & 31); }
unsigned __cdecl crt_rotr(unsigned v, int n) { return v >> (n & 31) | v << (-n & 31); }
ULONG64 __cdecl crt_rotl64(ULONG64 v, int n) { return v << (n & 63) | v >> (-n & 63); }
ULONG64 __cdecl crt_rotr64(ULONG64 v, int n) { return v >> (n & 63) | v << (-n & 63); }
EXPORT USHORT __cdecl _byteswap_ushort(USHORT v) { return __builtin_bswap16(v); }
EXPORT ULONG __cdecl _byteswap_ulong(ULONG v) { return __builtin_bswap32(v); }
EXPORT ULONG64 __cdecl _byteswap_uint64(ULONG64 v) { return __builtin_bswap64(v); }

/* ---- DLLs by hand, version numbers --------------------------------------------------------------------------------- */

EXPORT intptr_t __cdecl _loaddll(char *name) { return (intptr_t)LoadLibraryA(name); }
EXPORT int __cdecl _unloaddll(intptr_t h) { return FreeLibrary((HMODULE)h) ? 0 : (int)GetLastError(); }
EXPORT FARPROC __cdecl _getdllprocaddr(intptr_t h, char *name, intptr_t ordinal) { return GetProcAddress((HMODULE)h, name ? name : (char *)(ordinal & 0xffff)); }

/* the parts of the version, for programs older than GetVersionEx */
unsigned g_osver = 19045, g_winver = 0x0a00, g_winmajor = 10, g_winminor = 0, g_platform = 2;
EXPORT int __cdecl _get_osver(unsigned *v) { NEED(v, EINVAL); *v = g_osver; return 0; }
EXPORT int __cdecl _get_winver(unsigned *v) { NEED(v, EINVAL); *v = g_winver; return 0; }
EXPORT int __cdecl _get_winmajor(unsigned *v) { NEED(v, EINVAL); *v = g_winmajor; return 0; }
EXPORT int __cdecl _get_winminor(unsigned *v) { NEED(v, EINVAL); *v = g_winminor; return 0; }
EXPORT int __cdecl _get_osplatform(unsigned *v) { NEED(v, EINVAL); *v = g_platform; return 0; }
EXPORT unsigned *__cdecl __p__osver(void) { return &g_osver; }
EXPORT unsigned *__cdecl __p__winver(void) { return &g_winver; }
EXPORT unsigned *__cdecl __p__winmajor(void) { return &g_winmajor; }
EXPORT unsigned *__cdecl __p__winminor(void) { return &g_winminor; }
