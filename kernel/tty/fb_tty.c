/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <kernel/tty/fb_tty.h>
#include <kernel/fb.h>
#include <kernel/mm/heap.h>
#include <kernel/lib/string.h>
#include "font_spleen.h"
#include <kernel/board.h>
#include <kernel/sync.h>
#include <kernel/tick.h>
#include <kernel/time.h>
#include <kernel/proc.h>
#include <kernel/cmdline.h>
#include <kernel/tty/splash.h>

/* Text is kept as cells, eight bytes each. Who writes changes cells and is
 * done: one short lock, no pixel. A thread draws, at most FRAME_NS apart: it
 * compares the cells with what the screen shows and makes the pixels of those
 * that differ, a row of pixels at a time, the lock given back between two. So
 * a line of text costs its writer its characters and not the screen, a flood
 * of lines costs the pictures an eye can see of it, and interrupts are never
 * held off for longer than one row of pixels takes. The screen's memory is
 * only written: reading it back is slow (write-combining, over a bus).
 * Before the thread runs, and in a panic, whoever writes draws, at once. */

/* The glyphs are Spleen 8x16. On a big screen (2560x1440 and up) each glyph
 * pixel is drawn as a 2x2 block, so the text stays as large to the eye as on
 * a laptop; ranix.fontscale=1..3 chooses by hand. */
#define GLYPH_W 8
#define GLYPH_H 16
static u32 _scale = 1;
#define FONT_W  (GLYPH_W * _scale)
#define FONT_H  (GLYPH_H * _scale)

/* The screen. Its pixels may have 32, 24 or 16 bits: old VBE BIOSes (Intel G31
 * and the like) often offer only 24-bit modes. */
static fb_info_t *_fb;
static u32  _cols, _rows;

/* ANSI escape state */
#define ESC_NONE  0
#define ESC_ESC   1
#define ESC_CSI   2
#define ESC_OSC   3
#define ESC_SCS0  4   /* ESC ( : the next byte names G0's set */
#define ESC_SCS1  5   /* ESC ) : G1's */
#define ESC_HASH  6   /* ESC # : one byte, ignored (DECALN) */
#define ESC_PAL   7   /* ESC ] P : seven hex digits, a colour's number and its red, green and blue */
#define MAX_PARAMS 8

/* What a character cell shows: its glyph's number, its ink and its paper (as
 * 0xRRGGBB). A blank has no ink, so two blanks on the same paper are equal. */
typedef u64 cell_t;
#define CELL(g, ink, paper) ((u64)(g) << 48 | (u64)((g) ? (ink) : 0) << 24 | (paper))
#define CELL_INVERT  0xFFFFFFFFFFFFULL   /* the cursor: both colours turned */
#define CELL_UNKNOWN (~0ULL)             /* on the screen: anything */

/* One virtual terminal's screen (tty1 to tty63): its cells, cursor, colours and
 * escape parser. Only the active one is drawn. A text row is found through
 * map, so a scroll, of the whole screen or of a region, moves numbers and
 * blanks the new rows; no text is copied. VT 1's cells are made at boot, the
 * others' on first use. */
typedef struct {
    cell_t *cells;
    u16 *map;                 /* text row -> row of cells */
    u32  cur_col, cur_row;
    int  cursor_visible;
    u32  cur_fg, cur_bg;
    int  bold;
    int  esc_state, csi_params[MAX_PARAMS], csi_n, csi_private, csi_colon;
    u32  u8_state, u8_cp;
    /* What full-screen programs (whiptail, dialog, mc, vim, htop) lean on, as
     * Linux's vt: a scroll region (0 bottom: the last row), the cursor saved by
     * ESC 7 / CSI s, G0 and G1 with SO/SI (1: DEC line drawing), the deferred
     * wrap of the last column, reverse video. */
    u32  scr_top, scr_bot;
    u32  sv_col, sv_row, sv_fg, sv_bg;
    int  sv, sv_bold, sv_rev, sv_gl;
    u8   g[2], gl;
    int  wrap_pending, reverse;
    u32  ansi16[16];          /* its 16 colours (cmap, ESC ] P) */
    u32  def_fg, def_bg;      /* text that names no colour */
} vc_t;
static vc_t vcs[FB_TTY_VTS + 1];
static vc_t *A = &vcs[1];   /* on the screen */
static vc_t *V = &vcs[1];   /* being written (LOCK HELD); A outside a write */
#define _cur_col        (V->cur_col)
#define _cur_row        (V->cur_row)
#define _cursor_visible (V->cursor_visible)
#define _cur_fg         (V->cur_fg)
#define _cur_bg         (V->cur_bg)
#define _bold           (V->bold)
#define _esc_state      (V->esc_state)
#define _csi_params     (V->csi_params)
#define _csi_n          (V->csi_n)
#define _csi_private    (V->csi_private)
#define _csi_colon      (V->csi_colon)
#define utf8_state      (V->u8_state)
#define utf8_cp         (V->u8_cp)
#define _ansi16         (V->ansi16)
#define _def_fg         (V->def_fg)
#define _def_bg         (V->def_bg)

/* the text: every vc_t, which one is in front, what changed. LOCK HELD, below,
 * is this one. Taken inside pix_lock, never around it. */
static spinlock_t fb_tty_lock = SPINLOCK_INIT;

/* What the drawer has to look at again: a bit for each text row in front. */
#define DIRTY_WORDS 32                   /* 1024 rows of text */
static u32          _dirty[DIRTY_WORDS];
static int          _dirty_all, _repaint;    /* _repaint: nothing on the screen is as we left it */
static volatile int _due;                    /* something is there to draw, since tick _due_since */
static uint64_t     _due_since;
static u32          _filled;                 /* cells blanked since the lock was taken */

static int  _blink_ticks = 0;
static int  _blink_state = 1;

#define RGB(r, g, b) ((u32)(u8)(r) << 16 | (u32)(u8)(g) << 8 | (u8)(b))

/* The 16 colours of ECMA-48's SGR, red, green and blue: as built in, and as
 * PIO_CMAP (setvtrgb) last set them for every VT. ESC ] P changes one of a single
 * VT and ESC ] R takes that back (console_codes(4)). Text on the screen keeps the
 * colour it was written in. */
static const u8 cmap_boot[FB_TTY_CMAP] = {
    0x1C,0x1C,0x1C, 0xCC,0x00,0x00, 0x4E,0x9A,0x06, 0xC4,0xA0,0x00,
    0x34,0x65,0xA4, 0x75,0x50,0x7B, 0x06,0x98,0x9A, 0xD3,0xD7,0xCF,
    0x55,0x57,0x53, 0xEF,0x29,0x29, 0x8A,0xE2,0x34, 0xFC,0xE9,0x4F,
    0x72,0x9F,0xCF, 0xAD,0x7F,0xA8, 0x34,0xE2,0xE2, 0xEE,0xEE,0xEC,
};
static u8  cmap[FB_TTY_CMAP];
static int cmap_set;        /* cmap holds one; until then cmap_boot is in force */

