/* SPDX-License-Identifier: EUPL-1.2 */
/* emf.c: metafiles. Not written yet: making one fails, so no device context records */
#include "gdi.h"

void emf_rect(struct dc *d, DWORD t, int l, int o, int r, int b) { UNUSED(d); UNUSED(t); UNUSED(l); UNUSED(o); UNUSED(r); UNUSED(b); }
void emf_roundrect(struct dc *d, int l, int t, int r, int b, int w, int h) { UNUSED(d); UNUSED(l); UNUSED(t); UNUSED(r); UNUSED(b); UNUSED(w); UNUSED(h); }
void emf_arc(struct dc *d, DWORD y, int l, int t, int r, int b, int a, int c, int e, int f) { UNUSED(d); UNUSED(y); UNUSED(l); UNUSED(t); UNUSED(r); UNUSED(b); UNUSED(a); UNUSED(c); UNUSED(e); UNUSED(f); }
void emf_poly(struct dc *d, DWORD t, const POINT *p, int n) { UNUSED(d); UNUSED(t); UNUSED(p); UNUSED(n); }
void emf_polypoly(struct dc *d, DWORD t, const POINT *p, const INT *c, int n) { UNUSED(d); UNUSED(t); UNUSED(p); UNUSED(c); UNUSED(n); }
void emf_polydraw(struct dc *d, const POINT *p, const BYTE *t, int n) { UNUSED(d); UNUSED(p); UNUSED(t); UNUSED(n); }
void emf_two(struct dc *d, DWORD t, int a, int b) { UNUSED(d); UNUSED(t); UNUSED(a); UNUSED(b); }
void emf_one(struct dc *d, DWORD t, DWORD v) { UNUSED(d); UNUSED(t); UNUSED(v); }
void emf_none(struct dc *d, DWORD t) { UNUSED(d); UNUSED(t); }
void emf_pixel(struct dc *d, int x, int y, COLORREF c) { UNUSED(d); UNUSED(x); UNUSED(y); UNUSED(c); }
void emf_flood(struct dc *d, int x, int y, COLORREF c, UINT f) { UNUSED(d); UNUSED(x); UNUSED(y); UNUSED(c); UNUSED(f); }
void emf_select(struct dc *d, HGDIOBJ h) { UNUSED(d); UNUSED(h); }
void emf_xform(struct dc *d, const XFORM *x, DWORD m) { UNUSED(d); UNUSED(x); UNUSED(m); }
void emf_scale(struct dc *d, DWORD t, int a, int b, int c, int e) { UNUSED(d); UNUSED(t); UNUSED(a); UNUSED(b); UNUSED(c); UNUSED(e); }
void emf_text(struct dc *d, int x, int y, UINT o, const RECT *r, const WCHAR *s, UINT n, const INT *dx) { UNUSED(d); UNUSED(x); UNUSED(y); UNUSED(o); UNUSED(r); UNUSED(s); UNUSED(n); UNUSED(dx); }
void emf_region(struct dc *d, DWORD t, HRGN r, DWORD m, HBRUSH b, int w, int h) { UNUSED(d); UNUSED(t); UNUSED(r); UNUSED(m); UNUSED(b); UNUSED(w); UNUSED(h); }
void emf_gradient(struct dc *d, const TRIVERTEX *v, ULONG nv, const void *m, ULONG n, ULONG mode) { UNUSED(d); UNUSED(v); UNUSED(nv); UNUSED(m); UNUSED(n); UNUSED(mode); }
void emf_blt(struct dc *d, const struct emfblt *b, const struct surf *s, const struct dc *sd, const struct bitmap *m) { UNUSED(d); UNUSED(b); UNUSED(s); UNUSED(sd); UNUSED(m); }
void emf_dibits(struct dc *d, int x, int y, int w, int h, int sx, int sy, int sw, int sh, UINT first, UINT lines, const void *bits, const BITMAPINFO *i, UINT u, DWORD rop)
{
	UNUSED(d); UNUSED(x); UNUSED(y); UNUSED(w); UNUSED(h); UNUSED(sx); UNUSED(sy); UNUSED(sw); UNUSED(sh); UNUSED(first); UNUSED(lines); UNUSED(bits); UNUSED(i); UNUSED(u); UNUSED(rop);
}

