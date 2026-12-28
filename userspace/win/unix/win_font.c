/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * win_font.c: font files for gdi32.dll. fontconfig knows which there are,
 * FreeType reads and draws them. gdi32 decides which one a program gets.
 */
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_TRUETYPE_TABLES_H
#include FT_TRUETYPE_TAGS_H
#include FT_SFNT_NAMES_H
#include FT_GLYPH_H
#include FT_OUTLINE_H
#include FT_SIZES_H
#include FT_LCD_FILTER_H
#include <fontconfig/fontconfig.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "rxgui.h"

/* FreeType wants one thread at a time for a face and for making faces */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static FT_Library ft;

struct face { FT_Face f; int symbol; };

struct block { struct block *next; size_t used, size; uint8_t d[]; };
struct size {
	struct face *face;
	FT_Size sz;
	FT_Matrix m;
	int turned, load, boldx;
	FT_Render_Mode mode;
	uint32_t flags;
	struct block *mem;
};

static void *keep(struct size *s, size_t n)
{
	struct block *b = s->mem;
	n = (n + 7) & ~(size_t)7;
	if (!b || b->size - b->used < n) {
		size_t size = n > 8192 ? n : 16384 - sizeof *b;
		b = malloc(sizeof *b + size);
		if (!b) return NULL;
		b->used = 0;
		b->size = size;
		if (n > 8192 && s->mem) { b->next = s->mem->next; s->mem->next = b; } else { b->next = s->mem; s->mem = b; }
	}
	void *p = b->d + b->used;
	b->used += n;
	return p;
}

/* ---- which fonts there are ------------------------------------------------------------- */

/* languages that stand for a Windows code page: its bit in ulCodePageRange */
static const struct { const char *lang; int bit; } lang_bit[] = {
	{ "en", 0 }, { "de", 0 }, { "fr", 0 }, { "pl", 1 }, { "cs", 1 }, { "ru", 2 }, { "el", 3 }, { "tr", 4 }, { "he", 5 }, { "ar", 6 }, { "lv", 7 }, { "vi", 8 },
	{ "th", 16 }, { "ja", 17 }, { "zh-cn", 18 }, { "ko", 19 }, { "zh-tw", 20 },
};

static int weight_of(int fc) { double w = FcWeightToOpenTypeDouble(fc); return w < 1 ? 400 : (int)(w + 0.5); }

/* the value of a property in the wanted language; which: 0 the first, 1 the last of them */
static const char *named(FcPattern *p, const char *prop, const char *langprop, const char *lang, int last)
{
	FcChar8 *v, *l;
	const char *found = NULL;
	for (int i = 0; FcPatternGetString(p, prop, i, &v) == FcResultMatch; i++) {
		if (FcPatternGetString(p, langprop, i, &l) != FcResultMatch) l = (FcChar8 *)"en";
		if (strcmp((char *)l, lang)) continue;
		found = (char *)v;
		if (!last) break;
	}
	return found;
}
static const char *first(FcPattern *p, const char *prop) { FcChar8 *v; return FcPatternGetString(p, prop, 0, &v) == FcResultMatch ? (char *)v : ""; }

static const char *own_lang(void)
{
	static char l[8];
	if (!l[0]) {
		const char *e = getenv("LC_ALL");
		if (!e || !*e) e = getenv("LC_CTYPE");
		if (!e || !*e) e = getenv("LANG");
		int n = 0;
		while (e && n < 7 && e[n] && e[n] != '_' && e[n] != '.' && e[n] != '@') { l[n] = e[n]; n++; }
		if (!n || l[0] == 'C') strcpy(l, "en");
	}
	return l;
}

static int same_face(const rx_fontinfo *x, const rx_fontinfo *y)
{
	int r = strcasecmp(x->family, y->family);
	if (!r) r = x->italic - y->italic;
	if (!r) r = x->weight - y->weight;
	return r;
}
/* the same face can be there in several formats: TrueType and OpenType before the others */
static int old_format(const char *file) { const char *e = strrchr(file, '.'); return !e || (strcasecmp(e, ".ttf") && strcasecmp(e, ".otf") && strcasecmp(e, ".ttc") && strcasecmp(e, ".otc")); }
static int by_name(const void *a, const void *b)
{
	const rx_fontinfo *x = a, *y = b;
	int r = same_face(x, y);
	if (!r) r = old_format(x->file) - old_format(y->file);
	if (!r) r = strcmp(x->file, y->file);
	return r ? r : x->index - y->index;
}

