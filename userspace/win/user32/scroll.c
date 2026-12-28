/* SPDX-License-Identifier: EUPL-1.2 */
/* scroll.c: scroll bars, those in the frame of a window and those that are windows themselves */
#include "user.h"
#include "names.h"

enum { NONE, UP, PAGEUP, THUMB, PAGEDOWN, DOWN };
#define REPEAT 0xfffe                           /* number of the timer while a button is held */

/* the one the user holds at the moment */
static struct { HWND h; int bar, part, at, from; BOOL in; } hold;

static struct scroll *data_of(struct wnd *w, int bar, BOOL make)
{
	if (bar == SB_CTL) return w->ctl;
	if (!w->sb && make) { w->sb = mem_get(2 * sizeof *w->sb); if (w->sb) w->sb[0].max = w->sb[1].max = 100; }
	return w->sb && (bar == SB_HORZ || bar == SB_VERT) ? &w->sb[bar] : NULL;
}
static BOOL is_vert(const struct wnd *w, int bar) { return bar == SB_CTL ? (w->style & SBS_VERT) != 0 : bar == SB_VERT; }
static BOOL useful(const struct scroll *s) { return s->max > s->min && s->page <= s->max - s->min; }

RECT scroll_rect(struct wnd *w, int bar)
{
	RECT c = rc_move(w->c, -w->r.left, -w->r.top);
	if (bar == SB_CTL) return (RECT){ 0, 0, rc_w(&w->c), rc_h(&w->c) };
	if (w->style & WS_MINIMIZE) return (RECT){ 0, 0, 0, 0 };
	/* only when the client area left room for it */
	if (bar == SB_VERT) {
		int t = metric(SM_CXVSCROLL);
		if (!(w->style & WS_VSCROLL)) return (RECT){ 0, 0, 0, 0 };
		if (w->ex & WS_EX_LEFTSCROLLBAR) return c.left >= t ? (RECT){ c.left - t, c.top, c.left, c.bottom } : (RECT){ 0, 0, 0, 0 };
		return c.right + t <= rc_w(&w->r) ? (RECT){ c.right, c.top, c.right + t, c.bottom } : (RECT){ 0, 0, 0, 0 };
	}
	int t = metric(SM_CYHSCROLL);
	if (!(w->style & WS_HSCROLL)) return (RECT){ 0, 0, 0, 0 };
	return c.bottom + t <= rc_h(&w->r) ? (RECT){ c.left, c.bottom, c.right, c.bottom + t } : (RECT){ 0, 0, 0, 0 };
}

/* arrow size, start and length of the thumb along the bar; length 0 = there is none */
static void parts(const struct scroll *s, int len, int *arrow, int *start, int *thumb)
{
	int a = min(metric(SM_CYVSCROLL), len / 2), room = len - 2 * a, range = s->max - s->min + 1, least = scale(17);
	*arrow = a;
	*start = a;
	*thumb = 0;
	if (!useful(s) || room < scale(8)) return;
	int t = s->page ? max(MulDiv(room, s->page, range), least) : least;
	if (t >= room) { if (room <= least / 2) return; t = max(room / 2, 4); }
	int span = range - max(s->page, 1);
	*thumb = t;
	*start = a + (span > 0 ? MulDiv(room - t, min(max(s->pos - s->min, 0), span), span) : 0);
}

static void fill(HDC dc, const RECT *r, COLORREF c) { COLORREF o = SetBkColor(dc, c); ExtTextOutW(dc, 0, 0, ETO_OPAQUE, r, NULL, 0, NULL); SetBkColor(dc, o); }
static RECT along(const RECT *r, BOOL vert, int a, int b) { return vert ? (RECT){ r->left, r->top + a, r->right, r->top + b } : (RECT){ r->left + a, r->top, r->left + b, r->bottom }; }

