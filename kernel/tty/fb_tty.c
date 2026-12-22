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
#include <kernel/cmdline.h>
#include <kernel/tty/splash.h>

/* The glyphs are Spleen 8x16. On a big screen (2560x1440 and up) each glyph
 * pixel is drawn as a 2x2 block, so the text stays as large to the eye as on
 * a laptop; ranix.fontscale=1..3 chooses by hand. */
#define GLYPH_W 8
#define GLYPH_H 16
static u32 _scale = 1;
#define FONT_W  (GLYPH_W * _scale)
#define FONT_H  (GLYPH_H * _scale)

/* _fb is what the console draws into: the real framebuffer when it has 32-bit
 * pixels, otherwise a 32-bit view (_virt) whose rows are converted to the
 * screen's 24- or 16-bit pixels (_hw) as they are copied out. Old VBE BIOSes
 * (Intel G31 and the like) often offer only 24-bit modes. */
static fb_info_t *_fb;
static fb_info_t *_hw;
static fb_info_t  _virt;
static u32  _cols, _rows;

/* ANSI escape state */
#define ESC_NONE  0
#define ESC_ESC   1
#define ESC_CSI   2
#define ESC_OSC   3
#define ESC_SCS0  4   /* ESC ( : the next byte names G0's set */
#define ESC_SCS1  5   /* ESC ) : G1's */
#define ESC_HASH  6   /* ESC # : one byte, ignored (DECALN) */
#define MAX_PARAMS 8

/* One virtual terminal's screen (tty1 to tty6): its text in a shadow of the
 * screen's size, cursor, colours and escape parser. Only the active one is
 * drawn; a write to another updates its shadow, and a switch shows it whole.
 * The shadow's text rows are a ring: a scroll moves top (pixel rows, a
 * multiple of FONT_H) and blanks one row, where it copied the whole shadow up
 * (1.2 MB per line at 640x480, with interrupts off). Pixel rows below the last
 * whole text row are not in the ring. VT 1's shadow is made at boot, the
 * others on first use. */
typedef struct {
    u8  *pix;                 /* the shadow */
    u32  top, cur_col, cur_row;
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
    int  sv_bold, sv_rev, sv_gl;
    u8   g[2], gl;
    int  wrap_pending, reverse;
} vc_t;
static vc_t vcs[FB_TTY_VTS + 1];
static vc_t *A = &vcs[1];   /* on the screen */
static vc_t *V = &vcs[1];   /* being written (LOCK HELD); A outside a write */
#define shadow          (V->pix)
#define _top            (V->top)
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

/* LOCK HELD: logical pixel row y of the shadow */
static inline u8 *srow(u32 y)
{
    u32 ring = _rows * FONT_H;
    if (y < ring) { y += _top; if (y >= ring) y -= ring; }
    return shadow + (size_t)y * _fb->pitch;
}
static u32  _dirty_y0, _dirty_y1;

static spinlock_t fb_tty_lock = SPINLOCK_INIT;

/* cursor state — drawn directly on fb, not in shadow (the active VT's) */
static u32           _cursor_fb_col   = 0;
static u32           _cursor_fb_row   = 0;
static int           _cursor_on_fb    = 0;
static int           _blink_ticks     = 0;
static int           _blink_state     = 1;
static volatile int  _blink_dirty     = 0;

/* KD_GRAPHICS: a program owns the pixels. Text still lands in the shadow and
 * reaches the screen when text mode comes back. */
static int           _graphics        = 0;

/* Covered: the boot screen (splash.c) owns the pixels. Text lands in the
 * shadow as always and shows when the cover is lifted (Esc, an error). */
static int           _covered         = 0;

/* default colours (each VT has its own current ones) */
static u32 _def_fg = 0xFFFFFFFF;
static u32 _def_bg = 0xFF000000;