static const rx_fontinfo *f_list(int *count)
{
	static rx_fontinfo *all;
	static int n;
	pthread_mutex_lock(&lock);
	if (!all) {
		FcPattern *pat = FcPatternCreate();
		FcObjectSet *os = FcObjectSetBuild(FC_FAMILY, FC_FAMILYLANG, FC_STYLE, FC_STYLELANG, FC_FULLNAME, FC_FULLNAMELANG, FC_FILE, FC_INDEX, FC_WEIGHT, FC_SLANT, FC_SPACING,
			FC_LANG, FC_VARIABLE, (char *)NULL);
		FcPatternAddBool(pat, FC_SCALABLE, FcTrue);
		FcFontSet *fs = FcFontList(NULL, pat, os);
		all = calloc(fs ? fs->nfont + 1 : 1, sizeof *all);
		for (int i = 0; all && fs && i < fs->nfont; i++) {
			FcPattern *p = fs->fonts[i];
			rx_fontinfo *o = &all[n];
			FcBool var = FcFalse;
			int v;
			/* of a variable font take the instances its maker named */
			if (FcPatternGetBool(p, FC_VARIABLE, 0, &var) == FcResultMatch && var) continue;
			o->file = first(p, FC_FILE);
			if (!*o->file) continue;
			o->family = named(p, FC_FAMILY, FC_FAMILYLANG, "en", 1);
			o->group = named(p, FC_FAMILY, FC_FAMILYLANG, "en", 0);
			if (!o->family) o->family = first(p, FC_FAMILY);
			if (o->group && !strcmp(o->group, o->family)) o->group = NULL;
			o->style = named(p, FC_STYLE, FC_STYLELANG, "en", 0);
			if (!o->style) o->style = first(p, FC_STYLE);
			o->fullname = named(p, FC_FULLNAME, FC_FULLNAMELANG, "en", 0);
			if (!o->fullname) o->fullname = first(p, FC_FULLNAME);
			if (strcmp(own_lang(), "en")) o->local = named(p, FC_FAMILY, FC_FAMILYLANG, own_lang(), 1);
			if (FcPatternGetInteger(p, FC_INDEX, 0, &v) == FcResultMatch) o->index = v;
			o->weight = FcPatternGetInteger(p, FC_WEIGHT, 0, &v) == FcResultMatch ? weight_of(v) : 400;
			o->italic = FcPatternGetInteger(p, FC_SLANT, 0, &v) == FcResultMatch && v != FC_SLANT_ROMAN;
			o->fixed = FcPatternGetInteger(p, FC_SPACING, 0, &v) == FcResultMatch && v >= FC_DUAL;
			FcLangSet *ls;
			if (FcPatternGetLangSet(p, FC_LANG, 0, &ls) == FcResultMatch) {
				uint32_t got = 0, miss = 0;
				for (size_t k = 0; k < sizeof lang_bit / sizeof *lang_bit; k++)
					if (FcLangSetHasLang(ls, (FcChar8 *)lang_bit[k].lang) == FcLangEqual) got |= 1u << lang_bit[k].bit; else miss |= 1u << lang_bit[k].bit;
				o->charsets[0] = got & ~miss;
			}
			n++;
		}
		/* the strings live in the set: it stays */
		if (all) {
			int k = 0;
			qsort(all, n, sizeof *all, by_name);
			for (int i = 0; i < n; i++) if (!i || same_face(&all[i], &all[k - 1]) || !(old_format(all[i].file) || strcmp(all[i].style, all[k - 1].style) == 0)) all[k++] = all[i];
			n = k;
		}
		FcObjectSetDestroy(os);
		FcPatternDestroy(pat);
	}
	*count = n;
	pthread_mutex_unlock(&lock);
	return all;
}