static void draw(HDC dc, const RECT *r, BOOL vert, const struct scroll *s, int hot, int down, int thumbat, BOOL enabled, HBRUSH back)
{
	int len = vert ? rc_h(r) : rc_w(r), a, st, th;
	parts(s, len, &a, &st, &th);
	if (thumbat >= 0 && th) st = min(max(thumbat, a), len - a - th);
	BOOL on = enabled && th;
	RECT q = along(r, vert, 0, a);
	draw_scroll_button(dc, &q, (vert ? DFCS_SCROLLUP : DFCS_SCROLLLEFT) | (!enabled || s->off[0] || !useful(s) ? DFCS_INACTIVE : down == UP ? DFCS_PUSHED : hot == UP ? DFCS_HOT : 0));
	q = along(r, vert, len - a, len);
	draw_scroll_button(dc, &q, (vert ? DFCS_SCROLLDOWN : DFCS_SCROLLRIGHT) | (!enabled || s->off[1] || !useful(s) ? DFCS_INACTIVE : down == DOWN ? DFCS_PUSHED : hot == DOWN ? DFCS_HOT : 0));
	COLORREF track = RGB(240, 240, 240);
	RECT p1 = along(r, vert, a, on ? st : len - a), p2 = along(r, vert, on ? st + th : len - a, len - a);
	if (!rc_empty(&p1)) { if (down == PAGEUP) fill(dc, &p1, RGB(200, 200, 200)); else if (back) FillRect(dc, &p1, back); else fill(dc, &p1, track); }
	if (on) { q = along(r, vert, st, st + th); fill(dc, &q, down == THUMB ? RGB(96, 96, 96) : hot == THUMB ? RGB(166, 166, 166) : RGB(205, 205, 205)); }
	if (!rc_empty(&p2)) { if (down == PAGEDOWN) fill(dc, &p2, RGB(200, 200, 200)); else if (back) FillRect(dc, &p2, back); else fill(dc, &p2, track); }
}
void scroll_bar_draw(HDC dc, const RECT *r, BOOL vert, const struct scroll *s, int hot, BOOL pressed, BOOL enabled) { draw(dc, r, vert, s, hot, pressed ? hot : NONE, -1, enabled, NULL); }

void scroll_paint(struct wnd *w, HDC dc, int bar)
{
	const struct scroll *s = data_of(w, bar, FALSE);
	RECT r = scroll_rect(w, bar);
	if (!s || rc_empty(&r)) return;
	BOOL mine = hold.h == w->h && hold.bar == bar;
	HBRUSH b = NULL;
	if (bar == SB_CTL && w->parent) { b = (HBRUSH)send(w->parent, WM_CTLCOLORSCROLLBAR, (WPARAM)dc, (LPARAM)w->h); if (b == GetSysColorBrush(COLOR_SCROLLBAR)) b = NULL; }
	draw(dc, &r, is_vert(w, bar), s, bar == SB_CTL && w->q->in->focus == w ? THUMB : NONE, mine && hold.in ? hold.part : NONE, mine && hold.part == THUMB ? hold.at : -1, !(w->style & WS_DISABLED), b);
}
static void again(struct wnd *w, int bar)
{
	RECT r = scroll_rect(w, bar);
	if (rc_empty(&r) || !wnd_visible(w)) return;
	HDC dc = dc_get(w, NULL, (bar == SB_CTL ? 0 : DCX_WINDOW) | DCX_CACHE | DCX_CLIPSIBLINGS);
	if (dc) { scroll_paint(w, dc, bar); dc_release(dc); }
}

/* ---- the user pulls ------------------------------------------------------------------------------------------------- */

static int part_at(struct wnd *w, int bar, POINT p, int *along_)
{
	const struct scroll *s = data_of(w, bar, FALSE);
	RECT r = scroll_rect(w, bar), o = bar == SB_CTL ? cli_screen(w) : wnd_screen(w);
	BOOL v = is_vert(w, bar);
	POINT q = { p.x - o.left, p.y - o.top };
	int len = v ? rc_h(&r) : rc_w(&r), x = v ? q.y - r.top : q.x - r.left, a, st, th;
	*along_ = x;
	if (!s || !rc_has(&r, q)) return NONE;
	parts(s, len, &a, &st, &th);
	if (x < a) return UP;
	if (x >= len - a) return DOWN;
	if (!th) return NONE;
	return x < st ? PAGEUP : x < st + th ? THUMB : PAGEDOWN;
}