/* what v writes in now, and had saved, in one colour goes on in another */
static void vc_recolour(vc_t *v, u32 was, u32 now)
{
    u32 *use[] = { &v->cur_fg, &v->cur_bg, &v->sv_fg, &v->sv_bg };
    for (int i = 0; i < 4; i++)
        if (*use[i] == was) *use[i] = now;
}

/* LOCK HELD: colour i of v. Plain text is colour 7 on colour 0, but a pure white
 * and black for as long as those two are as built in. */
static void vc_colour(vc_t *v, int i, const u8 *rgb)
{
    u32 c = RGB(rgb[0], rgb[1], rgb[2]);
    vc_recolour(v, v->ansi16[i], c);
    v->ansi16[i] = c;
    if (i != 7 && i != 0) return;
    u32 *def = i ? &v->def_fg : &v->def_bg;
    if (memcmp(rgb, cmap_boot + 3 * i, 3) == 0) c = i ? RGB(0xFF, 0xFF, 0xFF) : RGB(0, 0, 0);
    vc_recolour(v, *def, c);
    *def = c;
}

/* LOCK HELD: all of v's as they are for every VT */
static void vc_colours(vc_t *v)
{
    for (int i = 0; i < 16; i++) vc_colour(v, i, (cmap_set ? cmap : cmap_boot) + 3 * i);
}

void fb_tty_get_cmap(u8 *rgb)
{
    uint64_t f = spin_lock_irq(&fb_tty_lock);
    memcpy(rgb, cmap_set ? cmap : cmap_boot, FB_TTY_CMAP);
    spin_unlock_irq(&fb_tty_lock, f);
}

void fb_tty_set_cmap(const u8 *rgb)
{
    uint64_t f = spin_lock_irq(&fb_tty_lock);
    memcpy(cmap, rgb, FB_TTY_CMAP);
    cmap_set = 1;
    for (int n = 1; n <= FB_TTY_VTS; n++) vc_colours(&vcs[n]);
    spin_unlock_irq(&fb_tty_lock, f);
}

static inline cell_t *vrow(const vc_t *v, u32 r) { return v->cells + (size_t)v->map[r] * _cols; }

/* LOCK HELD, all of these */
static inline void row_dirty(u32 r) { _dirty[r / 32] |= 1u << (r % 32); }

static void cells_fill(cell_t *c, u32 n)
{
    cell_t blank = CELL(0, 0, _cur_bg);
    for (u32 i = 0; i < n; i++) c[i] = blank;
    _filled += n;
}

static void put_cell(u32 col, u32 row, u32 cp)
{
    u32 g = spleen_index(cp);
    vrow(V, row)[col] = V->reverse ? CELL(g, _cur_bg, _cur_fg) : CELL(g, _cur_fg, _cur_bg);
    if (V == A) row_dirty(row);
}

/* ── the drawer ────────────────────────────────────────────── */

/* The screen's memory and who it belongs to. All that writes pixels is
 * draw_step(), under this lock and for one row of pixels: whoever takes the
 * screen has it alone once it has had the lock. */
static spinlock_t pix_lock = SPINLOCK_INIT;

/* KD_GRAPHICS: a program owns the pixels. Text still lands in the cells and
 * reaches the screen when text mode comes back. */
static volatile int _graphics = 0;

/* Covered: the boot screen (splash.c) owns the pixels. Text lands in the
 * cells as always and shows when the cover is lifted (Esc, an error). */
static volatile int _covered = 0;

#define NO_ROW (~0u)
static struct {
    cell_t *shown;            /* what the screen has */
    cell_t *want;             /* the text row being drawn ... */
    u32     row, y, x0, x1;   /* ... from its pixel row y on (FONT_H: done), the cells x0..x1-1 */
    u32     edge;             /* the next pixel row whose margin is still to be blanked */
    u32     cur_row, cur_col; /* where the cursor is drawn, NO_ROW: nowhere */
    u8     *line;             /* one row of pixels, as the screen wants them */
} D;

/* the display's own memory (fb_tty_mirror), and what was drawn there since show; under pix_lock */
static struct {
    fb_mirror_t m;            /* show NULL: there is none */
    u32 x1, y1, x2, y2;       /* x1 >= x2: nothing */
} M;

static wait_queue_t draw_wq = WAIT_QUEUE_INIT;
static volatile int sync_draw = 1;       /* no thread: whoever writes draws */

/* a colour as a pixel of the screen */
static u32 px(u32 rgb)
{
    u32 r = rgb >> 16 & 0xFF, g = rgb >> 8 & 0xFF, b = rgb & 0xFF;
    if (_fb->depth >= 24)
        return (_fb->depth == 32 ? 0xFF000000u : 0) | r << _fb->red_shift | g << _fb->green_shift | b << _fb->blue_shift;
    u32 gb = _fb->depth == 16 ? 6 : 5;   /* 5-6-5 or 5-5-5 */
    return (r >> 3) << _fb->red_shift | (g >> (8 - gb)) << _fb->green_shift | (b >> 3) << _fb->blue_shift;
}

/* PIX HELD: pixels x to x2 of the mirror's row y: from src, or black */
static void mirror_line(u32 x, u32 x2, u32 y, const u8 *src)
{
    if (x2 > M.m.width) x2 = M.m.width;
    if (!M.m.show || y >= M.m.height || x >= x2) return;
    u8 *to = M.m.mem + (size_t)y * M.m.pitch + (size_t)x * 4;
    if (src) memcpy(to, src, (size_t)(x2 - x) * 4);
    else memset(to, 0, (size_t)(x2 - x) * 4);
    if (M.x1 >= M.x2) { M.x1 = x; M.x2 = x2; M.y1 = y; M.y2 = y + 1; return; }
    if (x < M.x1) M.x1 = x;
    if (x2 > M.x2) M.x2 = x2;
    if (y < M.y1) M.y1 = y;
    if (y >= M.y2) M.y2 = y + 1;
}

/* PIX HELD: how many pixel rows there are to keep in order */
static u32 all_rows(void)
{
    return M.m.show && M.m.height > _fb->height ? M.m.height : _fb->height;
}

/* PIX HELD: n bytes of D.line to pixel x of pixel row y */
static void line_out(u32 x, u32 y, size_t n)
{
    mirror_line(x, x + (u32)n / 4, y, D.line);
    memcpy((u8 *)_fb->fb + (size_t)y * _fb->pitch + (size_t)x * ((_fb->depth + 7) / 8), D.line, n);
}