static int f_match(const char *family, int weight, int italic, int fixed, uint32_t ch, const char **file, int *index)
{
	static struct held { struct held *next; char s[]; } *names;
	FcPattern *p = FcPatternCreate();
	FcResult res;
	int ok = 0;
	if (family && *family) FcPatternAddString(p, FC_FAMILY, (const FcChar8 *)family);
	if (fixed) FcPatternAddString(p, FC_FAMILY, (const FcChar8 *)"monospace");
	FcPatternAddDouble(p, FC_WEIGHT, FcWeightFromOpenTypeDouble(weight ? weight : 400));
	FcPatternAddInteger(p, FC_SLANT, italic ? FC_SLANT_ITALIC : FC_SLANT_ROMAN);
	FcPatternAddBool(p, FC_SCALABLE, FcTrue);
	FcPatternAddBool(p, FC_COLOR, FcFalse);
	if (ch) {
		FcCharSet *cs = FcCharSetCreate();
		FcCharSetAddChar(cs, ch);
		FcPatternAddCharSet(p, FC_CHARSET, cs);
		FcCharSetDestroy(cs);
	}
	FcConfigSubstitute(NULL, p, FcMatchPattern);
	FcDefaultSubstitute(p);
	FcPattern *m = FcFontMatch(NULL, p, &res);
	if (m) {
		FcChar8 *f;
		FcCharSet *cs;
		FcBool sc = FcTrue, col = FcFalse;
		int i = 0;
		ok = FcPatternGetString(m, FC_FILE, 0, &f) == FcResultMatch;
		if (ch) ok = ok && FcPatternGetCharSet(m, FC_CHARSET, 0, &cs) == FcResultMatch && FcCharSetHasChar(cs, ch);
		FcPatternGetBool(m, FC_SCALABLE, 0, &sc);
		FcPatternGetBool(m, FC_COLOR, 0, &col);
		if (!sc || col) ok = 0;
		if (ok) {
			FcPatternGetInteger(m, FC_INDEX, 0, &i);
			pthread_mutex_lock(&lock);
			struct held *h = names;
			while (h && strcmp(h->s, (char *)f)) h = h->next;
			if (!h && (h = malloc(sizeof *h + strlen((char *)f) + 1))) { strcpy(h->s, (char *)f); h->next = names; names = h; }
			pthread_mutex_unlock(&lock);
			ok = h != NULL;
			if (h) *file = h->s;
			*index = i;
		}
		FcPatternDestroy(m);
	}
	FcPatternDestroy(p);
	return ok;
}

/* ---- metrics: from the tables, whether the face is open or not ----------------------------------- */

struct reader { FT_Face f; int fd; struct { uint32_t tag, off, len; } dir[64]; int n; };

static uint32_t be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
static int u16(const uint8_t *p) { return p[0] << 8 | p[1]; }
static int s16(const uint8_t *p) { return (int16_t)(p[0] << 8 | p[1]); }

/* what is there of the table's first n bytes; the rest is 0 */
static int table(struct reader *r, uint32_t tag, uint8_t *b, int n)
{
	memset(b, 0, n);
	if (r->f) {
		FT_ULong len = 0;
		if (FT_Load_Sfnt_Table(r->f, tag, 0, NULL, &len) || !len) return 0;
		if (len > (FT_ULong)n) len = n;
		return FT_Load_Sfnt_Table(r->f, tag, 0, b, &len) ? 0 : (int)len;
	}
	for (int i = 0; i < r->n; i++) if (r->dir[i].tag == tag) {
		ssize_t k = pread(r->fd, b, (uint32_t)n < r->dir[i].len ? (size_t)n : r->dir[i].len, r->dir[i].off);
		return k < 0 ? 0 : (int)k;
	}
	return 0;
}

static void read_metrics(struct reader *r, rx_facemetrics *m)
{
	uint8_t b[128];
	memset(m, 0, sizeof *m);
	m->upem = 1000;
	if (table(r, TTAG_head, b, 54) >= 54) {
		m->upem = u16(b + 18) ? u16(b + 18) : 1000;
		for (int i = 0; i < 4; i++) m->bbox[i] = s16(b + 36 + 2 * i);
		m->macstyle = u16(b + 44);
	}
	if (table(r, TTAG_hhea, b, 36) >= 36) {
		m->ascent = s16(b + 4);
		m->descent = -s16(b + 6);
		m->linegap = s16(b + 8);
		m->maxwidth = u16(b + 10);
	}
	if (table(r, TTAG_maxp, b, 6) >= 6) m->glyphs = u16(b + 4);
	if (table(r, TTAG_post, b, 32) >= 16) {
		m->slant = (int)(((int64_t)(int32_t)be32(b + 4) * 10) / 65536);
		m->underpos = s16(b + 8);
		m->underthick = s16(b + 10);
		m->fixed = be32(b + 12) != 0;
	}
	m->cff = table(r, FT_MAKE_TAG('C', 'F', 'F', ' '), b, 4) == 4 || table(r, FT_MAKE_TAG('C', 'F', 'F', '2'), b, 4) == 4;
	m->truetype = !m->cff && table(r, TTAG_glyf, b, 4) > 0;
	int n = table(r, TTAG_OS2, b, 96);
	if (n >= 68) {
		m->avgwidth = s16(b + 2);
		m->weight = u16(b + 4);
		m->fstype = u16(b + 8);
		m->subx = s16(b + 10); m->suby = s16(b + 12); m->subox = s16(b + 14); m->suboy = s16(b + 16);
		m->supx = s16(b + 18); m->supy = s16(b + 20); m->supox = s16(b + 22); m->supoy = s16(b + 24);
		m->strikethick = s16(b + 26);
		m->strikepos = s16(b + 28);
		m->familyclass = u16(b + 30);
		memcpy(m->panose, b + 32, 10);
		for (int i = 0; i < 4; i++) m->unicodes[i] = be32(b + 42 + 4 * i);
		memcpy(m->vendor, b + 58, 4);
		m->fsselection = u16(b + 62);
		m->first = u16(b + 64);
		m->last = u16(b + 66);
	}
	if (n >= 78) {
		m->typoascent = s16(b + 68);
		m->typodescent = -s16(b + 70);
		m->typolinegap = s16(b + 72);
		m->winascent = u16(b + 74);
		m->windescent = u16(b + 76);
	}
	if (n >= 86) { m->charsets[0] = be32(b + 78); m->charsets[1] = be32(b + 82); m->symbol = m->charsets[0] >> 31; }
	if (n >= 96) { m->xheight = s16(b + 86); m->capheight = s16(b + 88); m->dflt = u16(b + 90); m->brk = u16(b + 92); }
	m->italic = (m->fsselection & 1) || (m->macstyle & 2);
}

