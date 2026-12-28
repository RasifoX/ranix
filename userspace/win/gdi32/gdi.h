/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * gdi.h: what the files of gdi32.dll share.
 *
 * A device context draws into a `struct surf`: plain pixels in memory. For a
 * window these are the shared pixels of its top-level window; what was drawn is
 * reported as damage and user32 brings it to the desktop. Everything is drawn
 * by this DLL itself.
 */
#ifndef RANIX_WIN_GDI_H
#define RANIX_WIN_GDI_H

#define _GDI32_
#define _USER32_                        /* no import of user32: it imports us */
#define _WIN32_WINNT 0x0A00
#define NTDDI_VERSION 0x0A000006
#include "nt.h"
#include "rxgui.h"
#include "guidll.h"
#include "gdiuser.h"

#ifndef DEFAULT_BITMAP
#define DEFAULT_BITMAP 21               /* stock object: 1 x 1, what a new memory DC holds */
#endif
#ifndef EMR_SETTEXTJUSTIFICATION
#define EMR_SETTEXTJUSTIFICATION 120
#endif

/* ---- objects -------------------------------------------------------------- */

struct gobj {
	uint32_t handle;
	uint8_t type;                   /* OBJ_* */
	uint8_t stock, dead;            /* dead: deleted while selected, goes with the last user */
	LONG users;                     /* device contexts that have it selected */
};

void *ob_new(int type, SIZE_T size, HGDIOBJ *h);        /* zeroed, begins with struct gobj */
void *ob_get(HGDIOBJ h, int type);                      /* type 0 = any; NULL when it is not one */
void ob_free(struct gobj *);                            /* handle and memory */
void ob_use(HGDIOBJ h);
void ob_drop(HGDIOBJ h);
void ob_stock(HGDIOBJ h);
#define HOF(ob) ((HGDIOBJ)(ULONG_PTR)(ob)->g.handle)

extern CRITICAL_SECTION g_lock;                         /* object table, font lists */

/* ---- regions ---------------------------------------------------------------- */

/* rectangles in bands: sorted by top, then left; rectangles of one band have the same top and bottom */
struct rgn {
	struct gobj g;
	RECT box;
	int n, cap;
	RECT *r;                        /* NULL: n is 0 or 1 and box is the rectangle */
};

void rgn_init(struct rgn *);
void rgn_done(struct rgn *);
void rgn_rect(struct rgn *, int l, int t, int r, int b);
BOOL rgn_copy(struct rgn *d, const struct rgn *s);
BOOL rgn_op(struct rgn *d, const struct rgn *a, const struct rgn *b, int mode);   /* RGN_AND.. ; d may be a or b */
void rgn_offset(struct rgn *, int dx, int dy);
int rgn_kind(const struct rgn *);
BOOL rgn_has(const struct rgn *, int x, int y);
BOOL rgn_from_spans(struct rgn *, int top, int rows, const int (*lr)[2]);
static inline const RECT *rgn_rects(const struct rgn *r) { return r->r ? r->r : &r->box; }
int rgn_first(const struct rgn *, int y);               /* index of the first rectangle whose bottom is below y */
static inline BOOL rect_and(RECT *d, const RECT *a, const RECT *b)
{
	d->left = max(a->left, b->left); d->top = max(a->top, b->top);
	d->right = min(a->right, b->right); d->bottom = min(a->bottom, b->bottom);
	return d->left < d->right && d->top < d->bottom;
}

/* ---- pixels -------------------------------------------------------------------- */

enum pixfmt { PF_1, PF_4, PF_8, PF_16, PF_24, PF_32, PF_BGRX };

struct surf {
	int w, h;
	int stride;                     /* negative: bottom-up */
	uint8_t *bits;                  /* top row */
	uint8_t fmt, bpp;
	uint8_t shift[3], width[3];     /* red, green, blue of PF_16 and PF_32 */
	uint32_t mask[3];
	RGBQUAD *pal;                   /* PF_1, PF_4, PF_8; NULL for a black and white bitmap */
	int npal;
	void *inverse;                  /* colour to index, made when needed */
	uint32_t palserial;
};