static void tell(struct wnd *w, int bar, int code, int pos)
{
	HWND to = bar == SB_CTL ? HND(w->parent) : w->h;
	SendMessageW(to, is_vert(w, bar) ? WM_VSCROLL : WM_HSCROLL, MAKEWPARAM(code, pos), bar == SB_CTL ? (LPARAM)w->h : 0);
}

void scroll_track(struct wnd *w, int bar, POINT p)
{
	HWND h = w->h;
	struct scroll *s = data_of(w, bar, FALSE);
	int x, part = part_at(w, bar, p, &x);
	static const BYTE code[6] = { 0, SB_LINEUP, SB_PAGEUP, 0, SB_PAGEDOWN, SB_LINEDOWN };
	if (!s || part == NONE || !useful(s) || (part == UP && s->off[0]) || (part == DOWN && s->off[1]) || (s->off[0] && s->off[1])) return;
	RECT r = scroll_rect(w, bar);
	BOOL v = is_vert(w, bar);
	int len = v ? rc_h(&r) : rc_w(&r), a, st, th, start = s->pos, grab;
	parts(s, len, &a, &st, &th);
	grab = x - st;
	set_capture(w, 0);
	hold.h = h; hold.bar = bar; hold.part = part; hold.at = hold.from = st; hold.in = TRUE;
	s->track = s->pos;
	if (part != THUMB) { again(w, bar); tell(w, bar, code[part], 0); if (wnd_peek(h)) timer_set(h, REPEAT, 400, NULL, TRUE); } else again(w, bar);
	MSG m;
	while (wnd_peek(h) && w->q->in->capture == w) {
		if (!peek(&m, NULL, 0, 0, PM_REMOVE)) { msg_loop_wait(); continue; }
		if (m.message == WM_QUIT) { PostQuitMessage((int)m.wParam); break; }
		if (m.message == WM_LBUTTONUP) break;
		if (m.message == WM_KEYDOWN && m.wParam == VK_ESCAPE && part == THUMB) { s->track = start; tell(w, bar, SB_THUMBTRACK, start); break; }
		if (m.message == WM_MOUSEMOVE) {
			int now_ = part_at(w, bar, m.pt, &x);
			if (part != THUMB) { if (hold.in != (now_ == part)) { hold.in = now_ == part; again(w, bar); } continue; }
			/* the thumb follows; far beside the bar it goes back to where it was */
			RECT o = bar == SB_CTL ? cli_screen(w) : wnd_screen(w), q = rc_move(r, o.left, o.top);
			InflateRect(&q, v ? 8 * rc_w(&r) : 2 * rc_h(&r), v ? 2 * rc_w(&r) : 8 * rc_h(&r));
			parts(s, len, &a, &st, &th);
			int room = len - 2 * a - th, span = s->max - s->min + 1 - max(s->page, 1), pos;
			if (rc_has(&q, m.pt)) { hold.at = min(max(x - grab, a), a + room); pos = s->min + (room > 0 ? MulDiv(hold.at - a, span, room) : 0); }
			else { hold.at = hold.from; pos = start; }
			again(w, bar);
			if (pos != s->track) { s->track = pos; tell(w, bar, SB_THUMBTRACK, pos); }
			continue;
		}
		if (m.message == WM_SYSTIMER && m.hwnd == h && m.wParam == REPEAT) {
			timer_set(h, REPEAT, 50, NULL, TRUE);
			if (part_at(w, bar, pointer_now, &x) == part) tell(w, bar, code[part], 0);
			continue;
		}
		if (m.message < WM_MOUSEFIRST || m.message > WM_MOUSELAST) { TranslateMessage(&m); DispatchMessageW(&m); }
	}
	int pos = s->track;
	hold.h = NULL;
	if (!wnd_peek(h)) return;
	timer_kill(h, REPEAT, TRUE);
	if (w->q->in->capture == w) set_capture(NULL, 0);
	if (part == THUMB) { tell(w, bar, SB_THUMBPOSITION, pos); if (!wnd_peek(h)) return; }
	tell(w, bar, SB_ENDSCROLL, 0);
	if (wnd_peek(h)) again(w, bar);
}