/* what old and odd fonts leave out */
static void complete(rx_facemetrics *m, FT_Face f)
{
	if (f && !FT_IS_SFNT(f)) {
		m->upem = f->units_per_EM ? f->units_per_EM : 1000;
		m->ascent = f->ascender;
		m->descent = -f->descender;
		m->maxwidth = f->max_advance_width;
		m->glyphs = f->num_glyphs;
		m->bbox[0] = f->bbox.xMin; m->bbox[1] = f->bbox.yMin; m->bbox[2] = f->bbox.xMax; m->bbox[3] = f->bbox.yMax;
		m->underpos = f->underline_position;
		m->underthick = f->underline_thickness;
		m->fixed = FT_IS_FIXED_WIDTH(f) != 0;
		m->italic = (f->style_flags & FT_STYLE_FLAG_ITALIC) != 0;
		m->weight = f->style_flags & FT_STYLE_FLAG_BOLD ? 700 : 400;
	}
	if (m->ascent <= 0 && m->descent <= 0) { m->ascent = m->typoascent ? m->typoascent : m->winascent; m->descent = m->typoascent ? m->typodescent : m->windescent; }
	if (m->ascent <= 0 && m->descent <= 0) { m->ascent = m->bbox[3] > 0 ? m->bbox[3] : m->upem * 4 / 5; m->descent = m->bbox[1] < 0 ? -m->bbox[1] : m->upem / 5; }
	if (m->winascent <= 0 && m->windescent <= 0) { m->winascent = m->ascent; m->windescent = m->descent; }
	if (!m->typoascent) { m->typoascent = m->ascent; m->typodescent = m->descent; m->typolinegap = m->linegap; }
	if (!m->weight) m->weight = m->macstyle & 1 ? 700 : 400;
	if (m->weight < 10) m->weight *= 100;
	if (!m->maxwidth) m->maxwidth = m->upem;
	if (!m->avgwidth) m->avgwidth = m->upem / 2;
	if (!m->underthick) m->underthick = m->upem / 20;
	if (!m->underpos) m->underpos = -m->upem / 10;
	if (!m->strikethick) m->strikethick = m->underthick;
	if (!m->strikepos) m->strikepos = m->upem * 26 / 100;
	if (!m->xheight) m->xheight = m->upem / 2;
	if (!m->capheight) m->capheight = m->upem * 7 / 10;
	if (!m->last) { m->first = 32; m->last = 0xfffc; }
	if (!m->brk) m->brk = 32;
}