static inline uint8_t *surf_row(const struct surf *s, int y) { return s->bits + (LONG_PTR)y * s->stride; }
void surf_masks(struct surf *, uint32_t r, uint32_t g, uint32_t b);
void surf_format(struct surf *, int bpp);               /* the usual masks of that depth */
void row_get(const struct surf *, int x, int y, int n, uint32_t *raw);
void row_put(struct surf *, int x, int y, int n, const uint32_t *raw);
uint32_t px_raw(const struct surf *, COLORREF);         /* colour as a pixel of that surface */
COLORREF px_color(const struct surf *, uint32_t raw);
void raw_to_rgb(const struct surf *, uint32_t *px, int n);      /* raw to 0x00RRGGBB (alpha kept for 32 bits) */
void rgb_to_raw(const struct surf *, uint32_t *px, int n);
void surf_done(struct surf *);
void surf_palette_changed(struct surf *);
int dib_stride(int w, int bpp);

/* what a pixel of `s` is in `d`; mono rules as documented for BitBlt */
struct xl {
	uint8_t kind;
	const struct surf *s, *d;
	uint32_t tab[256];
	uint32_t key;
};
void xl_make(struct xl *, const struct surf *d, const struct surf *s, COLORREF text, COLORREF back, COLORREF srcback);
void xl_row(const struct xl *, uint32_t *px, int n);

/* a brush made ready for one surface */
struct ink {
	BOOL none, solid, holes;        /* holes: pixels with mask 0 are left alone */
	uint32_t px;
	int w, h, ox, oy;
	uint32_t *pat;                  /* w x h raw pixels */
	uint8_t *mask;
	uint32_t small[64];
	uint8_t smallmask[64];
};
void ink_solid(struct ink *, const struct surf *, COLORREF);
void ink_done(struct ink *);

/* all in surface coordinates; clip = where drawing is allowed */
void surf_fill(struct surf *, const RECT *, const struct ink *, int rop3, const struct rgn *clip);
void surf_blit(struct surf *d, const RECT *dr, const struct surf *s, int sx, int sy, const struct ink *, const struct xl *, int rop3, const struct rgn *clip);
void surf_stretch(struct surf *d, const RECT *dr, BOOL flipx, BOOL flipy, const struct surf *s, const RECT *sr, const struct ink *, const struct xl *, int rop3, int mode, const struct rgn *clip);
void surf_span(struct surf *, int y, int l, int r, const struct ink *, int rop3, const struct rgn *clip);
int rop2_to_3(int rop2);
void rop_row(int rop3, uint32_t *d, const uint32_t *s, const uint32_t *p, int n);
static inline BOOL rop_uses_s(int r) { return ((r >> 2) & 0x33) != (r & 0x33); }
static inline BOOL rop_uses_p(int r) { return ((r >> 4) & 0x0f) != (r & 0x0f); }
static inline BOOL rop_uses_d(int r) { return ((r >> 1) & 0x55) != (r & 0x55); }

struct bitmap {
	struct gobj g;
	struct surf s;
	BOOL dib;                       /* DIB section */
	BITMAPINFOHEADER bih;           /* DIB section: as given, completed */
	DWORD fields[3];
	void *app;                      /* DIB section: what the program got */
	HANDLE section;
	DWORD offset;
	void *view;                     /* mapped section */
	HDC dc;                         /* selected into this one */
	SIZE dim;
	RGBQUAD colors[256];
};

struct pen {
	struct gobj g;
	BOOL ext;
	EXTLOGPEN32 *x;                 /* ExtCreatePen */
	LOGPEN lp;
	DWORD style;                    /* all bits, also for CreatePen */
	int width;
	LOGBRUSH brush;
	DWORD *dash;
	int ndash;
};