static void *no(void) { SetLastError(ERROR_NOT_SUPPORTED); return NULL; }
EXPORT HDC WINAPI CreateEnhMetaFileW(HDC h, LPCWSTR f, const RECT *r, LPCWSTR d) { UNUSED(h); UNUSED(f); UNUSED(r); UNUSED(d); return no(); }
EXPORT HDC WINAPI CreateEnhMetaFileA(HDC h, LPCSTR f, const RECT *r, LPCSTR d) { UNUSED(h); UNUSED(f); UNUSED(r); UNUSED(d); return no(); }
EXPORT HENHMETAFILE WINAPI CloseEnhMetaFile(HDC h) { UNUSED(h); return no(); }
EXPORT WINBOOL WINAPI DeleteEnhMetaFile(HENHMETAFILE h) { UNUSED(h); return FALSE; }
EXPORT HENHMETAFILE WINAPI GetEnhMetaFileW(LPCWSTR f) { UNUSED(f); return no(); }
EXPORT HENHMETAFILE WINAPI GetEnhMetaFileA(LPCSTR f) { UNUSED(f); return no(); }
EXPORT HENHMETAFILE WINAPI SetEnhMetaFileBits(UINT n, const BYTE *b) { UNUSED(n); UNUSED(b); return no(); }
EXPORT UINT WINAPI GetEnhMetaFileBits(HENHMETAFILE h, UINT n, LPBYTE b) { UNUSED(h); UNUSED(n); UNUSED(b); return 0; }
EXPORT UINT WINAPI GetEnhMetaFileHeader(HENHMETAFILE h, UINT n, LPENHMETAHEADER e) { UNUSED(h); UNUSED(n); UNUSED(e); return 0; }
EXPORT UINT WINAPI GetEnhMetaFileDescriptionW(HENHMETAFILE h, UINT n, LPWSTR s) { UNUSED(h); UNUSED(n); UNUSED(s); return 0; }
EXPORT UINT WINAPI GetEnhMetaFileDescriptionA(HENHMETAFILE h, UINT n, LPSTR s) { UNUSED(h); UNUSED(n); UNUSED(s); return 0; }
EXPORT UINT WINAPI GetEnhMetaFilePaletteEntries(HENHMETAFILE h, UINT n, LPPALETTEENTRY e) { UNUSED(h); UNUSED(n); UNUSED(e); return 0; }
EXPORT WINBOOL WINAPI PlayEnhMetaFile(HDC d, HENHMETAFILE h, const RECT *r) { UNUSED(d); UNUSED(h); UNUSED(r); return FALSE; }
EXPORT WINBOOL WINAPI PlayEnhMetaFileRecord(HDC d, LPHANDLETABLE t, const ENHMETARECORD *r, UINT n) { UNUSED(d); UNUSED(t); UNUSED(r); UNUSED(n); return FALSE; }
EXPORT WINBOOL WINAPI EnumEnhMetaFile(HDC d, HENHMETAFILE h, ENHMFENUMPROC f, LPVOID p, const RECT *r) { UNUSED(d); UNUSED(h); UNUSED(f); UNUSED(p); UNUSED(r); return FALSE; }
EXPORT HENHMETAFILE WINAPI CopyEnhMetaFileW(HENHMETAFILE h, LPCWSTR f) { UNUSED(h); UNUSED(f); return no(); }
EXPORT HENHMETAFILE WINAPI CopyEnhMetaFileA(HENHMETAFILE h, LPCSTR f) { UNUSED(h); UNUSED(f); return no(); }
EXPORT WINBOOL WINAPI GdiComment(HDC h, UINT n, const BYTE *b) { UNUSED(n); UNUSED(b); return dc_get(h) != NULL; }
EXPORT HENHMETAFILE WINAPI SetWinMetaFileBits(UINT n, const BYTE *b, HDC h, const METAFILEPICT *p) { UNUSED(n); UNUSED(b); UNUSED(h); UNUSED(p); return no(); }
EXPORT UINT WINAPI GetWinMetaFileBits(HENHMETAFILE h, UINT n, LPBYTE b, INT m, HDC d) { UNUSED(h); UNUSED(n); UNUSED(b); UNUSED(m); UNUSED(d); return 0; }

EXPORT HDC WINAPI CreateMetaFileW(LPCWSTR f) { UNUSED(f); return no(); }
EXPORT HDC WINAPI CreateMetaFileA(LPCSTR f) { UNUSED(f); return no(); }
EXPORT HMETAFILE WINAPI CloseMetaFile(HDC h) { UNUSED(h); return no(); }
EXPORT WINBOOL WINAPI DeleteMetaFile(HMETAFILE h) { UNUSED(h); return FALSE; }
EXPORT HMETAFILE WINAPI GetMetaFileW(LPCWSTR f) { UNUSED(f); return no(); }
EXPORT HMETAFILE WINAPI GetMetaFileA(LPCSTR f) { UNUSED(f); return no(); }
EXPORT HMETAFILE WINAPI CopyMetaFileW(HMETAFILE h, LPCWSTR f) { UNUSED(h); UNUSED(f); return no(); }
EXPORT HMETAFILE WINAPI CopyMetaFileA(HMETAFILE h, LPCSTR f) { UNUSED(h); UNUSED(f); return no(); }
EXPORT HMETAFILE WINAPI SetMetaFileBitsEx(UINT n, const BYTE *b) { UNUSED(n); UNUSED(b); return no(); }
EXPORT UINT WINAPI GetMetaFileBitsEx(HMETAFILE h, UINT n, LPVOID b) { UNUSED(h); UNUSED(n); UNUSED(b); return 0; }
EXPORT WINBOOL WINAPI PlayMetaFile(HDC d, HMETAFILE h) { UNUSED(d); UNUSED(h); return FALSE; }
EXPORT WINBOOL WINAPI PlayMetaFileRecord(HDC d, LPHANDLETABLE t, LPMETARECORD r, UINT n) { UNUSED(d); UNUSED(t); UNUSED(r); UNUSED(n); return FALSE; }
EXPORT WINBOOL WINAPI EnumMetaFile(HDC d, HMETAFILE h, MFENUMPROC f, LPARAM l) { UNUSED(d); UNUSED(h); UNUSED(f); UNUSED(l); return FALSE; }