/* PIX HELD: the next row of pixels of the text row in D.want */
static void draw_line(void)
{
    u32 bpp = (_fb->depth + 7) / 8, gy = D.y / _scale, ink = 0, paper = 0;
    u64 colours = CELL_UNKNOWN;
    u8 *o = D.line;
    for (u32 c = D.x0; c < D.x1; c++) {
        cell_t w = D.want[c];
        if (colours != (w & CELL_INVERT)) {
            colours = w & CELL_INVERT;
            ink = px((u32)(w >> 24) & 0xFFFFFF);
            paper = px((u32)w & 0xFFFFFF);
        }
        u32 bits = spleen_glyphs[w >> 48][gy];
        if (bpp == 4 && _scale == 1) {
            u32 *p = (u32 *)o, d = ink ^ paper;
            for (u32 x = 0; x < GLYPH_W; x++) p[x] = paper ^ (d & -(bits >> (7 - x) & 1));
            o += GLYPH_W * 4;
            continue;
        }
        for (u32 x = 0; x < FONT_W; x++) {
            u32 v = bits & (0x80 >> (x / _scale)) ? ink : paper;
            for (u32 k = 0; k < bpp; k++) *o++ = (u8)(v >> (8 * k));
        }
    }
    line_out(D.x0 * FONT_W, D.row * FONT_H + D.y, (size_t)(o - D.line));
    D.y++;
}

/* PIX HELD: what the cells leave free at the right and at the bottom, black */
static void edge_line(void)
{
    u32 x = D.edge < _rows * FONT_H ? _cols * FONT_W : 0;
    if (D.edge < _fb->height) {
        size_t n = (size_t)(_fb->width - x) * ((_fb->depth + 7) / 8);
        memset(D.line, 0, n);
        line_out(x, D.edge, n);
    }
    mirror_line(x, M.m.width, D.edge, NULL);
    D.edge++;
}

/* PIX HELD: a text row that changed, looked for from the last one on and round.
 * 0: there is none. */
static int next_row(void)
{
    uint64_t f = spin_lock_irq(&fb_tty_lock);
    if (_repaint) {
        _repaint = 0;
        _dirty_all = 1;
        memset(D.shown, 0xFF, (size_t)_rows * _cols * sizeof(cell_t));
        D.edge = _cols * FONT_W < _fb->width || (M.m.show && _cols * FONT_W < M.m.width) ? 0 : _rows * FONT_H;
        D.cur_row = NO_ROW;
    }
    if (_dirty_all) {
        _dirty_all = 0;
        memset(_dirty, 0xFF, sizeof(_dirty));
    }
    u32 r = D.row, n = 0;
    do r = r + 1 < _rows ? r + 1 : 0;
    while (!(_dirty[r / 32] >> (r % 32) & 1) && ++n < _rows);
    if (n < _rows) {
        _dirty[r / 32] &= ~(1u << (r % 32));
        memcpy(D.want, vrow(A, r), _cols * sizeof(cell_t));
        if (D.cur_row == r) D.cur_row = NO_ROW;
        if (A->cur_row == r && A->cursor_visible && _blink_state) {
            if (D.cur_row != NO_ROW) row_dirty(D.cur_row);   /* it is still drawn there */
            D.cur_row = r;
            D.cur_col = A->cur_col;
            D.want[D.cur_col] ^= CELL_INVERT;
        }
    }
    spin_unlock_irq(&fb_tty_lock, f);
    if (n >= _rows) return 0;
    cell_t *s = D.shown + (size_t)r * _cols;
    u32 a = 0, b = _cols;
    while (a < b && s[a] == D.want[a]) a++;
    while (b > a && s[b - 1] == D.want[b - 1]) b--;
    memcpy(s + a, D.want + a, (b - a) * sizeof(cell_t));
    D.row = r;
    D.x0 = a;
    D.x1 = b;
    D.y = a < b ? 0 : FONT_H;
    return 1;
}

/* One step of the drawing, by whoever calls: a row of pixels out, or a row of
 * text looked at. 0: the screen shows the text, or is not ours. */
static int draw_step(void)
{
    uint64_t f = spin_lock_irq(&pix_lock);
    int more = !_graphics && !_covered;
    if (more) {
        if (D.y < FONT_H) draw_line();
        else if (next_row()) ;
        else if (D.edge < all_rows()) edge_line();
        else more = 0;
    }
    spin_unlock_irq(&pix_lock, f);
    return more;
}

/* No lock held: the display told what was drawn in its memory. 0: it did not take it. */
static int mirror_show(void)
{
    uint64_t f = spin_lock_irq(&pix_lock);
    u32 x1 = M.x1, y1 = M.y1, x2 = M.x2, y2 = M.y2;
    int (*show)(u32, u32, u32, u32, int) = M.m.show;
    int ours = show && x1 < x2 && !_graphics && !_covered;   /* else all of it is drawn anew when the screen comes back */
    M.x1 = M.x2 = 0;
    spin_unlock_irq(&pix_lock, f);
    if (!ours || show(x1, y1, x2, y2, sync_draw) == 0) return 1;
    f = spin_lock_irq(&pix_lock);
    if (M.x1 >= M.x2) { M.x1 = x1; M.y1 = y1; M.x2 = x2; M.y2 = y2; }
    else {
        if (x1 < M.x1) M.x1 = x1;
        if (y1 < M.y1) M.y1 = y1;
        if (x2 > M.x2) M.x2 = x2;
        if (y2 > M.y2) M.y2 = y2;
    }
    if (M.x2 > M.m.width) M.x2 = M.m.width;          /* it may be another display memory by now */
    if (M.y2 > M.m.height) M.y2 = M.m.height;
    if (M.y1 >= M.y2) M.x1 = M.x2 = 0;
    spin_unlock_irq(&pix_lock, f);
    return 0;
}

void fb_tty_mirror(const fb_mirror_t *m)
{
    uint64_t f = spin_lock_irq(&pix_lock);
    if (m && _fb && _fb->depth == 32 && _fb->red_shift == 16 && _fb->green_shift == 8 && !_fb->blue_shift) M.m = *m;
    else memset(&M.m, 0, sizeof(M.m));
    M.x1 = M.x2 = 0;
    int text = !_graphics && !_covered;
    spin_unlock_irq(&pix_lock, f);
    if (!_fb || !m || !text) return;
    f = spin_lock_irq(&fb_tty_lock);
    _repaint = 1;
    spin_unlock_irq(&fb_tty_lock, f);
    fb_tty_flush();
}

/* What has changed until now, to the screen: what is left of the round under way
 * and one more, the margins included. A program that never stops writing does
 * not keep us longer; what it wrote meanwhile stays due. */
static void draw_now(void)
{
    _due = 0;
    u32 n = 4 * (all_rows() + _rows);
    while (n && draw_step()) n--;
    if (!mirror_show() || !n) _due = 1;
}

/* LOCK HELD: there is something to draw. The cursor may have moved: the row it
 * is drawn in, the row it is in. */
static void want_drawn(void)
{
    if (_graphics || _covered) return;       /* all of it is drawn when the screen comes back */
    if (D.cur_row != NO_ROW) row_dirty(D.cur_row);
    row_dirty(A->cur_row);
    if (!_due) { _due_since = kernel_ticks; _due = 1; }
}

