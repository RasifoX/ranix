/* SPDX-License-Identifier: EUPL-1.2 */
/* dsa.c: growing arrays, of things (DSA) and of pointers (DPA) */
#include "cc.h"

#define GONE 0x7fffffff
struct _DSA { int n, room, size, grow; BYTE *v; };
struct _DPA { int n; void **v; HANDLE heap; int room, grow; };           /* n and v are where the macros of the header look */
static BOOL dsa_room(struct _DSA *a, int n) { if (n <= a->room) return TRUE; int r = (n + a->grow - 1) / a->grow * a->grow; void *g = mem_grow(a->v, (SIZE_T)r * (SIZE_T)a->size); if (!g) return FALSE; memset((BYTE *)g + (SIZE_T)a->room * (SIZE_T)a->size, 0, (SIZE_T)(r - a->room) * (SIZE_T)a->size); a->v = g; a->room = r; return TRUE; }
static BYTE *dsa_at(const struct _DSA *a, int i) { return a->v + (SIZE_T)i * (SIZE_T)a->size; }
EXPORT struct _DSA *WINAPI DSA_Create(int size, int grow) { struct _DSA *a = size > 0 ? mem_get(sizeof *a) : NULL; if (a) *a = (struct _DSA){ .size = size, .grow = max(grow, 1) }; return a; }
EXPORT BOOL WINAPI DSA_Destroy(struct _DSA *a) { if (a) { mem_put(a->v); mem_put(a); } return TRUE; }
EXPORT void *WINAPI DSA_GetItemPtr(struct _DSA *a, int i) { return a && i >= 0 && i < a->n ? dsa_at(a, i) : NULL; }
EXPORT BOOL WINAPI DSA_GetItem(struct _DSA *a, int i, void *o) { void *p = DSA_GetItemPtr(a, i); if (!p) return FALSE; memcpy(o, p, (SIZE_T)a->size); return TRUE; }
EXPORT int WINAPI DSA_InsertItem(struct _DSA *a, int i, const void *p) { if (!a || i < 0) return -1; i = min(i, a->n); if (!dsa_room(a, a->n + 1)) return -1; memmove(dsa_at(a, i + 1), dsa_at(a, i), (SIZE_T)(a->n - i) * (SIZE_T)a->size); memcpy(dsa_at(a, i), p, (SIZE_T)a->size); a->n++; return i; }
EXPORT BOOL WINAPI DSA_SetItem(struct _DSA *a, int i, const void *p) { if (!a || i < 0 || !dsa_room(a, i + 1)) return FALSE; memcpy(dsa_at(a, i), p, (SIZE_T)a->size); a->n = max(a->n, i + 1); return TRUE; }
EXPORT BOOL WINAPI DSA_DeleteItem(struct _DSA *a, int i) { if (!DSA_GetItemPtr(a, i)) return FALSE; memmove(dsa_at(a, i), dsa_at(a, i + 1), (SIZE_T)(a->n - i - 1) * (SIZE_T)a->size); a->n--; return TRUE; }
EXPORT BOOL WINAPI DSA_DeleteAllItems(struct _DSA *a) { if (!a) return FALSE; mem_put(a->v); a->v = NULL; a->n = a->room = 0; return TRUE; }
EXPORT void WINAPI DSA_EnumCallback(struct _DSA *a, PFNDAENUMCALLBACK f, void *p) { for (int i = 0; a && i < a->n; i++) if (!f(dsa_at(a, i), p)) break; }
EXPORT void WINAPI DSA_DestroyCallback(struct _DSA *a, PFNDAENUMCALLBACK f, void *p) { DSA_EnumCallback(a, f, p); DSA_Destroy(a); }
EXPORT struct _DSA *WINAPI DSA_Clone(struct _DSA *a) { struct _DSA *b = a ? DSA_Create(a->size, a->grow) : NULL; if (b && a->n && dsa_room(b, a->n)) { memcpy(b->v, a->v, (SIZE_T)a->n * (SIZE_T)a->size); b->n = a->n; } return b; }