struct brush {
	struct gobj g;
	LOGBRUSH lb;
	struct surf pat;                /* BS_PATTERN and BS_DIBPATTERN: an own copy */
	RGBQUAD colors[256];
	BOOL mono;                      /* pattern takes text and background colour */
	HBITMAP bmp;
	void *dib;                      /* packed DIB as given */
	SIZE_T dibsize;
};

struct pal { struct gobj g; int n; PALETTEENTRY *e; uint32_t serial; };

/* ---- fonts ------------------------------------------------------------------------ */

struct font { struct gobj g; ENUMLOGFONTEXDVW lf; int size; };

struct face;                                    /* one face of a font file */
struct glyph {
	struct glyph *next;
	uint32_t gid;                           /* bits 24-31: link + 1 when it comes from another font */
	int adv, lsb, bw;                       /* along the text, before turning */
	int advx, advy;                         /* 26.6 on the device, y up */
	BOOL drawn;                             /* what follows is there */
	int left, top, w, h, pitch;
	uint8_t *bits;
};
/* a font at one size, for one transformation */
struct rfont {
	struct rfont *next;
	LONG refs;
	uint32_t used;                          /* when, for throwing out the oldest */
	LOGFONTW lf;                            /* key: as asked for */
	float m[4];
	uint8_t gmode, mono;
	const struct face *face;
	void *sz;                               /* of rx_fonts */
	const struct link { const struct face *face; void *sz; } *link; /* the same size of other fonts, for characters this one lacks */
	int nlink;
	uint32_t flags;                         /* RXF_* */
	WCHAR name[LF_FACESIZE];                /* what GetTextFace says */
	int asc, desc, ppem, ppemx;             /* device pixels */
	double xs, ys;                          /* device pixels per logical unit along the text and across it */
	double cosa, sina;                      /* direction of the text on the device, y down */
	BOOL turned;                            /* not simply left to right */
	int ave, charset;
	int32_t matrix[4];
	struct glyph *glyphs[256];
	uint32_t *gids[256];                    /* by character page; ~0 = not looked up */
	int32_t *adv[256];                      /* by character page; INT_MIN = not looked up */
};

/* the functions below that take an rfont want the font lock */
void fonts_init(void);
void font_lock(void), font_unlock(void);
struct dc;
struct rfont *font_realize(struct dc *);        /* of the selected font; stays valid until the font or the transform changes. NULL: there are no fonts */
void font_release(struct rfont *);
uint32_t font_gid(struct rfont *, uint32_t ch, BOOL links);
struct glyph *font_glyph(struct rfont *, uint32_t gid, BOOL draw);
int font_adv(struct rfont *, WCHAR);
const rx_facemetrics *font_metrics(const struct rfont *);
void *font_face(const struct rfont *);          /* of rx_fonts */
void *font_sized(const struct face *, int32_t ppemx, int32_t ppemy, const int32_t *matrix, uint32_t flags);     /* close with size_close */
const rx_fonts *fonts(void);                    /* NULL: no font module */
void font_tm(const struct rfont *, TEXTMETRICW *);      /* logical units */
UINT font_codepage(const struct rfont *);

/* ---- device contexts ---------------------------------------------------------------- */

struct path {
	POINT *pt;                      /* device coordinates, 28.4 fixed */
	BYTE *type;                     /* PT_* */
	int n, cap;
	BOOL open;                      /* between BeginPath and EndPath */
	BOOL closed;                    /* a finished path is there */
	BOOL newfig;
};

struct emf;                             /* recording of an enhanced metafile */
struct wmf;

/* what SaveDC keeps */
struct dcstate {
	HGDIOBJ pen, brush, font, bitmap, pal;
	COLORREF text, back, dcpen, dcbrush;
	int bkmode, rop2, stretch, polyfill, arcdir, gmode, mapmode, extra, relabs, icm;
	UINT align;
	int brk, nbrk;                  /* SetTextJustification */
	int brkerr;
	FLOAT miter;
	POINT cur, org;                 /* current position (logical), brush origin */
	POINT worg, vorg;
	SIZE wext, vext;
	XFORM world;
	DWORD layout, mapperflags;
	RECT bounds;
	BOOL dobounds;
	struct rgn *clip, *meta;        /* device coordinates, NULL = none */
};