#define FRAME_NS    16666667ULL          /* pictures of a flood: no more often than a screen shows them */
#define REST_MAX_NS 250000000ULL

/* The drawer. After a picture it rests three times as long as it took, so a
 * screen that is slow to write leaves the CPU to the work whose text it shows. */
static void draw_thread(void)
{
    for (;;) {
        uint64_t f = spin_lock_irq(&fb_tty_lock);
        while (!_due) {
            sleep_on_locked(&draw_wq, &fb_tty_lock, f);
            f = spin_lock_irq(&fb_tty_lock);
        }
        spin_unlock_irq(&fb_tty_lock, f);
        uint64_t t = mono_ns();
        draw_now();
        uint64_t end = mono_ns(), rest = 3 * (end - t);
        if (rest > REST_MAX_NS) rest = REST_MAX_NS;
        if (end - t + rest < FRAME_NS) rest = FRAME_NS - (end - t);
        task_sleep_until_ns(end + rest);
    }
}

/* The boot is over: from here on the thread draws. */
void fb_tty_start(void)
{
    if (_fb && sync_draw && proc_create("fbcon", draw_thread) > 0) sync_draw = 0;
}

/* The end (a panic, a machine being switched off): no thread will run again, so
 * whoever writes draws. */
void fb_tty_sync(void)
{
    sync_draw = 1;
}

/* What was written so far is on the screen when this returns, unless a program
 * or the boot screen has it (tcdrain, a read of /dev/fb0). */
void fb_tty_drain(void)
{
    if (!_fb) return;
    uint64_t f = spin_lock_irq(&fb_tty_lock);
    want_drawn();                            /* a cursor that moved, too */
    spin_unlock_irq(&fb_tty_lock, f);
    draw_now();
}

/* The text is complete for now: have it drawn. */
void fb_tty_flush(void)
{
    if (!_fb) return;
    uint64_t f = spin_lock_irq(&fb_tty_lock);
    want_drawn();
    spin_unlock_irq(&fb_tty_lock, f);
    if (sync_draw) draw_now();
    else if (_due) wake_up(&draw_wq);
}

/* PIX HELD, the screen about to be someone else's: our cursor does not stay in
 * the picture. */
static void cursor_off(void)
{
    if (D.cur_row == NO_ROW || !D.want) return;
    D.row = D.cur_row;
    D.x0 = D.cur_col;
    D.x1 = D.x0 + 1;
    D.want[D.x0] = D.shown[(size_t)D.row * _cols + D.x0] ^ CELL_INVERT;
    for (D.y = 0; D.y < FONT_H; ) draw_line();
    D.cur_row = NO_ROW;
}

/* who has the pixels: *who is _graphics or _covered. 1: that changed */
static int screen_give(volatile int *who, int on)
{
    uint64_t f = spin_lock_irq(&pix_lock);
    int was = *who;
    if (on && !_graphics && !_covered) cursor_off();
    *who = on;
    spin_unlock_irq(&pix_lock, f);
    if (was == on) return 0;
    if (!on) {
        f = spin_lock_irq(&fb_tty_lock);
        _repaint = 1;                        /* it is as they left it */
        spin_unlock_irq(&fb_tty_lock, f);
        fb_tty_flush();
    }
    return 1;
}

/* ── rows and cells ── LOCK HELD */
static u32 reg_bot(void) { return V->scr_bot && V->scr_bot < _rows ? V->scr_bot : _rows - 1; }
static u32 reg_top(void) { return V->scr_top < reg_bot() ? V->scr_top : 0; }

/* cells c0..c1-1 of row r to the background, as an erase leaves them (reverse
 * video has no part in it, as in Linux) */
static void cells_blank(u32 r, u32 c0, u32 c1)
{
    if (c1 > _cols) c1 = _cols;
    if (c0 < c1) cells_fill(vrow(V, r) + c0, c1 - c0);
    if (V == A) row_dirty(r);
}

/* the region's rows top..bot up (down) by n, n blank rows at its bottom (top) */
static void region_move(u32 top, u32 bot, u32 n, int up)
{
    u32 rows = bot - top + 1;
    if (n > rows) n = rows;
    u16 *m = V->map + top;
    while (n--) {
        u16 freed = up ? m[0] : m[rows - 1];
        if (up) memmove(m, m + 1, (rows - 1) * sizeof(*m));
        else    memmove(m + 1, m, (rows - 1) * sizeof(*m));
        m[up ? rows - 1 : 0] = freed;
        cells_blank(up ? bot : top, 0, _cols);
    }
    if (V != A) return;
    if (rows == _rows) _dirty_all = 1;
    else for (u32 r = top; r <= bot; r++) row_dirty(r);
}

static void region_up(u32 top, u32 bot, u32 n)   { region_move(top, bot, n, 1); }
static void region_down(u32 top, u32 bot, u32 n) { region_move(top, bot, n, 0); }

/* line feed: down a row, at the region's bottom the region scrolls */
static void do_index(void)
{
    if (_cur_row == reg_bot()) region_up(reg_top(), reg_bot(), 1);
    else if (_cur_row < _rows - 1) _cur_row++;
}

static void do_rindex(void)
{
    if (_cur_row == reg_top()) region_down(reg_top(), reg_bot(), 1);
    else if (_cur_row > 0) _cur_row--;
}

/* the cells of the cursor's row from col on, right by n (insert) or left (delete) */
static void cells_shift(int right, u32 n)
{
    u32 c = _cur_col;
    if (n > _cols - c) n = _cols - c;
    cell_t *l = vrow(V, _cur_row);
    if (right) memmove(l + c + n, l + c, (size_t)(_cols - c - n) * sizeof(*l));
    else       memmove(l + c, l + c + n, (size_t)(_cols - c - n) * sizeof(*l));
    if (right) cells_blank(_cur_row, c, c + n);
    else       cells_blank(_cur_row, _cols - n, _cols);
}

/* DEC Special Graphics, 0x5f-0x7e: what ESC ( 0 makes of them (Linux's vt
 * GRAF_MAP, xterm's) */
static const u16 dec_graphics[32] = {
    0x0020, 0x25C6, 0x2592, 0x2409, 0x240C, 0x240D, 0x240A, 0x00B0,
    0x00B1, 0x2424, 0x240B, 0x2518, 0x2510, 0x250C, 0x2514, 0x253C,
    0x23BA, 0x23BB, 0x2500, 0x23BC, 0x23BD, 0x251C, 0x2524, 0x2534,
    0x252C, 0x2502, 0x2264, 0x2265, 0x03C0, 0x2260, 0x00A3, 0x00B7,
};

static void save_cursor(void)
{
    V->sv_col = _cur_col; V->sv_row = _cur_row; V->sv_fg = _cur_fg; V->sv_bg = _cur_bg;
    V->sv_bold = _bold; V->sv_rev = V->reverse; V->sv_gl = V->gl;
    V->sv = 1;
}

