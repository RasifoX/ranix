/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * font.c: which font a program gets, fonts at one size, their measures, and
 * the lists of fonts.
 *
 * Programs name fonts of Windows that are not here. The table `known` says
 * which fonts have the same or nearly the same widths, so that text keeps its
 * place in dialogs made for the original; after that the desktop's own rules
 * (fontconfig) decide.
 */
#include "gdi.h"
#include <winreg.h>

static CRITICAL_SECTION lock;
static const rx_fonts *ff;

struct face {
	WCHAR family[LF_FACESIZE], style[LF_FACESIZE], full[LF_FULLFACESIZE];
	int weight, italic, fixed;
	uint32_t charsets[2];
	const char *file;               /* NULL: in memory */
	int index;
	const void *mem;
	uint64_t len;
	void *f;                        /* of rx_fonts, opened when first used */
	BOOL havem, bad;
	rx_facemetrics m;
	int avg;                        /* average width of small letters, font units */
	struct fontres *own;            /* brought by the program */
};

struct family {
	struct family *next;            /* of the same hash */
	WCHAR name[LF_FULLFACESIZE];
	struct face **face;
	int n;
	BOOL hidden;                    /* found by name, not in lists */
	BOOL alias;                     /* its faces are those of another one */
	int bold;                       /* the name itself asks for bold */
};
static struct family *families[256], **order;
static int nfamily;

/* fonts a program added */
struct fontres { struct fontres *next; WCHAR *file; DWORD flags; int refs; HANDLE mem; void *data; struct face **face; int n; };
static struct fontres *added;

/* Fonts of Windows and what stands in for them, best first. A leading '-': a name Windows resolves but does not list, '*': bold. */
static const WCHAR *const known[][8] = {
	{ L"Arial", L"Liberation Sans", L"Arimo", L"Nimbus Sans", L"DejaVu Sans" },
	{ L"Arial Narrow", L"Liberation Sans Narrow", L"Nimbus Sans Narrow" },
	{ L"Arial Black", L"Liberation Sans", L"Arimo" },
	{ L"Times New Roman", L"Liberation Serif", L"Tinos", L"Nimbus Roman", L"DejaVu Serif" },
	{ L"Courier New", L"Liberation Mono", L"Cousine", L"Nimbus Mono PS", L"DejaVu Sans Mono" },
	{ L"Microsoft Sans Serif", L"Liberation Sans", L"Arimo", L"Nimbus Sans", L"DejaVu Sans" },
	{ L"Tahoma", L"DejaVu Sans Condensed", L"Liberation Sans", L"Arimo", L"DejaVu Sans" },
	{ L"Segoe UI", L"Selawik", L"Liberation Sans", L"Open Sans", L"Noto Sans", L"DejaVu Sans" },
	{ L"Segoe UI Symbol", L"Noto Sans Symbols2", L"Noto Sans Symbols", L"Symbola", L"DejaVu Sans" },
	{ L"Verdana", L"DejaVu Sans", L"Bitstream Vera Sans", L"Liberation Sans" },
	{ L"Calibri", L"Carlito", L"Liberation Sans", L"DejaVu Sans" },
	{ L"Cambria", L"Caladea", L"Liberation Serif", L"DejaVu Serif" },
	{ L"Candara", L"Carlito", L"Liberation Sans" },
	{ L"Constantia", L"Caladea", L"Liberation Serif" },
	{ L"Consolas", L"DejaVu Sans Mono", L"Liberation Mono", L"Noto Sans Mono" },
	{ L"Lucida Console", L"DejaVu Sans Mono", L"Liberation Mono", L"Noto Sans Mono" },
	{ L"Lucida Sans Unicode", L"DejaVu Sans", L"Liberation Sans" },
	{ L"Georgia", L"Gelasio", L"DejaVu Serif", L"Liberation Serif" },
	{ L"Trebuchet MS", L"Fira Sans", L"Liberation Sans", L"DejaVu Sans" },
	{ L"Comic Sans MS", L"Comic Neue", L"Comic Relief", L"DejaVu Sans" },
	{ L"Impact", L"Anton", L"Oswald", L"*Liberation Sans Narrow", L"*DejaVu Sans" },
	{ L"Palatino Linotype", L"P052", L"TeX Gyre Pagella", L"Liberation Serif" },
	{ L"Book Antiqua", L"P052", L"TeX Gyre Pagella", L"Liberation Serif" },
	{ L"Century Gothic", L"URW Gothic", L"TeX Gyre Adventor", L"Liberation Sans" },
	{ L"Symbol", L"Standard Symbols PS", L"DejaVu Sans" },
	{ L"MS Gothic", L"Noto Sans Mono CJK JP", L"IPAGothic", L"VL Gothic", L"Droid Sans Fallback" },
	{ L"MS PGothic", L"Noto Sans CJK JP", L"IPAPGothic", L"VL PGothic", L"Droid Sans Fallback" },
	{ L"MS UI Gothic", L"Noto Sans CJK JP", L"IPAPGothic", L"VL PGothic", L"Droid Sans Fallback" },
	{ L"MS Mincho", L"Noto Serif CJK JP", L"IPAMincho" },
	{ L"MS PMincho", L"Noto Serif CJK JP", L"IPAPMincho" },
	{ L"Meiryo", L"Noto Sans CJK JP", L"IPAPGothic", L"Droid Sans Fallback" },
	{ L"Yu Gothic", L"Noto Sans CJK JP", L"IPAPGothic", L"Droid Sans Fallback" },
	{ L"SimSun", L"Noto Serif CJK SC", L"WenQuanYi Zen Hei", L"Noto Sans CJK SC", L"Droid Sans Fallback" },
	{ L"NSimSun", L"Noto Serif CJK SC", L"WenQuanYi Zen Hei", L"Noto Sans CJK SC", L"Droid Sans Fallback" },
	{ L"SimHei", L"Noto Sans CJK SC", L"WenQuanYi Zen Hei", L"Droid Sans Fallback" },
	{ L"Microsoft YaHei", L"Noto Sans CJK SC", L"WenQuanYi Micro Hei", L"Droid Sans Fallback" },
	{ L"Microsoft YaHei UI", L"Noto Sans CJK SC", L"WenQuanYi Micro Hei", L"Droid Sans Fallback" },
	{ L"MingLiU", L"Noto Sans CJK TC", L"AR PL UMing TW", L"Droid Sans Fallback" },
	{ L"PMingLiU", L"Noto Sans CJK TC", L"AR PL UMing TW", L"Droid Sans Fallback" },
	{ L"Microsoft JhengHei", L"Noto Sans CJK TC", L"Droid Sans Fallback" },
	{ L"Malgun Gothic", L"Noto Sans CJK KR", L"NanumGothic", L"Droid Sans Fallback" },
	{ L"Gulim", L"Noto Sans CJK KR", L"NanumGothic", L"Droid Sans Fallback" },
	{ L"Batang", L"Noto Serif CJK KR", L"NanumMyeongjo" },
	/* the fonts of 1990, made of points or lines */
	{ L"MS Sans Serif", L"Liberation Sans", L"Arimo", L"Nimbus Sans", L"DejaVu Sans" },
	{ L"MS Serif", L"Liberation Serif", L"Tinos", L"Nimbus Roman", L"DejaVu Serif" },
	{ L"Courier", L"Liberation Mono", L"Cousine", L"DejaVu Sans Mono" },
	{ L"System", L"*Liberation Sans", L"*Arimo", L"*DejaVu Sans" },
	{ L"Fixedsys", L"*Liberation Mono", L"*DejaVu Sans Mono" },
	{ L"Terminal", L"Liberation Mono", L"DejaVu Sans Mono" },
	{ L"Small Fonts", L"Liberation Sans", L"DejaVu Sans" },
	/* FontSubstitutes of the registry */
	{ L"-MS Shell Dlg", L"Microsoft Sans Serif" },
	{ L"-MS Shell Dlg 2", L"Tahoma" },
	{ L"-Helv", L"MS Sans Serif" },
	{ L"-Tms Rmn", L"MS Serif" },
	{ L"-Times", L"Times New Roman" },
	{ L"-Helvetica", L"Arial" },
};

void font_lock(void) { EnterCriticalSection(&lock); }
void font_unlock(void) { LeaveCriticalSection(&lock); }

/* ---- the table of names ------------------------------------------------------------------- */

