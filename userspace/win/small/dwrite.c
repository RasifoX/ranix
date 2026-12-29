/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * dwrite.dll: DirectWrite, as far as programs that lay out their text themselves need it
 * (Qt and most toolkits): the installed fonts by family, their measures, tables and
 * outlines, and the pictures of glyphs. The fonts come from win_font.so, as those of gdi32.
 *
 * Not here, and said so by E_NOTIMPL: text formats and layouts, the analysis of scripts,
 * font sets, fallback, colour glyphs and variable axes.
 */
#include "small.h"
#ifdef _WIN64
#define COBJMACROS
#define INITGUID
#include <d2d1.h>
#include <dwrite_3.h>
#include "rxgui.h"

NTDLL PVOID NTAPI RtxUnixOpen(const char *);
NTDLL PVOID NTAPI RtxUnixSym(PVOID, const char *);
NTDLL NTSTATUS NTAPI RtxUnixToDos(const char *, WCHAR *, ULONG);
NTDLL NTSTATUS NTAPI RtxDosToUnix(const WCHAR *, char *, ULONG);

#define NOFONT ((HRESULT)0x88985002)
#define FILEERROR ((HRESULT)0x88985000)
#define FILENOTFOUND ((HRESULT)0x88985003)
#define TAG(a, b, c, d) ((uint32_t)(a) << 24 | (b) << 16 | (c) << 8 | (d))

static const rx_fonts *ff;
static const rx_fontinfo *info;
static int ninfo;

static void *get(SIZE_T n) { return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n); }
static void put(void *p) { if (p) HeapFree(GetProcessHeap(), 0, p); }
static int rounded(double v) { return (int)(v < 0 ? v - 0.5 : v + 0.5); }

/* ---- what all objects have ------------------------------------------------------------------- */

struct obj { void *const *vt; LONG refs; const IID *const *ids; void (*gone)(void *); };     /* refs < 0: it stays */
static HRESULT STDMETHODCALLTYPE no(void) { return E_NOTIMPL; }
static ULONG STDMETHODCALLTYPE obj_ref(void *v) { struct obj *o = v; return o->refs < 0 ? 1 : InterlockedIncrement(&o->refs); }
static ULONG STDMETHODCALLTYPE obj_drop(void *v)
{
	struct obj *o = v;
	if (o->refs < 0) return 1;
	LONG n = InterlockedDecrement(&o->refs);
	if (!n) { if (o->gone) o->gone(o); put(o); }
	return (ULONG)n;
}
static HRESULT STDMETHODCALLTYPE obj_ask(void *v, REFIID iid, void **out)
{
	struct obj *o = v;
	if (!out) return E_POINTER;
	*out = NULL;
	BOOL yes = IsEqualGUID(iid, &IID_IUnknown);
	for (int i = 0; o->ids[i] && !yes; i++) yes = IsEqualGUID(iid, o->ids[i]);
	if (!yes) return E_NOINTERFACE;
	obj_ref(o);
	*out = o;
	return S_OK;
}
/* a table with every method there: those that are not written say so */
#define TABLE(type, name) static union { type##Vtbl m; void *slot[sizeof(type##Vtbl) / sizeof(void *)]; } name
static void table_fill(void **slot, int n) { for (int i = 0; i < n; i++) slot[i] = (void *)no; slot[0] = (void *)obj_ask; slot[1] = (void *)obj_ref; slot[2] = (void *)obj_drop; }
#define FILL(t) table_fill((t).slot, COUNT((t).slot))
#define SET(t, method, fn) ((t).m.method = (void *)(fn))
static void *obj_new(SIZE_T n, void *const *vt, const IID *const *ids, void (*gone)(void *))
{
	struct obj *o = get(n);
	if (o) *o = (struct obj){ vt, 1, ids, gone };
	return o;
}

TABLE(IDWriteLocalizedStrings, strings_vt);
TABLE(IDWriteLocalFontFileLoader, loader_vt);
TABLE(IDWriteFontFileStream, stream_vt);
TABLE(IDWriteFontFile, file_vt);
TABLE(IDWriteFontFace3, face_vt);
TABLE(IDWriteFont3, font_vt);
TABLE(IDWriteFontList2, list_vt);
TABLE(IDWriteFontFamily2, family_vt);
TABLE(IDWriteFontCollection2, coll_vt);
TABLE(IDWriteRenderingParams3, params_vt);
TABLE(IDWriteGlyphRunAnalysis, run_vt);
TABLE(IDWriteGdiInterop, gdi_vt);
TABLE(IDWriteFactory6, factory_vt);

/* ---- names ------------------------------------------------------------------------------------- */

struct strings { struct obj o; int n; WCHAR lang[2][LOCALE_NAME_MAX_LENGTH]; WCHAR s[2][256]; };
static const IID *const strings_ids[] = { &IID_IDWriteLocalizedStrings, NULL };

static struct strings *strings_new(const WCHAR *english, const WCHAR *local)
{
	struct strings *t = obj_new(sizeof *t, strings_vt.slot, strings_ids, NULL);
	if (!t) return NULL;
	SIZE_T n = wcslen(english);
	memcpy(t->s[0], english, min(n, COUNT(t->s[0]) - 1) * 2);
	memcpy(t->lang[0], L"en-us", sizeof L"en-us");
	t->n = 1;
	if (local && _wcsicmp(local, english) && GetUserDefaultLocaleName(t->lang[1], LOCALE_NAME_MAX_LENGTH)) {
		n = wcslen(local);
		memcpy(t->s[1], local, min(n, COUNT(t->s[1]) - 1) * 2);
		t->n = 2;
	}
	return t;
}
static struct strings *strings_utf8(const char *english, const char *local)
{
	WCHAR a[256] = L"", b[256] = L"";
	MultiByteToWideChar(CP_UTF8, 0, english ? english : "", -1, a, COUNT(a) - 1);
	if (local) MultiByteToWideChar(CP_UTF8, 0, local, -1, b, COUNT(b) - 1);
	return strings_new(a, local ? b : NULL);
}
static UINT32 STDMETHODCALLTYPE strings_count(struct strings *t) { return (UINT32)t->n; }
static HRESULT STDMETHODCALLTYPE strings_find(struct strings *t, const WCHAR *name, UINT32 *i, WINBOOL *yes)
{
	*yes = FALSE; *i = ~0u;
	for (int k = 0; k < t->n; k++) if (!_wcsicmp(name, t->lang[k])) { *yes = TRUE; *i = (UINT32)k; break; }
	return S_OK;
}
static HRESULT text_out(const WCHAR *s, WCHAR *o, UINT32 n) { SIZE_T l = wcslen(s) + 1; if (l > n) return E_NOT_SUFFICIENT_BUFFER; memcpy(o, s, l * 2); return S_OK; }
static HRESULT STDMETHODCALLTYPE strings_langlen(struct strings *t, UINT32 i, UINT32 *n) { if (i >= (UINT32)t->n) { *n = ~0u; return E_FAIL; } *n = (UINT32)wcslen(t->lang[i]); return S_OK; }
static HRESULT STDMETHODCALLTYPE strings_lang(struct strings *t, UINT32 i, WCHAR *o, UINT32 n) { return i >= (UINT32)t->n ? E_FAIL : text_out(t->lang[i], o, n); }
static HRESULT STDMETHODCALLTYPE strings_len(struct strings *t, UINT32 i, UINT32 *n) { if (i >= (UINT32)t->n) { *n = ~0u; return E_FAIL; } *n = (UINT32)wcslen(t->s[i]); return S_OK; }
static HRESULT STDMETHODCALLTYPE strings_get(struct strings *t, UINT32 i, WCHAR *o, UINT32 n) { return i >= (UINT32)t->n ? E_FAIL : text_out(t->s[i], o, n); }

/* ---- files: a key and who can read it -------------------------------------------------------------- */

struct stream { struct obj o; HANDLE h, map; const BYTE *at; UINT64 size; };
static const IID *const stream_ids[] = { &IID_IDWriteFontFileStream, NULL };
static void stream_gone(void *v) { struct stream *s = v; if (s->at) UnmapViewOfFile(s->at); if (s->map) CloseHandle(s->map); if (s->h != INVALID_HANDLE_VALUE) CloseHandle(s->h); }
static HRESULT STDMETHODCALLTYPE stream_read(struct stream *s, const void **at, UINT64 off, UINT64 n, void **ctx)
{
	*at = NULL; *ctx = NULL;
	if (off > s->size || n > s->size - off) return E_FAIL;
	*at = s->at + off;
	return S_OK;
}
static void STDMETHODCALLTYPE stream_release(struct stream *s, void *ctx) { (void)s; (void)ctx; }
static HRESULT STDMETHODCALLTYPE stream_size(struct stream *s, UINT64 *n) { *n = s->size; return S_OK; }
static HRESULT STDMETHODCALLTYPE stream_time(struct stream *s, UINT64 *t) { FILETIME w; if (!GetFileTime(s->h, NULL, NULL, &w)) return E_FAIL; memcpy(t, &w, 8); return S_OK; }