static void restore_cursor(void)
{
    _cur_col = V->sv_col < _cols ? V->sv_col : _cols - 1;
    _cur_row = V->sv_row < _rows ? V->sv_row : _rows - 1;
    if (V->sv) { _cur_fg = V->sv_fg; _cur_bg = V->sv_bg; }
    _bold = V->sv_bold; V->reverse = V->sv_rev; V->gl = (u8)V->sv_gl;
    V->wrap_pending = 0;
}

/* LOCK HELD */
static void put_codepoint(u32 cp)
{
    if (!_fb) return;
    if ((cp < 0x20 || cp == 0x7F) && cp != 0x0E && cp != 0x0F) V->wrap_pending = 0;   /* a glyph keeps it */
    if (cp == '\n' || cp == 0x0B || cp == 0x0C) {
        _cur_col = 0; do_index();
    } else if (cp == 0x0E || cp == 0x0F) {
        V->gl = cp == 0x0E;   /* SO: G1, SI: G0 */
    } else if (cp == '\r') {
        _cur_col = 0;
    } else if (cp == '\b') {
        /* Backspace is cursor-left only, exactly like a serial terminal — it must
         * NOT blank the cell. The line discipline erases by sending "\b \b" (left,
         * space, left); if \b also blanked, the middle space would print and, at
         * column 0 where \b is a no-op, leave a stray blank glyph on the fb while
         * the serial side stayed correct. */
        if (_cur_col > 0) _cur_col--;
    } else if (cp == '\t') {
        _cur_col = (_cur_col + 8) & ~7u;   /* stops at the last column, as Linux */
        if (_cur_col >= _cols) _cur_col = _cols - 1;
    } else if (cp < 0x20 || cp == 0x7F) {
        /* other C0 controls (BEL, NUL, ...) and DEL print nothing — they must
         * not advance the cursor the way a glyph would (a serial terminal just
         * beeps/ignores them; the framebuffer must match). */
    } else {
        if (V->g[V->gl] && cp >= 0x5F && cp <= 0x7E) cp = dec_graphics[cp - 0x5F];
        /* The last column wraps at the next glyph, not at this one: a program
         * that writes the bottom right cell (every whiptail and dialog box) must
         * not scroll the screen up a line under it. */
        if (V->wrap_pending) { V->wrap_pending = 0; _cur_col = 0; do_index(); }
        put_cell(_cur_col, _cur_row, cp);
        if (_cur_col + 1 >= _cols) V->wrap_pending = 1;
        else _cur_col++;
    }
    if (_cur_row >= _rows) _cur_row = _rows - 1;
    _blink_state = 1;
    _blink_ticks = 0;
}

/* LOCK HELD */
static u32 ansi256(int n)
{
    if (n < 16) return _ansi16[n];
    if (n >= 232) {
        u8 v = (u8)(8 + (n - 232) * 10);
        return RGB(v, v, v);
    }
    n -= 16;
    u8 r = (u8)((n / 36) * 51);
    u8 g = (u8)(((n / 6) % 6) * 51);
    u8 b = (u8)((n % 6) * 51);
    return RGB(r, g, b);
}

/* LOCK HELD — process SGR params accumulated in _csi_params[0.._csi_n-1] */
static void handle_sgr(void)
{
    if (_csi_n == 0) { _cur_fg = _def_fg; _cur_bg = _def_bg; _bold = 0; V->reverse = 0; return; }
    int i = 0;
    while (i < _csi_n) {
        int p = _csi_params[i++];
        switch (p) {
        case 0:  _cur_fg = _def_fg; _cur_bg = _def_bg; _bold = 0; V->reverse = 0; break;
        case 1:  _bold = 1; break;
        case 22: _bold = 0; break;
        case 7:  V->reverse = 1; break;
        case 27: V->reverse = 0; break;
        case 39: _cur_fg = _def_fg; break;
        case 49: _cur_bg = _def_bg; break;
        case 30: case 31: case 32: case 33:
        case 34: case 35: case 36: case 37:
            _cur_fg = _ansi16[p - 30 + (_bold ? 8 : 0)]; break;
        case 40: case 41: case 42: case 43:
        case 44: case 45: case 46: case 47:
            _cur_bg = _ansi16[p - 40]; break;
        case 90: case 91: case 92: case 93:
        case 94: case 95: case 96: case 97:
            _cur_fg = _ansi16[p - 90 + 8]; break;
        case 100: case 101: case 102: case 103:
        case 104: case 105: case 106: case 107:
            _cur_bg = _ansi16[p - 100 + 8]; break;
        case 38:
            if (i + 1 < _csi_n && _csi_params[i] == 5) {
                _cur_fg = ansi256(_csi_params[i + 1]); i += 2;
            } else if (_csi_colon && i + 4 < _csi_n && _csi_params[i] == 2) {   /* 2:colourspace:r:g:b */
                _cur_fg = RGB(_csi_params[i+2], _csi_params[i+3], _csi_params[i+4]); i += 5;
            } else if (i + 3 < _csi_n && _csi_params[i] == 2) {
                _cur_fg = RGB(_csi_params[i+1], _csi_params[i+2], _csi_params[i+3]); i += 4;
            }
            break;
        case 48:
            if (i + 1 < _csi_n && _csi_params[i] == 5) {
                _cur_bg = ansi256(_csi_params[i + 1]); i += 2;
            } else if (_csi_colon && i + 4 < _csi_n && _csi_params[i] == 2) {   /* 2:colourspace:r:g:b */
                _cur_bg = RGB(_csi_params[i+2], _csi_params[i+3], _csi_params[i+4]); i += 5;
            } else if (i + 3 < _csi_n && _csi_params[i] == 2) {
                _cur_bg = RGB(_csi_params[i+1], _csi_params[i+2], _csi_params[i+3]); i += 4;
            }
            break;
        default: break;
        }
    }
}