struct dc {
	struct gobj g;                  /* OBJ_DC, OBJ_MEMDC, OBJ_ENHMETADC, OBJ_METADC */
	struct dcstate s;
	struct surf *surf;              /* where it draws; NULL = nowhere */
	struct surf wsurf;              /* window DC: a view of win->buf, valid between dc_begin and dc_end */
	struct rx_wsurf *win;
	POINT o;                        /* device (0,0) in the surface */
	SIZE size;                      /* of the device area */
	struct rgn *vis;                /* visible part, surface coordinates; NULL = all of the surface */
	struct rgn eff;                 /* vis, clip, meta together, surface coordinates */
	BOOL effok;
	XFORM l2d, d2l;                 /* logical to device and back */
	BOOL plain;                     /* l2d is only an offset */
	int dx, dy;                     /* that offset */
	struct rfont *rf;
	struct dcsave { struct dcsave *up; struct dcstate s; } *saved;
	int nsaved;
	struct path path;
	HWND hwnd;                      /* window DC */
	BOOL screen, display, info;     /* display: compatible with the screen; info: CreateIC */
	void *owner;                    /* for user32 */
	int pixelformat;
	ABORTPROC abort;
	struct emf *emf;
	struct wmf *wmf;
	struct printjob *print;
	DWORD tid;
};

struct dc *dc_get(HDC);                         /* sets ERROR_INVALID_HANDLE */
void dc_xform(struct dc *);                     /* recompute l2d */
struct rgn *dc_clip(struct dc *);               /* effective clip, surface coordinates */
/* before and after drawing: NULL = nothing to draw on. dc_end reports what was drawn (surface coordinates, NULL = nothing) */
struct surf *dc_begin(struct dc *);
void dc_end(struct dc *, const RECT *);
void lp2dp(const struct dc *, POINT *, int n);
void dp2lp(const struct dc *, POINT *, int n);
void lp2fix(const struct dc *, const POINT *, POINT *, int n);          /* to device 28.4 */
RECT lp_rect(const struct dc *, int l, int t, int r, int b);            /* device, ordered */
void dc_ink(struct dc *, struct ink *);                                 /* the selected brush */
void brush_ink(struct dc *, HGDIOBJ, struct ink *);
void bitmap_released(struct bitmap *);
int dib_header(const BITMAPINFO *, BITMAPINFOHEADER *, DWORD masks[3], int *ncolors, SIZE_T *size);   /* 0 = bad; size: header and colour table */
BOOL dib_surf(struct dc *, const BITMAPINFO *, UINT usage, const void *bits, struct surf *, RGBQUAD colors[256]);        /* bits NULL: behind the header */
struct bitmap *dc_bitmap(struct dc *);
HDC dc_new_window(void);
int dc_width_l2d(const struct dc *, int w);

/* the pixels of a rounded box w x h, its corners quarters of an ellipse ew x eh: row y has lr[y][0] to lr[y][1] - 1 */
void round_rows(int w, int h, int ew, int eh, int (*lr)[2]);