static unsigned hash_of(const WCHAR *s)
{
	unsigned h = 0;
	for (; *s; s++) h = h * 33 + (*s < 128 ? (*s >= 'A' && *s <= 'Z' ? *s | 32 : *s) : 0);
	return (h ^ h >> 8) & 255;
}
static struct family *family_find(const WCHAR *name)
{
	for (struct family *f = families[hash_of(name)]; f; f = f->next) if (!_wcsicmp(f->name, name)) return f;
	return NULL;
}
static struct family *family_make(const WCHAR *name, BOOL hidden)
{
	struct family *f = mem_get(sizeof *f);
	if (!f) return NULL;
	wcs_copy(f->name, name, LF_FULLFACESIZE);
	f->hidden = hidden;
	unsigned h = hash_of(name);
	f->next = families[h];
	families[h] = f;
	if (!(nfamily & 63)) order = mem_grow(order, (nfamily + 64) * sizeof *order);
	if (order) order[nfamily++] = f;
	return f;
}
static void family_put(struct family *f, struct face *c, BOOL front)
{
	if (!f) return;
	struct face **n = mem_grow(f->face, (f->n + 1) * sizeof *n);
	if (!n) return;
	f->face = n;
	if (front) { memmove(n + 1, n, f->n * sizeof *n); n[0] = c; } else n[f->n] = c;
	f->n++;
}
static struct family *family_alias(const WCHAR *name, const struct family *of, BOOL hidden, BOOL bold)
{
	struct family *f = family_make(name, hidden);
	if (!f) return NULL;
	f->alias = TRUE;
	f->bold = bold;
	for (int i = 0; i < of->n; i++) family_put(f, of->face[i], FALSE);
	return f;
}

static void face_put(struct face *c, BOOL front)
{
	struct family *f = family_find(c->family);
	if (f && f->alias) { f->alias = FALSE; f->hidden = FALSE; f->n = 0; f->bold = 0; }      /* the real one is here now */
	if (!f) f = family_make(c->family, FALSE);
	family_put(f, c, front);
}

static void utf(WCHAR *d, const char *s, int n) { int k = MultiByteToWideChar(CP_UTF8, 0, s, -1, d, n); if (!k) { d[n - 1] = 0; if (!*s) d[0] = 0; } }

/* the face of a file, whether it is in our list or not */
static struct face **all;
static int nall;
static struct face *face_new(const char *file, int index)
{
	struct face *c = mem_get(sizeof *c);
	if (!c) return NULL;
	c->file = file;
	c->index = index;
	if (!(nall & 63)) all = mem_grow(all, (nall + 64) * sizeof *all);
	if (all) all[nall++] = c;
	return c;
}
static struct face *face_of_file(const char *file, int index)
{
	for (int i = 0; i < nall; i++) if (all[i]->file && all[i]->index == index && !strcmp(all[i]->file, file)) return all[i];
	return NULL;
}

static void names_load(void)
{
	int n;
	const rx_fontinfo *l = ff->list(&n);
	for (int i = 0; i < n; i++) {
		struct face *c = face_new(l[i].file, l[i].index);
		if (!c) return;
		utf(c->family, l[i].family, LF_FACESIZE);
		utf(c->style, l[i].style, LF_FACESIZE);
		utf(c->full, l[i].fullname, LF_FULLFACESIZE);
		c->weight = l[i].weight;
		c->italic = l[i].italic;
		c->fixed = l[i].fixed;
		memcpy(c->charsets, l[i].charsets, sizeof c->charsets);
		face_put(c, FALSE);
	}
	/* other names of the same */
	for (int i = 0; i < n && i < nall; i++) {
		WCHAR w[LF_FULLFACESIZE];
		const char *other[] = { l[i].group, l[i].local };
		for (int k = 0; k < 2; k++) if (other[k]) {
			utf(w, other[k], LF_FULLFACESIZE);
			struct family *f = family_find(w);
			if (!f) f = family_make(w, TRUE);
			if (f && f->hidden) family_put(f, all[i], FALSE);
		}
		if (all[i]->full[0] && !family_find(all[i]->full)) family_put(family_make(all[i]->full, TRUE), all[i], FALSE);
	}
	for (int i = 0; i < COUNT(known); i++) {
		const WCHAR *name = known[i][0];
		BOOL hidden = *name == '-';
		name += hidden;
		if (family_find(name)) continue;
		for (int k = 1; k < COUNT(known[i]) && known[i][k]; k++) {
			const WCHAR *to = known[i][k];
			BOOL bold = *to == '*';
			const struct family *f = family_find(to + bold);
			if (f && f->n) { family_alias(name, f, hidden, bold || f->bold); break; }
		}
	}
}

const rx_fonts *fonts(void)
{
	static BOOL tried;
	if (tried) return ff;
	font_lock();
	if (!tried) {
		void *lib = RtxUnixOpen("win_font.so");
		rx_fonts_driver_fn get = NULL;
		if (lib) UNIXSYM(lib, get, RX_FONTS_SYMBOL);
		ff = get ? get() : NULL;
		if (ff) names_load(); else RtxLog("gdi32: win_font.so cannot be used: no text\n");
		tried = TRUE;
	}
	font_unlock();
	return ff;
}

/* ---- faces ---------------------------------------------------------------------------------------- */

static const rx_facemetrics *face_brief(struct face *c)
{
	if (!c->havem) {
		if (c->f) ff->face_metrics(c->f, &c->m);
		else if (!c->file || !ff->brief(c->file, c->index, &c->m)) c->m = (rx_facemetrics){ .upem = 1000, .ascent = 800, .descent = 200, .winascent = 800, .windescent = 200, .avgwidth = 500, .maxwidth = 1000 };
		c->havem = TRUE;
	}
	return &c->m;
}

/* Average width of small letters and the space, by how often they come in English text: the first definition of
 * OS/2 xAvgCharWidth, which the fonts of Windows carry. Newer fonts have the average of all glyphs there. */
static int average(struct face *c)
{
	static const uint8_t often[26] = { 64, 14, 27, 35, 100, 20, 14, 42, 63, 3, 6, 35, 20, 56, 56, 17, 4, 49, 56, 71, 31, 10, 18, 3, 18, 2 };
	int upem = c->m.upem, sum = 0, w;
	if (c->fixed || !upem) return c->m.avgwidth;
	void *sz = ff->size_open(c->f, upem * 64, upem * 64, NULL, RXF_NOHINT);
	if (!sz) return c->m.avgwidth;
	for (int i = 0; i <= 26; i++) {
		uint32_t g = ff->face_glyph(c->f, i < 26 ? 'a' + i : ' ');
		if (!g || !ff->glyph_width(sz, g, &w, NULL, NULL)) { sum = 0; break; }
		sum += w * (i < 26 ? often[i] : 166);
	}
	ff->size_close(sz);
	return sum ? (sum + 500) / 1000 : c->m.avgwidth;
}

static BOOL face_open(struct face *c)
{
	if (c->f) return TRUE;
	if (c->bad) return FALSE;
	c->f = ff->face_open(c->file, c->index, c->mem, c->len);
	if (!c->f) { c->bad = TRUE; return FALSE; }
	c->havem = TRUE;
	ff->face_metrics(c->f, &c->m);
	c->avg = average(c);
	return TRUE;
}

static BYTE family_kind(const struct face *c)
{
	const rx_facemetrics *m = &c->m;
	int k = m->panose[0], serif = m->panose[1], cls = m->familyclass >> 8;
	if (c->fixed || m->fixed || (k == 2 && m->panose[3] == 9)) return FF_MODERN;
	if (k == 3) return FF_SCRIPT;
	if (k == 4) return FF_DECORATIVE;
	if (k == 2 && serif >= 11) return FF_SWISS;
	if (k == 2 && serif >= 2) return FF_ROMAN;
	if (cls >= 1 && cls <= 7) return FF_ROMAN;
	return cls == 8 ? FF_SWISS : cls == 9 ? FF_DECORATIVE : cls == 10 ? FF_SCRIPT : wcsstr(c->family, L"Serif") && !wcsstr(c->family, L"Sans") ? FF_ROMAN : FF_SWISS;
}

/* ---- character sets ----------------------------------------------------------------------------------- */

static const struct cs { BYTE charset; UINT cp; int bit; const WCHAR *script; } sets[] = {
	{ ANSI_CHARSET, 1252, 0, L"Western" }, { EASTEUROPE_CHARSET, 1250, 1, L"Central European" }, { RUSSIAN_CHARSET, 1251, 2, L"Cyrillic" }, { GREEK_CHARSET, 1253, 3, L"Greek" },
	{ TURKISH_CHARSET, 1254, 4, L"Turkish" }, { HEBREW_CHARSET, 1255, 5, L"Hebrew" }, { ARABIC_CHARSET, 1256, 6, L"Arabic" }, { BALTIC_CHARSET, 1257, 7, L"Baltic" },
	{ VIETNAMESE_CHARSET, 1258, 8, L"Vietnamese" }, { THAI_CHARSET, 874, 16, L"Thai" }, { SHIFTJIS_CHARSET, 932, 17, L"Japanese" }, { GB2312_CHARSET, 936, 18, L"CHINESE_GB2312" },
	{ HANGEUL_CHARSET, 949, 19, L"Hangul" }, { CHINESEBIG5_CHARSET, 950, 20, L"CHINESE_BIG5" }, { JOHAB_CHARSET, 1361, 21, L"Hangul(Johab)" }, { MAC_CHARSET, 10000, 29, L"Mac" },
	{ OEM_CHARSET, CP_OEMCP, 30, L"OEM/DOS" }, { SYMBOL_CHARSET, CP_SYMBOL, 31, L"Symbol" },
};
static const struct cs *set_of(int charset) { for (int i = 0; i < COUNT(sets); i++) if (sets[i].charset == charset) return &sets[i]; return &sets[0]; }
static int own_charset(void) { UINT cp = GetACP(); for (int i = 0; i < COUNT(sets); i++) if (sets[i].cp == cp) return sets[i].charset; return ANSI_CHARSET; }