/* LOCK HELD */
static void execute_csi(char cmd)
{
    int p0 = (_csi_n > 0) ? _csi_params[0] : 0;
    int p1 = (_csi_n > 1) ? _csi_params[1] : 0;

    if (_csi_private) {
        if (p0 == 25 && (cmd == 'h' || cmd == 'l')) _cursor_visible = cmd == 'h';
        return;
    }

    V->wrap_pending = 0;   /* a cursor motion or an edit ends it */
    switch (cmd) {
    case 'A': {
        u32 n = p0 ? (u32)p0 : 1u;
        _cur_row = (n > _cur_row) ? 0 : _cur_row - n;
        break;
    }
    case 'B': {
        u32 n = p0 ? (u32)p0 : 1u;
        _cur_row = (_cur_row + n >= _rows) ? _rows - 1 : _cur_row + n;
        break;
    }
    case 'C': {
        u32 n = p0 ? (u32)p0 : 1u;
        _cur_col = (_cur_col + n >= _cols) ? _cols - 1 : _cur_col + n;
        break;
    }
    case 'D': {
        u32 n = p0 ? (u32)p0 : 1u;
        _cur_col = (n > _cur_col) ? 0 : _cur_col - n;
        break;
    }
    case 'H': case 'f': {
        u32 row = p0 ? (u32)(p0 - 1) : 0u;
        u32 col = p1 ? (u32)(p1 - 1) : 0u;
        _cur_row = (row >= _rows) ? _rows - 1 : row;
        _cur_col = (col >= _cols) ? _cols - 1 : col;
        break;
    }
    case 'J': {
        if (p0 == 2 || p0 == 3) {
            /* and what else is on the screen goes: a picture written to /dev/fb0 */
            cells_fill(V->cells, _rows * _cols);
            if (V == A) _repaint = 1;
            _cur_col = 0; _cur_row = 0;
        } else if (p0 == 0) {
            cells_blank(_cur_row, _cur_col, _cols);
            for (u32 r = _cur_row + 1; r < _rows; r++) cells_blank(r, 0, _cols);
        } else if (p0 == 1) {
            for (u32 r = 0; r < _cur_row; r++) cells_blank(r, 0, _cols);
            cells_blank(_cur_row, 0, _cur_col + 1);
        }
        break;
    }
    case 'K': cells_blank(_cur_row, p0 ? 0 : _cur_col, p0 == 1 ? _cur_col + 1 : _cols); break;
    case 'm': handle_sgr(); return;   /* keeps a pending wrap */
    case 'n': break;  /* DSR ignored — busybox uses TIOCGWINSZ */
    case 'G': case '`': {   /* column, absolute */
        u32 col = p0 ? (u32)(p0 - 1) : 0u;
        _cur_col = col >= _cols ? _cols - 1 : col;
        break;
    }
    case 'd': {             /* row, absolute */
        u32 row = p0 ? (u32)(p0 - 1) : 0u;
        _cur_row = row >= _rows ? _rows - 1 : row;
        break;
    }
    case 'E': case 'F': {   /* next / previous line, column 0 */
        u32 n = p0 ? (u32)p0 : 1u;
        if (cmd == 'E') _cur_row = _cur_row + n >= _rows ? _rows - 1 : _cur_row + n;
        else            _cur_row = n > _cur_row ? 0 : _cur_row - n;
        _cur_col = 0;
        break;
    }
    case 'r': {             /* DECSTBM: the scroll region, then home */
        u32 t = p0 ? (u32)(p0 - 1) : 0u, b = p1 ? (u32)(p1 - 1) : _rows - 1;
        if (b >= _rows) b = _rows - 1;
        if (t < b) { V->scr_top = t; V->scr_bot = b == _rows - 1 ? 0 : b; }
        _cur_row = 0; _cur_col = 0;
        break;
    }
    case 'L': case 'M': {   /* insert / delete lines at the cursor, inside the region */
        u32 n = p0 ? (u32)p0 : 1u;
        if (_cur_row >= reg_top() && _cur_row <= reg_bot()) {
            if (cmd == 'L') region_down(_cur_row, reg_bot(), n);
            else            region_up(_cur_row, reg_bot(), n);
        }
        _cur_col = 0;
        break;
    }
    case 'S': region_up(reg_top(), reg_bot(), p0 ? (u32)p0 : 1u); break;
    case 'T': region_down(reg_top(), reg_bot(), p0 ? (u32)p0 : 1u); break;
    case '@': cells_shift(1, p0 ? (u32)p0 : 1u); break;   /* insert blanks */
    case 'P': cells_shift(0, p0 ? (u32)p0 : 1u); break;   /* delete characters */
    case 'X': cells_blank(_cur_row, _cur_col, _cur_col + (p0 ? (u32)p0 : 1u)); break;
    case 's': save_cursor(); break;
    case 'u': restore_cursor(); break;
    default: break;
    }
}

static void fb_tty_tick(void);

/* 1 below 2560x1440, 2 from there; ranix.fontscale=N (1-3) overrides. */
static u32 pick_scale(const fb_info_t *fb)
{
    char b[4];
    if (cmdline_get("ranix.fontscale", b, sizeof(b)) && b[0] >= '1' && b[0] <= '3' && !b[1])
        return (u32)(b[0] - '0');
    return (fb->width >= 2560 && fb->height >= 1440) ? 2 : 1;
}

static int cursor_default = 1;               /* vt.global_cursor_default=0: none until a program shows it, as on Linux */

/* LOCK HELD: a fresh VT's state around the memory of its cells and map */
static void vc_setup(vc_t *v, void *mem)
{
    v->cells = mem;
    v->map = (u16 *)(v->cells + (size_t)_rows * _cols);
    v->cur_col = 0; v->cur_row = 0;
    v->cursor_visible = cursor_default;
    v->cur_fg = v->def_fg; v->cur_bg = v->def_bg; v->bold = 0;
    v->esc_state = ESC_NONE; v->csi_n = 0; v->csi_private = 0;
    v->u8_state = 0; v->u8_cp = 0;
    for (u32 r = 0; r < _rows; r++) v->map[r] = (u16)r;
    for (u32 i = 0; i < _rows * _cols; i++) v->cells[i] = CELL(0, 0, v->def_bg);
}

static void *vc_mem(void) { return kmalloc(((size_t)_cols * sizeof(cell_t) + sizeof(u16)) * _rows); }

void fb_tty_init(fb_info_t *fb)
{
    char arg[4];
    if (cmdline_get("vt.global_cursor_default", arg, sizeof(arg)) && arg[0] == '0') cursor_default = 0;
    _scale = pick_scale(fb);
    _fb    = fb;
    _cols  = fb->width  / FONT_W;
    _rows  = fb->height / FONT_H;
    if (_rows > DIRTY_WORDS * 32) _rows = DIRTY_WORDS * 32;

    void *mem = vc_mem();
    D.shown = kmalloc((size_t)_rows * _cols * sizeof(cell_t));
    D.want  = kmalloc((size_t)_cols * sizeof(cell_t));
    D.line  = kmalloc((size_t)fb->width * 4);
    if (!_cols || !_rows || !mem || !D.shown || !D.want || !D.line) {
        kfree(mem); kfree(D.shown); kfree(D.want); kfree(D.line);
        D.shown = D.want = NULL;
        _fb = NULL;                          /* no room: no text console */
        return;
    }
    for (int n = 1; n <= FB_TTY_VTS; n++) vc_colours(&vcs[n]);
    vc_setup(A, mem);
    D.y = FONT_H;
    D.cur_row = NO_ROW;
    /* Quiet boot: the boot screen paints next, and a black frame in between
     * would flicker. */
    _covered = splash_wanted();
    _repaint = 1;
    fb_tty_flush();
    tick_register(fb_tty_tick);
}

const u8 *fb_tty_glyph(u32 cp) { return spleen_lookup(cp); }

void fb_tty_get_font(int *w, int *h)
{
    if (w) *w = (int)FONT_W;
    if (h) *h = (int)FONT_H;
}