/* the files of this computer: the key is the path, its zero counted */
static const IID *const loader_ids[] = { &IID_IDWriteLocalFontFileLoader, &IID_IDWriteFontFileLoader, NULL };
static struct obj local = { loader_vt.slot, -1, loader_ids, NULL };
static HRESULT STDMETHODCALLTYPE local_open(void *l, const void *key, UINT32 n, IDWriteFontFileStream **out)
{
	(void)l; (void)n;
	*out = NULL;
	struct stream *s = obj_new(sizeof *s, stream_vt.slot, stream_ids, stream_gone);
	LARGE_INTEGER z;
	if (!s) return E_OUTOFMEMORY;
	s->h = CreateFileW(key, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
	if (s->h == INVALID_HANDLE_VALUE || !GetFileSizeEx(s->h, &z) || !(s->map = CreateFileMappingW(s->h, NULL, PAGE_READONLY, 0, 0, NULL)) ||
	    !(s->at = MapViewOfFile(s->map, FILE_MAP_READ, 0, 0, 0))) { obj_drop(s); return FILENOTFOUND; }
	s->size = (UINT64)z.QuadPart;
	*out = (void *)s;
	return S_OK;
}
static HRESULT STDMETHODCALLTYPE local_len(void *l, const void *key, UINT32 n, UINT32 *o) { (void)l; (void)n; *o = (UINT32)wcslen(key); return S_OK; }
static HRESULT STDMETHODCALLTYPE local_path(void *l, const void *key, UINT32 n, WCHAR *o, UINT32 max) { (void)l; (void)n; return text_out(key, o, max); }
static HRESULT STDMETHODCALLTYPE local_time(void *l, const void *key, UINT32 n, FILETIME *t)
{
	WIN32_FILE_ATTRIBUTE_DATA d;
	(void)l; (void)n;
	if (!GetFileAttributesExW(key, GetFileExInfoStandard, &d)) return FILENOTFOUND;
	*t = d.ftLastWriteTime;
	return S_OK;
}

struct file { struct obj o; IDWriteFontFileLoader *l; void *key; UINT32 n; };
static const IID *const file_ids[] = { &IID_IDWriteFontFile, NULL };
static void file_gone(void *v) { struct file *f = v; IDWriteFontFileLoader_Release(f->l); put(f->key); }
static struct file *file_new(IDWriteFontFileLoader *l, const void *key, UINT32 n)
{
	struct file *f = obj_new(sizeof *f, file_vt.slot, file_ids, file_gone);
	if (!f) return NULL;
	IDWriteFontFileLoader_AddRef(l);
	f->l = l; f->n = n; f->key = get(n + 2);
	if (!f->key) { obj_drop(f); return NULL; }
	memcpy(f->key, key, n);
	return f;
}
static HRESULT STDMETHODCALLTYPE file_key(struct file *f, const void **k, UINT32 *n) { *k = f->key; *n = f->n; return S_OK; }
static HRESULT STDMETHODCALLTYPE file_loader(struct file *f, IDWriteFontFileLoader **l) { IDWriteFontFileLoader_AddRef(f->l); *l = f->l; return S_OK; }

/* the whole of it in memory of our own */
static HRESULT file_read(struct file *f, BYTE **out, UINT64 *n)
{
	IDWriteFontFileStream *s;
	const void *at;
	void *ctx;
	*out = NULL;
	HRESULT r = IDWriteFontFileLoader_CreateStreamFromKey(f->l, f->key, f->n, &s);
	if (FAILED(r)) return r;
	if (SUCCEEDED(r = IDWriteFontFileStream_GetFileSize(s, n)) && *n && *n < 1u << 30 && SUCCEEDED(r = IDWriteFontFileStream_ReadFileFragment(s, &at, 0, *n, &ctx))) {
		if ((*out = HeapAlloc(GetProcessHeap(), 0, *n))) memcpy(*out, at, *n); else r = E_OUTOFMEMORY;
		IDWriteFontFileStream_ReleaseFileFragment(s, ctx);
	} else if (SUCCEEDED(r)) r = FILEERROR;
	IDWriteFontFileStream_Release(s);
	return r;
}
static uint32_t be32(const BYTE *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static HRESULT STDMETHODCALLTYPE file_analyze(struct file *f, WINBOOL *ok, DWRITE_FONT_FILE_TYPE *t, DWRITE_FONT_FACE_TYPE *face, UINT32 *faces)
{
	BYTE *b;
	UINT64 n;
	*ok = FALSE; *t = DWRITE_FONT_FILE_TYPE_UNKNOWN; *faces = 0;
	if (face) *face = DWRITE_FONT_FACE_TYPE_UNKNOWN;
	HRESULT r = file_read(f, &b, &n);
	if (FAILED(r)) return r;
	uint32_t tag = n >= 12 ? be32(b) : 0;
	if (tag == 0x10000 || tag == TAG('t', 'r', 'u', 'e')) { *t = DWRITE_FONT_FILE_TYPE_TRUETYPE; if (face) *face = DWRITE_FONT_FACE_TYPE_TRUETYPE; *faces = 1; }
	else if (tag == TAG('O', 'T', 'T', 'O')) { *t = DWRITE_FONT_FILE_TYPE_CFF; if (face) *face = DWRITE_FONT_FACE_TYPE_CFF; *faces = 1; }
	else if (tag == TAG('t', 't', 'c', 'f')) { *t = DWRITE_FONT_FILE_TYPE_TRUETYPE_COLLECTION; if (face) *face = DWRITE_FONT_FACE_TYPE_TRUETYPE_COLLECTION; *faces = be32(b + 8); }
	*ok = *faces != 0;
	put(b);
	return S_OK;
}

/* ---- faces ------------------------------------------------------------------------------------------ */

struct face {
	struct obj o;
	const rx_fontinfo *i;           /* NULL: from a file of the program's */
	struct file *file;
	BYTE *mem;                      /* the file, while the face is open */
	void *f, *design;               /* design: a size of one pixel for each font unit */
	rx_facemetrics m;
	int index, sim;
};
static const IID *const face_ids[] = { &IID_IDWriteFontFace, &IID_IDWriteFontFace1, &IID_IDWriteFontFace2, &IID_IDWriteFontFace3, NULL };
static void face_gone(void *v)
{
	struct face *c = v;
	if (c->design) ff->size_close(c->design);
	if (c->f) ff->face_close(c->f);
	if (c->file) obj_drop(c->file);
	put(c->mem);
}
static HRESULT face_ready(struct face *c)
{
	ff->face_metrics(c->f, &c->m);
	if (c->m.upem <= 0) c->m.upem = 1000;
	c->design = ff->size_open(c->f, c->m.upem * 64, c->m.upem * 64, NULL, RXF_NOHINT);
	return c->design ? S_OK : FILEERROR;
}
static HRESULT face_installed(const rx_fontinfo *i, int sim, struct face **out)
{
	WCHAR path[1024];
	struct face *c = obj_new(sizeof *c, face_vt.slot, face_ids, face_gone);
	*out = NULL;
	if (!c) return E_OUTOFMEMORY;
	c->i = i; c->index = i->index; c->sim = sim;
	if (!RtxUnixToDos(i->file, path, COUNT(path))) c->file = file_new((void *)&local, path, ((UINT32)wcslen(path) + 1) * 2);
	c->f = ff->face_open(i->file, i->index, NULL, 0);
	HRESULT r = c->f && c->file ? face_ready(c) : FILEERROR;
	if (FAILED(r)) { obj_drop(c); return r; }
	*out = c;
	return S_OK;
}
static HRESULT face_of_file(struct file *f, int index, int sim, struct face **out)
{
	UINT64 n;
	struct face *c = obj_new(sizeof *c, face_vt.slot, face_ids, face_gone);
	*out = NULL;
	if (!c) return E_OUTOFMEMORY;
	obj_ref(f);
	c->file = f; c->index = index; c->sim = sim;
	HRESULT r = file_read(f, &c->mem, &n);
	if (SUCCEEDED(r)) r = (c->f = ff->face_open(NULL, index, c->mem, n)) ? face_ready(c) : FILEERROR;
	if (FAILED(r)) { obj_drop(c); return r; }
	*out = c;
	return S_OK;
}

static void metrics_of(const rx_facemetrics *m, DWRITE_FONT_METRICS *o)
{
	/* OS/2 usWin*, or its typographic ones if the font asks for them (fsSelection, bit 7) */
	BOOL typo = m->fsselection >> 7 & 1;
	int a = typo ? m->typoascent : m->winascent, d = typo ? -m->typodescent : m->windescent, g = typo ? m->typolinegap : m->linegap - (a + d - (m->ascent + m->descent));
	if (a + d <= 0) { a = m->ascent; d = m->descent; g = m->linegap; }
	*o = (DWRITE_FONT_METRICS){ .designUnitsPerEm = (UINT16)m->upem, .ascent = (UINT16)a, .descent = (UINT16)(d < 0 ? 0 : d), .lineGap = (INT16)(g < 0 ? 0 : g),
		.capHeight = (UINT16)(m->capheight > 0 ? m->capheight : m->upem * 7 / 10), .xHeight = (UINT16)(m->xheight > 0 ? m->xheight : m->upem / 2),
		.underlinePosition = (INT16)m->underpos, .underlineThickness = (UINT16)m->underthick, .strikethroughPosition = (INT16)m->strikepos, .strikethroughThickness = (UINT16)m->strikethick };
}
static void metrics1_of(const rx_facemetrics *m, DWRITE_FONT_METRICS1 *o)
{
	memset(o, 0, sizeof *o);
	metrics_of(m, (DWRITE_FONT_METRICS *)o);
	o->glyphBoxLeft = (INT16)m->bbox[0]; o->glyphBoxBottom = (INT16)m->bbox[1]; o->glyphBoxRight = (INT16)m->bbox[2]; o->glyphBoxTop = (INT16)m->bbox[3];
	o->subscriptPositionX = (INT16)m->subox; o->subscriptPositionY = (INT16)m->suboy; o->subscriptSizeX = (INT16)m->subx; o->subscriptSizeY = (INT16)m->suby;
	o->superscriptPositionX = (INT16)m->supox; o->superscriptPositionY = (INT16)m->supoy; o->superscriptSizeX = (INT16)m->supx; o->superscriptSizeY = (INT16)m->supy;
	o->hasTypographicMetrics = m->fsselection >> 7 & 1;
}
static DWRITE_FONT_FACE_TYPE STDMETHODCALLTYPE face_type(struct face *c) { return c->m.cff ? DWRITE_FONT_FACE_TYPE_CFF : DWRITE_FONT_FACE_TYPE_TRUETYPE; }
static HRESULT STDMETHODCALLTYPE face_files(struct face *c, UINT32 *n, IDWriteFontFile **o)
{
	if (!o) { *n = 1; return S_OK; }
	if (*n < 1) return E_INVALIDARG;
	*n = 1;
	obj_ref(c->file);
	*o = (void *)c->file;
	return S_OK;
}
static UINT32 STDMETHODCALLTYPE face_index(struct face *c) { return (UINT32)c->index & 0xffff; }
static DWRITE_FONT_SIMULATIONS STDMETHODCALLTYPE face_sims(struct face *c) { return c->sim; }
static WINBOOL STDMETHODCALLTYPE face_symbol(struct face *c) { return c->m.symbol != 0; }
static void STDMETHODCALLTYPE face_metrics(struct face *c, DWRITE_FONT_METRICS *o) { metrics_of(&c->m, o); }
static void STDMETHODCALLTYPE face_metrics1(struct face *c, DWRITE_FONT_METRICS1 *o) { metrics1_of(&c->m, o); }
static UINT16 STDMETHODCALLTYPE face_count(struct face *c) { return (UINT16)c->m.glyphs; }
static int design_advance(struct face *c, UINT32 g) { int32_t a = 0; return ff->glyph_width(c->design, g, &a, NULL, NULL) ? a : 0; }

/* the points of a glyph in font units, y up; how many, their contours in *nc. Free both with put(*pt) */
struct shape { rx_pt26 *pt; BYTE *tag; int32_t *ends; int n, nc; };
static BOOL shape_get(void *size, UINT32 g, struct shape *s)
{
	int nc = 0, n = ff->outline(size, g, NULL, NULL, NULL, 0, 0, &nc);
	memset(s, 0, sizeof *s);
	if (n < 0) return FALSE;
	if (!n) return TRUE;
	BYTE *b = get((SIZE_T)n * (sizeof(rx_pt26) + 1) + (SIZE_T)nc * 4 + 8);
	if (!b) return FALSE;
	s->pt = (void *)b; s->ends = (void *)(b + (SIZE_T)n * sizeof(rx_pt26)); s->tag = (BYTE *)(s->ends + nc);
	s->n = ff->outline(size, g, s->pt, s->tag, s->ends, n, nc, &s->nc);
	return TRUE;
}
static HRESULT STDMETHODCALLTYPE face_glyphmetrics(struct face *c, const UINT16 *g, UINT32 n, DWRITE_GLYPH_METRICS *o, WINBOOL sideways)
{
	DWRITE_FONT_METRICS m;
	(void)sideways;
	metrics_of(&c->m, &m);
	for (UINT32 i = 0; i < n; i++) {
		struct shape s;
		int x0 = 0, x1 = 0, y0 = 0, y1 = 0, a = design_advance(c, g[i]);
		if (!shape_get(c->design, g[i], &s)) return E_INVALIDARG;
		for (int k = 0; k < s.n; k++) {
			int x = s.pt[k].x, y = s.pt[k].y;
			if (!k || x < x0) x0 = x;
			if (!k || x > x1) x1 = x;
			if (!k || y < y0) y0 = y;
			if (!k || y > y1) y1 = y;
		}
		put(s.pt);
		x0 >>= 6; y0 >>= 6; x1 = (x1 + 63) >> 6; y1 = (y1 + 63) >> 6;
		int height = m.ascent + m.descent;
		o[i] = (DWRITE_GLYPH_METRICS){ .leftSideBearing = x0, .advanceWidth = (UINT32)a, .rightSideBearing = a - x1, .topSideBearing = m.ascent - y1, .advanceHeight = (UINT32)height,
			.bottomSideBearing = height - m.ascent + y0, .verticalOriginY = m.ascent };
	}
	return S_OK;
}
static HRESULT STDMETHODCALLTYPE face_indices(struct face *c, const UINT32 *ch, UINT32 n, UINT16 *g) { for (UINT32 i = 0; i < n; i++) g[i] = (UINT16)ff->face_glyph(c->f, ch[i]); return S_OK; }
static WINBOOL STDMETHODCALLTYPE face_has(struct face *c, UINT32 ch) { return ff->face_glyph(c->f, ch) != 0; }
static HRESULT STDMETHODCALLTYPE face_table(struct face *c, UINT32 tag, const void **at, UINT32 *n, void **ctx, WINBOOL *yes)
{
	/* the tag comes with its first letter lowest */
	uint32_t t = __builtin_bswap32(tag);
	*at = NULL; *n = 0; *ctx = NULL; *yes = FALSE;
	int64_t l = ff->face_table(c->f, t, 0, NULL, 0);
	if (l <= 0) return S_OK;
	BYTE *b = HeapAlloc(GetProcessHeap(), 0, (SIZE_T)l);
	if (!b) return E_OUTOFMEMORY;
	if (ff->face_table(c->f, t, 0, b, (uint64_t)l) != l) { put(b); return S_OK; }
	*at = *ctx = b; *n = (UINT32)l; *yes = TRUE;
	return S_OK;
}
static void STDMETHODCALLTYPE face_table_free(struct face *c, void *ctx) { (void)c; put(ctx); }

static HRESULT STDMETHODCALLTYPE face_outline(struct face *c, FLOAT em, const UINT16 *g, const FLOAT *adv, const DWRITE_GLYPH_OFFSET *off, UINT32 n, WINBOOL sideways, WINBOOL rtl, IDWriteGeometrySink *sink)
{
	double k = em / c->m.upem / 64, pen = 0;
	if (sideways) return E_NOTIMPL;
	ID2D1SimplifiedGeometrySink_SetFillMode(sink, D2D1_FILL_MODE_WINDING);
	for (UINT32 i = 0; i < n; i++) {
		struct shape s;
		double a = adv ? adv[i] : design_advance(c, g[i]) * (double)em / c->m.upem;
		if (rtl) pen -= a;
		double ox = pen + (off ? rtl ? -off[i].advanceOffset : off[i].advanceOffset : 0), oy = off ? off[i].ascenderOffset : 0;
		if (!rtl) pen += a;
		if (!shape_get(c->design, g[i], &s)) return E_INVALIDARG;
#define AT(p) ((D2D1_POINT_2F){ (FLOAT)(ox + (p).x * k), (FLOAT)-(oy + (p).y * k) })
		for (int e = 0, first = 0; e < s.nc; first = s.ends[e++] + 1) {
			int count = s.ends[e] - first + 1, start = 0;
			const rx_pt26 *p = s.pt + first;
			const BYTE *t = s.tag + first;
			if (count < 2) continue;
			while (start < count && t[start]) start++;
			/* no point on the curve at all: it begins in the middle between two */
			rx_pt26 cur = start < count ? p[start] : (rx_pt26){ (p[0].x + p[count - 1].x) / 2, (p[0].y + p[count - 1].y) / 2 }, begin = cur;
			int from = start < count ? start + 1 : 0, left = start < count ? count - 1 : count;
			ID2D1SimplifiedGeometrySink_BeginFigure(sink, AT(cur), D2D1_FIGURE_BEGIN_FILLED);
			while (left > 0) {
				rx_pt26 q = p[from % count];
				int kind = t[from % count];
				if (!kind) { D2D1_POINT_2F l = AT(q); ID2D1SimplifiedGeometrySink_AddLines(sink, &l, 1); cur = q; from++; left--; continue; }
				rx_pt26 c1, c2, end;
				if (kind == 2) {
					c1 = q; c2 = p[(from + 1) % count]; end = left > 2 ? p[(from + 2) % count] : begin;
					from += 3; left -= 3;
				} else {
					rx_pt26 next = left > 1 ? p[(from + 1) % count] : begin;
					BOOL on = left <= 1 || !t[(from + 1) % count];
					end = on ? next : (rx_pt26){ (q.x + next.x) / 2, (q.y + next.y) / 2 };
					c1 = (rx_pt26){ cur.x + (q.x - cur.x) * 2 / 3, cur.y + (q.y - cur.y) * 2 / 3 };
					c2 = (rx_pt26){ end.x + (q.x - end.x) * 2 / 3, end.y + (q.y - end.y) * 2 / 3 };
					from += on ? 2 : 1; left -= on ? 2 : 1;
				}
				D2D1_BEZIER_SEGMENT b = { AT(c1), AT(c2), AT(end) };
				ID2D1SimplifiedGeometrySink_AddBeziers(sink, &b, 1);
				cur = end;
			}
			ID2D1SimplifiedGeometrySink_EndFigure(sink, D2D1_FIGURE_END_CLOSED);
		}
#undef AT
		put(s.pt);
	}
	return S_OK;
}
static HRESULT STDMETHODCALLTYPE face_mode(struct face *c, FLOAT em, FLOAT dip, DWRITE_MEASURING_MODE m, IDWriteRenderingParams *p, DWRITE_RENDERING_MODE *o) { (void)c; (void)em; (void)dip; (void)m; (void)p; *o = DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC; return S_OK; }
static HRESULT STDMETHODCALLTYPE face_mode1(struct face *c, FLOAT em, FLOAT x, FLOAT y, const DWRITE_MATRIX *t, WINBOOL s, DWRITE_OUTLINE_THRESHOLD h, DWRITE_MEASURING_MODE m, DWRITE_RENDERING_MODE *o) { (void)c; (void)em; (void)x; (void)y; (void)t; (void)s; (void)h; (void)m; *o = DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC; return S_OK; }
static HRESULT STDMETHODCALLTYPE face_mode2(struct face *c, FLOAT em, FLOAT x, FLOAT y, const DWRITE_MATRIX *t, WINBOOL s, DWRITE_OUTLINE_THRESHOLD h, DWRITE_MEASURING_MODE m, IDWriteRenderingParams *p, DWRITE_RENDERING_MODE *o, DWRITE_GRID_FIT_MODE *g) { (void)p; *g = DWRITE_GRID_FIT_MODE_DISABLED; return face_mode1(c, em, x, y, t, s, h, m, o); }
static HRESULT STDMETHODCALLTYPE face_mode3(struct face *c, FLOAT em, FLOAT x, FLOAT y, const DWRITE_MATRIX *t, WINBOOL s, DWRITE_OUTLINE_THRESHOLD h, DWRITE_MEASURING_MODE m, IDWriteRenderingParams *p, DWRITE_RENDERING_MODE1 *o, DWRITE_GRID_FIT_MODE *g) { (void)c; (void)em; (void)x; (void)y; (void)t; (void)s; (void)h; (void)m; (void)p; *g = DWRITE_GRID_FIT_MODE_DISABLED; *o = DWRITE_RENDERING_MODE1_NATURAL_SYMMETRIC; return S_OK; }
/* glyphs are not fitted to the grid here: the measures of GDI are the designed ones */
static HRESULT STDMETHODCALLTYPE face_gdimetrics(struct face *c, FLOAT em, FLOAT dip, const DWRITE_MATRIX *t, DWRITE_FONT_METRICS *o) { (void)em; (void)dip; (void)t; metrics_of(&c->m, o); return S_OK; }
static HRESULT STDMETHODCALLTYPE face_gdimetrics1(struct face *c, FLOAT em, FLOAT dip, const DWRITE_MATRIX *t, DWRITE_FONT_METRICS1 *o) { (void)em; (void)dip; (void)t; metrics1_of(&c->m, o); return S_OK; }
static HRESULT STDMETHODCALLTYPE face_gdiglyphs(struct face *c, FLOAT em, FLOAT dip, const DWRITE_MATRIX *t, WINBOOL nat, const UINT16 *g, UINT32 n, DWRITE_GLYPH_METRICS *o, WINBOOL s) { (void)em; (void)dip; (void)t; (void)nat; return face_glyphmetrics(c, g, n, o, s); }
static HRESULT STDMETHODCALLTYPE face_advances(struct face *c, UINT32 n, const UINT16 *g, INT32 *o, WINBOOL s) { (void)s; for (UINT32 i = 0; i < n; i++) o[i] = design_advance(c, g[i]); return S_OK; }
static HRESULT STDMETHODCALLTYPE face_gdiadvances(struct face *c, FLOAT em, FLOAT dip, const DWRITE_MATRIX *t, WINBOOL nat, WINBOOL s, UINT32 n, const UINT16 *g, INT32 *o) { (void)em; (void)dip; (void)t; (void)nat; return face_advances(c, n, g, o, s); }
static WINBOOL STDMETHODCALLTYPE face_never(void *c) { (void)c; return FALSE; }
static UINT32 STDMETHODCALLTYPE face_none(void *c) { (void)c; return 0; }
static WINBOOL STDMETHODCALLTYPE face_fixed(struct face *c) { return c->m.fixed != 0; }
static HRESULT STDMETHODCALLTYPE face_kernpairs(struct face *c, UINT32 n, const UINT16 *g, INT32 *o) { (void)c; (void)g; memset(o, 0, n * 4ull); return S_FALSE; }
static HRESULT ranges_of(void *f, UINT32 max, DWRITE_UNICODE_RANGE *o, UINT32 *n)
{
	*n = ff->face_chars(f, NULL, 0);
	if (!o || !max) return *n ? E_NOT_SUFFICIENT_BUFFER : S_OK;
	_Static_assert(sizeof(DWRITE_UNICODE_RANGE) == 8, "first and last");
	ff->face_chars(f, (uint32_t (*)[2])o, max);
	return *n > max ? E_NOT_SUFFICIENT_BUFFER : S_OK;
}
static HRESULT STDMETHODCALLTYPE face_ranges(struct face *c, UINT32 max, DWRITE_UNICODE_RANGE *o, UINT32 *n) { return ranges_of(c->f, max, o, n); }
static void STDMETHODCALLTYPE face_panose(struct face *c, DWRITE_PANOSE *p) { memcpy(p, c->m.panose, 10); }
static DWRITE_FONT_WEIGHT STDMETHODCALLTYPE face_weight(struct face *c) { return c->i ? c->i->weight : c->m.weight > 0 ? c->m.weight : 400; }
static DWRITE_FONT_STRETCH STDMETHODCALLTYPE any_stretch(void *c) { (void)c; return DWRITE_FONT_STRETCH_NORMAL; }
static DWRITE_FONT_STYLE STDMETHODCALLTYPE face_style(struct face *c) { return (c->i ? c->i->italic : c->m.italic) || c->sim & DWRITE_FONT_SIMULATIONS_OBLIQUE ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL; }

static HRESULT given(struct strings *t, IDWriteLocalizedStrings **o) { *o = (void *)t; return t ? S_OK : E_OUTOFMEMORY; }
static const char *family_name(const rx_fontinfo *i) { return i->group && *i->group ? i->group : i->family; }
/* an entry of the name table; an empty one is none */
static HRESULT named(void *f, int id, int instead, IDWriteLocalizedStrings **o, WINBOOL *yes)
{
	WCHAR s[256];
	int n = ff->face_names(f, id, s, COUNT(s) - 1);
	if (n <= 0 && instead >= 0) n = ff->face_names(f, instead, s, COUNT(s) - 1);
	*o = NULL;
	if (yes) *yes = n > 0;
	if (n <= 0 && yes) return S_OK;
	s[n < 0 ? 0 : min(n, (int)COUNT(s) - 1)] = 0;
	return given(strings_new(s, NULL), o);
}
static HRESULT information(void *f, DWRITE_INFORMATIONAL_STRING_ID id, IDWriteLocalizedStrings **o, WINBOOL *yes)
{
	static const int8_t entry[] = { -1, 0, 5, 7, 8, 9, 12, 10, 11, 13, 14, 1, 2, 16, 17, 19, 4, 6, 20 };
	*o = NULL; *yes = FALSE;
	if ((unsigned)id >= COUNT(entry) || entry[id] < 0) return S_OK;
	return named(f, entry[id], entry[id] == 16 ? 1 : entry[id] == 17 ? 2 : -1, o, yes);
}
static HRESULT STDMETHODCALLTYPE face_family(struct face *c, IDWriteLocalizedStrings **o) { return c->i ? given(strings_utf8(family_name(c->i), c->i->local), o) : named(c->f, 16, 1, o, NULL); }
static HRESULT STDMETHODCALLTYPE face_stylename(struct face *c, IDWriteLocalizedStrings **o) { return c->i ? given(strings_utf8(c->i->style, NULL), o) : named(c->f, 17, 2, o, NULL); }
static HRESULT STDMETHODCALLTYPE face_info(struct face *c, DWRITE_INFORMATIONAL_STRING_ID id, IDWriteLocalizedStrings **o, WINBOOL *yes) { return information(c->f, id, o, yes); }

/* ---- fonts, families, the collection: made once and kept ---------------------------------------------- */

struct font { struct obj o; const rx_fontinfo *i; struct family *in; LONG havem; rx_facemetrics m; };
struct family { struct obj o; struct font **f; int n; };
struct list { struct obj o; struct family *in; int n; struct font *f[]; };
static const IID *const font_ids[] = { &IID_IDWriteFont, &IID_IDWriteFont1, &IID_IDWriteFont2, &IID_IDWriteFont3, NULL };
static const IID *const family_ids[] = { &IID_IDWriteFontFamily, &IID_IDWriteFontList, &IID_IDWriteFontFamily1, &IID_IDWriteFontFamily2, NULL };
static const IID *const list_ids[] = { &IID_IDWriteFontList, &IID_IDWriteFontList1, &IID_IDWriteFontList2, NULL };
static const IID *const coll_ids[] = { &IID_IDWriteFontCollection, &IID_IDWriteFontCollection1, &IID_IDWriteFontCollection2, NULL };
static struct obj coll = { coll_vt.slot, -1, coll_ids, NULL };
static struct font *fonts;
static struct family *fams;
static int nfams;

static BOOL same_text(const char *a, const char *b) { return a && b && !_stricmp(a, b); }
static int font_order(const struct font *a, const struct font *b) { return a->i->weight != b->i->weight ? a->i->weight - b->i->weight : a->i->italic - b->i->italic; }
static void collect(void)
{
	fonts = get((SIZE_T)ninfo * sizeof *fonts);
	fams = get((SIZE_T)ninfo * sizeof *fams);
	struct font **room = get((SIZE_T)ninfo * sizeof *room);
	BYTE *taken = get((SIZE_T)ninfo + 1);
	if (!fonts || !fams || !room || !taken) { ninfo = 0; return; }
	for (int i = 0; i < ninfo; i++) {
		if (taken[i]) continue;
		struct family *m = &fams[nfams++];
		*m = (struct family){ { family_vt.slot, -1, family_ids, NULL }, room, 0 };
		for (int k = i; k < ninfo; k++) {
			if (taken[k] || !same_text(family_name(&info[k]), family_name(&info[i]))) continue;
			taken[k] = 1;
			struct font *f = &fonts[k];
			f->o = (struct obj){ font_vt.slot, -1, font_ids, NULL };
			f->i = &info[k];
			f->in = m;
			int at = m->n++;
			while (at && font_order(m->f[at - 1], f) > 0) { m->f[at] = m->f[at - 1]; at--; }
			m->f[at] = f;
		}
		room += m->n;
	}
	put(taken);
}

static const rx_facemetrics *font_m(struct font *f)
{
	if (!f->havem) { if (!ff->brief(f->i->file, f->i->index, &f->m) || f->m.upem <= 0) f->m = (rx_facemetrics){ .upem = 1000, .ascent = 800, .descent = 200, .winascent = 800, .windescent = 200 }; InterlockedExchange(&f->havem, 1); }
	return &f->m;
}
static HRESULT STDMETHODCALLTYPE font_family(struct font *f, IDWriteFontFamily **o) { *o = (void *)f->in; return S_OK; }
static DWRITE_FONT_WEIGHT STDMETHODCALLTYPE font_weight(struct font *f) { return f->i->weight; }
static DWRITE_FONT_STYLE STDMETHODCALLTYPE font_style(struct font *f) { return f->i->italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL; }
static WINBOOL STDMETHODCALLTYPE font_symbol(struct font *f) { return font_m(f)->symbol != 0; }
static HRESULT STDMETHODCALLTYPE font_names(struct font *f, IDWriteLocalizedStrings **o) { return given(strings_utf8(f->i->style, NULL), o); }
static HRESULT STDMETHODCALLTYPE font_make(struct font *f, IDWriteFontFace3 **o) { struct face *c; HRESULT r = face_installed(f->i, 0, &c); *o = (void *)c; return r; }
static HRESULT STDMETHODCALLTYPE font_info(struct font *f, DWRITE_INFORMATIONAL_STRING_ID id, IDWriteLocalizedStrings **o, WINBOOL *yes)
{
	*o = NULL; *yes = FALSE;
	void *v = ff->face_open(f->i->file, f->i->index, NULL, 0);
	if (!v) return FILEERROR;
	HRESULT r = information(v, id, o, yes);
	ff->face_close(v);
	return r;
}
static DWRITE_FONT_SIMULATIONS STDMETHODCALLTYPE font_sims(struct font *f) { (void)f; return DWRITE_FONT_SIMULATIONS_NONE; }
static void STDMETHODCALLTYPE font_metrics(struct font *f, DWRITE_FONT_METRICS *o) { metrics_of(font_m(f), o); }
static void STDMETHODCALLTYPE font_metrics1(struct font *f, DWRITE_FONT_METRICS1 *o) { metrics1_of(font_m(f), o); }
static WINBOOL STDMETHODCALLTYPE font_has3(struct font *f, UINT32 ch)
{
	void *v = ff->face_open(f->i->file, f->i->index, NULL, 0);
	BOOL y = v && ff->face_glyph(v, ch);
	if (v) ff->face_close(v);
	return y;
}
static HRESULT STDMETHODCALLTYPE font_has(struct font *f, UINT32 ch, WINBOOL *yes) { *yes = font_has3(f, ch); return S_OK; }
static void STDMETHODCALLTYPE font_panose(struct font *f, DWRITE_PANOSE *p) { memcpy(p, font_m(f)->panose, 10); }
static HRESULT STDMETHODCALLTYPE font_ranges(struct font *f, UINT32 max, DWRITE_UNICODE_RANGE *o, UINT32 *n)
{
	void *v = ff->face_open(f->i->file, f->i->index, NULL, 0);
	*n = 0;
	if (!v) return FILEERROR;
	HRESULT r = ranges_of(v, max, o, n);
	ff->face_close(v);
	return r;
}
static WINBOOL STDMETHODCALLTYPE font_fixed(struct font *f) { return f->i->fixed != 0; }
static WINBOOL STDMETHODCALLTYPE font_equal(struct font *f, IDWriteFont *g) { return (void *)f == (void *)g; }
static DWRITE_LOCALITY STDMETHODCALLTYPE here(void *f) { (void)f; return DWRITE_LOCALITY_LOCAL; }
static DWRITE_LOCALITY STDMETHODCALLTYPE here_nth(void *f, UINT32 i) { (void)f; (void)i; return DWRITE_LOCALITY_LOCAL; }

static HRESULT STDMETHODCALLTYPE get_coll(void *v, IDWriteFontCollection **o) { (void)v; *o = (void *)&coll; return S_OK; }
static UINT32 STDMETHODCALLTYPE family_count(struct family *m) { return (UINT32)m->n; }
static HRESULT STDMETHODCALLTYPE family_font(struct family *m, UINT32 i, IDWriteFont **o) { *o = NULL; if (i >= (UINT32)m->n) return E_INVALIDARG; *o = (void *)m->f[i]; return S_OK; }
static HRESULT STDMETHODCALLTYPE family_names(struct family *m, IDWriteLocalizedStrings **o) { return given(strings_utf8(family_name(m->f[0]->i), m->f[0]->i->local), o); }
static int distance(const struct font *f, int weight, int style) { int d = f->i->weight - weight; return (d < 0 ? -d : d) + (!f->i->italic != !style ? 10000 : 0); }
static struct font *nearest(struct family *m, int weight, int style)
{
	struct font *best = m->f[0];
	for (int i = 1; i < m->n; i++) if (distance(m->f[i], weight, style) < distance(best, weight, style)) best = m->f[i];
	return best;
}
static HRESULT STDMETHODCALLTYPE family_first(struct family *m, DWRITE_FONT_WEIGHT w, DWRITE_FONT_STRETCH s, DWRITE_FONT_STYLE y, IDWriteFont **o) { (void)s; *o = (void *)nearest(m, w, y); return S_OK; }
/* all of them, the nearest first */
static HRESULT STDMETHODCALLTYPE family_matching(struct family *m, DWRITE_FONT_WEIGHT w, DWRITE_FONT_STRETCH s, DWRITE_FONT_STYLE y, IDWriteFontList **o)
{
	(void)s;
	struct list *l = obj_new(sizeof *l + (SIZE_T)m->n * sizeof *l->f, list_vt.slot, list_ids, NULL);
	*o = (void *)l;
	if (!l) return E_OUTOFMEMORY;
	l->in = m;
	for (int i = 0; i < m->n; i++) {
		int at = l->n++;
		while (at && distance(l->f[at - 1], w, y) > distance(m->f[i], w, y)) { l->f[at] = l->f[at - 1]; at--; }
		l->f[at] = m->f[i];
	}
	return S_OK;
}
static HRESULT STDMETHODCALLTYPE family_axes(struct family *m, const DWRITE_FONT_AXIS_VALUE *v, UINT32 n, IDWriteFontList2 **o)
{
	int w = 400, italic = 0;
	for (UINT32 i = 0; i < n; i++) {
		if (v[i].axisTag == DWRITE_FONT_AXIS_TAG_WEIGHT) w = (int)v[i].value;
		else if (v[i].axisTag == DWRITE_FONT_AXIS_TAG_ITALIC && v[i].value > 0.5f) italic = 1;
		else if (v[i].axisTag == DWRITE_FONT_AXIS_TAG_SLANT && v[i].value < -1) italic = 1;
	}
	return family_matching(m, w, DWRITE_FONT_STRETCH_NORMAL, italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, (IDWriteFontList **)o);
}
static UINT32 STDMETHODCALLTYPE list_count(struct list *l) { return (UINT32)l->n; }
static HRESULT STDMETHODCALLTYPE list_font(struct list *l, UINT32 i, IDWriteFont **o) { *o = NULL; if (i >= (UINT32)l->n) return E_INVALIDARG; *o = (void *)l->f[i]; return S_OK; }

static UINT32 STDMETHODCALLTYPE coll_count(void *v) { (void)v; return (UINT32)nfams; }
static HRESULT STDMETHODCALLTYPE coll_family(void *v, UINT32 i, IDWriteFontFamily **o) { (void)v; *o = NULL; if (i >= (UINT32)nfams) return E_INVALIDARG; *o = (void *)&fams[i]; return S_OK; }
/* by either of its names, or that of one of its fonts for GDI ("Segoe UI Light") */
static struct family *by_name(const WCHAR *name, struct font **exact)
{
	char s[512] = "";
	*exact = NULL;
	if (!WideCharToMultiByte(CP_UTF8, 0, name, -1, s, sizeof s, NULL, NULL)) return NULL;
	for (int i = 0; i < nfams; i++) if (same_text(s, family_name(fams[i].f[0]->i)) || same_text(s, fams[i].f[0]->i->local)) return &fams[i];
	for (int i = 0; i < ninfo; i++) if (same_text(s, info[i].family) || same_text(s, info[i].fullname)) { *exact = &fonts[i]; return fonts[i].in; }
	return NULL;
}
static HRESULT STDMETHODCALLTYPE coll_find(void *v, const WCHAR *name, UINT32 *i, WINBOOL *yes)
{
	struct font *f;
	struct family *m = by_name(name, &f);
	(void)v;
	*yes = m != NULL;
	*i = m ? (UINT32)(m - fams) : ~0u;
	return S_OK;
}
static HRESULT STDMETHODCALLTYPE coll_fromface(void *v, IDWriteFontFace *face, IDWriteFont **o)
{
	struct face *c = (void *)face;
	(void)v;
	*o = NULL;
	if (!c || c->o.vt != (void *const *)face_vt.slot || !c->i) return NOFONT;
	*o = (void *)&fonts[c->i - info];
	return S_OK;
}
static HRESULT STDMETHODCALLTYPE coll_matching(void *v, const WCHAR *name, const DWRITE_FONT_AXIS_VALUE *a, UINT32 n, IDWriteFontList2 **o)
{
	struct font *f;
	struct family *m = by_name(name, &f);
	(void)v;
	*o = NULL;
	return m ? family_axes(m, a, n, o) : NOFONT;
}
static DWRITE_FONT_FAMILY_MODEL STDMETHODCALLTYPE coll_model(void *v) { (void)v; return DWRITE_FONT_FAMILY_MODEL_TYPOGRAPHIC; }

/* ---- how text is to look --------------------------------------------------------------------------------- */

struct params { struct obj o; FLOAT gamma, contrast, grey, clear; DWRITE_PIXEL_GEOMETRY geometry; DWRITE_RENDERING_MODE1 mode; DWRITE_GRID_FIT_MODE fit; };
static const IID *const params_ids[] = { &IID_IDWriteRenderingParams, &IID_IDWriteRenderingParams1, &IID_IDWriteRenderingParams2, &IID_IDWriteRenderingParams3, NULL };
static HRESULT params_new(FLOAT gamma, FLOAT contrast, FLOAT grey, FLOAT clear, int geometry, int mode, int fit, void **o)
{
	struct params *p = obj_new(sizeof *p, params_vt.slot, params_ids, NULL);
	*o = p;
	if (!p) return E_OUTOFMEMORY;
	p->gamma = gamma; p->contrast = contrast; p->grey = grey; p->clear = clear; p->geometry = geometry; p->mode = mode; p->fit = fit;
	return S_OK;
}
static FLOAT STDMETHODCALLTYPE params_gamma(struct params *p) { return p->gamma; }
static FLOAT STDMETHODCALLTYPE params_contrast(struct params *p) { return p->contrast; }
static FLOAT STDMETHODCALLTYPE params_grey(struct params *p) { return p->grey; }
static FLOAT STDMETHODCALLTYPE params_clear(struct params *p) { return p->clear; }
static DWRITE_PIXEL_GEOMETRY STDMETHODCALLTYPE params_geometry(struct params *p) { return p->geometry; }
static DWRITE_RENDERING_MODE STDMETHODCALLTYPE params_mode(struct params *p) { return p->mode == DWRITE_RENDERING_MODE1_NATURAL_SYMMETRIC_DOWNSAMPLED ? DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC : (DWRITE_RENDERING_MODE)p->mode; }
static DWRITE_RENDERING_MODE1 STDMETHODCALLTYPE params_mode1(struct params *p) { return p->mode; }
static DWRITE_GRID_FIT_MODE STDMETHODCALLTYPE params_fit(struct params *p) { return p->fit; }

/* ---- the picture of a run of glyphs -------------------------------------------------------------------------- */

struct run { struct obj o; int kind; RECT r; BYTE *px; };        /* kind: samples a pixel, 1 or 3; px: of r */
static const IID *const run_ids[] = { &IID_IDWriteGlyphRunAnalysis, NULL };
static void run_gone(void *v) { put(((struct run *)v)->px); }

static HRESULT run_new(const DWRITE_GLYPH_RUN *g, double dip, const DWRITE_MATRIX *t, int aliased, int grey, double bx, double by, IDWriteGlyphRunAnalysis **out)
{
	*out = NULL;
	struct face *c = g ? (void *)g->fontFace : NULL;
	if (!c || c->o.vt != (void *const *)face_vt.slot || g->fontEmSize < 0) return E_INVALIDARG;
	if (g->isSideways) return E_NOTIMPL;
	struct run *n = obj_new(sizeof *n, run_vt.slot, run_ids, run_gone);
	struct { rx_glyph g; int x, y; } *at = get((SIZE_T)(g->glyphCount + 1) * sizeof *at);
	if (!n || !at) { put(at); if (n) obj_drop(n); return E_OUTOFMEMORY; }
	n->kind = aliased || grey ? 1 : 3;
	DWRITE_MATRIX id = { 1, 0, 0, 1, 0, 0 };
	if (!t) t = &id;
	BOOL turned = t->m11 != t->m22 || t->m12 || t->m21 || t->m11 <= 0;
	double k = turned ? 1 : t->m11;                 /* a plain scale becomes the size, anything else a matrix */
	int32_t mat[4] = { rounded(t->m11 * 65536), rounded(-t->m21 * 65536), rounded(-t->m12 * 65536), rounded(t->m22 * 65536) };
	int px = rounded(g->fontEmSize * dip * k * 64);
	void *size = px > 0 ? ff->size_open(c->f, px, px, turned ? mat : NULL, (aliased ? RXF_MONO : grey ? 0 : RXF_LCD) | RXF_NOHINT |
		(c->sim & DWRITE_FONT_SIMULATIONS_BOLD ? RXF_BOLD : 0) | (c->sim & DWRITE_FONT_SIMULATIONS_OBLIQUE ? RXF_ITALIC : 0)) : NULL;
	double pen = 0;
	BOOL rtl = g->bidiLevel & 1, any = FALSE;
	for (UINT32 i = 0; size && i < g->glyphCount; i++) {
		double a = g->glyphAdvances ? g->glyphAdvances[i] : design_advance(c, g->glyphIndices[i]) * (double)g->fontEmSize / c->m.upem;
		if (rtl) pen -= a;
		double x = bx + pen, y = by;
		if (g->glyphOffsets) { x += rtl ? -g->glyphOffsets[i].advanceOffset : g->glyphOffsets[i].advanceOffset; y -= g->glyphOffsets[i].ascenderOffset; }
		if (!rtl) pen += a;
		double X = (x * t->m11 + y * t->m21 + t->dx) * dip, Y = (x * t->m12 + y * t->m22 + t->dy) * dip;
		if (!ff->glyph(size, g->glyphIndices[i], &at[i].g) || !at[i].g.bits) { at[i].g.w = 0; continue; }
		at[i].x = rounded(X) + at[i].g.left;
		at[i].y = rounded(Y) - at[i].g.top;
		RECT r = { at[i].x, at[i].y, at[i].x + at[i].g.w, at[i].y + at[i].g.h };
		if (!any) n->r = r;
		else { n->r.left = min(n->r.left, r.left); n->r.top = min(n->r.top, r.top); n->r.right = max(n->r.right, r.right); n->r.bottom = max(n->r.bottom, r.bottom); }
		any = TRUE;
	}
	SIZE_T w = (SIZE_T)(n->r.right - n->r.left), h = (SIZE_T)(n->r.bottom - n->r.top);
	HRESULT r = S_OK;
	if (any && w < 1 << 16 && h < 1 << 16 && (n->px = get(w * h * (SIZE_T)n->kind))) {
		for (UINT32 i = 0; i < g->glyphCount; i++) for (int y = 0; at[i].g.w && y < at[i].g.h; y++) {
			const BYTE *s = at[i].g.bits + (SIZE_T)y * (SIZE_T)at[i].g.pitch;
			BYTE *d = n->px + ((SIZE_T)(at[i].y - n->r.top + y) * w + (SIZE_T)(at[i].x - n->r.left)) * (SIZE_T)n->kind;
			for (int x = 0; x < at[i].g.w * n->kind; x++) {
				BYTE v = aliased ? s[x >> 3] >> (7 - (x & 7)) & 1 ? 255 : 0 : s[x];
				if (v > d[x]) d[x] = v;
			}
		}
	} else if (any) r = E_OUTOFMEMORY;
	if (size) ff->size_close(size);
	put(at);
	if (FAILED(r)) { obj_drop(n); return r; }
	*out = (void *)n;
	return S_OK;
}
static HRESULT STDMETHODCALLTYPE run_bounds(struct run *n, DWRITE_TEXTURE_TYPE t, RECT *r) { *r = (t == DWRITE_TEXTURE_CLEARTYPE_3x1 ? 3 : 1) == n->kind ? n->r : (RECT){ 0 }; return S_OK; }
static HRESULT STDMETHODCALLTYPE run_texture(struct run *n, DWRITE_TEXTURE_TYPE t, const RECT *r, BYTE *o, UINT32 size)
{
	int k = t == DWRITE_TEXTURE_CLEARTYPE_3x1 ? 3 : 1;
	if (!r || !o || r->right < r->left || r->bottom < r->top) return E_INVALIDARG;
	SIZE_T w = (SIZE_T)(r->right - r->left);
	if (w * (SIZE_T)(r->bottom - r->top) * (SIZE_T)k > size) return E_NOT_SUFFICIENT_BUFFER;
	if (k != n->kind) return (HRESULT)0x88985013;            /* DWRITE_E_UNSUPPORTEDOPERATION: made for the other kind */
	memset(o, 0, w * (SIZE_T)(r->bottom - r->top) * (SIZE_T)k);
	int x0 = max(r->left, n->r.left), x1 = min(r->right, n->r.right);
	for (int y = max(r->top, n->r.top); n->px && x1 > x0 && y < min(r->bottom, n->r.bottom); y++)
		memcpy(o + ((SIZE_T)(y - r->top) * w + (SIZE_T)(x0 - r->left)) * (SIZE_T)k,
			n->px + ((SIZE_T)(y - n->r.top) * (SIZE_T)(n->r.right - n->r.left) + (SIZE_T)(x0 - n->r.left)) * (SIZE_T)k, (SIZE_T)(x1 - x0) * (SIZE_T)k);
	return S_OK;
}
static HRESULT STDMETHODCALLTYPE run_blend(struct run *n, IDWriteRenderingParams *p, FLOAT *gamma, FLOAT *contrast, FLOAT *clear)
{
	(void)n;
	if (!p) return E_INVALIDARG;
	*gamma = IDWriteRenderingParams_GetGamma(p); *contrast = IDWriteRenderingParams_GetEnhancedContrast(p); *clear = IDWriteRenderingParams_GetClearTypeLevel(p);
	return S_OK;
}

/* ---- to and from GDI -------------------------------------------------------------------------------------------- */

static const IID *const gdi_ids[] = { &IID_IDWriteGdiInterop, NULL };
static struct obj gdi = { gdi_vt.slot, -1, gdi_ids, NULL };
static HRESULT STDMETHODCALLTYPE gdi_font(void *v, const LOGFONTW *l, IDWriteFont **o)
{
	struct font *f;
	(void)v;
	*o = NULL;
	if (!l) return E_INVALIDARG;
	struct family *m = by_name(l->lfFaceName, &f);
	if (!m) return NOFONT;
	/* the name of one weight ("... Light"), asked for as an ordinary one */
	if (!f || l->lfWeight > 500 || l->lfItalic) f = nearest(m, l->lfWeight ? l->lfWeight : 400, l->lfItalic);
	*o = (void *)f;
	return S_OK;
}
static void logfont(const rx_fontinfo *i, LOGFONTW *l)
{
	memset(l, 0, sizeof *l);
	l->lfWeight = i->weight; l->lfItalic = i->italic != 0; l->lfCharSet = DEFAULT_CHARSET;
	MultiByteToWideChar(CP_UTF8, 0, i->family, -1, l->lfFaceName, LF_FACESIZE - 1);
}
static HRESULT STDMETHODCALLTYPE gdi_tolog(void *v, struct font *f, LOGFONTW *l, WINBOOL *sys) { (void)v; if (!f || !l) return E_INVALIDARG; logfont(f->i, l); if (sys) *sys = TRUE; return S_OK; }
static HRESULT STDMETHODCALLTYPE gdi_facetolog(void *v, struct face *c, LOGFONTW *l) { (void)v; if (!c || !l || !c->i) return E_INVALIDARG; logfont(c->i, l); return S_OK; }
static HRESULT STDMETHODCALLTYPE gdi_fromdc(void *v, HDC dc, IDWriteFontFace **o)
{
	/* a program with a device context has gdi32, and what it takes for a font that is not there is known there */
	HMODULE m = GetModuleHandleW(L"gdi32.dll");
	HGDIOBJ (WINAPI *current)(HDC, UINT) = m ? (void *)GetProcAddress(m, "GetCurrentObject") : NULL;
	int (WINAPI *object)(HANDLE, int, LPVOID) = m ? (void *)GetProcAddress(m, "GetObjectW") : NULL, (WINAPI *name)(HDC, int, LPWSTR) = m ? (void *)GetProcAddress(m, "GetTextFaceW") : NULL;
	LOGFONTW l;
	IDWriteFont *f;
	*o = NULL;
	if (!current || !object || !name || !object(current(dc, OBJ_FONT), sizeof l, &l)) return E_FAIL;
	name(dc, LF_FACESIZE, l.lfFaceName);
	HRESULT r = gdi_font(v, &l, &f);
	return FAILED(r) ? r : font_make((void *)f, (IDWriteFontFace3 **)o);
}

/* ---- the factory --------------------------------------------------------------------------------------------------- */

static const IID *const factory_ids[] = { &IID_IDWriteFactory, &IID_IDWriteFactory1, &IID_IDWriteFactory2, &IID_IDWriteFactory3, &IID_IDWriteFactory4, &IID_IDWriteFactory5, &IID_IDWriteFactory6, NULL };
static struct obj factory = { factory_vt.slot, -1, factory_ids, NULL };
static IDWriteFontFileLoader *loaders[32];

static HRESULT STDMETHODCALLTYPE fa_system(void *v, IDWriteFontCollection **o, WINBOOL look) { (void)v; (void)look; *o = (void *)&coll; return S_OK; }
static HRESULT STDMETHODCALLTYPE fa_system1(void *v, WINBOOL cloud, IDWriteFontCollection1 **o, WINBOOL look) { (void)v; (void)cloud; (void)look; *o = (void *)&coll; return S_OK; }
static HRESULT STDMETHODCALLTYPE fa_system2(void *v, WINBOOL cloud, DWRITE_FONT_FAMILY_MODEL m, IDWriteFontCollection2 **o) { (void)v; (void)cloud; (void)m; *o = (void *)&coll; return S_OK; }
static HRESULT STDMETHODCALLTYPE fa_loader(void *v, IDWriteFontFileLoader *l)
{
	(void)v;
	if (!l) return E_INVALIDARG;
	for (int i = 0; i < (int)COUNT(loaders); i++) if (loaders[i] == l) return (HRESULT)0x88985006;       /* it is known already */
	for (int i = 0; i < (int)COUNT(loaders); i++) if (!InterlockedCompareExchangePointer((void **)&loaders[i], l, NULL)) { IDWriteFontFileLoader_AddRef(l); return S_OK; }
	return E_OUTOFMEMORY;
}
static HRESULT STDMETHODCALLTYPE fa_unloader(void *v, IDWriteFontFileLoader *l)
{
	(void)v;
	for (int i = 0; l && i < (int)COUNT(loaders); i++) if (InterlockedCompareExchangePointer((void **)&loaders[i], NULL, l) == l) { IDWriteFontFileLoader_Release(l); return S_OK; }
	return E_INVALIDARG;
}
static HRESULT STDMETHODCALLTYPE fa_file(void *v, const WCHAR *path, const FILETIME *t, IDWriteFontFile **o)
{
	(void)v; (void)t;
	if (!path) return E_INVALIDARG;
	*o = (void *)file_new((void *)&local, path, ((UINT32)wcslen(path) + 1) * 2);
	return *o ? S_OK : E_OUTOFMEMORY;
}
static HRESULT STDMETHODCALLTYPE fa_custom(void *v, const void *key, UINT32 n, IDWriteFontFileLoader *l, IDWriteFontFile **o)
{
	(void)v;
	*o = NULL;
	if (!key || !l) return E_INVALIDARG;
	*o = (void *)file_new(l, key, n);
	return *o ? S_OK : E_OUTOFMEMORY;
}
static HRESULT STDMETHODCALLTYPE fa_face(void *v, DWRITE_FONT_FACE_TYPE t, UINT32 n, IDWriteFontFile *const *f, UINT32 index, DWRITE_FONT_SIMULATIONS sim, IDWriteFontFace **o)
{
	(void)v; (void)t;
	*o = NULL;
	if (n != 1 || !f || !f[0] || ((struct obj *)f[0])->vt != (void *const *)file_vt.slot) return E_INVALIDARG;
	return face_of_file((void *)f[0], (int)index, sim, (struct face **)o);
}
static HRESULT STDMETHODCALLTYPE fa_params(void *v, IDWriteRenderingParams **o)
{
	(void)v;
	int s = ff->smooth();
	return params_new(1.8f, 0.5f, 1.0f, s >= 2 ? 1.0f : 0.0f, s == 2 ? DWRITE_PIXEL_GEOMETRY_RGB : s == 3 ? DWRITE_PIXEL_GEOMETRY_BGR : DWRITE_PIXEL_GEOMETRY_FLAT, DWRITE_RENDERING_MODE1_DEFAULT, DWRITE_GRID_FIT_MODE_DEFAULT, (void **)o);
}
static HRESULT STDMETHODCALLTYPE fa_monitor(void *v, HMONITOR m, IDWriteRenderingParams **o) { (void)m; return fa_params(v, o); }
static HRESULT STDMETHODCALLTYPE fa_own(void *v, FLOAT g, FLOAT c, FLOAT l, DWRITE_PIXEL_GEOMETRY p, DWRITE_RENDERING_MODE m, IDWriteRenderingParams **o) { (void)v; return params_new(g, c, c, l, p, m, 0, (void **)o); }
static HRESULT STDMETHODCALLTYPE fa_own1(void *v, FLOAT g, FLOAT c, FLOAT y, FLOAT l, DWRITE_PIXEL_GEOMETRY p, DWRITE_RENDERING_MODE m, IDWriteRenderingParams1 **o) { (void)v; return params_new(g, c, y, l, p, m, 0, (void **)o); }
static HRESULT STDMETHODCALLTYPE fa_own2(void *v, FLOAT g, FLOAT c, FLOAT y, FLOAT l, DWRITE_PIXEL_GEOMETRY p, DWRITE_RENDERING_MODE m, DWRITE_GRID_FIT_MODE f, IDWriteRenderingParams2 **o) { (void)v; return params_new(g, c, y, l, p, m, f, (void **)o); }
static HRESULT STDMETHODCALLTYPE fa_own3(void *v, FLOAT g, FLOAT c, FLOAT y, FLOAT l, DWRITE_PIXEL_GEOMETRY p, DWRITE_RENDERING_MODE1 m, DWRITE_GRID_FIT_MODE f, IDWriteRenderingParams3 **o) { (void)v; return params_new(g, c, y, l, p, m, f, (void **)o); }
static HRESULT STDMETHODCALLTYPE fa_gdi(void *v, IDWriteGdiInterop **o) { (void)v; *o = (void *)&gdi; return S_OK; }
static HRESULT STDMETHODCALLTYPE fa_run(void *v, const DWRITE_GLYPH_RUN *g, FLOAT dip, const DWRITE_MATRIX *t, DWRITE_RENDERING_MODE m, DWRITE_MEASURING_MODE e, FLOAT x, FLOAT y, IDWriteGlyphRunAnalysis **o)
{ (void)v; (void)e; return run_new(g, dip, t, m == DWRITE_RENDERING_MODE_ALIASED, 0, x, y, o); }
static HRESULT STDMETHODCALLTYPE fa_run2(void *v, const DWRITE_GLYPH_RUN *g, const DWRITE_MATRIX *t, DWRITE_RENDERING_MODE m, DWRITE_MEASURING_MODE e, DWRITE_GRID_FIT_MODE f, DWRITE_TEXT_ANTIALIAS_MODE a, FLOAT x, FLOAT y, IDWriteGlyphRunAnalysis **o)
{ (void)v; (void)e; (void)f; return run_new(g, 1, t, m == DWRITE_RENDERING_MODE_ALIASED, a == DWRITE_TEXT_ANTIALIAS_MODE_GRAYSCALE, x, y, o); }
static HRESULT STDMETHODCALLTYPE fa_colour(void) { return (HRESULT)0x8898500c; }          /* DWRITE_E_NOCOLOR: a run to be drawn in one */

static void tables(void)
{
	FILL(strings_vt); FILL(loader_vt); FILL(stream_vt); FILL(file_vt); FILL(face_vt); FILL(font_vt); FILL(list_vt); FILL(family_vt); FILL(coll_vt); FILL(params_vt); FILL(run_vt); FILL(gdi_vt); FILL(factory_vt);
	SET(strings_vt, GetCount, strings_count); SET(strings_vt, FindLocaleName, strings_find); SET(strings_vt, GetLocaleNameLength, strings_langlen); SET(strings_vt, GetLocaleName, strings_lang);
	SET(strings_vt, GetStringLength, strings_len); SET(strings_vt, GetString, strings_get);
	SET(loader_vt, CreateStreamFromKey, local_open); SET(loader_vt, GetFilePathLengthFromKey, local_len); SET(loader_vt, GetFilePathFromKey, local_path); SET(loader_vt, GetLastWriteTimeFromKey, local_time);
	SET(stream_vt, ReadFileFragment, stream_read); SET(stream_vt, ReleaseFileFragment, stream_release); SET(stream_vt, GetFileSize, stream_size); SET(stream_vt, GetLastWriteTime, stream_time);
	SET(file_vt, GetReferenceKey, file_key); SET(file_vt, GetLoader, file_loader); SET(file_vt, Analyze, file_analyze);

	SET(face_vt, GetType, face_type); SET(face_vt, GetFiles, face_files); SET(face_vt, GetIndex, face_index); SET(face_vt, GetSimulations, face_sims); SET(face_vt, IsSymbolFont, face_symbol);
	SET(face_vt, GetMetrics, face_metrics); SET(face_vt, GetGlyphCount, face_count); SET(face_vt, GetDesignGlyphMetrics, face_glyphmetrics); SET(face_vt, GetGlyphIndices, face_indices);
	SET(face_vt, TryGetFontTable, face_table); SET(face_vt, ReleaseFontTable, face_table_free); SET(face_vt, GetGlyphRunOutline, face_outline); SET(face_vt, GetRecommendedRenderingMode, face_mode);
	SET(face_vt, GetGdiCompatibleMetrics, face_gdimetrics); SET(face_vt, GetGdiCompatibleGlyphMetrics, face_gdiglyphs); SET(face_vt, IDWriteFontFace1_GetMetrics, face_metrics1);
	SET(face_vt, IDWriteFontFace1_GetGdiCompatibleMetrics, face_gdimetrics1); SET(face_vt, GetUnicodeRanges, face_ranges); SET(face_vt, IsMonospacedFont, face_fixed);
	SET(face_vt, GetDesignGlyphAdvances, face_advances); SET(face_vt, GetGdiCompatibleGlyphAdvances, face_gdiadvances); SET(face_vt, GetKerningPairAdjustments, face_kernpairs);
	SET(face_vt, HasKerningPairs, face_never); SET(face_vt, IDWriteFontFace1_GetRecommendedRenderingMode, face_mode1); SET(face_vt, HasVerticalGlyphVariants, face_never);
	SET(face_vt, IsColorFont, face_never); SET(face_vt, GetColorPaletteCount, face_none); SET(face_vt, GetPaletteEntryCount, face_none); SET(face_vt, IDWriteFontFace2_GetRecommendedRenderingMode, face_mode2);
	SET(face_vt, GetPanose, face_panose); SET(face_vt, GetWeight, face_weight); SET(face_vt, GetStretch, any_stretch); SET(face_vt, GetStyle, face_style); SET(face_vt, GetFamilyNames, face_family);
	SET(face_vt, GetFaceNames, face_stylename); SET(face_vt, GetInformationalStrings, face_info); SET(face_vt, HasCharacter, face_has); SET(face_vt, IDWriteFontFace3_GetRecommendedRenderingMode, face_mode3);

	SET(font_vt, GetFontFamily, font_family); SET(font_vt, GetWeight, font_weight); SET(font_vt, GetStretch, any_stretch); SET(font_vt, GetStyle, font_style); SET(font_vt, IsSymbolFont, font_symbol);
	SET(font_vt, GetFaceNames, font_names); SET(font_vt, GetInformationalStrings, font_info); SET(font_vt, GetSimulations, font_sims); SET(font_vt, GetMetrics, font_metrics); SET(font_vt, HasCharacter, font_has);
	SET(font_vt, CreateFontFace, font_make); SET(font_vt, IDWriteFont1_GetMetrics, font_metrics1); SET(font_vt, GetPanose, font_panose); SET(font_vt, GetUnicodeRanges, font_ranges);
	SET(font_vt, IsMonospacedFont, font_fixed); SET(font_vt, IsColorFont, face_never); SET(font_vt, IDWriteFont3_CreateFontFace, font_make); SET(font_vt, Equals, font_equal);
	SET(font_vt, IDWriteFont3_HasCharacter, font_has3); SET(font_vt, GetLocality, here);

	SET(list_vt, GetFontCollection, get_coll); SET(list_vt, GetFontCount, list_count); SET(list_vt, GetFont, list_font); SET(list_vt, GetFontLocality, here_nth); SET(list_vt, IDWriteFontList1_GetFont, list_font);
	SET(family_vt, GetFontCollection, get_coll); SET(family_vt, GetFontCount, family_count); SET(family_vt, GetFont, family_font); SET(family_vt, GetFamilyNames, family_names);
	SET(family_vt, GetFirstMatchingFont, family_first); SET(family_vt, GetMatchingFonts, family_matching); SET(family_vt, GetFontLocality, here_nth); SET(family_vt, IDWriteFontFamily1_GetFont, family_font);
	SET(family_vt, IDWriteFontFamily2_GetMatchingFonts, family_axes);
	SET(coll_vt, GetFontFamilyCount, coll_count); SET(coll_vt, GetFontFamily, coll_family); SET(coll_vt, FindFamilyName, coll_find); SET(coll_vt, GetFontFromFontFace, coll_fromface);
	SET(coll_vt, IDWriteFontCollection1_GetFontFamily, coll_family); SET(coll_vt, IDWriteFontCollection2_GetFontFamily, coll_family); SET(coll_vt, GetMatchingFonts, coll_matching); SET(coll_vt, GetFontFamilyModel, coll_model);

	SET(params_vt, GetGamma, params_gamma); SET(params_vt, GetEnhancedContrast, params_contrast); SET(params_vt, GetClearTypeLevel, params_clear); SET(params_vt, GetPixelGeometry, params_geometry);
	SET(params_vt, GetRenderingMode, params_mode); SET(params_vt, GetGrayscaleEnhancedContrast, params_grey); SET(params_vt, GetGridFitMode, params_fit); SET(params_vt, GetRenderingMode1, params_mode1);
	SET(run_vt, GetAlphaTextureBounds, run_bounds); SET(run_vt, CreateAlphaTexture, run_texture); SET(run_vt, GetAlphaBlendParams, run_blend);
	SET(gdi_vt, CreateFontFromLOGFONT, gdi_font); SET(gdi_vt, ConvertFontToLOGFONT, gdi_tolog); SET(gdi_vt, ConvertFontFaceToLOGFONT, gdi_facetolog); SET(gdi_vt, CreateFontFaceFromHdc, gdi_fromdc);

	SET(factory_vt, GetSystemFontCollection, fa_system); SET(factory_vt, RegisterFontFileLoader, fa_loader); SET(factory_vt, UnregisterFontFileLoader, fa_unloader); SET(factory_vt, CreateFontFileReference, fa_file);
	SET(factory_vt, CreateCustomFontFileReference, fa_custom); SET(factory_vt, CreateFontFace, fa_face); SET(factory_vt, CreateRenderingParams, fa_params); SET(factory_vt, CreateMonitorRenderingParams, fa_monitor);
	SET(factory_vt, CreateCustomRenderingParams, fa_own); SET(factory_vt, GetGdiInterop, fa_gdi); SET(factory_vt, CreateGlyphRunAnalysis, fa_run);
	SET(factory_vt, IDWriteFactory1_CreateCustomRenderingParams, fa_own1); SET(factory_vt, IDWriteFactory2_CreateCustomRenderingParams, fa_own2); SET(factory_vt, IDWriteFactory2_CreateGlyphRunAnalysis, fa_run2);
	SET(factory_vt, TranslateColorGlyphRun, fa_colour); SET(factory_vt, IDWriteFactory3_CreateGlyphRunAnalysis, fa_run2); SET(factory_vt, IDWriteFactory3_CreateCustomRenderingParams, fa_own3);
	SET(factory_vt, IDWriteFactory3_GetSystemFontCollection, fa_system1); SET(factory_vt, IDWriteFactory4_TranslateColorGlyphRun, fa_colour); SET(factory_vt, IDWriteFactory6_GetSystemFontCollection, fa_system2);
}

static BOOL CALLBACK begin(PINIT_ONCE o, void *a, void **b)
{
	(void)o; (void)a; (void)b;
	void *lib = RtxUnixOpen("win_font.so");
	rx_fonts_driver_fn driver = lib ? (rx_fonts_driver_fn)RtxUnixSym(lib, RX_FONTS_SYMBOL) : NULL;
	ff = driver ? driver() : NULL;
	if (!ff) { RtxLog("dwrite: win_font.so cannot be used"); return TRUE; }
	info = ff->list(&ninfo);
	tables();
	collect();
	return TRUE;
}

EXPORT HRESULT WINAPI DWriteCreateFactory(DWRITE_FACTORY_TYPE type, REFIID iid, IUnknown **out)
{
	static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
	(void)type;
	if (!out) return E_INVALIDARG;
	*out = NULL;
	InitOnceExecuteOnce(&once, begin, NULL, NULL);
	return ff && nfams ? obj_ask(&factory, iid, (void **)out) : E_FAIL;
}
#else
/* 32-bit programs are told that it is not there, and those that can take the fonts of GDI */
EXPORT HRESULT WINAPI DWriteCreateFactory(int type, REFIID iid, void **out) { (void)type; (void)iid; if (!out) return E_INVALIDARG; *out = NULL; return E_NOTIMPL; }
#endif
DLL_MAIN