static inline u32 make_px(u8 r, u8 g, u8 b)
{
    return 0xFF000000u
         | ((u32)r << _fb->red_shift)
         | ((u32)g << _fb->green_shift)
         | ((u32)b << _fb->blue_shift);
}
#define RGB(r,g,b) make_px((r),(g),(b))

static u32 _ansi16[16]; /* populated in fb_tty_init after _fb is set */



/* one 32-bit console pixel (0xAARRGGBB in _virt's layout) as the screen wants it */
static void hw_put(u8 *dst, u32 px)
{
    u32 r = (px >> 16) & 0xff, g = (px >> 8) & 0xff, b = px & 0xff;
    if (_hw->depth == 24) {
        u32 v = r << _hw->red_shift | g << _hw->green_shift | b << _hw->blue_shift;
        dst[0] = (u8)v; dst[1] = (u8)(v >> 8); dst[2] = (u8)(v >> 16);
    } else {   /* 16 (5-6-5) or 15 (5-5-5) bits */
        u32 gb = _hw->depth == 16 ? 6 : 5;
        u16 v = (u16)((r >> 3) << _hw->red_shift | (g >> (8 - gb)) << _hw->green_shift |
                      (b >> 3) << _hw->blue_shift);
        dst[0] = (u8)v; dst[1] = (u8)(v >> 8);
    }
}

/* LOCK HELD: shadow pixels x0..x0+n of row y to the screen */
static void hw_row(u32 y, u32 x0, u32 n, u32 invert)
{
    u32 bpp = (_hw->depth + 7) / 8;
    const u32 *src = (const u32 *)srow(y) + x0;
    u8 *dst = (u8 *)_hw->fb + y * _hw->pitch + x0 * bpp;
    for (u32 x = 0; x < n; x++, dst += bpp) hw_put(dst, src[x] ^ invert);
}

/* LOCK HELD */
static void flush_region(u32 y_start, u32 y_end)
{
    if (y_end > _fb->height) y_end = _fb->height;
    if (y_start >= y_end) return;
    if (_fb != _hw) {
        for (u32 y = y_start; y < y_end; y++) hw_row(y, 0, _fb->width, 0);
        return;
    }
    /* the ring wraps once at most: two runs */
    while (y_start < y_end) {
        u32 ring = _rows * FONT_H, n = y_end - y_start;
        if (y_start < ring && _top) {
            u32 phys = y_start + _top >= ring ? y_start + _top - ring : y_start + _top;
            u32 until_wrap = phys < _top ? ring - y_start : ring - phys;
            if (n > until_wrap) n = until_wrap;
        }
        memcpy((u8 *)_fb->fb + (size_t)y_start * _fb->pitch, srow(y_start), (size_t)n * _fb->pitch);
        y_start += n;
    }
}

/* LOCK HELD */
static void flush_all(void)
{
    if (_fb != _hw) { flush_region(0, _fb->height); return; }
    flush_region(0, _fb->height);
}

/* LOCK HELD */
static void cursor_erase_from_fb(void)
{
    if (!_cursor_on_fb || !_fb || _graphics || _covered || V != A) return;
    u32 px = _cursor_fb_col * FONT_W;
    u32 py = _cursor_fb_row * FONT_H;
    for (u32 y = 0; y < FONT_H && py + y < _fb->height; y++) {
        if (_fb != _hw) { hw_row(py + y, px, FONT_W, 0); continue; }
        u32 *dst = (u32 *)((u8 *)_fb->fb + (py + y) * _fb->pitch) + px;
        u32 *src = (u32 *)srow(py + y) + px;
        for (u32 x = 0; x < FONT_W; x++) dst[x] = src[x];
    }
    _cursor_on_fb = 0;
}