void fb_tty_get_size(int *cols, int *rows)
{
    if (cols) *cols = (int)_cols;
    if (rows) *rows = (int)_rows;
}

void fb_tty_get_cursor(int *col, int *row)
{
    if (col) *col = (int)_cur_col;
    if (row) *row = (int)_cur_row;
}

/* LOCK HELD */
static void _putchar_locked(unsigned char u)
{
    if (_esc_state == ESC_ESC) {
        if (u == '[') {
            _esc_state = ESC_CSI;
            _csi_n = 0; _csi_private = 0; _csi_colon = 0;
            for (int i = 0; i < MAX_PARAMS; i++) _csi_params[i] = 0;
        } else if (u == ']') {
            _esc_state = ESC_OSC;
            _csi_n = 0;
        } else if (u == '(' || u == ')') {
            _esc_state = u == '(' ? ESC_SCS0 : ESC_SCS1;
        } else if (u == '#') {
            _esc_state = ESC_HASH;
        } else {
            _esc_state = ESC_NONE;
            switch (u) {
            case '7': save_cursor(); break;
            case '8': restore_cursor(); break;
            case 'M': V->wrap_pending = 0; do_rindex(); break;              /* reverse index */
            case 'D': V->wrap_pending = 0; do_index(); break;               /* index */
            case 'E': V->wrap_pending = 0; _cur_col = 0; do_index(); break; /* next line */
            case 'c':                                                       /* reset */
                V->scr_top = V->scr_bot = 0; V->g[0] = V->g[1] = 0; V->gl = 0;
                V->reverse = 0; V->wrap_pending = 0; _bold = 0;
                _cur_fg = _def_fg; _cur_bg = _def_bg;
                _csi_n = 1; _csi_params[0] = 2; _csi_private = 0; execute_csi('J');
                break;
            default: break;
            }
        }
        return;
    }
    if (_esc_state == ESC_SCS0 || _esc_state == ESC_SCS1) {
        V->g[_esc_state == ESC_SCS1] = u == '0';   /* '0' line drawing; 'B', 'U', anything else text */
        _esc_state = ESC_NONE;
        return;
    }
    if (_esc_state == ESC_HASH) { _esc_state = ESC_NONE; return; }

    /* ECMA-48: parameter bytes 0x30-0x3F, then intermediate bytes 0x20-0x2F,
     * then one final byte 0x40-0x7E. ':' separates sub-parameters (ITU T.416,
     * "38:5:n", "38:2::r:g:b"), kept here as parameters of their own; '<' '='
     * '>' '?' mark a private sequence. Anything else ends the sequence. */
    if (_esc_state == ESC_CSI) {
        if (u >= '<' && u <= '?') { _csi_private = 1; return; }
        if (u >= '0' && u <= '9') {
            if (_csi_n == 0) _csi_n = 1;
            _csi_params[_csi_n - 1] = _csi_params[_csi_n - 1] * 10 + (u - '0');
            return;
        }
        if (u == ';' || u == ':') {
            if (u == ':') _csi_colon = 1;
            if (_csi_n == 0) _csi_n = 1;
            if (_csi_n < MAX_PARAMS) { _csi_n++; _csi_params[_csi_n - 1] = 0; }
            return;
        }
        if (u >= 0x20 && u <= 0x2F) { _csi_private = 1; return; }   /* intermediates: DECSCUSR "2 q" etc., not ours */
        if (u >= 0x40 && u <= 0x7E) execute_csi((char)u);
        _esc_state = ESC_NONE;
        return;
    }

    if (_esc_state == ESC_PAL) {
        int d = u >= '0' && u <= '9' ? u - '0' : (u | 0x20) >= 'a' && (u | 0x20) <= 'f' ? (u | 0x20) - 'a' + 10 : -1;
        if (d >= 0) _csi_params[_csi_n++] = d;
        if (_csi_n == 7) {
            const int *c = _csi_params;
            const u8 rgb[3] = { (u8)(c[1] << 4 | c[2]), (u8)(c[3] << 4 | c[4]), (u8)(c[5] << 4 | c[6]) };
            vc_colour(V, c[0], rgb);
        }
        if (d < 0 || _csi_n == 7) _esc_state = ESC_NONE;
        return;
    }

    if (_esc_state == ESC_OSC) {
        int first = _csi_n == 0;
        _csi_n = 1;
        if (first && u == 'P') {          /* the Linux console's own two: they have no end */
            _esc_state = ESC_PAL;
            _csi_n = 0;
        } else if (first && u == 'R') {
            vc_colours(V);
            _esc_state = ESC_NONE;
        } else if (u == 0x07 || u == 0x9C) {
            _esc_state = ESC_NONE;
        } else if (u == 0x1B) {
            _esc_state = ESC_ESC;
        }
        return;
    }

    if (u == 0x1B) {
        _esc_state = ESC_ESC;
        utf8_state = 0;
        return;
    }

    if (u < 0x80) {
        utf8_state = 0;
        put_codepoint(u);
    } else if (u >= 0xC0 && u <= 0xDF) {
        utf8_cp = u & 0x1F;
        utf8_state = 1;
    } else if (u >= 0xE0 && u <= 0xEF) {
        utf8_cp = u & 0x0F;
        utf8_state = 2;
    } else if (u >= 0x80 && u <= 0xBF) {
        if (utf8_state > 0) {
            utf8_cp = (utf8_cp << 6) | (u & 0x3F);
            if (--utf8_state == 0) put_codepoint(utf8_cp);
        } else {
            put_codepoint('?');
        }
    } else {
        utf8_state = 0;
        put_codepoint('?');
    }
}

/* Text for v (NULL: the VT in front when it begins). The lock is given back in
 * between: a long write holds nobody else up, nor interrupts off. */
#define HOLD_CHARS 256
#define HOLD_CELLS 16384
static void vt_put(vc_t *v, const char *buf, size_t len)
{
    for (size_t i = 0; i < len; ) {
        uint64_t f = spin_lock_irq(&fb_tty_lock);
        if (!v) v = A;
        if (!v->cells) { spin_unlock_irq(&fb_tty_lock, f); return; }
        V = v;
        _filled = 0;
        size_t end = len - i > HOLD_CHARS ? i + HOLD_CHARS : len;
        while (i < end && _filled < HOLD_CELLS) _putchar_locked((unsigned char)buf[i++]);
        V = A;
        spin_unlock_irq(&fb_tty_lock, f);
    }
}

void fb_tty_write(const char *buf, size_t len)
{
    if (!_fb) return;   /* no framebuffer: an escape sequence must not reach _fb */
    vt_put(NULL, buf, len);
}

/* A kernel line for the VT in front. new_line: buf begins a kernel line,
 * which then starts at the left margin: when a program left the cursor
 * mid-line (a prompt, a progress bar, an echoed ^C) that line is ended
 * first, so neither text is cut into the other. The kernel's text is plain:
 * an escape sequence or UTF-8 character the program left half written does
 * not swallow it, and goes on after it. */