/* ---- numbers ----------------------------------------------------------------------------------------------------------- */

static BOOL set_info(struct scroll *s, const SCROLLINFO *i)
{
	struct scroll o = *s;
	if (i->fMask & SIF_RANGE) {
		s->min = i->nMin;
		s->max = i->nMax;
		if ((LONGLONG)s->max - s->min < 0 || (LONGLONG)s->max - s->min > 0x7fffffff) s->min = s->max = 0;
	}
	if (i->fMask & SIF_PAGE) s->page = (int)min(i->nPage, 0x7fffffffu);
	if (i->fMask & SIF_POS) s->pos = i->nPos;
	if (s->page > s->max - s->min + 1) s->page = s->max - s->min + 1;
	s->pos = max(min(s->pos, s->max - max(s->page - 1, 0)), s->min);
	return memcmp(&o, s, sizeof o) != 0;
}
static BOOL get_info(const struct wnd *w, int bar, const struct scroll *s, SCROLLINFO *i)
{
	if (i->fMask & SIF_RANGE) { i->nMin = s->min; i->nMax = s->max; }
	if (i->fMask & SIF_PAGE) i->nPage = (UINT)s->page;
	if (i->fMask & SIF_POS) i->nPos = s->pos;
	if (i->fMask & SIF_TRACKPOS && i->cbSize >= sizeof *i) i->nTrackPos = hold.h == w->h && hold.bar == bar && hold.part == THUMB ? s->track : s->pos;
	return (i->fMask & SIF_ALL) != 0;
}