static int f_brief(const char *file, int index, rx_facemetrics *m)
{
	struct reader r = { .fd = open(file, O_RDONLY | O_CLOEXEC) };
	uint8_t b[12 + 64 * 16];
	uint32_t at = 0;
	int ok = 0;
	if (r.fd < 0) return 0;
	ssize_t n = pread(r.fd, b, sizeof b, 0);
	if (n >= 16 && be32(b) == TTAG_ttcf) {
		uint8_t o[4];
		uint32_t k = index & 0xffff;
		n = k < be32(b + 8) && pread(r.fd, o, 4, 12 + 4 * (off_t)k) == 4 ? pread(r.fd, b, sizeof b, at = be32(o)) : 0;
	}
	if (n >= 12 && (be32(b) == 0x10000 || be32(b) == TTAG_OTTO || be32(b) == TTAG_true)) {
		int t = u16(b + 4);
		for (int i = 0; i < t && i < 64 && 12 + 16 * i + 16 <= n; i++) {
			r.dir[r.n].tag = be32(b + 12 + 16 * i);
			r.dir[r.n].off = be32(b + 12 + 16 * i + 8);
			r.dir[r.n++].len = be32(b + 12 + 16 * i + 12);
		}
		read_metrics(&r, m);
		complete(m, NULL);
		ok = 1;
	}
	close(r.fd);
	if (!ok) {
		FT_Face f;
		pthread_mutex_lock(&lock);
		if (ft && !FT_New_Face(ft, file, index, &f)) {
			struct reader q = { .f = f };
			read_metrics(&q, m);
			complete(m, f);
			FT_Done_Face(f);
			ok = 1;
		}
		pthread_mutex_unlock(&lock);
	}
	return ok;
}

/* ---- faces ------------------------------------------------------------------------------------- */

static void *f_face_open(const char *file, int index, const void *mem, uint64_t len)
{
	struct face *o = calloc(1, sizeof *o);
	if (!o) return NULL;
	pthread_mutex_lock(&lock);
	int e = !ft ? 1 : mem ? FT_New_Memory_Face(ft, mem, len, index, &o->f) : FT_New_Face(ft, file, index, &o->f);
	if (!e && !FT_IS_SCALABLE(o->f)) { FT_Done_Face(o->f); e = 1; }
	if (!e) {
		/* a symbol font has its characters at U+F000 */
		if (FT_Select_Charmap(o->f, FT_ENCODING_UNICODE)) {
			if (!FT_Select_Charmap(o->f, FT_ENCODING_MS_SYMBOL)) o->symbol = 1;
			else if (o->f->num_charmaps) FT_Set_Charmap(o->f, o->f->charmaps[0]);
		}
		FT_CharMap sym = NULL;
		for (int i = 0; i < o->f->num_charmaps; i++) if (o->f->charmaps[i]->platform_id == 3 && o->f->charmaps[i]->encoding_id == 0) sym = o->f->charmaps[i];
		if (sym) { int uni = 0; for (int i = 0; i < o->f->num_charmaps; i++) uni |= o->f->charmaps[i]->platform_id == 3 && (o->f->charmaps[i]->encoding_id == 1 || o->f->charmaps[i]->encoding_id == 10);
			if (!uni && !FT_Set_Charmap(o->f, sym)) o->symbol = 1; }
	}
	pthread_mutex_unlock(&lock);
	if (e) { free(o); return NULL; }
	return o;
}

static void f_face_close(void *v)
{
	struct face *o = v;
	if (!o) return;
	pthread_mutex_lock(&lock);
	FT_Done_Face(o->f);
	pthread_mutex_unlock(&lock);
	free(o);
}

static void f_face_metrics(void *v, rx_facemetrics *m)
{
	struct face *o = v;
	struct reader r = { .f = o->f };
	pthread_mutex_lock(&lock);
	read_metrics(&r, m);
	complete(m, o->f);
	if (o->symbol) m->symbol = 1;
	pthread_mutex_unlock(&lock);
}

static uint32_t glyph_of(struct face *o, uint32_t ch)
{
	uint32_t g = o->symbol && ch < 0x100 ? FT_Get_Char_Index(o->f, 0xf000 | ch) : 0;
	return g ? g : FT_Get_Char_Index(o->f, ch);
}
static uint32_t f_face_glyph(void *v, uint32_t ch)
{
	pthread_mutex_lock(&lock);
	uint32_t g = glyph_of(v, ch);
	pthread_mutex_unlock(&lock);
	return g;
}

static uint32_t f_face_chars(void *v, uint32_t (*ranges)[2], uint32_t max)
{
	struct face *o = v;
	FT_UInt g;
	uint32_t n = 0, from = 0, to = 0;
	pthread_mutex_lock(&lock);
	FT_ULong c = FT_Get_First_Char(o->f, &g);
	while (g) {
		if (n && c == to + 1) to = c;
		else {
			if (n && n <= max) { ranges[n - 1][0] = from; ranges[n - 1][1] = to; }
			from = to = c;
			n++;
		}
		c = FT_Get_Next_Char(o->f, c, &g);
	}
	if (n && n <= max) { ranges[n - 1][0] = from; ranges[n - 1][1] = to; }
	pthread_mutex_unlock(&lock);
	return n;
}