static BOOL face_has(const struct face *c, int charset)
{
	const struct cs *s = set_of(charset);
	uint32_t have = c->charsets[0] | (c->havem ? c->m.charsets[0] : 0);
	return s->bit == 30 || (have >> s->bit & 1);
}
static int charset_for(const struct face *c, int want)
{
	if (c->m.symbol) return SYMBOL_CHARSET;
	if (want == DEFAULT_CHARSET) want = own_charset();
	if (want != SYMBOL_CHARSET && face_has(c, want)) return want;
	return ANSI_CHARSET;
}

EXPORT WINBOOL WINAPI TranslateCharsetInfo(DWORD *src, LPCHARSETINFO o, DWORD how)
{
	const struct cs *s = NULL;
	for (int i = 0; i < COUNT(sets) && !s; i++) {
		if (how == TCI_SRCCHARSET && sets[i].charset == (BYTE)(ULONG_PTR)src) s = &sets[i];
		if (how == TCI_SRCCODEPAGE && sets[i].cp == (UINT)(ULONG_PTR)src) s = &sets[i];
		if (how == TCI_SRCFONTSIG && (src[2] >> sets[i].bit & 1)) s = &sets[i];
	}
	if (!s || s->bit >= 29) { if (!s || s->bit != 31) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; } }
	*o = (CHARSETINFO){ s->charset, s->cp, { { 0 }, { 0 } } };
	o->fs.fsCsb[0] = 1u << s->bit;
	return TRUE;
}

/* ---- choosing ---------------------------------------------------------------------------------------------- */

static const struct family *generic(int pitch)
{
	const WCHAR *n = (pitch & 3) == FIXED_PITCH || (pitch & 0xf0) == FF_MODERN ? L"Courier New" : (pitch & 0xf0) == FF_ROMAN ? L"Times New Roman" : L"Arial";
	const struct family *f = family_find(n);
	const char *file;
	int index;
	if (f && f->n) return f;
	/* a desktop without any font we know */
	if (ff->match("", 400, 0, (pitch & 3) == FIXED_PITCH, 0, &file, &index)) { struct face *c = face_of_file(file, index); if (c) return family_find(c->family); }
	for (int i = 0; i < nfamily; i++) if (order[i]->n) return order[i];
	return NULL;
}

static const struct family *choose_family(const LOGFONTW *lf, BOOL *found)
{
	WCHAR name[LF_FACESIZE];
	wcs_copy(name, lf->lfFaceName + (lf->lfFaceName[0] == '@'), LF_FACESIZE);
	*found = TRUE;
	if (name[0]) {
		struct family *f = family_find(name);
		if (f && f->n) return f;
		/* "Arial CE", "Courier New TUR": the names of Windows 95 for one character set */
		WCHAR *sp = wcsrchr(name, ' ');
		if (sp) {
			static const WCHAR *const tail[] = { L"CE", L"CYR", L"Greek", L"TUR", L"Baltic", L"(Hebrew)", L"(Arabic)", L"(Vietnamese)" };
			for (int i = 0; i < COUNT(tail); i++) if (!_wcsicmp(sp + 1, tail[i])) { *sp = 0; f = family_find(name); *sp = ' '; if (f && f->n) return f; break; }
		}
		/* does the desktop know a stand-in for it? It always answers something: what it says to a name nobody knows does not count */
		AUTOFREE char *u = ansi_of(CP_UTF8, name, -1);
		const char *file, *none;
		int index, k;
		if (u && ff->match(u, 400, 0, 0, 0, &file, &index) && (!ff->match("no such font", 400, 0, 0, 0, &none, &k) || strcmp(file, none) || index != k)) {
			struct face *c = face_of_file(file, index);
			if (c) { const struct family *of = family_find(c->family); if (of && of->n) return family_alias(name, of, TRUE, FALSE); }
		}
	}
	*found = FALSE;
	return generic(lf->lfPitchAndFamily);
}

static struct face *choose_face(const struct family *f, const LOGFONTW *lf, uint32_t *sim)
{
	int want = lf->lfWeight ? lf->lfWeight : FW_NORMAL, best = INT_MAX;
	struct face *c = NULL;
	if (f->bold && want < FW_BOLD) want = FW_BOLD;
	for (int i = 0; i < f->n; i++) {
		struct face *t = f->face[i];
		int d = abs(t->weight - want) * 2 + (want > 500 ? t->weight < want : t->weight > want);
		if (!!t->italic != !!lf->lfItalic) d += lf->lfItalic ? 2000 : 4000;
		if (lf->lfCharSet == SYMBOL_CHARSET ? 0 : lf->lfCharSet > SYMBOL_CHARSET && !face_has(t, lf->lfCharSet)) d += 500;
		if (d < best && !t->bad) { best = d; c = t; }
	}
	*sim = 0;
	if (!c) return NULL;
	if (want >= 600 && c->weight < 600 && want - c->weight >= 200) *sim |= RXF_BOLD;
	if (lf->lfItalic && !c->italic) *sim |= RXF_ITALIC;
	return c;
}

/* ---- one size --------------------------------------------------------------------------------------------------- */

static struct rfont *cache[64];
static int ncached;
static uint32_t clock_;

static unsigned rhash(const LOGFONTW *lf, const float *m)
{
	const uint32_t *u = (const void *)m;
	unsigned h = lf->lfHeight * 31 + lf->lfWeight * 7 + lf->lfEscapement + lf->lfWidth * 131 + lf->lfItalic * 3 + (u[0] ^ u[3] >> 7) + hash_of(lf->lfFaceName) * 17;
	return (h ^ h >> 6 ^ h >> 12) & 63;
}

static void rfont_free(struct rfont *r)
{
	for (int i = 0; i < 256; i++) {
		while (r->glyphs[i]) { struct glyph *g = r->glyphs[i]; r->glyphs[i] = g->next; mem_put(g); }
		mem_put(r->gids[i]);
		mem_put(r->adv[i]);
	}
	for (int i = 0; i < r->nlink; i++) ff->size_close(r->link[i].sz);
	mem_put((void *)r->link);
	ff->size_close(r->sz);
	mem_put(r);
}

/* the oldest ones nobody uses go when there are many */
static void trim(int keep)
{
	while (ncached > keep) {
		struct rfont **old = NULL;
		for (int i = 0; i < COUNT(cache); i++) for (struct rfont **p = &cache[i]; *p; p = &(*p)->next) if (!(*p)->refs && (!old || (int)((*p)->used - (*old)->used) < 0)) old = p;
		if (!old) return;
		struct rfont *r = *old;
		*old = r->next;
		ncached--;
		rfont_free(r);
	}
}

void font_release(struct rfont *r) { if (r) InterlockedDecrement(&r->refs); }

static int scaled(double v, int ppem, int upem) { return m_round(v * ppem / upem); }