void fb_tty_kernel_write(const char *buf, size_t len, int new_line)
{
    if (!_fb) return;
    uint64_t f = spin_lock_irq(&fb_tty_lock);
    int esc = _esc_state;
    u32 u8s = utf8_state, u8cp = utf8_cp;
    _esc_state = ESC_NONE;
    utf8_state = 0;
    if (new_line && (_cur_col || V->wrap_pending)) put_codepoint('\n');
    for (size_t i = 0; i < len; i++)
        _putchar_locked((unsigned char)buf[i]);
    _esc_state = esc;
    utf8_state = u8s;
    utf8_cp = u8cp;
    int line = len && buf[len - 1] == '\n';
    if (line) want_drawn();
    spin_unlock_irq(&fb_tty_lock, f);
    /* The thread is woken by the next tick, not from here: a kernel line can
     * come from anywhere, the scheduler with its locks held as well. */
    if (line && sync_draw) draw_now();
}

/* ── virtual terminals ─────────────────────────────────────── */

/* VT n's cells, made on first use (outside the lock: it may sleep). 0, or
 * -ENOMEM when there is no room for one more screen. */
static int vc_ensure(int n)
{
    if (!_fb) return 0;
    if (vcs[n].cells) return 0;
    void *mem = vc_mem();
    if (!mem) return -12;
    uint64_t f = spin_lock_irq(&fb_tty_lock);
    int used = !vcs[n].cells;
    if (used) vc_setup(&vcs[n], mem);
    spin_unlock_irq(&fb_tty_lock, f);
    if (!used) kfree(mem);
    return 0;
}

int fb_tty_vt_ready(int n)
{
    if (n < 1 || n > FB_TTY_VTS) return -6;   /* ENXIO */
    return vc_ensure(n);
}

int fb_tty_active(void) { return (int)(A - vcs); }

/* Text for VT n (0: the one in front). Behind, it only changes that VT's
 * cells; in front it shows as any console write. */
void fb_tty_write_vt(int n, const char *buf, size_t len)
{
    if (!_fb) return;
    if (n < 0 || n > FB_TTY_VTS) return;
    if (n && vc_ensure(n)) return;            /* no room: that VT shows nothing */
    vt_put(n ? &vcs[n] : NULL, buf, len);
}

void fb_tty_get_cursor_vt(int n, int *col, int *row)
{
    vc_t *v = (n >= 1 && n <= FB_TTY_VTS) ? &vcs[n] : A;
    if (col) *col = (int)v->cur_col;
    if (row) *row = (int)v->cur_row;
}

/* Bring VT n in front: its text to the screen. Not while a program
 * owns the pixels (KD_GRAPHICS) or the boot screen covers them: the switch
 * still happens, and shows when text comes back. So it does with no framebuffer
 * at all, on a machine whose one display is a DRM device: a display server
 * waits there to be in front as on any other. 0, or -ENXIO / -ENOMEM. */
int fb_tty_switch(int n)
{
    if (n < 1 || n > FB_TTY_VTS) return -6;
    int r = vc_ensure(n);
    if (r) return r;
    uint64_t f = spin_lock_irq(&fb_tty_lock);
    if (&vcs[n] != A) {
        A = V = &vcs[n];
        _dirty_all = 1;
        _blink_state = 1;
        _blink_ticks = 0;
    }
    spin_unlock_irq(&fb_tty_lock, f);
    fb_tty_flush();
    return 0;
}

/* What programs wrote to the console (prompts, fsck questions), the newest
 * CON_RING bytes: the boot screen's reveal puts them back under the kernel log,
 * so a prompt written behind the cover is not lost. */
#define CON_RING 2048
static char     con_ring[CON_RING];
static uint64_t con_total;

void fb_tty_console_write(const char *buf, size_t len)
{
    uint64_t f = spin_lock_irq(&fb_tty_lock);
    for (size_t i = 0; i < len; i++) con_ring[(con_total + i) % CON_RING] = buf[i];
    con_total += len;
    spin_unlock_irq(&fb_tty_lock, f);
    fb_tty_write(buf, len);
}

/* The newest console bytes, oldest first, at most cap: their count */
size_t fb_tty_console_tail(char *out, size_t cap)
{
    uint64_t f = spin_lock_irq(&fb_tty_lock);
    size_t n = con_total < CON_RING ? (size_t)con_total : CON_RING;
    if (n > cap) n = cap;
    for (size_t i = 0; i < n; i++) out[i] = con_ring[(con_total - n + i) % CON_RING];
    spin_unlock_irq(&fb_tty_lock, f);
    return n;
}

/* LOCK NOT HELD. A panic or a program's exit may land here: text wins. */
void fb_tty_set_graphics(int on)
{
    if (!_fb || !screen_give(&_graphics, !!on)) return;
    /* outside the lock: the boot screen paints, or lets the desktop have it */
    if (on) splash_display_taken();
    else    splash_display_back();
}

/* LOCK NOT HELD. on: stop drawing text (the boot screen paints); off: the
 * text comes back. Not while a program owns the pixels. */
void fb_tty_set_cover(int on)
{
    if (_fb) screen_give(&_covered, !!on);
}

int fb_tty_get_cover(void) { return _covered; }

int fb_tty_get_graphics(void) { return _graphics; }

/* An empty screen, whoever had it: a panic clears to show itself, over the
 * boot screen and a desktop too. */
void fb_tty_clear(void)
{
    if (!_fb) return;
    uint64_t f = spin_lock_irq(&pix_lock);
    _graphics = 0;
    _covered  = 0;
    spin_unlock_irq(&pix_lock, f);
    f = spin_lock_irq(&fb_tty_lock);
    V = A;                         /* a panic may have cut a write to another VT */
    _cur_col  = 0;
    _cur_row  = 0;
    _cur_fg   = _def_fg;
    _cur_bg   = _def_bg;
    _bold     = 0;
    cells_fill(V->cells, _rows * _cols);
    _repaint  = 1;
    spin_unlock_irq(&fb_tty_lock, f);
    fb_tty_flush();
}

/* The boot CPU's timer: the cursor blinks, kernel lines wake the drawer. If
 * that has had no turn for a second (every CPU busy with real-time work, a
 * scheduler that is stuck), the text gets on the screen from here, a little
 * at a time. */
static void fb_tty_tick(void)
{
    if (_graphics || _covered) return;
    if (++_blink_ticks >= TIMER_HZ / 2) {
        uint64_t f = spin_lock_irq(&fb_tty_lock);
        _blink_ticks = 0;
        _blink_state ^= 1;
        if (A->cursor_visible) want_drawn();
        spin_unlock_irq(&fb_tty_lock, f);
        if (sync_draw && _due) draw_now();
    }
    if (!_due || sync_draw) return;
    wake_up(&draw_wq);
    if (kernel_ticks - _due_since > TIMER_HZ)
        for (int i = 0; i < 4; i++) draw_step();
}