/* shape.c, path.c: device coordinates 28.4 */
struct poly { POINT *pt; int *cnt; int npt, ncnt, cappt, capcnt, used; };       /* used: points that belong to a finished figure */
void poly_add(struct poly *, int x, int y);
void poly_end(struct poly *);                   /* the points since the last end are one closed figure */
void poly_done(struct poly *);
void poly_fill(struct surf *, POINT o, const struct poly *, int mode, const struct ink *, int rop3, const struct rgn *clip, RECT *drawn);
BOOL poly_region(struct rgn *, const struct poly *, int mode);
void stroke(struct dc *, const POINT *pt, const BYTE *type, int n);     /* the selected pen along a flattened path */
void flatten(const struct path *, struct path *out);
void bezier(struct path *out, POINT a, POINT b, POINT c, POINT d);
void path_add(struct path *, int type, POINT fix);
void path_clear(struct path *);
BOOL path_arc(struct dc *, struct path *, int l, int t, int r, int b, int xs, int ys, int xe, int ye, int kind, BOOL dir);
void path_ellipse(struct dc *, struct path *, int l, int t, int r, int b);
void path_widen(struct dc *, const struct path *flat, struct poly *out);
void path_poly(const struct path *flat, struct poly *out);              /* every figure closed */
void path_paint(struct dc *, const struct path *, BOOL fill, BOOL line);
double pen_width(const struct dc *, const struct pen *);                /* device pixels, at least 1 */
static inline BOOL in_path(const struct dc *dc) { return dc->path.open; }
static inline int fx(int v) { return v * 16; }
#define FXROUND(v) (((v) + 8) >> 4)

/* text.c */
BOOL text_out(struct dc *, int x, int y, UINT opt, const RECT *rc, const WCHAR *s, UINT n, const INT *dx);

/* emf.c: a metafile DC draws nothing, every call is written down there */
#define REC(dc, call) do { if ((dc)->emf) { call; return TRUE; } } while (0)
void emf_rect(struct dc *, DWORD type, int l, int t, int r, int b);                     /* EMR_RECTANGLE, EMR_ELLIPSE, clip rectangles */
void emf_roundrect(struct dc *, int l, int t, int r, int b, int ew, int eh);
void emf_arc(struct dc *, DWORD type, int l, int t, int r, int b, int xs, int ys, int xe, int ye);
void emf_poly(struct dc *, DWORD type, const POINT *, int n);
void emf_polypoly(struct dc *, DWORD type, const POINT *, const INT *cnt, int n);
void emf_polydraw(struct dc *, const POINT *, const BYTE *, int n);
void emf_two(struct dc *, DWORD type, int a, int b);                                    /* records with a point, a size or a number and one more */
void emf_one(struct dc *, DWORD type, DWORD v);
void emf_none(struct dc *, DWORD type);                                                 /* also EMR_FILLPATH.. with their bounds */
void emf_pixel(struct dc *, int x, int y, COLORREF);
void emf_flood(struct dc *, int x, int y, COLORREF, UINT);
void emf_select(struct dc *, HGDIOBJ);
void emf_xform(struct dc *, const XFORM *, DWORD mode);                                 /* 0 = set */
void emf_scale(struct dc *, DWORD type, int xn, int xd, int yn, int yd);
void emf_text(struct dc *, int x, int y, UINT opt, const RECT *, const WCHAR *, UINT n, const INT *dx);
void emf_region(struct dc *, DWORD type, HRGN, DWORD mode, HBRUSH, int w, int h);        /* clip, fill, frame, invert, paint */
void emf_gradient(struct dc *, const TRIVERTEX *, ULONG nv, const void *mesh, ULONG n, ULONG mode);
struct emfblt { DWORD type; int x, y, w, h, sx, sy, sw, sh; DWORD rop; int mx, my; const POINT *pt; };
void emf_blt(struct dc *, const struct emfblt *, const struct surf *src, const struct dc *srcdc, const struct bitmap *mask);
void emf_dibits(struct dc *, int x, int y, int w, int h, int sx, int sy, int sw, int sh, UINT first, UINT lines, const void *bits, const BITMAPINFO *, UINT usage, DWORD rop);

/* maths without a C library */
double m_sin(double), m_cos(double), m_atan2(double, double);
static inline double m_sqrt(double v) { __asm__("sqrtsd %1, %0" : "=x"(v) : "x"(v)); return v; }
static inline double m_abs(double v) { return v < 0 ? -v : v; }
static inline int m_floor(double v) { int i = (int)v; return i - (v < i); }
static inline int m_ceil(double v) { int i = (int)v; return i + (v > i); }
static inline int m_round(double v) { return m_floor(v + 0.5); }

#endif