static struct rfont *build(const LOGFONTW *lf, const XFORM *x, BOOL advanced, BOOL mono)
{
	BOOL found;
	uint32_t sim;
	const struct family *f = choose_family(lf, &found);
	struct face *c = f ? choose_face(f, lf, &sim) : NULL;
	if (!c || !face_open(c)) return NULL;
	struct rfont *r = mem_get(sizeof *r);
	if (!r) return NULL;
	const rx_facemetrics *m = &c->m;
	double esc = lf->lfEscapement * (3.14159265358979323846 / 1800), ori = (advanced ? lf->lfOrientation : lf->lfEscapement) * (3.14159265358979323846 / 1800);
	/* what is logical to what is on the device, both with y up: xx xy yx yy */
	double l[4] = { x->eM11, -x->eM21, -x->eM12, x->eM22 }, t[4];
	if (!advanced) { l[0] = m_abs(l[0]); l[3] = m_abs(l[3]); l[1] = l[2] = 0; }
	double co = m_cos(ori), so = m_sin(ori), ce = m_cos(esc), se = m_sin(esc);
	if (advanced) { t[0] = l[0] * co + l[1] * so; t[1] = -l[0] * so + l[1] * co; t[2] = l[2] * co + l[3] * so; t[3] = -l[2] * so + l[3] * co; }
	else { t[0] = l[3] * co; t[1] = -l[3] * so; t[2] = l[3] * so; t[3] = l[3] * co; }               /* only the height is scaled, then turned */
	double along = m_sqrt(t[0] * t[0] + t[2] * t[2]), across = along ? m_abs(t[0] * t[3] - t[1] * t[2]) / along : 0;
	if (along < 1e-6 || across < 1e-6) { along = across = 1; t[0] = t[3] = 1; t[1] = t[2] = 0; }
	/* the direction the text runs in */
	double dx = advanced ? l[0] * ce + l[1] * se : ce, dy = advanced ? l[2] * ce + l[3] * se : se, dl = m_sqrt(dx * dx + dy * dy);
	r->cosa = dx / dl;
	r->sina = -dy / dl;
	r->xs = advanced ? dl : l[0];
	r->ys = advanced ? across : l[3];
	if (r->xs < 1e-6) r->xs = 1;
	/* height: the em, or with a positive number the whole line */
	double h = lf->lfHeight ? m_abs((double)lf->lfHeight) * across : 0;
	int cell = m->winascent + m->windescent;
	r->ppem = !lf->lfHeight ? 16 : lf->lfHeight < 0 ? m_round(h) : m_round(h * m->upem / cell);
	if (r->ppem < 1) r->ppem = 1;
	if (r->ppem > 4000) r->ppem = 4000;
	double wide = 1;
	if (lf->lfWidth) wide = m_abs((double)lf->lfWidth) * (advanced ? along : l[0]) * m->upem / (c->avg ? c->avg : m->upem / 2) / r->ppem;
	else if (advanced) wide = along / across;
	if (wide < 0.01) wide = 0.01;
	if (wide > 100) wide = 100;
	for (int i = 0; i < 4; i++) t[i] /= i & 1 ? across : along;
	r->turned = !(m_abs(t[0] - 1) < 1e-4 && m_abs(t[3] - 1) < 1e-4 && m_abs(t[1]) < 1e-4 && m_abs(t[2]) < 1e-4);
	if (m_abs(r->sina) > 1e-4 || r->cosa < 0) r->turned = TRUE;
	for (int i = 0; i < 4; i++) r->matrix[i] = m_round(t[i] * 65536);
	r->ppemx = m_round(r->ppem * wide * 64);
	r->flags = sim;
	int q = lf->lfQuality, user = ff->smooth();
	if (mono || q == NONANTIALIASED_QUALITY || (user == 0 && q != ANTIALIASED_QUALITY && q < CLEARTYPE_QUALITY)) r->flags |= RXF_MONO;
	else if (user >= 2 && q != ANTIALIASED_QUALITY && !r->turned) r->flags |= RXF_LCD;
	r->sz = ff->size_open(c->f, r->ppemx, r->ppem * 64, r->turned ? r->matrix : NULL, r->flags);
	if (!r->sz) { mem_put(r); return NULL; }
	r->face = c;
	r->lf = *lf;
	r->mono = mono;
	r->gmode = advanced;
	memcpy(r->m, x, sizeof r->m);
	r->asc = scaled(m->winascent, r->ppem, m->upem);
	r->desc = scaled(m->windescent, r->ppem, m->upem);
	r->ave = m_round((double)c->avg * r->ppemx / 64 / m->upem);
	if (r->ave < 1) r->ave = 1;
	r->charset = charset_for(c, lf->lfCharSet);
	wcs_copy(r->name, found ? f->alias && f->hidden ? c->family : f->name : f->name, LF_FACESIZE);
	return r;
}

struct rfont *font_realize(struct dc *dc)
{
	if (dc->rf) return dc->rf;
	const struct font *o = ob_get(dc->s.font, OBJ_FONT);
	if (!o) { struct font *d = (struct font *)ob_get(GetStockObject(SYSTEM_FONT), OBJ_FONT); o = d; }
	if (!o || !fonts()) return NULL;
	const LOGFONTW *lf = &o->lf.elfEnumLogfontEx.elfLogFont;
	BOOL adv = dc->s.gmode == GM_ADVANCED && (dc->s.world.eM11 != 1 || dc->s.world.eM22 != 1 || dc->s.world.eM12 != 0 || dc->s.world.eM21 != 0), mono = dc->surf && dc->surf->bpp == 1;
	unsigned h = rhash(lf, &dc->l2d.eM11);
	font_lock();
	struct rfont *r = cache[h];
	while (r && (r->gmode != adv || r->mono != mono || memcmp(r->m, &dc->l2d, sizeof r->m) || memcmp(&r->lf, lf, offsetof(LOGFONTW, lfFaceName)) || _wcsicmp(r->lf.lfFaceName, lf->lfFaceName))) r = r->next;
	if (!r && (r = build(lf, &dc->l2d, adv, mono))) {
		r->next = cache[h];
		cache[h] = r;
		ncached++;
		if (ncached > 96) { r->refs++; trim(64); r->refs--; }
	}
	if (r) { InterlockedIncrement(&r->refs); r->used = ++clock_; }
	font_unlock();
	return dc->rf = r;
}

const rx_facemetrics *font_metrics(const struct rfont *r) { return &r->face->m; }
void *font_face(const struct rfont *r) { return r->face->f; }
UINT font_codepage(const struct rfont *r) { const struct cs *s = set_of(r->charset); return s->charset == SYMBOL_CHARSET ? GetACP() : s->cp; }

/* ---- characters and glyphs --------------------------------------------------------------------------------------------- */

/* another font for a character this one lacks: one we use already, or what the desktop says */
static uint32_t linked(struct rfont *r, uint32_t ch)
{
	for (int i = 0; i < r->nlink; i++) { uint32_t g = ff->face_glyph(r->link[i].face->f, ch); if (g) return g | (uint32_t)(i + 1) << 24; }
	const char *file;
	int index;
	if (r->nlink >= 32 || ch < 0x20 || (ch >= 0xe000 && ch < 0xf900)) return 0;
	AUTOFREE char *u = ansi_of(CP_UTF8, r->face->family, -1);
	if (!ff->match(u, r->face->weight, r->face->italic, r->face->fixed, ch, &file, &index)) return 0;
	struct face *c = face_of_file(file, index);
	if (!c && (c = face_new(file, index))) c->weight = 400;
	if (!c || !face_open(c)) return 0;
	uint32_t g = ff->face_glyph(c->f, ch);
	if (!g) return 0;
	struct link *l = mem_grow((void *)r->link, (r->nlink + 1) * sizeof *l);
	if (!l) return 0;
	r->link = l;
	l[r->nlink].face = c;
	l[r->nlink].sz = ff->size_open(c->f, r->ppemx, r->ppem * 64, r->turned ? r->matrix : NULL, r->flags & ~(c->weight >= 600 ? RXF_BOLD : 0u));
	if (!l[r->nlink].sz) return 0;
	return g | (uint32_t)++r->nlink << 24;
}

/* characters that show nothing and take no place */
static BOOL invisible(uint32_t ch) { return ch < 0x20 || (ch >= 0x200b && ch <= 0x200f) || (ch >= 0x202a && ch <= 0x202e) || (ch >= 0x2060 && ch <= 0x2064) || (ch >= 0xfe00 && ch <= 0xfe0f) || ch == 0xfeff || ch == 0x7f; }
#define NOTHING 0x00ffffffu             /* glyph number of those */

static uint32_t lookup(struct rfont *r, uint32_t ch, BOOL links)
{
	uint32_t g = ff->face_glyph(r->face->f, ch);
	if (g || !links) return g;
	if (ch == 0xa0) return ff->face_glyph(r->face->f, ' ');
	if (invisible(ch)) return NOTHING;
	return linked(r, ch);
}

uint32_t font_gid(struct rfont *r, uint32_t ch, BOOL links)
{
	if (ch > 0xffff || !links) return lookup(r, ch, links);
	uint32_t **p = &r->gids[ch >> 8];
	if (!*p) {
		*p = mem_raw(256 * sizeof **p);
		if (!*p) return lookup(r, ch, links);
		memset(*p, 0xff, 256 * sizeof **p);
	}
	uint32_t *g = &(*p)[ch & 255];
	if (*g == ~0u) *g = lookup(r, ch, TRUE);
	return *g;
}

struct glyph *font_glyph(struct rfont *r, uint32_t gid, BOOL draw)
{
	struct glyph **b = &r->glyphs[(gid ^ gid >> 8) & 255], *g = *b;
	while (g && g->gid != gid) g = g->next;
	if (g && (g->drawn || !draw)) return g;
	if (!g) {
		g = mem_get(sizeof *g);
		if (!g) return NULL;
		g->gid = gid;
		g->next = *b;
		*b = g;
		if (gid == NOTHING) { g->drawn = TRUE; return g; }
	}
	void *sz = gid >> 24 ? r->link[(gid >> 24) - 1].sz : r->sz;
	uint32_t id = gid & 0xffffff;
	if (draw || r->turned) {
		rx_glyph o;
		if (!ff->glyph(sz, id, &o)) { g->drawn = TRUE; return g; }
		*g = (struct glyph){ .next = g->next, .gid = gid, .adv = o.advance, .lsb = o.lsb, .bw = o.bw, .advx = o.advx, .advy = o.advy, .drawn = TRUE, .left = o.left, .top = o.top,
			.w = o.w, .h = o.h, .pitch = o.pitch, .bits = o.bits };
	} else {
		int32_t a, l, w;
		if (ff->glyph_width(sz, id, &a, &l, &w)) { g->adv = a; g->lsb = l; g->bw = w; g->advx = a * 64; }
	}
	return g;
}