/* LOCK HELD */
static void cursor_draw_on_fb(void)
{
    if (!_cursor_visible || !_fb || !_blink_state || _graphics || _covered || V != A) return;
    u32 px = _cur_col * FONT_W;
    u32 py = _cur_row * FONT_H;
    for (u32 y = 0; y < FONT_H && py + y < _fb->height; y++) {
        if (_fb != _hw) { hw_row(py + y, px, FONT_W, 0x00FFFFFF); continue; }
        u32 *line = (u32 *)((u8 *)_fb->fb + (py + y) * _fb->pitch) + px;
        for (u32 x = 0; x < FONT_W; x++) line[x] ^= 0x00FFFFFF;
    }
    _cursor_fb_col = _cur_col;
    _cursor_fb_row = _cur_row;
    _cursor_on_fb  = 1;
}

/* LOCK HELD */
static void dirty_flush_locked(void)
{
    if (!_fb || _graphics || _covered) return;
    if (_cursor_visible) {
        u32 py = _cur_row * FONT_H;
        if (py < _dirty_y0) _dirty_y0 = py;
        if (py + FONT_H > _dirty_y1) _dirty_y1 = py + FONT_H;
    }
    if (_dirty_y1 > _dirty_y0) {
        cursor_erase_from_fb();
        flush_region(_dirty_y0, _dirty_y1);
        cursor_draw_on_fb();
    }
    _dirty_y0 = _fb->height;
    _dirty_y1 = 0;
}

/* LOCK HELD */
static void scroll_up(void)
{
    u32 row_bytes = FONT_H * _fb->pitch;
    _top += FONT_H;
    if (_top >= _rows * FONT_H) _top = 0;
    u64 bg = (u64)_cur_bg | ((u64)_cur_bg << 32);
    u64 *last = (u64 *)srow((_rows - 1) * FONT_H);   /* the old top row, contiguous */
    u32 count = row_bytes / 8;
    for (u32 i = 0; i < count; i++) last[i] = bg;
    /* dirty region covers entire screen after a scroll */
    if (V == A) { _dirty_y0 = 0; _dirty_y1 = _fb->height; }
}

/* LOCK HELD */
static void draw_glyph(u32 col, u32 row, u32 cp)
{
    const u8 *glyph = spleen_lookup(cp);
    u32 fg = V->reverse ? _cur_bg : _cur_fg, bg = V->reverse ? _cur_fg : _cur_bg;
    u32 px = col * FONT_W;
    u32 py = row * FONT_H;
    for (u32 y = 0; y < FONT_H; y++) {
        u32 *line = (u32 *)srow(py + y);
        u8 bits = glyph[y / _scale];
        for (u32 x = 0; x < FONT_W; x++)
            line[px + x] = (bits & (0x80 >> (x / _scale))) ? fg : bg;
    }
    if (V != A) return;   /* a background VT: only its shadow */
    if (py < _dirty_y0) _dirty_y0 = py;
    if (py + FONT_H > _dirty_y1) _dirty_y1 = py + FONT_H;
}

/* ── rows and cells, moved in the shadow ── LOCK HELD */
static u32 reg_bot(void) { return V->scr_bot && V->scr_bot < _rows ? V->scr_bot : _rows - 1; }
static u32 reg_top(void) { return V->scr_top < reg_bot() ? V->scr_top : 0; }

static void rows_dirty(u32 r0, u32 r1)   /* text rows r0..r1 */
{
    if (V != A) return;
    if (r0 * FONT_H < _dirty_y0) _dirty_y0 = r0 * FONT_H;
    if ((r1 + 1) * FONT_H > _dirty_y1) _dirty_y1 = (r1 + 1) * FONT_H;
}

static void row_copy(u32 dst, u32 src)
{
    for (u32 y = 0; y < FONT_H; y++)
        memcpy(srow(dst * FONT_H + y), srow(src * FONT_H + y), (size_t)_cols * FONT_W * 4);
}

/* cells c0..c1-1 of row r to the background, as an erase leaves them */
static void cells_blank(u32 r, u32 c0, u32 c1)
{
    if (c1 > _cols) c1 = _cols;
    for (u32 y = 0; y < FONT_H; y++) {
        u32 *line = (u32 *)srow(r * FONT_H + y);
        for (u32 x = c0 * FONT_W; x < c1 * FONT_W; x++) line[x] = _cur_bg;
    }
    rows_dirty(r, r);
}