static void bars_shown(struct wnd *w, DWORD bits, BOOL on)
{
	DWORD v = on ? w->style | bits : w->style & ~bits;
	if (v == w->style) return;
	w->style = v;
	SetWindowPos(w->h, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

EXPORT int WINAPI SetScrollInfo(HWND h, int bar, LPCSCROLLINFO i, WINBOOL redraw)
{
	struct wnd *w = wnd_get(h);
	if (!w || !i || (i->cbSize != sizeof *i && i->cbSize != sizeof *i - 4)) return 0;
	if (bar == SB_CTL) return (int)SendMessageW(h, SBM_SETSCROLLINFO, redraw, (LPARAM)i);
	struct scroll *s = data_of(w, bar, TRUE);
	if (!s) return 0;
	BOOL changed = set_info(s, i);
	DWORD bit = bar == SB_VERT ? WS_VSCROLL : WS_HSCROLL;
	if (i->fMask & (SIF_RANGE | SIF_PAGE)) {
		if (useful(s)) { if (s->off[0] && s->off[1]) { s->off[0] = s->off[1] = FALSE; changed = TRUE; } if (!(w->style & bit)) { bars_shown(w, bit, TRUE); return wnd_peek(h) ? s->pos : 0; } }
		else if (i->fMask & SIF_DISABLENOSCROLL) { if (!s->off[0] || !s->off[1]) { s->off[0] = s->off[1] = TRUE; changed = TRUE; } if (!(w->style & bit)) bars_shown(w, bit, TRUE); }
		else if (w->style & bit) { bars_shown(w, bit, FALSE); return wnd_peek(h) ? s->pos : 0; }
	}
	if (redraw && changed && w->style & bit) again(w, bar);
	return s->pos;
}
EXPORT WINBOOL WINAPI GetScrollInfo(HWND h, int bar, LPSCROLLINFO i)
{
	struct wnd *w = wnd_get(h);
	if (!w || !i || (i->cbSize != sizeof *i && i->cbSize != sizeof *i - 4)) return FALSE;
	if (bar == SB_CTL) return SendMessageW(h, SBM_GETSCROLLINFO, 0, (LPARAM)i) != 0;
	const struct scroll *s = data_of(w, bar, FALSE);
	if (!s) return fail(ERROR_NO_SCROLLBARS);
	return get_info(w, bar, s, i);
}
EXPORT int WINAPI SetScrollPos(HWND h, int bar, int pos, WINBOOL redraw)
{
	int old = GetScrollPos(h, bar);
	SCROLLINFO i = { .cbSize = sizeof i, .fMask = SIF_POS, .nPos = pos };
	if (bar == SB_CTL) return (int)SendMessageW(h, SBM_SETPOS, pos, redraw);
	SetScrollInfo(h, bar, &i, redraw);
	return old;
}
EXPORT int WINAPI GetScrollPos(HWND h, int bar)
{
	SCROLLINFO i = { .cbSize = sizeof i, .fMask = SIF_POS };
	if (bar == SB_CTL) return (int)SendMessageW(h, SBM_GETPOS, 0, 0);
	return GetScrollInfo(h, bar, &i) ? i.nPos : 0;
}
EXPORT WINBOOL WINAPI SetScrollRange(HWND h, int bar, int lo, int hi, WINBOOL redraw)
{
	struct wnd *w = wnd_get(h);
	SCROLLINFO i = { .cbSize = sizeof i, .fMask = SIF_RANGE, .nMin = lo, .nMax = hi };
	if (!w) return FALSE;
	if (bar == SB_CTL) { SendMessageW(h, redraw ? SBM_SETRANGEREDRAW : SBM_SETRANGE, lo, hi); return TRUE; }
	SetScrollInfo(h, bar, &i, redraw);
	return TRUE;
}
EXPORT WINBOOL WINAPI GetScrollRange(HWND h, int bar, LPINT lo, LPINT hi)
{
	struct wnd *w = wnd_get(h);
	SCROLLINFO i = { .cbSize = sizeof i, .fMask = SIF_RANGE };
	int a = 0, b = 0;
	if (!w) return FALSE;
	if (bar == SB_CTL) SendMessageW(h, SBM_GETRANGE, (WPARAM)&a, (LPARAM)&b); else { GetScrollInfo(h, bar, &i); a = i.nMin; b = i.nMax; }
	if (lo) *lo = a;
	if (hi) *hi = b;
	return TRUE;
}
EXPORT WINBOOL WINAPI ShowScrollBar(HWND h, int bar, WINBOOL show)
{
	struct wnd *w = wnd_get(h);
	if (!w) return FALSE;
	if (bar == SB_CTL) { ShowWindow(h, show ? SW_SHOW : SW_HIDE); return TRUE; }
	if (bar == SB_BOTH) { data_of(w, SB_VERT, TRUE); bars_shown(w, WS_VSCROLL | WS_HSCROLL, show); }
	else if (bar == SB_VERT || bar == SB_HORZ) { data_of(w, bar, TRUE); bars_shown(w, bar == SB_VERT ? WS_VSCROLL : WS_HSCROLL, show); }
	else return fail(ERROR_INVALID_PARAMETER);
	return TRUE;
}
EXPORT WINBOOL WINAPI EnableScrollBar(HWND h, UINT bar, UINT arrows)
{
	struct wnd *w = wnd_get(h);
	BOOL changed = FALSE;
	if (!w) return FALSE;
	for (int b = bar == SB_BOTH ? SB_HORZ : (int)bar; b <= (bar == SB_BOTH ? SB_VERT : (int)bar); b++) {
		struct scroll *s = data_of(w, b, TRUE);
		if (!s) continue;
		BOOL a = arrows & ESB_DISABLE_UP, c = (arrows & ESB_DISABLE_DOWN) != 0;
		if (s->off[0] == a && s->off[1] == c) continue;
		s->off[0] = a; s->off[1] = c;
		changed = TRUE;
		if (b == SB_CTL) EnableWindow(h, arrows != ESB_DISABLE_BOTH);
		again(w, b);
	}
	return changed;
}
static BOOL bar_info(struct wnd *w, int bar, SCROLLBARINFO *o)
{
	const struct scroll *s = data_of(w, bar, FALSE);
	RECT r = scroll_rect(w, bar), c = bar == SB_CTL ? cli_screen(w) : wnd_screen(w);
	BOOL v = is_vert(w, bar);
	int a = 0, st = 0, th = 0;
	if (o->cbSize != sizeof *o) return FALSE;
	if (s) parts(s, v ? rc_h(&r) : rc_w(&r), &a, &st, &th);
	o->rcScrollBar = rc_move(r, c.left, c.top);
	o->dxyLineButton = a;
	o->xyThumbTop = st;
	o->xyThumbBottom = st + th;
	o->reserved = 0;
	memset(o->rgstate, 0, sizeof o->rgstate);
	if (rc_empty(&r)) o->rgstate[0] = STATE_SYSTEM_INVISIBLE;
	else if (!s || !useful(s)) o->rgstate[0] = STATE_SYSTEM_UNAVAILABLE;
	if (s && s->off[0]) o->rgstate[1] = STATE_SYSTEM_UNAVAILABLE;
	if (s && s->off[1]) o->rgstate[5] = STATE_SYSTEM_UNAVAILABLE;
	return TRUE;
}
EXPORT WINBOOL WINAPI GetScrollBarInfo(HWND h, LONG id, PSCROLLBARINFO o)
{
	struct wnd *w = wnd_get(h);
	if (!w || !o) return FALSE;
	if (id == OBJID_CLIENT) return SendMessageW(h, SBM_GETSCROLLBARINFO, 0, (LPARAM)o) != 0;
	return id == OBJID_VSCROLL ? bar_info(w, SB_VERT, o) : id == OBJID_HSCROLL ? bar_info(w, SB_HORZ, o) : FALSE;
}

/* ---- the control --------------------------------------------------------------------------------------------------------------- */

static LRESULT CALLBACK scrollbar_proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct wnd *w = wnd_peek(h);
	if (!w) return 0;
	struct scroll *s = w->ctl;
	BOOL box = w->style & (SBS_SIZEBOX | SBS_SIZEGRIP) ? TRUE : FALSE, v = (w->style & SBS_VERT) != 0;
	if (!s && m != WM_NCCREATE) return DefWindowProcW(h, m, wp, lp);
	switch (m) {
	case WM_NCCREATE: w->ctl = mem_get(sizeof *s); break;
	case WM_NCDESTROY: w->ctl = NULL; mem_put(s); return 0;
	case WM_CREATE: {
		int cx = rc_w(&w->r), cy = rc_h(&w->r), sx = metric(SM_CXVSCROLL), sy = metric(SM_CYHSCROLL), x = w->r.left, y = w->r.top;
		if (box) { if (w->style & (SBS_SIZEBOXTOPLEFTALIGN | SBS_SIZEBOXBOTTOMRIGHTALIGN)) { if (w->style & SBS_SIZEBOXBOTTOMRIGHTALIGN) { x += cx - sx; y += cy - sy; } MoveWindow(h, x, y, sx, sy, FALSE); } }
		else if (v && w->style & (SBS_LEFTALIGN | SBS_RIGHTALIGN)) MoveWindow(h, w->style & SBS_RIGHTALIGN ? x + cx - sx : x, y, sx, cy, FALSE);
		else if (!v && w->style & (SBS_TOPALIGN | SBS_BOTTOMALIGN)) MoveWindow(h, x, w->style & SBS_BOTTOMALIGN ? y + cy - sy : y, cx, sy, FALSE);
		return 0;
	}
	case WM_ERASEBKGND: return 1;
	case WM_PAINT: case WM_PRINTCLIENT: {
		PAINTSTRUCT p;
		HDC dc = m == WM_PRINTCLIENT || wp ? (HDC)wp : BeginPaint(h, &p);
		if (box) { RECT r = scroll_rect(w, SB_CTL); fill(dc, &r, GetSysColor(COLOR_3DFACE)); if (w->style & SBS_SIZEGRIP) DrawFrameControl(dc, &r, DFC_SCROLL, DFCS_SCROLLSIZEGRIP); }
		else scroll_paint(w, dc, SB_CTL);
		if (dc != (HDC)wp) EndPaint(h, &p);
		return 0;
	}
	case WM_ENABLE: case WM_SETFOCUS: case WM_KILLFOCUS: if (m == WM_ENABLE) s->off[0] = s->off[1] = !wp; again(w, SB_CTL); return 0;
	case WM_SIZE: InvalidateRect(h, NULL, FALSE); return 0;
	case WM_GETDLGCODE: return DLGC_WANTARROWS;
	case WM_NCHITTEST: if (w->style & SBS_SIZEGRIP) { struct wnd *t = top_of(w); return t && t->style & WS_MAXIMIZE ? HTCLIENT : HTBOTTOMRIGHT; } break;
	case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {
		POINT o = client_origin(w), p = { GET_X_LPARAM(lp) + o.x, GET_Y_LPARAM(lp) + o.y };
		if (box) { struct wnd *t = w->parent; if (t) send(t, WM_SYSCOMMAND, SC_SIZE | WMSZ_BOTTOMRIGHT, MAKELPARAM(p.x, p.y)); return 0; }
		if (w->style & WS_TABSTOP) SetFocus(h);
		if (wnd_peek(h)) scroll_track(w, SB_CTL, p);
		return 0;
	}
	case WM_KEYDOWN: case WM_KEYUP: {
		static const struct { BYTE k, c; } key[] = { { VK_PRIOR, SB_PAGEUP }, { VK_NEXT, SB_PAGEDOWN }, { VK_HOME, SB_TOP }, { VK_END, SB_BOTTOM }, { VK_LEFT, SB_LINEUP }, { VK_UP, SB_LINEUP }, { VK_RIGHT, SB_LINEDOWN }, { VK_DOWN, SB_LINEDOWN } };
		for (int i = 0; i < COUNT(key); i++) if (key[i].k == wp) { tell(w, SB_CTL, m == WM_KEYUP ? SB_ENDSCROLL : key[i].c, 0); return 0; }
		break;
	}
	case SBM_SETPOS: { int old = s->pos; SCROLLINFO i = { .cbSize = sizeof i, .fMask = SIF_POS, .nPos = (int)wp }; if (set_info(s, &i) && lp) again(w, SB_CTL); return old; }
	case SBM_GETPOS: return s->pos;
	case SBM_SETRANGE: case SBM_SETRANGEREDRAW: {
		int old = s->pos;
		SCROLLINFO i = { .cbSize = sizeof i, .fMask = SIF_RANGE, .nMin = (int)wp, .nMax = (int)lp };
		if (set_info(s, &i) && m == SBM_SETRANGEREDRAW) again(w, SB_CTL);
		return old != s->pos ? old : 0;
	}
	case SBM_GETRANGE: if (wp) *(int *)wp = s->min; if (lp) *(int *)lp = s->max; return 0;
	case SBM_ENABLE_ARROWS: return EnableScrollBar(h, SB_CTL, (UINT)wp);
	case SBM_SETSCROLLINFO: {
		const SCROLLINFO *i = (SCROLLINFO *)lp;
		BOOL changed = set_info(s, i);
		if (i->fMask & (SIF_RANGE | SIF_PAGE)) { BOOL off = !useful(s) && i->fMask & SIF_DISABLENOSCROLL; if (s->off[0] != off || s->off[1] != off) { s->off[0] = s->off[1] = off; changed = TRUE; } }
		if (changed && wp) again(w, SB_CTL);
		return s->pos;
	}
	case SBM_GETSCROLLINFO: return get_info(w, SB_CTL, s, (SCROLLINFO *)lp);
	case SBM_GETSCROLLBARINFO: return bar_info(w, SB_CTL, (SCROLLBARINFO *)lp);
	}
	return DefWindowProcW(h, m, wp, lp);
}
void scrollbar_register(void) { class_system(L"ScrollBar", CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS | CS_PARENTDC, scrollbar_proc, 0, (HCURSOR)(ULONG_PTR)32512, NULL); }