int font_adv(struct rfont *r, WCHAR ch)
{
	int32_t **p = &r->adv[ch >> 8];
	if (!*p) {
		*p = mem_raw(256 * sizeof **p);
		if (!*p) return 0;
		for (int i = 0; i < 256; i++) (*p)[i] = INT_MIN;
	}
	int32_t *a = &(*p)[ch & 255];
	if (*a == INT_MIN) { const struct glyph *g = font_glyph(r, font_gid(r, ch, TRUE), FALSE); *a = g ? g->adv : 0; }
	return *a;
}

/* ---- measures ------------------------------------------------------------------------------------------------------------------- */

static int back(double v, double scale) { return m_round(v / scale); }

void font_tm(const struct rfont *r, TEXTMETRICW *t)
{
	const struct face *c = r->face;
	const rx_facemetrics *m = &c->m;
	int gap = m->linegap - ((m->winascent + m->windescent) - (m->ascent + m->descent));
	double xs = r->xs, ys = r->ys;
	*t = (TEXTMETRICW){
		.tmAscent = back(r->asc, ys), .tmDescent = back(r->desc, ys), .tmInternalLeading = back(r->asc + r->desc - r->ppem, ys), .tmExternalLeading = back(gap > 0 ? scaled(gap, r->ppem, m->upem) : 0, ys),
		.tmAveCharWidth = back(r->ave, xs), .tmMaxCharWidth = back(m_round((double)m->maxwidth * r->ppemx / 64 / m->upem), xs),
		.tmWeight = r->flags & RXF_BOLD ? FW_BOLD : c->weight, .tmDigitizedAspectX = 96, .tmDigitizedAspectY = 96,
		.tmFirstChar = m->symbol ? 0xf020 : m->first < 0x20 ? 0x20 : m->first, .tmLastChar = m->last, .tmDefaultChar = m->dflt ? m->dflt : 0x1f, .tmBreakChar = m->brk ? m->brk : 0x20,
		.tmItalic = c->italic || (r->flags & RXF_ITALIC) ? 255 : 0, .tmUnderlined = r->lf.lfUnderline ? 1 : 0, .tmStruckOut = r->lf.lfStrikeOut ? 1 : 0,
		.tmPitchAndFamily = (c->fixed || m->fixed ? 0 : TMPF_FIXED_PITCH) | TMPF_VECTOR | (m->cff ? TMPF_DEVICE : TMPF_TRUETYPE) | family_kind(c), .tmCharSet = r->charset };
	t->tmHeight = t->tmAscent + t->tmDescent;
	/* programs expect TrueType, also where the outlines are of the other kind */
	t->tmPitchAndFamily = (t->tmPitchAndFamily & ~TMPF_DEVICE) | TMPF_TRUETYPE;
}

static void tm_narrow(TEXTMETRICA *a, const TEXTMETRICW *w)
{
	memcpy(a, w, offsetof(TEXTMETRICA, tmFirstChar));
	a->tmFirstChar = w->tmFirstChar > 255 ? (w->tmCharSet == SYMBOL_CHARSET ? 0x20 : 0x1e) : w->tmFirstChar;
	a->tmLastChar = w->tmLastChar > 255 ? 255 : w->tmLastChar;
	a->tmDefaultChar = w->tmDefaultChar > 255 ? '?' : w->tmDefaultChar;
	a->tmBreakChar = w->tmBreakChar > 255 ? ' ' : w->tmBreakChar;
	memcpy(&a->tmItalic, &w->tmItalic, sizeof *a - offsetof(TEXTMETRICA, tmItalic));
}

EXPORT WINBOOL WINAPI GetTextMetricsW(HDC h, LPTEXTMETRICW t)
{
	struct dc *dc = dc_get(h);
	struct rfont *r = dc ? font_realize(dc) : NULL;
	if (!r || !t) return FALSE;
	font_tm(r, t);
	return TRUE;
}
EXPORT WINBOOL WINAPI GetTextMetricsA(HDC h, LPTEXTMETRICA t)
{
	TEXTMETRICW w;
	if (!t || !GetTextMetricsW(h, &w)) return FALSE;
	tm_narrow(t, &w);
	return TRUE;
}

static UINT outline_metrics(struct dc *dc, UINT size, OUTLINETEXTMETRICW *o, BOOL wide)
{
	struct rfont *r = font_realize(dc);
	if (!r) return 0;
	const struct face *c = r->face;
	const rx_facemetrics *m = &c->m;
	const WCHAR *str[4] = { r->name, r->name, c->style, r->name[0] && !_wcsicmp(r->name, c->family) ? c->full : r->name };
	int unit = wide ? 2 : 1;
	UINT fixed = wide ? sizeof(OUTLINETEXTMETRICW) : sizeof(OUTLINETEXTMETRICA), need = fixed;
	for (int i = 0; i < 4; i++) need += (wide ? wcslen(str[i]) + 1 : (SIZE_T)WideCharToMultiByte(CP_ACP, 0, str[i], -1, NULL, 0, NULL, NULL)) * unit;
	if (!o) return need;
	if (size < fixed) return 0;
	OUTLINETEXTMETRICW w = { .otmSize = need };
	font_tm(r, &w.otmTextMetrics);
#define Y(v) back(scaled(v, r->ppem, m->upem), r->ys)
#define X(v) back(m_round((double)(v) * r->ppemx / 64 / m->upem), r->xs)
	memcpy(&w.otmPanoseNumber, m->panose, 10);
	w.otmfsSelection = m->fsselection;
	w.otmfsType = m->fstype;
	w.otmsCharSlopeRise = 1;
	w.otmItalicAngle = m->slant;
	w.otmEMSquare = m->upem;
	w.otmAscent = Y(m->typoascent);
	w.otmDescent = -Y(m->typodescent);
	w.otmLineGap = Y(m->typolinegap);
	w.otmsCapEmHeight = Y(m->capheight);
	w.otmsXHeight = Y(m->xheight);
	w.otmrcFontBox = (RECT){ X(m->bbox[0]), Y(m->bbox[3]), X(m->bbox[2]), Y(m->bbox[1]) };
	w.otmMacAscent = Y(m->ascent);
	w.otmMacDescent = -Y(m->descent);
	w.otmMacLineGap = Y(m->linegap);
	w.otmusMinimumPPEM = 6;
	w.otmptSubscriptSize = (POINT){ X(m->subx), Y(m->suby) };
	w.otmptSubscriptOffset = (POINT){ X(m->subox), Y(m->suboy) };
	w.otmptSuperscriptSize = (POINT){ X(m->supx), Y(m->supy) };
	w.otmptSuperscriptOffset = (POINT){ X(m->supox), Y(m->supoy) };
	w.otmsStrikeoutSize = max(Y(m->strikethick), 1);
	w.otmsStrikeoutPosition = Y(m->strikepos);
	w.otmsUnderscoreSize = max(Y(m->underthick), 1);
	w.otmsUnderscorePosition = Y(m->underpos);
#undef X
#undef Y
	char *at;
	PSTR *where;
	if (wide) { memcpy(o, &w, sizeof w); at = (char *)o + sizeof w; where = &o->otmpFamilyName; }
	else {
		OUTLINETEXTMETRICA *a = (OUTLINETEXTMETRICA *)o;
		a->otmSize = need;
		tm_narrow(&a->otmTextMetrics, &w.otmTextMetrics);
		memcpy(&a->otmFiller, &w.otmFiller, offsetof(OUTLINETEXTMETRICA, otmpFamilyName) - offsetof(OUTLINETEXTMETRICA, otmFiller));
		at = (char *)o + sizeof *a;
		where = &a->otmpFamilyName;
	}
	for (int i = 0; i < 4; i++) {
		int left = (int)size - (int)(at - (char *)o), n = wide ? (int)(wcslen(str[i]) + 1) * 2 : WideCharToMultiByte(CP_ACP, 0, str[i], -1, NULL, 0, NULL, NULL);
		if (n > left) { where[i] = NULL; continue; }
		if (wide) memcpy(at, str[i], n); else WideCharToMultiByte(CP_ACP, 0, str[i], -1, at, n, NULL, NULL);
		where[i] = (PSTR)(at - (char *)o);
		at += n;
	}
	return min(size, need);
}
EXPORT UINT WINAPI GetOutlineTextMetricsW(HDC h, UINT n, LPOUTLINETEXTMETRICW o) { struct dc *dc = dc_get(h); return dc ? outline_metrics(dc, n, o, TRUE) : 0; }
EXPORT UINT WINAPI GetOutlineTextMetricsA(HDC h, UINT n, LPOUTLINETEXTMETRICA o) { struct dc *dc = dc_get(h); return dc ? outline_metrics(dc, n, (OUTLINETEXTMETRICW *)o, FALSE) : 0; }