/* the region's rows top..bot up by n, n blank rows at its bottom */
static void region_up(u32 top, u32 bot, u32 n)
{
    if (n > bot - top + 1) n = bot - top + 1;
    if (top == 0 && bot == _rows - 1) { while (n--) scroll_up(); return; }   /* the ring */
    for (u32 r = top; r + n <= bot; r++) row_copy(r, r + n);
    for (u32 r = bot + 1 - n; r <= bot; r++) cells_blank(r, 0, _cols);
    rows_dirty(top, bot);
}

static void region_down(u32 top, u32 bot, u32 n)
{
    if (n > bot - top + 1) n = bot - top + 1;
    for (u32 r = bot; r >= top + n; r--) row_copy(r, r - n);
    for (u32 r = top; r < top + n; r++) cells_blank(r, 0, _cols);
    rows_dirty(top, bot);
}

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
    for (u32 y = 0; y < FONT_H; y++) {
        u32 *line = (u32 *)srow(_cur_row * FONT_H + y);
        if (right) memmove(line + (c + n) * FONT_W, line + c * FONT_W, (size_t)(_cols - c - n) * FONT_W * 4);
        else       memmove(line + c * FONT_W, line + (c + n) * FONT_W, (size_t)(_cols - c - n) * FONT_W * 4);
    }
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
}

static void restore_cursor(void)
{
    _cur_col = V->sv_col < _cols ? V->sv_col : _cols - 1;
    _cur_row = V->sv_row < _rows ? V->sv_row : _rows - 1;
    if (V->sv_fg || V->sv_bg) { _cur_fg = V->sv_fg; _cur_bg = V->sv_bg; }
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
        draw_glyph(_cur_col, _cur_row, cp);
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
        if (cmd == 'h' && p0 == 25) { _cursor_visible = 1; cursor_draw_on_fb(); }
        if (cmd == 'l' && p0 == 25) { cursor_erase_from_fb(); _cursor_visible = 0; }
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
            u32 shadow_size = _fb->pitch * _fb->height;
            u64 bg = (u64)_cur_bg | ((u64)_cur_bg << 32);
            u64 *ptr = (u64 *)shadow;
            for (u32 i = 0; i < shadow_size / 8; i++) ptr[i] = bg;
            _top = 0;
            if (V == A) { _dirty_y0 = 0; _dirty_y1 = _fb->height; }
            _cur_col = 0; _cur_row = 0;
        } else if (p0 == 0) {
            for (u32 c = _cur_col; c < _cols; c++) draw_glyph(c, _cur_row, ' ');
            for (u32 r = _cur_row + 1; r < _rows; r++)
                for (u32 c = 0; c < _cols; c++) draw_glyph(c, r, ' ');
        } else if (p0 == 1) {
            for (u32 r = 0; r < _cur_row; r++)
                for (u32 c = 0; c < _cols; c++) draw_glyph(c, r, ' ');
            for (u32 c = 0; c <= _cur_col; c++) draw_glyph(c, _cur_row, ' ');
        }
        break;
    }
    case 'K': {
        u32 from, to;
        if (p0 == 0)      { from = _cur_col; to = _cols; }
        else if (p0 == 1) { from = 0; to = _cur_col + 1; }
        else              { from = 0; to = _cols; }
        for (u32 c = from; c < to; c++) draw_glyph(c, _cur_row, ' ');
        break;
    }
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

void fb_tty_tick(void);

/* 1 below 2560x1440, 2 from there; ranix.fontscale=N (1-3) overrides. */
static u32 pick_scale(const fb_info_t *fb)
{
    char b[4];
    if (cmdline_get("ranix.fontscale", b, sizeof(b)) && b[0] >= '1' && b[0] <= '3' && !b[1])
        return (u32)(b[0] - '0');
    return (fb->width >= 2560 && fb->height >= 1440) ? 2 : 1;
}