/* the file itself with tag 0; tag as the program gives it: first letter in the lowest byte */
static int64_t f_face_table(void *v, uint32_t tag, uint64_t off, void *buf, uint64_t len)
{
	struct face *o = v;
	FT_ULong all = 0, n = len;
	int64_t r = -1;
	pthread_mutex_lock(&lock);
	if (!FT_Load_Sfnt_Table(o->f, tag ? __builtin_bswap32(tag) : 0, 0, NULL, &all) && all) {
		if (!buf) r = off < all ? (int64_t)(all - off) : -1;
		else if (off < all) {
			if (n > all - off) n = all - off;
			if (n && !FT_Load_Sfnt_Table(o->f, tag ? __builtin_bswap32(tag) : 0, off, buf, &n)) r = n;
		}
	}
	pthread_mutex_unlock(&lock);
	return r;
}

static int f_face_kern(void *v, int32_t (*pairs)[3], int max)
{
	struct face *o = v;
	FT_ULong len = 0;
	int count = 0;
	uint8_t *b = NULL;
	pthread_mutex_lock(&lock);
	if (!FT_Load_Sfnt_Table(o->f, TTAG_kern, 0, NULL, &len) && len > 4 && (b = malloc(len)) && FT_Load_Sfnt_Table(o->f, TTAG_kern, 0, b, &len)) { free(b); b = NULL; }
	pthread_mutex_unlock(&lock);
	if (!b) return 0;
	if (u16(b) == 0) {
		FT_ULong at = 4;
		for (int t = u16(b + 2); t > 0 && at + 14 <= len; t--) {
			int size = u16(b + at + 2), cover = u16(b + at + 4), n = u16(b + at + 6);
			/* horizontal kerning values, pairs in order */
			if ((cover & 7) == 1 && cover >> 8 == 0)
				for (int i = 0; i < n && at + 14 + 6 * (FT_ULong)i + 6 <= len; i++, count++) if (count < max) {
					const uint8_t *q = b + at + 14 + 6 * i;
					pairs[count][0] = u16(q); pairs[count][1] = u16(q + 2); pairs[count][2] = s16(q + 4);
				}
			at += size ? size : 14 + 6 * n;
		}
	}
	free(b);
	return count;
}

static int f_face_names(void *v, int id, uint16_t *out, int max)
{
	struct face *o = v;
	FT_SfntName nm, best = { 0 };
	int score = 0, n = 0;
	pthread_mutex_lock(&lock);
	for (FT_UInt i = 0; i < FT_Get_Sfnt_Name_Count(o->f); i++) {
		if (FT_Get_Sfnt_Name(o->f, i, &nm) || nm.name_id != id) continue;
		int s = nm.platform_id == 3 && (nm.encoding_id == 1 || nm.encoding_id == 0 || nm.encoding_id == 10) ? nm.language_id == 0x409 ? 4 : 2 : nm.platform_id == 0 ? 3 : nm.platform_id == 1 && !nm.encoding_id ? 1 : 0;
		if (s > score) { score = s; best = nm; }
	}
	if (score > 1) for (FT_UInt i = 0; i + 1 < best.string_len; i += 2, n++) { if (n < max) out[n] = u16(best.string + i); }
	else if (score) for (FT_UInt i = 0; i < best.string_len; i++, n++) { if (n < max) out[n] = best.string[i]; }
	else {
		const char *s = id == 1 ? o->f->family_name : id == 2 ? o->f->style_name : NULL;
		for (; s && *s; s++, n++) if (n < max) out[n] = (unsigned char)*s;
	}
	pthread_mutex_unlock(&lock);
	return n;
}

/* ---- one size ---------------------------------------------------------------------------------------- */

static int hintstyle = FC_HINT_FULL, smooth = 1;