EXPORT int WINAPI GetTextFaceW(HDC h, int n, LPWSTR o)
{
	struct dc *dc = dc_get(h);
	struct rfont *r = dc ? font_realize(dc) : NULL;
	const WCHAR *s = r ? r->name : L"System";
	int len = (int)wcslen(s) + 1;
	if (!dc) return 0;
	if (!o) return len;
	if (n <= 0) return 0;
	wcs_copy(o, s, n);
	return min(len, n);
}
EXPORT int WINAPI GetTextFaceA(HDC h, int n, LPSTR o)
{
	WCHAR w[LF_FACESIZE];
	if (!GetTextFaceW(h, LF_FACESIZE, w)) return 0;
	AUTOFREE char *a = ansi_of(CP_ACP, w, -1);
	int len = (int)strlen(a) + 1;
	if (!o) return len;
	if (n <= 0) return 0;
	len = min(len, n);
	memcpy(o, a, len);
	o[len - 1] = 0;
	return len;
}
EXPORT int WINAPI GetTextFaceAliasW(HDC h, int n, LPWSTR o) { return GetTextFaceW(h, n, o); }

EXPORT int WINAPI GetTextCharsetInfo(HDC h, LPFONTSIGNATURE s, DWORD f)
{
	struct dc *dc = dc_get(h);
	struct rfont *r = dc ? font_realize(dc) : NULL;
	UNUSED(f);
	if (s) memset(s, 0, sizeof *s);
	if (!r) return dc ? ANSI_CHARSET : DEFAULT_CHARSET;
	if (s) { memcpy(s->fsUsb, r->face->m.unicodes, 16); s->fsCsb[0] = r->face->m.charsets[0] | r->face->charsets[0]; s->fsCsb[1] = r->face->m.charsets[1]; }
	return r->charset;
}
EXPORT int WINAPI GetTextCharset(HDC h) { return GetTextCharsetInfo(h, NULL, 0); }

EXPORT DWORD WINAPI GetFontData(HDC h, DWORD table, DWORD off, PVOID buf, DWORD n)
{
	struct dc *dc = dc_get(h);
	struct rfont *r = dc ? font_realize(dc) : NULL;
	if (!r) return GDI_ERROR;
	int64_t k = ff->face_table(r->face->f, table, off, n ? buf : NULL, n);
	return k < 0 ? GDI_ERROR : (DWORD)k;
}

EXPORT DWORD WINAPI GetFontUnicodeRanges(HDC h, LPGLYPHSET o)
{
	struct dc *dc = dc_get(h);
	struct rfont *r = dc ? font_realize(dc) : NULL;
	if (!r) return 0;
	uint32_t n = ff->face_chars(r->face->f, NULL, 0), k = 0;
	AUTOFREE uint32_t (*p)[2] = mem_raw((SIZE_T)(n + 1) * sizeof *p);
	if (!p) return 0;
	n = ff->face_chars(r->face->f, p, n);
	while (k < n && p[k][0] < 0x10000) k++;
	DWORD size = offsetof(GLYPHSET, ranges) + max(k, 1u) * sizeof(WCRANGE);
	if (o) {
		*o = (GLYPHSET){ .cbThis = size, .cRanges = k };
		for (uint32_t i = 0; i < k; i++) { uint32_t to = min(p[i][1], 0xffffu); o->ranges[i].wcLow = p[i][0]; o->ranges[i].cGlyphs = to - p[i][0] + 1; o->cGlyphsSupported += to - p[i][0] + 1; }
	}
	return size;
}

static int kerning(HDC h, DWORD n, KERNINGPAIR *o)
{
	struct dc *dc = dc_get(h);
	struct rfont *r = dc ? font_realize(dc) : NULL;
	if (!r) return 0;
	int have = ff->face_kern(r->face->f, NULL, 0), k = 0;
	if (!have) return 0;
	/* the table speaks of glyphs, the program wants characters */
	AUTOFREE int32_t (*p)[3] = mem_raw((SIZE_T)have * sizeof *p);
	AUTOFREE WCHAR *ch = mem_get(65536 * sizeof *ch);
	AUTOFREE uint32_t (*rg)[2] = mem_raw(4096 * sizeof *rg);
	if (!p || !ch || !rg) return 0;
	have = min(ff->face_kern(r->face->f, p, have), have);
	uint32_t m = min(ff->face_chars(r->face->f, rg, 4096), 4096u);
	for (uint32_t i = 0; i < m; i++) for (uint32_t c = rg[i][0]; c <= rg[i][1] && c < 0x10000; c++) { uint32_t g = ff->face_glyph(r->face->f, c); if (g < 65536 && !ch[g]) ch[g] = c; }
	for (int i = 0; i < have; i++) if (ch[p[i][0] & 0xffff] && ch[p[i][1] & 0xffff]) {
		if (o && k < (int)n) o[k] = (KERNINGPAIR){ ch[p[i][0] & 0xffff], ch[p[i][1] & 0xffff], back(m_round((double)p[i][2] * r->ppemx / 64 / r->face->m.upem), r->xs) };
		else if (o) break;
		k++;
	}
	return k;
}
EXPORT DWORD WINAPI GetKerningPairsW(HDC h, DWORD n, LPKERNINGPAIR o) { return kerning(h, n, o); }
EXPORT DWORD WINAPI GetKerningPairsA(HDC h, DWORD n, LPKERNINGPAIR o)
{
	int all_ = kerning(h, 0, NULL), k = 0;
	AUTOFREE KERNINGPAIR *p = mem_raw((SIZE_T)(all_ + 1) * sizeof *p);
	if (!p) return 0;
	all_ = kerning(h, all_, p);
	for (int i = 0; i < all_; i++) {
		char a = 0, b = 0;
		BOOL x = FALSE, y = FALSE;
		WideCharToMultiByte(1252, WC_NO_BEST_FIT_CHARS, &p[i].wFirst, 1, &a, 1, NULL, &x);
		WideCharToMultiByte(1252, WC_NO_BEST_FIT_CHARS, &p[i].wSecond, 1, &b, 1, NULL, &y);
		if (x || y) continue;
		if (o) { if (k >= (int)n) break; o[k] = (KERNINGPAIR){ (BYTE)a, (BYTE)b, p[i].iKernAmount }; }
		k++;
	}
	return k;
}

/* ---- font objects ---------------------------------------------------------------------------------------------------------------------- */

static HFONT font_new(const void *lf, int size)
{
	HGDIOBJ h;
	struct font *f = lf ? ob_new(OBJ_FONT, sizeof *f, &h) : NULL;
	if (!f) return NULL;
	memcpy(&f->lf, lf, size);
	f->size = size;
	f->lf.elfEnumLogfontEx.elfLogFont.lfFaceName[LF_FACESIZE - 1] = 0;
	return h;
}
EXPORT HFONT WINAPI CreateFontIndirectW(const LOGFONTW *lf) { return font_new(lf, sizeof *lf); }
EXPORT HFONT WINAPI CreateFontIndirectExW(const ENUMLOGFONTEXDVW *lf) { return font_new(lf, sizeof *lf); }

static void lf_wide(LOGFONTW *w, const LOGFONTA *a)
{
	memcpy(w, a, offsetof(LOGFONTA, lfFaceName));
	char name[LF_FACESIZE + 1] = { 0 };
	memcpy(name, a->lfFaceName, LF_FACESIZE);
	memset(w->lfFaceName, 0, sizeof w->lfFaceName);
	MultiByteToWideChar(CP_ACP, 0, name, -1, w->lfFaceName, LF_FACESIZE);
	w->lfFaceName[LF_FACESIZE - 1] = 0;
}
static void lf_narrow(LOGFONTA *a, const LOGFONTW *w)
{
	memcpy(a, w, offsetof(LOGFONTA, lfFaceName));
	memset(a->lfFaceName, 0, sizeof a->lfFaceName);
	WideCharToMultiByte(CP_ACP, 0, w->lfFaceName, -1, a->lfFaceName, LF_FACESIZE, NULL, NULL);
	a->lfFaceName[LF_FACESIZE - 1] = 0;
}
EXPORT HFONT WINAPI CreateFontIndirectA(const LOGFONTA *a) { LOGFONTW w; if (!a) return NULL; lf_wide(&w, a); return CreateFontIndirectW(&w); }
EXPORT HFONT WINAPI CreateFontIndirectExA(const ENUMLOGFONTEXDVA *a)
{
	ENUMLOGFONTEXDVW w = { 0 };
	if (!a) return NULL;
	lf_wide(&w.elfEnumLogfontEx.elfLogFont, &a->elfEnumLogfontEx.elfLogFont);
	return CreateFontIndirectExW(&w);
}
EXPORT HFONT WINAPI CreateFontW(int h, int w, int esc, int ori, int weight, DWORD it, DWORD ul, DWORD so, DWORD cs, DWORD op, DWORD cp, DWORD q, DWORD pf, LPCWSTR face)
{
	LOGFONTW lf = { h, w, esc, ori, weight, it, ul, so, cs, op, cp, q, pf, { 0 } };
	if (face) wcs_copy(lf.lfFaceName, face, LF_FACESIZE);
	return CreateFontIndirectW(&lf);
}
EXPORT HFONT WINAPI CreateFontA(int h, int w, int esc, int ori, int weight, DWORD it, DWORD ul, DWORD so, DWORD cs, DWORD op, DWORD cp, DWORD q, DWORD pf, LPCSTR face)
{
	LOGFONTA lf = { h, w, esc, ori, weight, it, ul, so, cs, op, cp, q, pf, { 0 } };
	for (int i = 0; face && face[i] && i < LF_FACESIZE - 1; i++) lf.lfFaceName[i] = face[i];
	return CreateFontIndirectA(&lf);
}

