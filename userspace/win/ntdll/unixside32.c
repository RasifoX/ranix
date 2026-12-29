/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * unixside32.c: how a 32-bit program reaches the desktop. The ELF modules are 64-bit code:
 * winstart calls their functions for us, through its gate, and copies from memory that is
 * out of our reach. What we hand over is below 2 GB, so our pointers are theirs too; what
 * they hand back is turned here into the types of rxgui.h as 32-bit code has them. There is
 * a table for windows and one for fonts; sound, OpenGL and the net's lookups are told that
 * there is nothing yet. Threads come from winstart itself.
 */
#include "ntdll.h"
#include "rxlx.h"
#include "rxgui.h"

#define GATE_UNIX 0x58550000u           /* standin/wow.c */
enum { U_OPEN, U_SYM, U_CALL, U_COPY, U_LENGTH };

BOOL g_unixwant;
const rx_unix_t *g_unix;                /* stays 0: its functions are not ours to call */

BOOL unixside_start(void) { return FALSE; }
void unixside_thread(void) { }
void unixside_thread_end(void) { }

/* what: operation, then its values; the answer has 64 bits */
static LONG64 gate(LONG64 *v)
{
	LONG64 r;
	void *p = v;
	__asm__ volatile("call *%%fs:0xC0" : "=A"(r), "+c"(p) : "a"(GATE_UNIX) : "memory", "cc", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5", "xmm6", "xmm7");
	return r;
}
#define CALL(fn, ...) gate((LONG64[10]){ U_CALL, fn, ##__VA_ARGS__ })
static void copy(void *to, LONG64 from, ULONG n) { if (n) gate((LONG64[]){ U_COPY, (ULONG_PTR)to, from, n }); }

/* a string of theirs, ours to free */
static char *string(LONG64 s)
{
	if (!s) return NULL;
	ULONG n = (ULONG)gate((LONG64[]){ U_LENGTH, s });
	char *p = rx_alloc(n + 1);
	if (p) copy(p, s, n);
	return p;
}

/* ---- windows: rx_gui, its functions by their place ------------------------------------- */

static struct { uint32_t size, kind; LONG64 f[64]; } G;
enum { G_open, G_close, G_wait, G_wake, G_release, G_window, G_change, G_destroy, G_restack, G_activate, G_attention, G_icon, G_shape, G_drag,
	G_buffer, G_buffer_free, G_present, G_capture, G_cursor, G_cursor_named, G_cursor_free, G_cursor_set, G_pointer, G_warp, G_grab, G_ungrab,
	G_raw_input, G_keymap, G_leds, G_text_input, G_monitors, G_modes, G_set_mode, G_gamma, G_dpi, G_managed, G_clip_own, G_clip_reply,
	G_clip_targets, G_clip_get, G_beep, G_child, G_child_place, G_child_free, G_native, G_COUNT };
#define GC(name, ...) CALL(G.f[G_##name], ##__VA_ARGS__)
#define PTR(p) (LONG64)(ULONG_PTR)(p)

typedef struct { uint64_t cookie, owner; uint32_t flags, state; rx_rect r; int32_t minw, minh, maxw, maxh; LONG64 title; uint32_t opacity, noactivate; } wincfg64;
typedef struct { LONG64 bits; int32_t width, height, stride; uint64_t id; } buffer64;
typedef struct { uint32_t type, time; uint64_t cookie; int32_t x, y, a, b; rx_rect r; LONG64 text; } event64;
C_ASSERT(sizeof(wincfg64) == 72 && sizeof(buffer64) == 32 && sizeof(event64) == 56);

static wincfg64 *cfg64(wincfg64 *t, const rx_wincfg *c)
{
	*t = (wincfg64){ c->cookie, c->owner, c->flags, c->state, c->r, c->minw, c->minh, c->maxw, c->maxh, PTR(c->title), c->opacity, c->noactivate };
	return t;
}
static buffer64 *buf64(buffer64 *t, const rx_buffer *b) { *t = (buffer64){ PTR(b->bits), b->width, b->height, b->stride, b->id }; return t; }

static int g_open(const char *app) { return (int)GC(open, PTR(app)); }
static void g_close(void) { GC(close); }
static int g_wait(rx_event *ev, int max, int ms)
{
	event64 e[16];
	int n = (int)GC(wait, PTR(e), max > 16 ? 16 : max, ms);
	for (int i = 0; i < n; i++) {
		ev[i] = (rx_event){ e[i].type, e[i].time, e[i].cookie, e[i].x, e[i].y, e[i].a, e[i].b, e[i].r, string(e[i].text) };
		if (e[i].text) GC(release, e[i].text);
	}
	return n;
}
static void g_wake(void) { GC(wake); }
static void g_release(void *p) { rx_free(p); }        /* what string() and g_clip_get made */
static uint64_t g_window(const rx_wincfg *c) { wincfg64 t; return (uint64_t)GC(window, PTR(cfg64(&t, c))); }
static void g_change(uint64_t w, uint32_t what, const rx_wincfg *c) { wincfg64 t; GC(change, (LONG64)w, what, PTR(cfg64(&t, c))); }
static void g_destroy(uint64_t w) { GC(destroy, (LONG64)w); }
static void g_restack(uint64_t w, uint64_t above, int bottom) { GC(restack, (LONG64)w, (LONG64)above, bottom); }
static void g_activate(uint64_t w) { GC(activate, (LONG64)w); }
static void g_attention(uint64_t w, int on) { GC(attention, (LONG64)w, on); }
static void g_icon(uint64_t w, const uint32_t *p, int x, int y) { GC(icon, (LONG64)w, PTR(p), x, y); }
static void g_shape(uint64_t w, const rx_rect *r, int n) { GC(shape, (LONG64)w, PTR(r), n); }
static void g_drag(uint64_t w, int edge, int x, int y) { GC(drag, (LONG64)w, edge, x, y); }
static int g_buffer(rx_buffer *b, int w, int h)
{
	buffer64 t = { 0 };
	int e = (int)GC(buffer, PTR(&t), w, h);
	if (!e && t.bits >> 32) { GC(buffer_free, PTR(&t)); e = 12; }     /* out of our reach */
	*b = e ? (rx_buffer){ 0 } : (rx_buffer){ (void *)(ULONG_PTR)t.bits, t.width, t.height, t.stride, t.id };
	return e;
}
static void g_buffer_free(rx_buffer *b) { buffer64 t; GC(buffer_free, PTR(buf64(&t, b))); *b = (rx_buffer){ 0 }; }
static int g_present(uint64_t w, const rx_buffer *b, const rx_rect *r, int n) { buffer64 t; return (int)GC(present, (LONG64)w, PTR(buf64(&t, b)), PTR(r), n); }
static int g_capture(const rx_rect *r, uint32_t *p, int stride) { return (int)GC(capture, PTR(r), PTR(p), stride); }
static uint64_t g_cursor(const uint32_t *p, int w, int h, int x, int y) { return (uint64_t)GC(cursor, PTR(p), w, h, x, y); }
static uint64_t g_cursor_named(const char *n) { return (uint64_t)GC(cursor_named, PTR(n)); }
static void g_cursor_free(uint64_t c) { GC(cursor_free, (LONG64)c); }
static void g_cursor_set(uint64_t w, uint64_t c) { GC(cursor_set, (LONG64)w, (LONG64)c); }
static void g_pointer(int *x, int *y, uint32_t *b) { GC(pointer, PTR(x), PTR(y), PTR(b)); }
static void g_warp(int x, int y) { GC(warp, x, y); }
static int g_grab(uint64_t w, const rx_rect *r) { return (int)GC(grab, (LONG64)w, PTR(r)); }
static void g_ungrab(void) { GC(ungrab); }
static void g_raw_input(int on) { GC(raw_input, on); }
static int g_keymap(rx_keymap *k, int group) { return (int)GC(keymap, PTR(k), group); }
static void g_leds(uint32_t *l) { GC(leds, PTR(l)); }
static void g_text_input(uint64_t w, int on, const rx_rect *r) { GC(text_input, (LONG64)w, on, PTR(r)); }
static int g_monitors(rx_monitor *m, int max) { return (int)GC(monitors, PTR(m), max); }
static int g_modes(const char *n, rx_mode *m, int max) { return (int)GC(modes, PTR(n), PTR(m), max); }
static int g_set_mode(const char *n, const rx_mode *m) { return (int)GC(set_mode, PTR(n), PTR(m)); }
static int g_gamma(const char *n, uint16_t *v, int set) { return (int)GC(gamma, PTR(n), PTR(v), set); }
static int g_dpi(void) { return (int)GC(dpi); }
static int g_managed(void) { return (int)GC(managed); }
static int g_clip_own(uint64_t w, const char *const *t, int n)
{
	LONG64 *p = rx_alloc((n + 1) * sizeof *p);
	if (!p) return 0;
	for (int i = 0; i < n; i++) p[i] = PTR(t[i]);
	int r = (int)GC(clip_own, (LONG64)w, PTR(p), n);
	rx_free(p);
	return r;
}
static void g_clip_reply(int req, const void *d, uint64_t n) { GC(clip_reply, req, PTR(d), (LONG64)n); }
static int g_clip_targets(char *b, int n) { return (int)GC(clip_targets, PTR(b), n); }
static int64_t g_clip_get(const char *t, void **d)
{
	LONG64 p = 0, n = GC(clip_get, PTR(t), PTR(&p));
	*d = NULL;
	if (n >= 0 && n < 0x40000000 && (*d = rx_alloc((ULONG)n + 1))) copy(*d, p, (ULONG)n); else n = -1;
	if (p) GC(release, p);
	return n;
}
static void g_beep(void) { GC(beep); }
static uint64_t g_child(uint64_t w, const rx_rect *r, uint32_t v) { return (uint64_t)GC(child, (LONG64)w, PTR(r), v); }
static void g_child_place(uint64_t c, uint64_t w, const rx_rect *r, int on) { GC(child_place, (LONG64)c, (LONG64)w, PTR(r), on); }
static void g_child_free(uint64_t c) { GC(child_free, (LONG64)c); }
static void g_native(uint64_t c, uint64_t *h, void **dpy, char *name, int n, uint32_t *v, uint32_t *depth)
{
	LONG64 d = 0;
	GC(native, (LONG64)c, PTR(h), PTR(&d), PTR(name), n, PTR(v), PTR(depth));
	if (dpy) *dpy = NULL;                   /* of no use to 32-bit code */
}

static rx_gui gui32 = { sizeof gui32, 0, g_open, g_close, g_wait, g_wake, g_release, g_window, g_change, g_destroy, g_restack, g_activate, g_attention,
	g_icon, g_shape, g_drag, g_buffer, g_buffer_free, g_present, g_capture, g_cursor, g_cursor_named, g_cursor_free, g_cursor_set, g_pointer, g_warp,
	g_grab, g_ungrab, g_raw_input, g_keymap, g_leds, g_text_input, g_monitors, g_modes, g_set_mode, g_gamma, g_dpi, g_managed, g_clip_own, g_clip_reply,
	g_clip_targets, g_clip_get, g_beep, g_child, g_child_place, g_child_free, g_native };
C_ASSERT(sizeof(rx_gui) == 8 + 4 * G_COUNT);

/* ---- fonts: rx_fonts --------------------------------------------------------------------- */

static struct { uint32_t size, pad; LONG64 f[32]; } F;
enum { F_list, F_match, F_brief, F_face_open, F_face_close, F_face_metrics, F_face_glyph, F_face_chars, F_face_table, F_face_kern, F_face_names,
	F_size_open, F_size_close, F_glyph, F_glyph_width, F_outline, F_smooth, F_COUNT };
#define FC(name, ...) CALL(F.f[F_##name], ##__VA_ARGS__)

typedef struct { LONG64 file; int32_t index, pad; LONG64 family, group, style, fullname, local; int32_t weight, italic, fixed; uint32_t charsets[2]; } info64;
typedef struct { int32_t v[10]; LONG64 bits; } glyph64;
C_ASSERT(sizeof(info64) == 80 && sizeof(glyph64) == 48 && FIELD_OFFSET(rx_glyph, bits) == 40);

/* what a face_open and a size_open answer: their pointer; a size keeps the bitmaps it gave */
struct theirs { LONG64 p; struct bits { struct bits *next; uint8_t b[]; } *bits; };
static struct theirs *wrap(LONG64 p, LONG64 close)
{
	struct theirs *t = p ? rx_alloc(sizeof *t) : NULL;
	if (t) t->p = p;
	else if (p) CALL(close, p);
	return t;
}
#define T(x) (((struct theirs *)(x))->p)

static const rx_fontinfo *f_list(int *n)
{
	static rx_fontinfo *l;
	static int count;
	if (!l) {
		int k = 0;
		LONG64 at = FC(list, PTR(&k));
		rx_fontinfo *t = at && k > 0 ? rx_alloc(k * sizeof *t) : NULL;
		for (int i = 0; t && i < k; i++) {
			info64 f;
			copy(&f, at + (LONG64)i * sizeof f, sizeof f);
			t[i] = (rx_fontinfo){ string(f.file), f.index, string(f.family), string(f.group), string(f.style), string(f.fullname), string(f.local),
				f.weight, f.italic, f.fixed, { f.charsets[0], f.charsets[1] } };
		}
		count = t ? k : 0;
		l = t;
	}
	*n = count;
	return l;
}
static int f_match(const char *fam, int w, int it, int fx, uint32_t ch, const char **file, int *index)
{
	static struct name { struct name *next; char *s; } *names;       /* few, and the answer stays valid */
	LONG64 p = 0;
	int r = (int)FC(match, PTR(fam), w, it, fx, ch, PTR(&p), PTR(index));
	char *s = r ? string(p) : NULL;
	*file = NULL;
	if (!s) return 0;
	for (struct name *n = names; n; n = n->next) if (!strcmp(n->s, s)) { rx_free(s); *file = n->s; return r; }
	struct name *n = rx_alloc(sizeof *n);
	if (n) { n->s = s; do n->next = names; while (InterlockedCompareExchangePointer((PVOID *)&names, n, n->next) != n->next); }
	*file = s;
	return r;
}
static int f_brief(const char *f, int i, rx_facemetrics *m) { return (int)FC(brief, PTR(f), i, PTR(m)); }
static void *f_face_open(const char *f, int i, const void *mem, uint64_t n) { return wrap(FC(face_open, PTR(f), i, PTR(mem), (LONG64)n), F.f[F_face_close]); }
static void f_face_close(void *f) { FC(face_close, T(f)); rx_free(f); }
static void f_face_metrics(void *f, rx_facemetrics *m) { FC(face_metrics, T(f), PTR(m)); }
static uint32_t f_face_glyph(void *f, uint32_t ch) { return (uint32_t)FC(face_glyph, T(f), ch); }
static uint32_t f_face_chars(void *f, uint32_t (*r)[2], uint32_t max) { return (uint32_t)FC(face_chars, T(f), PTR(r), max); }
static int64_t f_face_table(void *f, uint32_t tag, uint64_t off, void *b, uint64_t n) { return FC(face_table, T(f), tag, (LONG64)off, PTR(b), (LONG64)n); }
static int f_face_kern(void *f, int32_t (*p)[3], int max) { return (int)FC(face_kern, T(f), PTR(p), max); }
static int f_face_names(void *f, int id, uint16_t *s, int max) { return (int)FC(face_names, T(f), id, PTR(s), max); }
static void *f_size_open(void *f, int32_t x, int32_t y, const int32_t *m, uint32_t fl) { return wrap(FC(size_open, T(f), x, y, PTR(m), fl), F.f[F_size_close]); }
static void f_size_close(void *s)
{
	FC(size_close, T(s));
	for (struct bits *b = ((struct theirs *)s)->bits, *n; b; b = n) { n = b->next; rx_free(b); }
	rx_free(s);
}
static int f_glyph(void *s, uint32_t gid, rx_glyph *g)
{
	struct theirs *t = s;
	glyph64 r = { { 0 }, 0 };
	int e = (int)FC(glyph, t->p, gid, PTR(&r));
	memcpy(g, r.v, sizeof r.v);
	g->bits = NULL;
	ULONG n = g->h > 0 ? (ULONG)g->h * (ULONG)(g->pitch < 0 ? -g->pitch : g->pitch) : 0;
	struct bits *b = r.bits && n ? rx_alloc(sizeof *b + n) : NULL;
	if (!b) { g->w = g->h = 0; return e; }
	copy(b->b, r.bits, n);
	do b->next = t->bits; while (InterlockedCompareExchangePointer((PVOID *)&t->bits, b, b->next) != b->next);
	g->bits = b->b;
	return e;
}
static int f_glyph_width(void *s, uint32_t gid, int32_t *a, int32_t *l, int32_t *b) { return (int)FC(glyph_width, T(s), gid, PTR(a), PTR(l), PTR(b)); }
static int f_outline(void *s, uint32_t gid, rx_pt26 *p, uint8_t *tag, int32_t *ends, int maxpt, int maxends, int *n)
{
	return (int)FC(outline, T(s), gid, PTR(p), PTR(tag), PTR(ends), maxpt, maxends, PTR(n));
}
static int f_smooth(void) { return (int)FC(smooth); }

static const rx_fonts fonts32 = { sizeof fonts32, f_list, f_match, f_brief, f_face_open, f_face_close, f_face_metrics, f_face_glyph, f_face_chars,
	f_face_table, f_face_kern, f_face_names, f_size_open, f_size_close, f_glyph, f_glyph_width, f_outline, f_smooth };
C_ASSERT(sizeof(rx_fonts) == 4 + 4 * F_COUNT);

/* ---- the two that are known ---------------------------------------------------------------- */

static LONG64 libs[4];

/* function name of one of our own modules, with whole numbers and pointers: the one way that is the same for 32-bit
 * programs. -1 when there is none */
EXPORT LONG64 NTAPI RtxUnixCall(const char *lib, const char *name, const LONG64 *a, ULONG n)
{
	LONG64 v[10] = { U_CALL }, h = gate((LONG64[]){ U_OPEN, PTR(lib) });
	v[1] = h ? gate((LONG64[]){ U_SYM, h, PTR(name) }) : 0;
	if (!v[1] || n > 6) return -1;
	for (ULONG i = 0; i < n; i++) v[2 + i] = a[i];
	return gate(v);
}

EXPORT PVOID NTAPI RtxUnixOpen(const char *name)
{
	int i = !strcmp(name, "win_font.so") ? 1 : !strcmp(name, "win_x11.so") ? 2 : !strcmp(name, "win_wl.so") ? 3 : 0;
	if (i && !libs[i]) libs[i] = gate((LONG64[]){ U_OPEN, PTR(name) });
	return i && libs[i] ? &libs[i] : NULL;
}

/* their table of functions, all of its pointers, when it is as long as ours */
static BOOL table(LONG64 lib, const char *get, void *to, ULONG count)
{
	LONG64 f = gate((LONG64[]){ U_SYM, lib, PTR(get) }), t = f ? CALL(f) : 0;
	uint32_t size = 0;
	if (t) copy(&size, t, sizeof size);
	if (size != 8 + 8 * count) return FALSE;
	copy(to, t, size);
	return TRUE;
}

static const rx_gui *gui_driver(void) { gui32.kind = G.kind; return &gui32; }
static const rx_fonts *font_driver(void) { return &fonts32; }

EXPORT PVOID NTAPI RtxUnixSym(PVOID lib, const char *name)
{
	if (!lib) return NULL;
	LONG64 h = *(LONG64 *)lib;
	if (!strcmp(name, RX_FONTS_SYMBOL)) return table(h, name, &F, F_COUNT) ? (PVOID)font_driver : NULL;
	if (strcmp(name, RX_GUI_SYMBOL) || !table(h, name, &G, G_COUNT)) return NULL;
	LONG64 low = gate((LONG64[]){ U_SYM, h, PTR("rx_low_memory") });       /* the pixels where we reach them */
	if (low) CALL(low, 1);
	return (PVOID)gui_driver;
}