static void *f_size_open(void *v, int32_t px, int32_t py, const int32_t *m, uint32_t flags)
{
	struct size *s = calloc(1, sizeof *s);
	if (!s) return NULL;
	s->face = v;
	s->flags = flags;
	s->m = (FT_Matrix){ 0x10000, 0, 0, 0x10000 };
	if (flags & RXF_ITALIC) s->m.xy = 0x5700;               /* 18.8 degrees, as slanted fonts on Windows */
	if (m) {
		FT_Matrix t = { m[0], m[1], m[2], m[3] };
		s->turned = 1;
		FT_Matrix_Multiply(&t, &s->m);
	}
	if (flags & RXF_BOLD) s->boldx = 64 * (1 + (px >> 6) / 50);
	int nohint = (flags & RXF_NOHINT) || m || hintstyle == FC_HINT_NONE;
	s->mode = flags & RXF_MONO ? FT_RENDER_MODE_MONO : flags & RXF_LCD ? FT_RENDER_MODE_LCD : FT_RENDER_MODE_NORMAL;
	s->load = FT_LOAD_NO_BITMAP | FT_LOAD_IGNORE_GLOBAL_ADVANCE_WIDTH | (nohint && !(flags & RXF_MONO && !m) ? FT_LOAD_NO_HINTING : flags & RXF_MONO ? FT_LOAD_TARGET_MONO : hintstyle == FC_HINT_SLIGHT ? FT_LOAD_TARGET_LIGHT : FT_LOAD_TARGET_NORMAL);
	pthread_mutex_lock(&lock);
	int e = FT_New_Size(s->face->f, &s->sz);
	if (!e) {
		FT_Activate_Size(s->sz);
		e = FT_Set_Char_Size(s->face->f, px, py, 72, 72);
		if (e) FT_Done_Size(s->sz);
	}
	pthread_mutex_unlock(&lock);
	if (e) { free(s); return NULL; }
	return s;
}

static void f_size_close(void *v)
{
	struct size *s = v;
	if (!s) return;
	pthread_mutex_lock(&lock);
	FT_Done_Size(s->sz);
	pthread_mutex_unlock(&lock);
	while (s->mem) { struct block *b = s->mem; s->mem = b->next; free(b); }
	free(s);
}

/* the outline as the program asked for it, before the matrix; and its measures */
static int load(struct size *s, uint32_t gid, rx_glyph *o)
{
	FT_Face f = s->face->f;
	FT_BBox b;
	if (f->size != s->sz && FT_Activate_Size(s->sz)) return 0;
	if (FT_Load_Glyph(f, gid, s->load)) return 0;
	FT_GlyphSlot g = f->glyph;
	if (g->format != FT_GLYPH_FORMAT_OUTLINE) return 0;
	/* advances come in whole pixels; black and white text follows the hinted advance, smooth text the designed one */
	int adv = s->mode == FT_RENDER_MODE_MONO && !(s->load & FT_LOAD_NO_HINTING) ? (int)((g->advance.x + 32) >> 6) : (int)((g->linearHoriAdvance + 0x8000) >> 16);
	if (s->boldx && g->outline.n_points) { FT_Outline_EmboldenXY(&g->outline, s->boldx, 0); if (!FT_IS_FIXED_WIDTH(f)) adv += s->boldx >> 6; }
	if (o) {
		FT_Outline_Get_CBox(&g->outline, &b);
		o->advance = adv;
		if (g->outline.n_points) {
			o->lsb = (int)(b.xMin >> 6);
			o->bw = (int)((b.xMax + 63) >> 6) - o->lsb;
		} else { o->lsb = 0; o->bw = 0; }
		FT_Vector a = { s->turned ? (FT_Pos)((g->linearHoriAdvance + 512) >> 10) + (s->boldx && !FT_IS_FIXED_WIDTH(f) ? s->boldx : 0) : (FT_Pos)adv * 64, 0 };
		if (s->turned) FT_Vector_Transform(&a, &s->m);
		o->advx = a.x;
		o->advy = a.y;
	}
	if ((s->turned || (s->flags & RXF_ITALIC)) && g->outline.n_points) FT_Outline_Transform(&g->outline, &s->m);
	return 1;
}

static int f_glyph(void *v, uint32_t gid, rx_glyph *o)
{
	struct size *s = v;
	memset(o, 0, sizeof *o);
	pthread_mutex_lock(&lock);
	int ok = load(s, gid, o);
	FT_GlyphSlot g = s->face->f->glyph;
	if (ok && g->outline.n_points && !FT_Render_Glyph(g, s->mode)) {
		const FT_Bitmap *b = &g->bitmap;
		int bytes = s->mode == FT_RENDER_MODE_MONO ? (b->width + 7) / 8 : b->width;
		o->left = g->bitmap_left;
		o->top = g->bitmap_top;
		o->w = s->mode == FT_RENDER_MODE_LCD ? b->width / 3 : b->width;
		o->h = b->rows;
		o->pitch = bytes;
		if (o->w && o->h && (o->bits = keep(s, (size_t)bytes * b->rows)))
			for (unsigned y = 0; y < b->rows; y++) memcpy(o->bits + (size_t)y * bytes, b->buffer + (ptrdiff_t)y * b->pitch, bytes);
		if (!o->bits) o->w = o->h = 0;
	}
	pthread_mutex_unlock(&lock);
	return ok;
}