/* ---- lists of fonts ------------------------------------------------------------------------------------------------------------------------ */

struct listing { ENUMLOGFONTEXW lf; NEWTEXTMETRICEXW tm; DWORD type; };

static void describe(struct listing *o, const struct family *f, struct face *c, const struct cs *s)
{
	const rx_facemetrics *m = face_brief(c);
	LOGFONTW *lf = &o->lf.elfLogFont;
	int ppem = 32, cell = m->winascent + m->windescent, avg = c->avg ? c->avg : m->avgwidth;
	BOOL bold = c->weight >= 600;
	memset(o, 0, sizeof *o);
	NEWTEXTMETRICW *t = &o->tm.ntmTm;
	int gap = m->linegap - (cell - (m->ascent + m->descent));
	*t = (NEWTEXTMETRICW){ .tmAscent = scaled(m->winascent, ppem, m->upem), .tmDescent = scaled(m->windescent, ppem, m->upem), .tmExternalLeading = gap > 0 ? scaled(gap, ppem, m->upem) : 0,
		.tmAveCharWidth = scaled(avg, ppem, m->upem), .tmMaxCharWidth = scaled(m->maxwidth, ppem, m->upem), .tmWeight = c->weight, .tmDigitizedAspectX = 96, .tmDigitizedAspectY = 96,
		.tmFirstChar = m->first, .tmLastChar = m->last, .tmDefaultChar = m->dflt ? m->dflt : 0x1f, .tmBreakChar = m->brk ? m->brk : 0x20, .tmItalic = c->italic ? 255 : 0,
		.tmPitchAndFamily = (c->fixed || m->fixed ? 0 : TMPF_FIXED_PITCH) | TMPF_VECTOR | TMPF_TRUETYPE | family_kind(c), .tmCharSet = s->charset,
		.ntmFlags = (m->cff ? NTM_PS_OPENTYPE : 0) | (bold ? NTM_BOLD : 0) | (c->italic ? NTM_ITALIC : 0) | (!bold && !c->italic ? NTM_REGULAR : 0), .ntmSizeEM = m->upem, .ntmCellHeight = cell, .ntmAvgWidth = avg };
	t->tmHeight = t->tmAscent + t->tmDescent;
	t->tmInternalLeading = t->tmHeight - ppem;
	memcpy(o->tm.ntmFontSig.fsUsb, m->unicodes, 16);
	o->tm.ntmFontSig.fsCsb[0] = m->charsets[0] | c->charsets[0];
	o->tm.ntmFontSig.fsCsb[1] = m->charsets[1];
	*lf = (LOGFONTW){ .lfHeight = t->tmHeight, .lfWidth = t->tmAveCharWidth, .lfWeight = c->weight, .lfItalic = c->italic ? 255 : 0, .lfCharSet = s->charset, .lfOutPrecision = OUT_STROKE_PRECIS,
		.lfClipPrecision = CLIP_STROKE_PRECIS, .lfQuality = PROOF_QUALITY, .lfPitchAndFamily = (c->fixed || m->fixed ? FIXED_PITCH : VARIABLE_PITCH) | family_kind(c) };
	wcs_copy(lf->lfFaceName, f->name, LF_FACESIZE);
	wcs_copy(o->lf.elfFullName, f->alias ? f->name : c->full[0] ? c->full : f->name, LF_FULLFACESIZE);
	wcs_copy(o->lf.elfStyle, c->style, LF_FACESIZE);
	wcs_copy(o->lf.elfScript, s->script, LF_FACESIZE);
	o->type = TRUETYPE_FONTTYPE;
}

/* calls back without our lock: the callback may draw */
static int enumerate(const WCHAR *name, int charset, BOOL once, FONTENUMPROCW fn, FONTENUMPROCA fa, LPARAM lp)
{
	int r = 1, n;
	const struct family *one = NULL;
	if (!fonts()) return 1;
	font_lock();
	if (name && *name) {
		one = family_find(name + (*name == '@'));
		if (!one || !one->n) { font_unlock(); return 1; }
	}
	n = one ? 1 : nfamily;
	for (int i = 0; i < n && r; i++) {
		const struct family *f = one ? one : order[i];
		if (!one && (f->hidden || !f->n)) continue;
		for (int k = 0; k < (one ? f->n : 1) && r; k++) {
			struct face *c = f->face[k];
			if (!one) { uint32_t sim; LOGFONTW q = { .lfCharSet = DEFAULT_CHARSET }; c = choose_face(f, &q, &sim); if (!c) continue; }
			face_brief(c);
			BOOL any = FALSE;
			for (int j = 0; j < COUNT(sets) && r; j++) {
				const struct cs *s = &sets[j];
				if (s->bit == 30 || (c->m.symbol ? s->charset != SYMBOL_CHARSET : s->charset == SYMBOL_CHARSET || !face_has(c, s->charset))) continue;
				if (charset != DEFAULT_CHARSET && charset != s->charset) continue;
				if (once && any) break;
				any = TRUE;
				struct listing l;
				describe(&l, f, c, s);
				font_unlock();
				if (fn) r = fn((LOGFONTW *)&l.lf, (TEXTMETRICW *)&l.tm, l.type, lp);
				else {
					ENUMLOGFONTEXA a;
					NEWTEXTMETRICEXA t;
					memset(&a, 0, sizeof a);
					lf_narrow(&a.elfLogFont, &l.lf.elfLogFont);
					WideCharToMultiByte(CP_ACP, 0, l.lf.elfFullName, -1, (char *)a.elfFullName, LF_FULLFACESIZE, NULL, NULL);
					WideCharToMultiByte(CP_ACP, 0, l.lf.elfStyle, -1, (char *)a.elfStyle, LF_FACESIZE, NULL, NULL);
					WideCharToMultiByte(CP_ACP, 0, l.lf.elfScript, -1, (char *)a.elfScript, LF_FACESIZE, NULL, NULL);
					tm_narrow((TEXTMETRICA *)&t.ntmTm, (TEXTMETRICW *)&l.tm.ntmTm);
					memcpy(&t.ntmTm.ntmFlags, &l.tm.ntmTm.ntmFlags, 4 * sizeof(DWORD));
					t.ntmFontSig = l.tm.ntmFontSig;
					r = fa((LOGFONTA *)&a, (TEXTMETRICA *)&t, l.type, lp);
				}
				font_lock();
			}
		}
	}
	font_unlock();
	return r;
}

EXPORT int WINAPI EnumFontFamiliesExW(HDC h, LPLOGFONTW lf, FONTENUMPROCW fn, LPARAM lp, DWORD f) { UNUSED(f); return dc_get(h) && lf ? enumerate(lf->lfFaceName, lf->lfCharSet, FALSE, fn, NULL, lp) : 0; }
EXPORT int WINAPI EnumFontFamiliesExA(HDC h, LPLOGFONTA lf, FONTENUMPROCA fn, LPARAM lp, DWORD f)
{
	LOGFONTW w;
	UNUSED(f);
	if (!dc_get(h) || !lf) return 0;
	lf_wide(&w, lf);
	return enumerate(w.lfFaceName, w.lfCharSet, FALSE, NULL, fn, lp);
}
EXPORT int WINAPI EnumFontFamiliesW(HDC h, LPCWSTR name, FONTENUMPROCW fn, LPARAM lp) { return dc_get(h) ? enumerate(name, DEFAULT_CHARSET, TRUE, fn, NULL, lp) : 0; }
EXPORT int WINAPI EnumFontFamiliesA(HDC h, LPCSTR name, FONTENUMPROCA fn, LPARAM lp)
{
	AUTOFREE WCHAR *w = name ? wide_of(CP_ACP, name, -1) : NULL;
	return dc_get(h) ? enumerate(w, DEFAULT_CHARSET, TRUE, NULL, fn, lp) : 0;
}
EXPORT int WINAPI EnumFontsW(HDC h, LPCWSTR name, FONTENUMPROCW fn, LPARAM lp) { return EnumFontFamiliesW(h, name, fn, lp); }
EXPORT int WINAPI EnumFontsA(HDC h, LPCSTR name, FONTENUMPROCA fn, LPARAM lp) { return EnumFontFamiliesA(h, name, fn, lp); }