void fb_tty_init(fb_info_t *fb)
{
    _hw = fb;
    if (fb->depth != 32) {
        _virt = *fb;
        _virt.depth = 32;
        _virt.pitch = fb->width * 4;
        _virt.red_shift = 16; _virt.green_shift = 8; _virt.blue_shift = 0;
        _virt.set_virt_offset = 0;   /* panning moves the screen's own rows */
        fb = &_virt;
    }
    _fb       = fb;
    _scale    = pick_scale(fb);
    _cols     = fb->width  / FONT_W;
    _rows     = fb->height / FONT_H;
    _cur_col  = 0;
    _cur_row  = 0;
    _dirty_y0 = fb->height;
    _dirty_y1 = 0;

    /* Build ANSI palette using actual framebuffer channel layout */
    _ansi16[0]  = RGB(0x1C,0x1C,0x1C); _ansi16[1]  = RGB(0xCC,0x00,0x00);
    _ansi16[2]  = RGB(0x4E,0x9A,0x06); _ansi16[3]  = RGB(0xC4,0xA0,0x00);
    _ansi16[4]  = RGB(0x34,0x65,0xA4); _ansi16[5]  = RGB(0x75,0x50,0x7B);
    _ansi16[6]  = RGB(0x06,0x98,0x9A); _ansi16[7]  = RGB(0xD3,0xD7,0xCF);
    _ansi16[8]  = RGB(0x55,0x57,0x53); _ansi16[9]  = RGB(0xEF,0x29,0x29);
    _ansi16[10] = RGB(0x8A,0xE2,0x34); _ansi16[11] = RGB(0xFC,0xE9,0x4F);
    _ansi16[12] = RGB(0x72,0x9F,0xCF); _ansi16[13] = RGB(0xAD,0x7F,0xA8);
    _ansi16[14] = RGB(0x34,0xE2,0xE2); _ansi16[15] = RGB(0xEE,0xEE,0xEC);

    _def_fg = RGB(0xFF,0xFF,0xFF);
    _def_bg = RGB(0x00,0x00,0x00);
    _cur_fg = _def_fg;
    _cur_bg = _def_bg;

    u32 shadow_size = fb->pitch * fb->height;
    shadow = kmalloc(shadow_size);
    if (!shadow) return;
    _cursor_visible = 1;
    _blink_state = 1;
    /* Quiet boot: the boot screen paints next, and a black frame in between
     * would flicker. The shadow is cleared all the same. */
    _covered = splash_wanted();
    fb_tty_clear_shadow();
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

void fb_tty_flush(void)
{
    uint64_t f = spin_lock_irq(&fb_tty_lock);
    dirty_flush_locked();
    spin_unlock_irq(&fb_tty_lock, f);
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

    if (_esc_state == ESC_OSC) {
        if (u == 0x07 || u == 0x9C) {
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

void fb_tty_putchar(char c)
{
    if (!_fb) return;
    uint64_t f = spin_lock_irq(&fb_tty_lock);
    _putchar_locked((unsigned char)c);
    spin_unlock_irq(&fb_tty_lock, f);
    if (c == '\n') fb_tty_flush();
}

void fb_tty_puts(const char *s) { while (*s) fb_tty_putchar(*s++); }

void fb_tty_write(const char *buf, size_t len)
{
    if (!_fb) return;   /* no framebuffer: an escape sequence must not reach _fb */
    uint64_t f = spin_lock_irq(&fb_tty_lock);
    for (size_t i = 0; i < len; i++)
        _putchar_locked((unsigned char)buf[i]);
    spin_unlock_irq(&fb_tty_lock, f);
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
    if (len && buf[len - 1] == '\n') dirty_flush_locked();
    spin_unlock_irq(&fb_tty_lock, f);
}

/* ── virtual terminals ─────────────────────────────────────── */

/* LOCK HELD: a fresh VT's state around a blank shadow sh */
static void vc_setup(vc_t *v, u8 *sh)
{
    v->pix = sh;
    v->top = 0; v->cur_col = 0; v->cur_row = 0;
    v->cursor_visible = 1;
    v->cur_fg = _def_fg; v->cur_bg = _def_bg; v->bold = 0;
    v->esc_state = ESC_NONE; v->csi_n = 0; v->csi_private = 0;
    v->u8_state = 0; v->u8_cp = 0;
    u64 bg = (u64)_def_bg | ((u64)_def_bg << 32);
    u64 *p = (u64 *)sh;
    for (u32 i = 0; i < _fb->pitch * _fb->height / 8; i++) p[i] = bg;
}

/* VT n's shadow, made on first use (outside the lock: it may sleep). 0, or
 * -ENOMEM when there is no room for one more screen. */
static int vc_ensure(int n)
{
    if (!_fb) return 0;
    if (vcs[n].pix) return 0;
    u8 *sh = kmalloc(_fb->pitch * _fb->height);
    if (!sh) return -12;
    uint64_t f = spin_lock_irq(&fb_tty_lock);
    int used = vcs[n].pix == 0;
    if (used) vc_setup(&vcs[n], sh);
    spin_unlock_irq(&fb_tty_lock, f);
    if (!used) kfree(sh);
    return 0;
}

int fb_tty_vt_ready(int n)
{
    if (n < 1 || n > FB_TTY_VTS) return -6;   /* ENXIO */
    return vc_ensure(n);
}

int fb_tty_active(void) { return (int)(A - vcs); }

/* Text for VT n (0: the one in front). Behind, it only changes that VT's
 * shadow; in front it shows as any console write. */
void fb_tty_write_vt(int n, const char *buf, size_t len)
{
    if (!_fb) return;
    if (n < 0 || n > FB_TTY_VTS) return;
    if (n && vc_ensure(n)) return;            /* no room: that VT shows nothing */
    uint64_t f = spin_lock_irq(&fb_tty_lock);
    vc_t *v = n ? &vcs[n] : A;
    if (v->pix) {
        V = v;
        for (size_t i = 0; i < len; i++)
            _putchar_locked((unsigned char)buf[i]);
        V = A;
    }
    spin_unlock_irq(&fb_tty_lock, f);
}

void fb_tty_get_cursor_vt(int n, int *col, int *row)
{
    vc_t *v = (n >= 1 && n <= FB_TTY_VTS) ? &vcs[n] : A;
    if (col) *col = (int)v->cur_col;
    if (row) *row = (int)v->cur_row;
}

/* Bring VT n in front: its whole shadow to the screen. Not while a program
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
        cursor_erase_from_fb();
        A = V = &vcs[n];
        _cursor_on_fb = 0;
        _blink_state = 1;
        _blink_ticks = 0;
        if (_fb && !_graphics && !_covered) {
            flush_all();
            _dirty_y0 = _fb->height;
            _dirty_y1 = 0;
            cursor_draw_on_fb();
        }
    }
    spin_unlock_irq(&fb_tty_lock, f);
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
    if (!_fb) return;
    int back = 0, taken = 0;
    uint64_t f = spin_lock_irq(&fb_tty_lock);
    if (_graphics && !on) {
        _graphics = 0;
        _cursor_on_fb = 0;
        back = 1;
        if (!_covered) {
            flush_all();
            _dirty_y0 = _fb->height;
            _dirty_y1 = 0;
            cursor_draw_on_fb();
        }
    } else if (on && !_graphics) {
        cursor_erase_from_fb();
        _graphics = 1;
        taken = 1;
    }
    spin_unlock_irq(&fb_tty_lock, f);
    /* outside the lock: the boot screen paints, or lets the desktop have it */
    if (taken) splash_display_taken();
    if (back) splash_display_back();
}

/* LOCK NOT HELD. on: stop drawing text (the boot screen paints); off: the
 * text the shadow holds comes back. Not while a program owns the pixels. */
void fb_tty_set_cover(int on)
{
    if (!_fb) return;
    uint64_t f = spin_lock_irq(&fb_tty_lock);
    if (on && !_covered) {
        cursor_erase_from_fb();
        _covered = 1;
    } else if (!on && _covered) {
        _covered = 0;
        if (!_graphics) {
            _cursor_on_fb = 0;
            flush_all();
            _dirty_y0 = _fb->height;
            _dirty_y1 = 0;
            cursor_draw_on_fb();
        }
    }
    spin_unlock_irq(&fb_tty_lock, f);
}

int fb_tty_get_cover(void) { return _covered; }

int fb_tty_get_graphics(void) { return _graphics; }

/* The shadow blank, the cursor home; the screen is left alone. */
void fb_tty_clear_shadow(void)
{
    if (!_fb) return;
    uint64_t f = spin_lock_irq(&fb_tty_lock);
    u32 shadow_size = _fb->pitch * _fb->height;
    u64 bg = (u64)_def_bg | ((u64)_def_bg << 32);
    u64 *p = (u64 *)shadow;
    for (u32 i = 0; i < shadow_size / 8; i++) p[i] = bg;
    _top = 0;
    _cur_col  = 0;
    _cur_row  = 0;
    _dirty_y0 = _fb->height;
    _dirty_y1 = 0;
    if (!_covered && !_graphics) { flush_all(); cursor_draw_on_fb(); }
    spin_unlock_irq(&fb_tty_lock, f);
}

void fb_tty_clear(void)
{
    if (!_fb) return;
    uint64_t f = spin_lock_irq(&fb_tty_lock);
    _graphics = 0;                 /* the panic path clears to show itself */
    _covered  = 0;                 /* over the boot screen too */
    u32 shadow_size = _fb->pitch * _fb->height;
    u64 bg = (u64)_def_bg | ((u64)_def_bg << 32);
    u64 *p = (u64 *)shadow;
    for (u32 i = 0; i < shadow_size / 8; i++) p[i] = bg;
    _top = 0;
    _cur_col  = 0;
    _cur_row  = 0;
    _cur_fg   = _def_fg;
    _cur_bg   = _def_bg;
    _bold     = 0;
    _dirty_y0 = _fb->height;
    _dirty_y1 = 0;
    flush_all();
    cursor_draw_on_fb();
    spin_unlock_irq(&fb_tty_lock, f);
}

void fb_tty_show_cursor(int show)
{
    uint64_t f = spin_lock_irq(&fb_tty_lock);
    if (!show) cursor_erase_from_fb();
    _cursor_visible = show;
    if (show) cursor_draw_on_fb();
    spin_unlock_irq(&fb_tty_lock, f);
}

void fb_tty_erase_eol(void)
{
    if (!_fb) return;
    uint64_t f = spin_lock_irq(&fb_tty_lock);
    u32 saved = _cur_col;
    for (u32 c = _cur_col; c < _cols; c++) draw_glyph(c, _cur_row, ' ');
    _cur_col = saved;
    spin_unlock_irq(&fb_tty_lock, f);
}

void fb_tty_tick(void)
{
    if (!_cursor_visible || !_fb || _graphics || _covered) return;
    uint64_t f = spin_lock_irq(&fb_tty_lock);
    if (++_blink_ticks < (TIMER_HZ / 2)) {
        spin_unlock_irq(&fb_tty_lock, f);
        return;
    }
    _blink_ticks = 0;
    _blink_state ^= 1;
    _blink_dirty = 1;
    cursor_erase_from_fb();
    cursor_draw_on_fb();
    spin_unlock_irq(&fb_tty_lock, f);
}

void fb_tty_set_col(u32 col)
{
    uint64_t f = spin_lock_irq(&fb_tty_lock);
    cursor_erase_from_fb();
    _cur_col = col;
    cursor_draw_on_fb();
    spin_unlock_irq(&fb_tty_lock, f);
}