static int f_glyph_width(void *v, uint32_t gid, int32_t *advance, int32_t *lsb, int32_t *bw)
{
	rx_glyph g;
	pthread_mutex_lock(&lock);
	int ok = load(v, gid, &g);
	pthread_mutex_unlock(&lock);
	if (!ok) return 0;
	*advance = g.advance;
	if (lsb) *lsb = g.lsb;
	if (bw) *bw = g.bw;
	return 1;
}

static int f_outline(void *v, uint32_t gid, rx_pt26 *pt, uint8_t *tag, int32_t *ends, int maxpt, int maxends, int *nends)
{
	struct size *s = v;
	int n = -1;
	pthread_mutex_lock(&lock);
	if (load(s, gid, NULL)) {
		const FT_Outline *o = &s->face->f->glyph->outline;
		n = o->n_points;
		for (int i = 0; i < n && i < maxpt; i++) {
			pt[i] = (rx_pt26){ (int32_t)o->points[i].x, (int32_t)o->points[i].y };
			tag[i] = FT_CURVE_TAG(o->tags[i]) == FT_CURVE_TAG_ON ? 0 : FT_CURVE_TAG(o->tags[i]) == FT_CURVE_TAG_CUBIC ? 2 : 1;
		}
		for (int i = 0; i < o->n_contours && i < maxends; i++) ends[i] = o->contours[i];
		*nends = o->n_contours;
	}
	pthread_mutex_unlock(&lock);
	return n;
}

static int f_smooth(void) { return smooth; }

/* ---- the start --------------------------------------------------------------------------------------------- */

/* how the user wants text drawn on this desktop */
static void ask_style(void)
{
	FcPattern *p = FcPatternCreate(), *m;
	FcResult res;
	FcConfigSubstitute(NULL, p, FcMatchPattern);
	FcDefaultSubstitute(p);
	m = FcFontMatch(NULL, p, &res);
	if (m) {
		FcBool aa = FcTrue, hint = FcTrue;
		int rgba = FC_RGBA_UNKNOWN, style = FC_HINT_FULL, filter = FC_LCD_DEFAULT;
		FcPatternGetBool(m, FC_ANTIALIAS, 0, &aa);
		FcPatternGetBool(m, FC_HINTING, 0, &hint);
		FcPatternGetInteger(m, FC_HINT_STYLE, 0, &style);
		FcPatternGetInteger(m, FC_RGBA, 0, &rgba);
		FcPatternGetInteger(m, FC_LCD_FILTER, 0, &filter);
		smooth = !aa ? 0 : rgba == FC_RGBA_RGB ? 2 : rgba == FC_RGBA_BGR ? 3 : 1;
		hintstyle = hint ? style : FC_HINT_NONE;
		if (smooth > 1) FT_Library_SetLcdFilter(ft, filter == FC_LCD_LIGHT ? FT_LCD_FILTER_LIGHT : filter == FC_LCD_LEGACY ? FT_LCD_FILTER_LEGACY : filter == FC_LCD_NONE ? FT_LCD_FILTER_NONE : FT_LCD_FILTER_DEFAULT);
		FcPatternDestroy(m);
	}
	FcPatternDestroy(p);
}

__attribute__((visibility("default"))) const rx_fonts *rx_fonts_driver(void)
{
	static const rx_fonts t = {
		.size = sizeof t, .list = f_list, .match = f_match, .brief = f_brief, .face_open = f_face_open, .face_close = f_face_close, .face_metrics = f_face_metrics,
		.face_glyph = f_face_glyph, .face_chars = f_face_chars, .face_table = f_face_table, .face_kern = f_face_kern, .face_names = f_face_names, .size_open = f_size_open,
		.size_close = f_size_close, .glyph = f_glyph, .glyph_width = f_glyph_width, .outline = f_outline, .smooth = f_smooth,
	};
	pthread_mutex_lock(&lock);
	if (!ft) {
		if (FT_Init_FreeType(&ft)) ft = NULL;
		else if (FcInit()) ask_style();
	}
	pthread_mutex_unlock(&lock);
	return ft ? &t : NULL;
}