/* ---- fonts a program brings along ------------------------------------------------------------------------------------------------------------- */

/* the faces of one file or piece of memory; `res` owns them */
static int faces_add(struct fontres *res, const void *mem, uint64_t len)
{
	for (int i = 0; i < 64; i++) {
		void *f = ff->face_open(NULL, i, mem, len);
		if (!f) break;
		struct face *c = face_new(NULL, i);
		struct face **l = c ? mem_grow(res->face, (res->n + 1) * sizeof *l) : NULL;
		if (!l) { ff->face_close(f); break; }
		res->face = l;
		l[res->n++] = c;
		c->f = f;
		c->mem = mem;
		c->len = len;
		c->own = res;
		ff->face_metrics(f, &c->m);
		c->havem = TRUE;
		c->weight = c->m.weight;
		c->italic = c->m.italic;
		c->fixed = c->m.fixed;
		memcpy(c->charsets, c->m.charsets, sizeof c->charsets);
		if (!c->charsets[0]) c->charsets[0] = 1;
		c->avg = average(c);
		uint16_t w[LF_FULLFACESIZE];
		static const struct { int id, max; size_t at; } nm[] = { { 1, LF_FACESIZE, offsetof(struct face, family) }, { 2, LF_FACESIZE, offsetof(struct face, style) }, { 4, LF_FULLFACESIZE, offsetof(struct face, full) } };
		for (int k = 0; k < COUNT(nm); k++) {
			int n = min(ff->face_names(f, nm[k].id, w, nm[k].max - 1), nm[k].max - 1);
			memcpy((char *)c + nm[k].at, w, n * 2);
		}
		face_put(c, TRUE);
		if (c->full[0] && !family_find(c->full)) family_put(family_make(c->full, TRUE), c, TRUE);
		/* a file with one face answers for every number */
		if (len < 12 || memcmp(mem, "ttcf", 4)) break;
	}
	return res->n;
}

static void cache_drop(void)
{
	/* a name may mean another font now */
	for (int i = 0; i < COUNT(cache); i++) for (struct rfont *r = cache[i]; r; r = r->next) r->lf.lfFaceName[0] = 0xffff;
	trim(0);
}

static int res_add(const WCHAR *file, DWORD flags)
{
	int n = 0;
	if (!file || !fonts()) return 0;
	font_lock();
	for (struct fontres *r = added; r; r = r->next) if (r->file && !_wcsicmp(r->file, file) && r->flags == flags) { r->refs++; n = r->n; }
	font_unlock();
	if (n) return n;
	HANDLE f = CreateFileW(file, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	if (f == INVALID_HANDLE_VALUE) return 0;
	LARGE_INTEGER size;
	HANDLE map = GetFileSizeEx(f, &size) && size.QuadPart ? CreateFileMappingW(f, NULL, PAGE_READONLY, 0, 0, NULL) : NULL;
	void *p = map ? MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0) : NULL;
	CloseHandle(f);
	if (map) CloseHandle(map);
	struct fontres *r = p ? mem_get(sizeof *r) : NULL;
	if (!r) return 0;
	font_lock();
	r->file = wcs_dup(file);
	r->flags = flags;
	r->refs = 1;
	r->data = p;
	n = faces_add(r, p, size.QuadPart);
	if (n) { r->next = added; added = r; cache_drop(); }
	font_unlock();
	if (!n) { UnmapViewOfFile(p); mem_put(r->file); mem_put(r); }
	return n;
}

static void res_forget(struct fontres *r)
{
	/* the faces stay for fonts still in use, only their names go */
	for (int k = 0; k < r->n; k++) for (int i = 0; i < nfamily; i++) {
		struct family *f = order[i];
		for (int j = 0; j < f->n; j++) if (f->face[j] == r->face[k]) { memmove(f->face + j, f->face + j + 1, (f->n - j - 1) * sizeof *f->face); f->n--; j--; }
	}
	cache_drop();
}
static BOOL res_remove(const WCHAR *file, DWORD flags)
{
	BOOL ok = FALSE;
	if (!file || !fonts()) return FALSE;
	font_lock();
	for (struct fontres **p = &added; *p && !ok; p = &(*p)->next) {
		struct fontres *r = *p;
		if (!r->file || _wcsicmp(r->file, file) || r->flags != flags) continue;
		ok = TRUE;
		if (--r->refs) break;
		*p = r->next;
		res_forget(r);
		break;
	}
	font_unlock();
	return ok;
}
EXPORT int WINAPI AddFontResourceExW(LPCWSTR f, DWORD fl, PVOID x) { UNUSED(x); return res_add(f, fl); }
EXPORT int WINAPI AddFontResourceW(LPCWSTR f) { return res_add(f, 0); }
EXPORT WINBOOL WINAPI RemoveFontResourceExW(LPCWSTR f, DWORD fl, PVOID x) { UNUSED(x); return res_remove(f, fl); }
EXPORT WINBOOL WINAPI RemoveFontResourceW(LPCWSTR f) { return res_remove(f, 0); }
EXPORT int WINAPI AddFontResourceExA(LPCSTR f, DWORD fl, PVOID x) { AUTOFREE WCHAR *w = f ? wide_of(CP_ACP, f, -1) : NULL; UNUSED(x); return res_add(w, fl); }
EXPORT int WINAPI AddFontResourceA(LPCSTR f) { return AddFontResourceExA(f, 0, NULL); }
EXPORT WINBOOL WINAPI RemoveFontResourceExA(LPCSTR f, DWORD fl, PVOID x) { AUTOFREE WCHAR *w = f ? wide_of(CP_ACP, f, -1) : NULL; UNUSED(x); return res_remove(w, fl); }
EXPORT WINBOOL WINAPI RemoveFontResourceA(LPCSTR f) { return RemoveFontResourceExA(f, 0, NULL); }

EXPORT HANDLE WINAPI AddFontMemResourceEx(PVOID mem, DWORD len, PVOID x, DWORD *count)
{
	static LONG serial;
	UNUSED(x);
	if (count) *count = 0;
	if (!mem || !len || !fonts()) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
	struct fontres *r = mem_get(sizeof *r);
	void *p = r ? mem_raw(len) : NULL;
	if (!p) { mem_put(r); return NULL; }
	memcpy(p, mem, len);
	r->data = p;
	r->refs = 1;
	r->mem = (HANDLE)(ULONG_PTR)(0x0a000000 + InterlockedIncrement(&serial));
	font_lock();
	int n = faces_add(r, p, len);
	if (n) { r->next = added; added = r; cache_drop(); }
	font_unlock();
	if (!n) { mem_put(p); mem_put(r); return NULL; }
	if (count) *count = n;
	return r->mem;
}
EXPORT WINBOOL WINAPI RemoveFontMemResourceEx(HANDLE h)
{
	BOOL ok = FALSE;
	if (!h || !fonts()) return FALSE;
	font_lock();
	for (struct fontres **p = &added; *p; p = &(*p)->next) if ((*p)->mem == h) { struct fontres *r = *p; *p = r->next; res_forget(r); ok = TRUE; break; }
	font_unlock();
	return ok;
}
EXPORT WINBOOL WINAPI CreateScalableFontResourceW(DWORD a, LPCWSTR b, LPCWSTR c, LPCWSTR d) { UNUSED(a); UNUSED(b); UNUSED(c); UNUSED(d); SetLastError(ERROR_NOT_SUPPORTED); return FALSE; }
EXPORT WINBOOL WINAPI CreateScalableFontResourceA(DWORD a, LPCSTR b, LPCSTR c, LPCSTR d) { UNUSED(a); UNUSED(b); UNUSED(c); UNUSED(d); SetLastError(ERROR_NOT_SUPPORTED); return FALSE; }
EXPORT WINBOOL WINAPI GetRasterizerCaps(LPRASTERIZER_STATUS s, UINT n)
{
	RASTERIZER_STATUS r = { sizeof r, TT_AVAILABLE | TT_ENABLED, GetUserDefaultLangID() };
	if (!s || !n) return FALSE;
	memcpy(s, &r, min(n, sizeof r));
	return TRUE;
}
EXPORT WINBOOL WINAPI GetAspectRatioFilterEx(HDC h, LPSIZE s) { UNUSED(h); *s = (SIZE){ 0, 0 }; return TRUE; }

/* what DllMain does for this file */
void fonts_init(void) { InitializeCriticalSection(&lock); }
void *font_sized(const struct face *c, int32_t px, int32_t py, const int32_t *m, uint32_t flags) { return ff->size_open(c->f, px, py, m, flags); }