EXPORT BOOL WINAPI DPA_Grow(struct _DPA *a, int n) { if (!a) return FALSE; if (n <= a->room) return TRUE; int r = (n + a->grow - 1) / a->grow * a->grow; void *g = mem_grow(a->v, (SIZE_T)r * sizeof(void *)); if (!g) return FALSE; a->v = g; for (int i = a->room; i < r; i++) a->v[i] = NULL; a->room = r; return TRUE; }
EXPORT struct _DPA *WINAPI DPA_CreateEx(int grow, HANDLE heap) { struct _DPA *a = mem_get(sizeof *a); if (a) *a = (struct _DPA){ .grow = max(grow, 1), .heap = heap }; return a; }
EXPORT struct _DPA *WINAPI DPA_Create(int grow) { return DPA_CreateEx(grow, NULL); }
EXPORT BOOL WINAPI DPA_Destroy(struct _DPA *a) { if (a) { mem_put(a->v); mem_put(a); } return TRUE; }
EXPORT struct _DPA *WINAPI DPA_Clone(struct _DPA *const a, struct _DPA *to) { if (!a) return NULL; struct _DPA *b = to ? to : DPA_Create(a->grow); if (!b || !DPA_Grow(b, a->n)) return NULL; if (a->n) memcpy(b->v, a->v, (SIZE_T)a->n * sizeof(void *)); b->n = a->n; return b; }
EXPORT void *WINAPI DPA_GetPtr(struct _DPA *a, INT_PTR i) { return a && i >= 0 && i < a->n ? a->v[i] : NULL; }
EXPORT int WINAPI DPA_GetPtrIndex(struct _DPA *a, const void *p) { for (int i = 0; a && i < a->n; i++) if (a->v[i] == p) return i; return -1; }
EXPORT int WINAPI DPA_InsertPtr(struct _DPA *a, int i, void *p) { if (!a || i < 0) return -1; i = min(i, a->n); if (!DPA_Grow(a, a->n + 1)) return -1; memmove(&a->v[i + 1], &a->v[i], (SIZE_T)(a->n - i) * sizeof(void *)); a->v[i] = p; a->n++; return i; }
EXPORT BOOL WINAPI DPA_SetPtr(struct _DPA *a, int i, void *p) { if (!a || i < 0 || !DPA_Grow(a, i + 1)) return FALSE; a->v[i] = p; a->n = max(a->n, i + 1); return TRUE; }
EXPORT void *WINAPI DPA_DeletePtr(struct _DPA *a, int i) { if (!a || i < 0 || i >= a->n) return NULL; void *p = a->v[i]; memmove(&a->v[i], &a->v[i + 1], (SIZE_T)(a->n - i - 1) * sizeof(void *)); a->n--; return p; }
EXPORT BOOL WINAPI DPA_DeleteAllPtrs(struct _DPA *a) { if (!a) return FALSE; mem_put(a->v); a->v = NULL; a->n = a->room = 0; return TRUE; }
EXPORT void WINAPI DPA_EnumCallback(struct _DPA *a, PFNDAENUMCALLBACK f, void *p) { for (int i = 0; a && i < a->n; i++) if (!f(a->v[i], p)) break; }
EXPORT void WINAPI DPA_DestroyCallback(struct _DPA *a, PFNDAENUMCALLBACK f, void *p) { DPA_EnumCallback(a, f, p); DPA_Destroy(a); }
EXPORT BOOL WINAPI DPA_Sort(struct _DPA *a, PFNDACOMPARE f, LPARAM p)
{
	/* merge sort */
	if (!a || !f) return FALSE;
	int n = a->n;
	AUTOFREE void **b = mem_get((SIZE_T)(n + 1) * sizeof *b);
	if (!b) return FALSE;
	void **s = a->v, **d = b;
	for (int w = 1; w < n; w *= 2) {
		for (int i = 0; i < n; i += 2 * w) { int x = i, m = min(i + w, n), y = m, e = min(i + 2 * w, n); for (int k = i; k < e; k++) d[k] = x < m && (y >= e || f(s[x], s[y], p) <= 0) ? s[x++] : s[y++]; }
		void **q = s; s = d; d = q;
	}
	if (s != a->v) memcpy(a->v, s, (SIZE_T)n * sizeof *s);
	return TRUE;
}
EXPORT int WINAPI DPA_Search(struct _DPA *a, void *what, int from, PFNDACOMPARE f, LPARAM p, UINT how)
{
	if (!a || !f) return -1;
	if (!(how & 1)) { for (int i = max(from, 0); i < a->n; i++) if (!f(what, a->v[i], p)) return i; return -1; }
	int lo = 0, hi = a->n;
	while (lo < hi) { int m = (lo + hi) / 2; if (f(what, a->v[m], p) > 0) lo = m + 1; else hi = m; }
	if (lo < a->n && !f(what, a->v[lo], p)) return lo;
	return how & 2 ? max(lo - 1, 0) : how & 4 ? lo : -1;
}
