/* SPDX-License-Identifier: EUPL-1.2 */
/* small.c: progress bar, up-down arrows, track bar, links, font holder, pager, IP address and hot key fields */
#include "cc.h"

/* ---- progress ------------------------------------------------------------------------------------------------------------ */

struct prog { struct base b; int lo, hi, pos, step, state, march; COLORREF bar, bk; };
static void prog_paint(struct prog *p, HDC given)
{
	struct buf b;
	HDC dc = buf_begin(&b, p->b.h, given);
	if (dc) {
		static const COLORREF c[4] = { RGB(6, 176, 37), RGB(6, 176, 37), RGB(218, 38, 38), RGB(218, 203, 38) };
		BOOL up = style_of(p->b.h) & PBS_VERTICAL;
		RECT r = b.r;
		fill(dc, &r, p->bk == CLR_DEFAULT ? RGB(230, 230, 230) : p->bk);
		frame(dc, &r, RGB(188, 188, 188));
		InflateRect(&r, -1, -1);
		int len = up ? rc_h(&r) : rc_w(&r), a = 0, z;
		if (style_of(p->b.h) & PBS_MARQUEE) { int k = len / 4; a = p->march % (len + k) - k; z = a + k; a = max(a, 0); z = min(z, len); }
		else z = p->hi > p->lo ? MulDiv(len, p->pos - p->lo, p->hi - p->lo) : 0;
		if (up) { r.top = r.bottom - z; r.bottom -= a; } else { r.right = r.left + z; r.left += a; }
		if (!rc_empty(&r)) fill(dc, &r, p->bar == CLR_DEFAULT ? c[p->state & 3] : p->bar);
	}
	buf_end(&b);
}
static int prog_set(struct prog *p, int v) { int o = p->pos; p->pos = min(max(v, p->lo), p->hi); if (o != p->pos) { InvalidateRect(p->b.h, NULL, FALSE); UpdateWindow(p->b.h); } return o; }
static LRESULT CALLBACK prog_proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct prog *p = state_of(h);
	if (!p && m != WM_NCCREATE) return DefWindowProcW(h, m, wp, lp);
	switch (m) {
	case WM_NCCREATE:
		if (!(p = base_new(h, sizeof *p))) return FALSE;
		p->hi = 100; p->step = 10; p->bar = p->bk = CLR_DEFAULT; p->state = PBST_NORMAL;
		SetWindowLongPtrW(h, GWL_EXSTYLE, GetWindowLongPtrW(h, GWL_EXSTYLE) & ~(LONG_PTR)(WS_EX_CLIENTEDGE | WS_EX_STATICEDGE));
		SetWindowLongPtrW(h, GWL_STYLE, (LONG_PTR)(style_of(h) & ~(DWORD)WS_BORDER));
		break;
	case WM_NCDESTROY: base_free(p); return 0;
	case WM_ERASEBKGND: return 1;
	case WM_PAINT: case WM_PRINTCLIENT: prog_paint(p, (HDC)wp); return 0;
	case WM_TIMER: p->march += scale(6); InvalidateRect(h, NULL, FALSE); return 0;
	case WM_SIZE: InvalidateRect(h, NULL, FALSE); return 0;
	case PBM_SETRANGE: case PBM_SETRANGE32: { LRESULT o = MAKELRESULT(p->lo, p->hi); int a = m == PBM_SETRANGE ? LOWORD(lp) : (int)wp, z = m == PBM_SETRANGE ? HIWORD(lp) : (int)lp; p->lo = a; p->hi = z; prog_set(p, p->pos); InvalidateRect(h, NULL, FALSE); return o; }
	case PBM_GETRANGE: if (lp) *(PBRANGE *)lp = (PBRANGE){ p->lo, p->hi }; return wp ? p->lo : p->hi;
	case PBM_SETPOS: return prog_set(p, (int)wp);
	case PBM_GETPOS: return p->pos;
	case PBM_DELTAPOS: return prog_set(p, p->pos + (int)wp);
	case PBM_SETSTEP: { int o = p->step; p->step = (int)wp; return o; }
	case PBM_GETSTEP: return p->step;
	case PBM_STEPIT: { int v = p->pos + p->step; return prog_set(p, v > p->hi ? p->lo + (v - p->hi) : v); }
	case PBM_SETBARCOLOR: { COLORREF o = p->bar; p->bar = (COLORREF)lp; InvalidateRect(h, NULL, FALSE); return o; }
	case PBM_GETBARCOLOR: return p->bar;
	case PBM_SETBKCOLOR: { COLORREF o = p->bk; p->bk = (COLORREF)lp; InvalidateRect(h, NULL, FALSE); return o; }
	case PBM_GETBKCOLOR: return p->bk;
	case PBM_SETSTATE: { int o = p->state; p->state = (int)wp; InvalidateRect(h, NULL, FALSE); return o; }
	case PBM_GETSTATE: return p->state;
	case PBM_SETMARQUEE: if (wp) SetTimer(h, 1, lp ? (UINT)lp : 30, NULL); else KillTimer(h, 1); return TRUE;
	}
	return base_proc(&p->b, h, m, wp, lp);
}

/* ---- two arrows beside a field ------------------------------------------------------------------------------------------------- */

struct upd { struct base b; HWND buddy; int lo, hi, pos, base, hot, down; UDACCEL a[8]; int na; DWORD since; };
static BOOL ud_flat(HWND h) { return (style_of(h) & UDS_HORZ) != 0; }
static RECT ud_half(HWND h, int which) { RECT r; GetClientRect(h, &r); if (ud_flat(h)) { if (which) r.left = r.right / 2; else r.right /= 2; } else if (which) r.top = r.bottom / 2; else r.bottom /= 2; return r; }
static void ud_paint(struct upd *u, HDC given)
{
	struct buf b;
	HWND h = u->b.h;
	HDC dc = buf_begin(&b, h, given);
	BOOL off = style_of(h) & WS_DISABLED;
	if (dc) for (int i = 0; i < 2; i++) {
		RECT r = ud_half(h, i);
		fill(dc, &r, u->down == i + 1 ? RGB(204, 228, 247) : u->hot == i + 1 ? RGB(229, 241, 251) : RGB(240, 240, 240));
		frame(dc, &r, u->down == i + 1 ? RGB(0, 84, 153) : u->hot == i + 1 ? RGB(0, 120, 215) : RGB(200, 200, 200));
		arrow(dc, &r, ud_flat(h) ? 2 + i : i, off ? RGB(191, 191, 191) : RGB(64, 64, 64));
	}
	buf_end(&b);
}
static BOOL is_list(HWND h) { WCHAR c[16]; return GetClassNameW(h, c, COUNT(c)) && !_wcsicmp(c, L"ListBox"); }
static void ud_show(struct upd *u)
{
	WCHAR t[40], o[40];
	if (!u->buddy || !(style_of(u->b.h) & UDS_SETBUDDYINT)) return;
	if (is_list(u->buddy)) { SendMessageW(u->buddy, LB_SETCURSEL, (WPARAM)u->pos, 0); return; }
	if (u->base == 16) _snwprintf(t, COUNT(t), L"0x%04X", (UINT)u->pos);
	else {
		_snwprintf(t, COUNT(t), L"%d", u->pos);
		if (!(style_of(u->b.h) & UDS_NOTHOUSANDS)) for (int n = (int)wcslen(t), k = n - 3; k > (*t == '-'); k -= 3) { memmove(t + k + 1, t + k, (wcslen(t + k) + 1) * 2); t[k] = ','; }
	}
	*o = 0;
	GetWindowTextW(u->buddy, o, COUNT(o));
	if (wcscmp(t, o)) SetWindowTextW(u->buddy, t);
}
/* what the user typed counts */
static BOOL ud_read(struct upd *u)
{
	WCHAR t[40], *p = t;
	LONGLONG v = 0;
	BOOL neg = FALSE, any = FALSE;
	if (!u->buddy || !(style_of(u->b.h) & UDS_SETBUDDYINT)) return TRUE;
	if (is_list(u->buddy)) { u->pos = (int)SendMessageW(u->buddy, LB_GETCURSEL, 0, 0); return TRUE; }
	if (!GetWindowTextW(u->buddy, t, COUNT(t))) return FALSE;
	while (*p == ' ') p++;
	if (*p == '-') { neg = TRUE; p++; }
	if (u->base == 16 && *p == '0' && (p[1] | 32) == 'x') p += 2;
	for (; *p; p++) { int d = *p >= '0' && *p <= '9' ? *p - '0' : u->base == 16 && (*p | 32) >= 'a' && (*p | 32) <= 'f' ? (*p | 32) - 'a' + 10 : -1; if (*p == ',' || *p == '.') continue; if (d < 0) return FALSE; v = v * u->base + d; any = TRUE; }
	if (!any) return FALSE;
	if (neg) v = -v;
	if (v < min(u->lo, u->hi) || v > max(u->lo, u->hi)) return FALSE;
	u->pos = (int)v;
	return TRUE;
}
static int ud_clamp(const struct upd *u, int v) { return min(max(v, min(u->lo, u->hi)), max(u->lo, u->hi)); }
static void ud_step(struct upd *u, int dir)
{
	/* the upper or right arrow goes towards the upper limit */
	int s = 1, lo = u->lo, hi = u->hi;
	HWND h = u->b.h;
	DWORD t = (GetTickCount() - u->since) / 1000;
	for (int i = 0; i < u->na; i++) if (t >= u->a[i].nSec) s = (int)u->a[i].nInc;
	ud_read(u);
	NMUPDOWN n = { .iPos = u->pos, .iDelta = hi >= lo ? dir * s : -dir * s };
	if (notify(&u->b, UDN_DELTAPOS, &n) || !IsWindow(h)) return;
	int v = u->pos + n.iDelta;
	if (style_of(h) & UDS_WRAP) { if (v > max(lo, hi)) v = min(lo, hi); else if (v < min(lo, hi)) v = max(lo, hi); }
	v = ud_clamp(u, v);
	if (v != u->pos) { u->pos = v; ud_show(u); }
	SendMessageW(GetParent(h), ud_flat(h) ? WM_HSCROLL : WM_VSCROLL, MAKEWPARAM(SB_THUMBPOSITION, u->pos), (LPARAM)h);
}
static LRESULT CALLBACK ud_keys(HWND h, UINT m, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR data)
{
	HWND w = (HWND)data;
	struct upd *u = IsWindow(w) ? state_of(w) : NULL;
	if (u && m == WM_KEYDOWN && style_of(w) & UDS_ARROWKEYS && (wp == VK_UP || wp == VK_DOWN)) { u->since = GetTickCount(); ud_step(u, wp == VK_UP ? 1 : -1); return 0; }
	if (u && m == WM_MOUSEWHEEL && style_of(w) & UDS_ARROWKEYS) { u->since = GetTickCount(); ud_step(u, GET_WHEEL_DELTA_WPARAM(wp) > 0 ? 1 : -1); return 0; }
	if (m == WM_NCDESTROY) RemoveWindowSubclass(h, ud_keys, id);
	return DefSubclassProc(h, m, wp, lp);
}
static void ud_buddy(struct upd *u, HWND b)
{
	HWND h = u->b.h;
	DWORD st = style_of(h);
	RECT r, c;
	if (u->buddy && IsWindow(u->buddy)) RemoveWindowSubclass(u->buddy, ud_keys, (UINT_PTR)h);
	u->buddy = IsWindow(b) ? b : NULL;
	if (!u->buddy) return;
	SetWindowSubclass(u->buddy, ud_keys, (UINT_PTR)h, (DWORD_PTR)h);
	if (!(st & (UDS_ALIGNLEFT | UDS_ALIGNRIGHT))) return;
	/* it takes its room from the field */
	GetWindowRect(b, &r);
	GetWindowRect(h, &c);
	MapWindowPoints(NULL, GetParent(h), (POINT *)&r, 2);
	int w = GetSystemMetrics(SM_CXVSCROLL);
	if (st & UDS_HORZ) w *= 2;
	SetWindowPos(b, NULL, st & UDS_ALIGNLEFT ? r.left + w : r.left, r.top, rc_w(&r) - w, rc_h(&r), SWP_NOZORDER | SWP_NOACTIVATE);
	SetWindowPos(h, NULL, st & UDS_ALIGNLEFT ? r.left : r.right - w, r.top, w, rc_h(&r), SWP_NOZORDER | SWP_NOACTIVATE);
}
static LRESULT CALLBACK ud_proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct upd *u = state_of(h);
	if (!u && m != WM_NCCREATE) return DefWindowProcW(h, m, wp, lp);
	switch (m) {
	case WM_NCCREATE:
		if (!(u = base_new(h, sizeof *u))) return FALSE;
		u->lo = 100; u->hi = 0; u->base = 10;
		u->na = 3; u->a[0] = (UDACCEL){ 0, 1 }; u->a[1] = (UDACCEL){ 2, 5 }; u->a[2] = (UDACCEL){ 5, 20 };
		SetWindowLongPtrW(h, GWL_STYLE, (LONG_PTR)(style_of(h) & ~(DWORD)WS_BORDER));
		break;
	case WM_CREATE: if (style_of(h) & UDS_AUTOBUDDY) ud_buddy(u, GetWindow(h, GW_HWNDPREV)); return 0;
	case WM_NCDESTROY: if (u->buddy && IsWindow(u->buddy)) RemoveWindowSubclass(u->buddy, ud_keys, (UINT_PTR)h); base_free(u); return 0;
	case WM_ERASEBKGND: return 1;
	case WM_PAINT: case WM_PRINTCLIENT: ud_paint(u, (HDC)wp); return 0;
	case WM_SIZE: InvalidateRect(h, NULL, FALSE); return 0;
	case WM_MOUSEMOVE: { RECT r = ud_half(h, 0), q = ud_half(h, 1); POINT p = pt_of(lp); int k = PtInRect(&r, p) ? 1 : PtInRect(&q, p) ? 2 : 0; if (k != u->hot) { u->hot = k; InvalidateRect(h, NULL, FALSE); track_leave(h); } return 0; }
	case WM_MOUSELEAVE: u->hot = 0; InvalidateRect(h, NULL, FALSE); return 0;
	case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {
		RECT r = ud_half(h, 0);
		if (u->buddy && !is_list(u->buddy)) { WCHAR c[8]; if (GetClassNameW(u->buddy, c, COUNT(c)) && !_wcsicmp(c, L"Edit")) SetFocus(u->buddy); }
		u->down = PtInRect(&r, pt_of(lp)) ? 1 : 2;
		u->since = GetTickCount();
		SetCapture(h);
		SetTimer(h, 1, GetDoubleClickTime(), NULL);
		InvalidateRect(h, NULL, FALSE);
		ud_step(u, (u->down == 1) != ud_flat(h) ? 1 : -1);
		return 0;
	}
	case WM_TIMER: SetTimer(h, 1, 50, NULL); if (u->down && u->hot == u->down) ud_step(u, (u->down == 1) != ud_flat(h) ? 1 : -1); return 0;
	case WM_LBUTTONUP: if (u->down) { ReleaseCapture(); NMHDR n; notify(&u->b, NM_RELEASEDCAPTURE, &n); } return 0;
	case WM_CAPTURECHANGED: KillTimer(h, 1); if (u->down) { u->down = 0; InvalidateRect(h, NULL, FALSE); SendMessageW(GetParent(h), ud_flat(h) ? WM_HSCROLL : WM_VSCROLL, MAKEWPARAM(SB_ENDSCROLL, u->pos), (LPARAM)h); } return 0;
	case UDM_SETRANGE: { LRESULT o = 0; u->hi = (short)LOWORD(lp); u->lo = (short)HIWORD(lp); return o; }
	case UDM_GETRANGE: return MAKELONG(u->hi, u->lo);
	case UDM_SETRANGE32: u->lo = (int)wp; u->hi = (int)lp; return 0;
	case UDM_GETRANGE32: if (wp) *(int *)wp = u->lo; if (lp) *(int *)lp = u->hi; return 0;
	case UDM_SETPOS: case UDM_SETPOS32: { int o = u->pos; u->pos = ud_clamp(u, m == UDM_SETPOS ? (short)LOWORD(lp) : (int)lp); ud_show(u); return o; }
	case UDM_GETPOS: { BOOL ok = ud_read(u); return MAKELRESULT(u->pos, !ok); }
	case UDM_GETPOS32: { BOOL ok = ud_read(u); if (lp) *(BOOL *)lp = !ok; return u->pos; }
	case UDM_SETBUDDY: { HWND o = u->buddy; ud_buddy(u, (HWND)wp); return (LRESULT)o; }
	case UDM_GETBUDDY: return (LRESULT)u->buddy;
	case UDM_SETBASE: { int o = u->base; if (wp != 10 && wp != 16) return 0; u->base = (int)wp; ud_show(u); return o; }
	case UDM_GETBASE: return u->base;
	case UDM_SETACCEL: if (!wp || !lp) return FALSE; u->na = min((int)wp, COUNT(u->a)); memcpy(u->a, (void *)lp, (SIZE_T)u->na * sizeof *u->a); return TRUE;
	case UDM_GETACCEL: for (int i = 0; i < u->na && i < (int)wp && lp; i++) ((UDACCEL *)lp)[i] = u->a[i]; return u->na;
	}
	return base_proc(&u->b, h, m, wp, lp);
}
EXPORT HWND WINAPI CreateUpDownControl(DWORD st, int x, int y, int cx, int cy, HWND p, int id, HINSTANCE i, HWND buddy, int hi, int lo, int pos)
{
	HWND h = CreateWindowExW(0, UPDOWN_CLASSW, NULL, st, x, y, cx, cy, p, (HMENU)(INT_PTR)id, i, NULL);
	if (!h) return NULL;
	SendMessageW(h, UDM_SETBUDDY, (WPARAM)buddy, 0);
	SendMessageW(h, UDM_SETRANGE32, (WPARAM)lo, hi);
	SendMessageW(h, UDM_SETPOS32, 0, pos);
	return h;
}

/* ---- a knob on a line -------------------------------------------------------------------------------------------------------------- */

struct trk { struct base b; int lo, hi, pos, line, page, a, z, freq, len; int *tic, ntic; BOOL drag, hot; int grab; HWND tip, bud[2]; };
static BOOL tr_vert(HWND h) { return (style_of(h) & TBS_VERT) != 0; }
static void tr_geometry(struct trk *t, RECT *chan, RECT *thumb)
{
	RECT r;
	HWND h = t->b.h;
	DWORD st = style_of(h);
	GetClientRect(h, &r);
	BOOL v = tr_vert(h);
	int len = v ? r.bottom : r.right, deep = v ? r.right : r.bottom, l = st & TBS_FIXEDLENGTH && t->len ? t->len : min(scale(21), max(deep - scale(4), 6)), w = max(l / 2 | 1, 5), tics = st & TBS_NOTICKS ? 0 : scale(8);
	int c = st & TBS_BOTH || st & TBS_NOTICKS ? deep / 2 : st & TBS_TOP ? min(tics + l / 2 + scale(2), deep - l / 2) : scale(2) + l / 2;
	int from = scale(8), to = len - scale(8), k = scale(4), range = t->hi - t->lo, x = from + (range > 0 ? MulDiv(to - from, t->pos - t->lo, range) : 0);
	if (st & TBS_NOTICKS && deep > l + scale(12)) c = scale(2) + l / 2;
	*chan = (RECT){ from, c - k / 2, to, c - k / 2 + k };
	*thumb = (RECT){ x - w / 2, c - l / 2, x - w / 2 + w, c - l / 2 + l };
	if (v) { *chan = (RECT){ chan->top, chan->left, chan->bottom, chan->right }; *thumb = (RECT){ thumb->top, thumb->left, thumb->bottom, thumb->right }; }
}
static void tr_paint(struct trk *t, HDC given)
{
	struct buf b;
	RECT c, k;
	HWND h = t->b.h;
	HDC dc = buf_begin(&b, h, given);
	if (dc) {
		DWORD st = style_of(h);
		BOOL v = tr_vert(h), off = st & WS_DISABLED;
		HBRUSH br = (HBRUSH)SendMessageW(GetParent(h), WM_CTLCOLORSTATIC, (WPARAM)dc, (LPARAM)h);
		FillRect(dc, &b.r, br ? br : GetSysColorBrush(COLOR_BTNFACE));
		tr_geometry(t, &c, &k);
		fill(dc, &c, RGB(231, 234, 234));
		frame(dc, &c, RGB(214, 214, 214));
		if (st & TBS_ENABLESELRANGE && t->z > t->a && t->hi > t->lo) { RECT s = c; int l = v ? rc_h(&c) : rc_w(&c), p = MulDiv(l, t->a - t->lo, t->hi - t->lo), q = MulDiv(l, t->z - t->lo, t->hi - t->lo); if (v) { s.top = c.top + p; s.bottom = c.top + q; } else { s.left = c.left + p; s.right = c.left + q; } fill(dc, &s, SYS(HIGHLIGHT)); }
		if (!(st & TBS_NOTICKS) && t->hi > t->lo) {
			int l = v ? rc_h(&c) : rc_w(&c), o = v ? c.top : c.left, n = 0;
			#define TIC(val, tall) do { int x_ = o + MulDiv(l, (val) - t->lo, t->hi - t->lo), e_ = scale(tall); \
				if (!(st & TBS_TOP) || st & TBS_BOTH) { if (v) hline(dc, k.right + 2, k.right + 2 + e_, x_, RGB(160, 160, 160)); else vline(dc, x_, k.bottom + 2, k.bottom + 2 + e_, RGB(160, 160, 160)); } \
				if (st & (TBS_TOP | TBS_BOTH)) { if (v) hline(dc, k.left - 2 - e_, k.left - 2, x_, RGB(160, 160, 160)); else vline(dc, x_, k.top - 2 - e_, k.top - 2, RGB(160, 160, 160)); } } while (0)
			TIC(t->lo, 4); TIC(t->hi, 4);
			if (st & TBS_AUTOTICKS) for (int i = t->lo + max(t->freq, 1); i < t->hi && n < 2000; i += max(t->freq, 1), n++) TIC(i, 3);
			for (int i = 0; i < t->ntic; i++) TIC(t->tic[i], 3);
		}
		if (!(st & TBS_NOTHUMB)) fill(dc, &k, off ? RGB(204, 204, 204) : t->drag ? RGB(0, 84, 153) : t->hot ? RGB(23, 23, 23) : RGB(0, 122, 217));
		if (GetFocus() == h && !(SendMessageW(h, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS)) { SetTextColor(dc, 0); SetBkColor(dc, 0xffffff); DrawFocusRect(dc, &b.r); }
	}
	buf_end(&b);
}
static void tr_move(struct trk *t, int v, int code)
{
	HWND h = t->b.h;
	t->pos = min(max(v, t->lo), t->hi);
	InvalidateRect(h, NULL, FALSE);
	UpdateWindow(h);
	SendMessageW(GetParent(h), tr_vert(h) ? WM_VSCROLL : WM_HSCROLL, code == TB_THUMBPOSITION || code == TB_THUMBTRACK ? MAKEWPARAM(code, t->pos) : (WPARAM)code, (LPARAM)h);
}
static int tr_value(struct trk *t, POINT p)
{
	RECT c, k;
	tr_geometry(t, &c, &k);
	BOOL v = tr_vert(t->b.h);
	int l = v ? rc_h(&c) : rc_w(&c), x = (v ? p.y - c.top : p.x - c.left) - t->grab;
	return l > 0 ? t->lo + MulDiv(min(max(x, 0), l), t->hi - t->lo, l) : t->lo;
}
static LRESULT CALLBACK tr_proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct trk *t = state_of(h);
	if (!t && m != WM_NCCREATE) return DefWindowProcW(h, m, wp, lp);
	switch (m) {
	case WM_NCCREATE: if (!(t = base_new(h, sizeof *t))) return FALSE; t->hi = 100; t->line = 1; t->page = 20; t->freq = 1; break;
	case WM_NCDESTROY: mem_put(t->tic); base_free(t); return 0;
	case WM_ERASEBKGND: return 1;
	case WM_PAINT: case WM_PRINTCLIENT: tr_paint(t, (HDC)wp); return 0;
	case WM_SIZE: case WM_SETFOCUS: case WM_KILLFOCUS: InvalidateRect(h, NULL, FALSE); return 0;
	case WM_GETDLGCODE: return DLGC_WANTARROWS;
	case WM_LBUTTONDOWN: {
		RECT c, k;
		POINT p = pt_of(lp);
		SetFocus(h);
		tr_geometry(t, &c, &k);
		if (PtInRect(&k, p)) { t->drag = TRUE; t->grab = tr_vert(h) ? p.y - (k.top + k.bottom) / 2 : p.x - (k.left + k.right) / 2; SetCapture(h); InvalidateRect(h, NULL, FALSE); }
		else { BOOL up = tr_vert(h) ? p.y < k.top : p.x < k.left; tr_move(t, t->pos + (up ? -t->page : t->page), up ? TB_PAGEUP : TB_PAGEDOWN); SendMessageW(GetParent(h), tr_vert(h) ? WM_VSCROLL : WM_HSCROLL, TB_ENDTRACK, (LPARAM)h); }
		return 0;
	}
	case WM_MOUSEMOVE: {
		RECT c, k;
		if (t->drag) { int v = tr_value(t, pt_of(lp)); if (v != t->pos) tr_move(t, v, TB_THUMBTRACK); return 0; }
		tr_geometry(t, &c, &k);
		BOOL hot = PtInRect(&k, pt_of(lp));
		if (hot != t->hot) { t->hot = hot; InvalidateRect(h, NULL, FALSE); track_leave(h); }
		return 0;
	}
	case WM_MOUSELEAVE: if (t->hot) { t->hot = FALSE; InvalidateRect(h, NULL, FALSE); } return 0;
	case WM_LBUTTONUP: if (t->drag) { t->drag = FALSE; ReleaseCapture(); tr_move(t, t->pos, TB_THUMBPOSITION); if (IsWindow(h)) { notify(&t->b, NM_RELEASEDCAPTURE, NULL); SendMessageW(GetParent(h), tr_vert(h) ? WM_VSCROLL : WM_HSCROLL, TB_ENDTRACK, (LPARAM)h); } } return 0;
	case WM_CAPTURECHANGED: if (t->drag) { t->drag = FALSE; InvalidateRect(h, NULL, FALSE); } return 0;
	case WM_MOUSEWHEEL: tr_move(t, t->pos - GET_WHEEL_DELTA_WPARAM(wp) / WHEEL_DELTA * t->line, GET_WHEEL_DELTA_WPARAM(wp) > 0 ? TB_LINEUP : TB_LINEDOWN); return 0;
	case WM_KEYDOWN: {
		int v = t->pos, c;
		switch (wp) {
		case VK_LEFT: case VK_UP: v -= t->line; c = TB_LINEUP; break;
		case VK_RIGHT: case VK_DOWN: v += t->line; c = TB_LINEDOWN; break;
		case VK_PRIOR: v -= t->page; c = TB_PAGEUP; break;
		case VK_NEXT: v += t->page; c = TB_PAGEDOWN; break;
		case VK_HOME: v = t->lo; c = TB_TOP; break;
		case VK_END: v = t->hi; c = TB_BOTTOM; break;
		default: return 0;
		}
		tr_move(t, v, c);
		return 0;
	}
	case WM_KEYUP: SendMessageW(GetParent(h), tr_vert(h) ? WM_VSCROLL : WM_HSCROLL, TB_ENDTRACK, (LPARAM)h); return 0;
	case TBM_GETPOS: return t->pos;
	case TBM_GETRANGEMIN: return t->lo;
	case TBM_GETRANGEMAX: return t->hi;
	case TBM_SETPOS: case TBM_SETPOSNOTIFY: t->pos = min(max((int)lp, t->lo), t->hi); InvalidateRect(h, NULL, FALSE); return 0;
	case TBM_SETRANGE: t->lo = (short)LOWORD(lp); t->hi = (short)HIWORD(lp); if (0) { case TBM_SETRANGEMIN: t->lo = (int)lp; } if (0) { case TBM_SETRANGEMAX: t->hi = (int)lp; } t->pos = min(max(t->pos, t->lo), max(t->hi, t->lo)); InvalidateRect(h, NULL, FALSE); return 0;
	case TBM_SETTIC: { int *g = mem_grow(t->tic, (SIZE_T)(t->ntic + 1) * sizeof *g); if (!g) return FALSE; t->tic = g; g[t->ntic++] = (int)lp; InvalidateRect(h, NULL, FALSE); return TRUE; }
	case TBM_CLEARTICS: t->ntic = 0; InvalidateRect(h, NULL, FALSE); return 0;
	case TBM_SETTICFREQ: t->freq = (int)wp; InvalidateRect(h, NULL, FALSE); return 0;
	case TBM_GETNUMTICS: return style_of(h) & TBS_NOTICKS ? 0 : 2 + (style_of(h) & TBS_AUTOTICKS ? (t->hi - t->lo - 1) / max(t->freq, 1) : t->ntic);
	case TBM_SETPAGESIZE: { int o = t->page; t->page = (int)lp; return o; }
	case TBM_GETPAGESIZE: return t->page;
	case TBM_SETLINESIZE: { int o = t->line; t->line = (int)lp; return o; }
	case TBM_GETLINESIZE: return t->line;
	case TBM_SETSEL: t->a = (short)LOWORD(lp); t->z = (short)HIWORD(lp); InvalidateRect(h, NULL, FALSE); return 0;
	case TBM_SETSELSTART: t->a = (int)lp; InvalidateRect(h, NULL, FALSE); return 0;
	case TBM_SETSELEND: t->z = (int)lp; InvalidateRect(h, NULL, FALSE); return 0;
	case TBM_GETSELSTART: return t->a;
	case TBM_GETSELEND: return t->z;
	case TBM_CLEARSEL: t->a = t->z = 0; InvalidateRect(h, NULL, FALSE); return 0;
	case TBM_SETTHUMBLENGTH: t->len = (int)wp; InvalidateRect(h, NULL, FALSE); return 0;
	case TBM_GETTHUMBLENGTH: return t->len ? t->len : scale(21);
	case TBM_GETTHUMBRECT: case TBM_GETCHANNELRECT: { RECT c, k; tr_geometry(t, &c, &k); *(RECT *)lp = m == TBM_GETTHUMBRECT ? k : c; return 0; }
	case TBM_SETBUDDY: { HWND o = t->bud[wp != 0]; t->bud[wp != 0] = (HWND)lp; return (LRESULT)o; }
	case TBM_GETBUDDY: return (LRESULT)t->bud[wp != 0];
	case TBM_SETTOOLTIPS: t->tip = (HWND)wp; return 0;
	case TBM_GETTOOLTIPS: return (LRESULT)t->tip;
	}
	return base_proc(&t->b, h, m, wp, lp);
}

/* ---- text with links: <a href="...">words</a> ---------------------------------------------------------------------------------------- */

struct run { int at, n, link; };                /* a piece of the shown text; link: number, -1 = plain */
struct place { RECT r; int link; };
struct link { WCHAR id[48], *url; UINT state; };
struct lnk { struct base b; WCHAR *raw, *text; struct run run[64]; int nrun; struct link l[32]; int nl, focus; struct place p[128]; int np; HFONT line; };
static BOOL attr(const WCHAR *s, const WCHAR *e, const WCHAR *name, WCHAR *o, int max)
{
	int n = (int)wcslen(name);
	for (; s + n < e; s++) if (!_wcsnicmp(s, name, (SIZE_T)n) && s[n] == '=') {
		WCHAR q = s[n + 1], *d = o;
		s += n + 2;
		if (q != '"' && q != '\'') { q = ' '; s--; }
		while (s < e && *s != q && d - o < max - 1) *d++ = *s++;
		*d = 0;
		return TRUE;
	}
	return FALSE;
}
static void lk_parse(struct lnk *k, const WCHAR *s)
{
	for (int i = 0; i < k->nl; i++) mem_put(k->l[i].url);
	mem_put(k->raw); mem_put(k->text);
	k->raw = wcs_dup(s ? s : L"");
	k->text = mem_get((wcslen(k->raw) + 1) * 2);
	k->nrun = k->nl = k->focus = 0;
	int n = 0, from = 0, link = -1;
	#define RUN() do { if (n > from && k->nrun < COUNT(k->run)) k->run[k->nrun++] = (struct run){ from, n - from, link }; from = n; } while (0)
	for (s = k->raw; *s; ) {
		if (*s == '<' && (s[1] | 32) == 'a' && (s[2] == ' ' || s[2] == '>') && link < 0) {
			const WCHAR *e = wcschr(s, '>');
			if (e && k->nl < COUNT(k->l)) {
				WCHAR u[2100];
				RUN();
				struct link *l = &k->l[link = k->nl++];
				*l = (struct link){ .state = LIS_ENABLED };
				attr(s, e, L"id", l->id, COUNT(l->id));
				l->url = wcs_dup(attr(s, e, L"href", u, COUNT(u)) ? u : L"");
				s = e + 1;
				continue;
			}
		}
		if (*s == '<' && s[1] == '/' && (s[2] | 32) == 'a' && s[3] == '>' && link >= 0) { RUN(); link = -1; s += 4; continue; }
		k->text[n++] = *s++;
	}
	RUN();
}
/* words one after the other, broken where the line ends */
static int lk_layout(struct lnk *k, HDC dc, int width, BOOL draw)
{
	int x = 0, y = 0, lh = font_height(font_of(&k->b));
	HFONT f = font_of(&k->b);
	if (!k->line) { LOGFONTW l; GetObjectW(f, sizeof l, &l); l.lfUnderline = TRUE; k->line = CreateFontIndirectW(&l); }
	k->np = 0;
	for (int i = 0; i < k->nrun; i++) {
		const struct run *r = &k->run[i];
		HGDIOBJ o = SelectObject(dc, r->link >= 0 ? k->line : f);
		for (int a = r->at, end = r->at + r->n; a < end; ) {
			int z = a;
			SIZE s;
			if (k->text[a] == '\n') { x = 0; y += lh; a++; continue; }
			while (z < end && k->text[z] != ' ' && k->text[z] != '\n') z++;
			int w = z;
			while (z < end && k->text[z] == ' ') z++;
			GetTextExtentPoint32W(dc, k->text + a, w - a, &s);
			if (x && x + s.cx > width) { x = 0; y += lh; }
			GetTextExtentPoint32W(dc, k->text + a, z - a, &s);
			if (draw) { SetTextColor(dc, r->link >= 0 ? RGB(0, 102, 204) : GetSysColor(style_of(k->b.h) & WS_DISABLED ? COLOR_GRAYTEXT : COLOR_WINDOWTEXT)); }
			if (draw) TextOutW(dc, x, y, k->text + a, z - a);
			if (r->link >= 0 && k->np < COUNT(k->p)) k->p[k->np++] = (struct place){ { x, y, x + s.cx, y + lh }, r->link };
			x += s.cx;
			a = z;
		}
		SelectObject(dc, o);
	}
	return y + lh;
}
static int lk_hit(const struct lnk *k, POINT p) { for (int i = 0; i < k->np; i++) if (PtInRect(&k->p[i].r, p)) return k->p[i].link; return -1; }
static void lk_fill(const struct lnk *k, int i, LITEM *o) { memset(o, 0, sizeof *o); o->mask = LIF_ITEMINDEX | LIF_ITEMID | LIF_URL | LIF_STATE; o->iLink = i; wcs_copy(o->szID, k->l[i].id, COUNT(o->szID)); wcs_copy(o->szUrl, txt(k->l[i].url), COUNT(o->szUrl)); }
static LRESULT CALLBACK lk_proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct lnk *k = state_of(h);
	if (!k && m != WM_NCCREATE) return DefWindowProcW(h, m, wp, lp);
	switch (m) {
	case WM_NCCREATE: if (!(k = base_new(h, sizeof *k))) return FALSE; lk_parse(k, ((CREATESTRUCTW *)lp)->lpszName); break;
	case WM_NCDESTROY: lk_parse(k, L""); mem_put(k->raw); mem_put(k->text); if (k->line) DeleteObject(k->line); base_free(k); return 0;
	case WM_ERASEBKGND: return 1;
	case WM_PAINT: case WM_PRINTCLIENT: {
		struct buf b;
		HDC dc = buf_begin(&b, h, (HDC)wp);
		if (dc) { HBRUSH br = (HBRUSH)SendMessageW(GetParent(h), WM_CTLCOLORSTATIC, (WPARAM)dc, (LPARAM)h); FillRect(dc, &b.r, br ? br : GetSysColorBrush(COLOR_BTNFACE)); SetBkMode(dc, TRANSPARENT); lk_layout(k, dc, b.r.right, TRUE); if (GetFocus() == h) for (int i = 0; i < k->np; i++) if (k->p[i].link == k->focus) { SetTextColor(dc, 0); SetBkColor(dc, 0xffffff); DrawFocusRect(dc, &k->p[i].r); } }
		buf_end(&b);
		return 0;
	}
	case WM_SETFONT: if (k->line) DeleteObject(k->line); k->line = NULL; break;
	case WM_SETTEXT: lk_parse(k, (WCHAR *)lp); InvalidateRect(h, NULL, FALSE); return TRUE;
	case WM_GETTEXT: return text_out(k->raw, (void *)lp, (int)wp, FALSE);
	case WM_GETTEXTLENGTH: return (LRESULT)wcslen(k->raw);
	case WM_SETFOCUS: case WM_KILLFOCUS: InvalidateRect(h, NULL, FALSE); return 0;
	case WM_NCHITTEST: { POINT p = pt_of(lp); ScreenToClient(h, &p); return lk_hit(k, p) >= 0 ? HTCLIENT : HTTRANSPARENT; }
	case WM_SETCURSOR: SetCursor(LoadCursorW(NULL, (LPCWSTR)IDC_HAND)); return TRUE;
	case WM_GETDLGCODE: return DLGC_WANTCHARS * 0;
	case WM_LBUTTONDOWN: { int i = lk_hit(k, pt_of(lp)); if (i >= 0) { k->focus = i; SetFocus(h); } return 0; }
	case WM_LBUTTONUP: { NMLINK n; int i = lk_hit(k, pt_of(lp)); if (i >= 0) { lk_fill(k, i, &n.item); notify(&k->b, NM_CLICK, &n); } return 0; }
	case WM_KEYDOWN: if ((wp == VK_RETURN || wp == VK_SPACE) && k->nl) { NMLINK n; lk_fill(k, k->focus, &n.item); notify(&k->b, NM_RETURN, &n); } return 0;
	case LM_HITTEST: { LHITTESTINFO *i = (LHITTESTINFO *)lp; int n = lk_hit(k, i->pt); if (n < 0) return FALSE; lk_fill(k, n, &i->item); return TRUE; }
	case LM_GETITEM: { LITEM *i = (LITEM *)lp; if (i->iLink < 0 || i->iLink >= k->nl) return FALSE; UINT mask = i->mask; if (mask & LIF_ITEMID) wcs_copy(i->szID, k->l[i->iLink].id, COUNT(i->szID)); if (mask & LIF_URL) wcs_copy(i->szUrl, k->l[i->iLink].url, COUNT(i->szUrl)); if (mask & LIF_STATE) i->state = k->l[i->iLink].state & i->stateMask; return TRUE; }
	case LM_SETITEM: { const LITEM *i = (LITEM *)lp; if (i->iLink < 0 || i->iLink >= k->nl) return FALSE; struct link *l = &k->l[i->iLink]; if (i->mask & LIF_ITEMID) wcs_copy(l->id, i->szID, COUNT(l->id)); if (i->mask & LIF_URL) { mem_put(l->url); l->url = wcs_dup(i->szUrl); } if (i->mask & LIF_STATE) l->state = (l->state & ~i->stateMask) | (i->state & i->stateMask); return TRUE; }
	case LM_GETIDEALSIZE: {
		HDC dc = CreateCompatibleDC(NULL);
		int hh = lk_layout(k, dc, wp ? (int)wp : 32767, FALSE);
		SIZE *z = (SIZE *)lp;
		if (z) { SIZE s = text_size(font_of(&k->b), k->text, -1); z->cx = wp ? min(s.cx, (LONG)wp) : s.cx; z->cy = hh; }
		DeleteDC(dc);
		return hh;
	}
	}
	return base_proc(&k->b, h, m, wp, lp);
}

/* ---- a window without anything of its own ----------------------------------------------------------------------------------------------- */

static LRESULT CALLBACK nf_proc(HWND h, UINT m, WPARAM wp, LPARAM lp) { return DefWindowProcW(h, m, wp, lp); }

/* ---- a hot key as text ---------------------------------------------------------------------------------------------------------------------- */

struct hkey { struct base b; BYTE vk, mod; UINT bad; BYTE instead; };
static void hk_text(const struct hkey *k, WCHAR *o)
{
	*o = 0;
	if (k->mod & HOTKEYF_CONTROL) wcscat(o, L"Ctrl + ");
	if (k->mod & HOTKEYF_SHIFT) wcscat(o, L"Shift + ");
	if (k->mod & HOTKEYF_ALT) wcscat(o, L"Alt + ");
	if (k->vk) { WCHAR n[40] = L""; GetKeyNameTextW((LONG)(MapVirtualKeyW(k->vk, MAPVK_VK_TO_VSC) << 16 | (k->mod & HOTKEYF_EXT ? 1 << 24 : 0)), n, COUNT(n)); wcscat(o, n); }
	if (!*o) wcscpy(o, L"None");
}
static LRESULT CALLBACK hk_proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct hkey *k = state_of(h);
	if (!k && m != WM_NCCREATE) return DefWindowProcW(h, m, wp, lp);
	switch (m) {
	case WM_NCCREATE: if (!(k = base_new(h, sizeof *k))) return FALSE; SetWindowLongPtrW(h, GWL_EXSTYLE, GetWindowLongPtrW(h, GWL_EXSTYLE) | WS_EX_CLIENTEDGE); break;
	case WM_NCDESTROY: base_free(k); return 0;
	case WM_ERASEBKGND: return 1;
	case WM_PAINT: { struct buf b; WCHAR t[128]; HDC dc = buf_begin(&b, h, NULL); if (dc) { fill(dc, &b.r, SYS(WINDOW)); hk_text(k, t); HGDIOBJ o = SelectObject(dc, font_of(&k->b)); SetTextColor(dc, SYS(WINDOWTEXT)); b.r.left += scale(3); DrawTextW(dc, t, -1, &b.r, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX); b.r.left = 0; SelectObject(dc, o); } buf_end(&b); return 0; }
	case WM_GETDLGCODE: return DLGC_WANTCHARS | DLGC_WANTARROWS;
	case WM_LBUTTONDOWN: SetFocus(h); return 0;
	case WM_KEYDOWN: case WM_SYSKEYDOWN: {
		BYTE mod = (BYTE)((GetKeyState(VK_CONTROL) < 0 ? HOTKEYF_CONTROL : 0) | (GetKeyState(VK_SHIFT) < 0 ? HOTKEYF_SHIFT : 0) | (GetKeyState(VK_MENU) < 0 ? HOTKEYF_ALT : 0));
		BOOL pure = wp == VK_CONTROL || wp == VK_SHIFT || wp == VK_MENU, clear = !mod && (wp == VK_BACK || wp == VK_DELETE || wp == VK_ESCAPE);
		static const UINT comb[8] = { HKCOMB_NONE, HKCOMB_S, HKCOMB_C, HKCOMB_SC, HKCOMB_A, HKCOMB_SA, HKCOMB_CA, HKCOMB_SCA };
		if (!pure && !clear && k->bad & comb[mod & 7]) mod = k->instead;
		k->vk = pure || clear ? 0 : (BYTE)wp;
		k->mod = clear ? 0 : mod | (lp & 1 << 24 && !pure ? HOTKEYF_EXT : 0);
		InvalidateRect(h, NULL, FALSE);
		SendMessageW(GetParent(h), WM_COMMAND, MAKEWPARAM(GetWindowLongPtrW(h, GWLP_ID), EN_CHANGE), (LPARAM)h);
		return 0;
	}
	case WM_KEYUP: case WM_SYSKEYUP: if (!k->vk && k->mod) { k->mod = 0; InvalidateRect(h, NULL, FALSE); } return 0;
	case WM_CHAR: case WM_SYSCHAR: return 0;
	case WM_SETFOCUS: case WM_KILLFOCUS: InvalidateRect(h, NULL, FALSE); return 0;
	case HKM_SETHOTKEY: k->vk = LOBYTE(wp); k->mod = HIBYTE(wp); InvalidateRect(h, NULL, FALSE); return 0;
	case HKM_GETHOTKEY: return MAKEWORD(k->vk, k->mod);
	case HKM_SETRULES: k->bad = (UINT)wp; k->instead = (BYTE)lp; return 0;
	}
	return base_proc(&k->b, h, m, wp, lp);
}

/* ---- four numbers with dots ------------------------------------------------------------------------------------------------------------------- */

struct ip { struct base b; HWND e[4]; BYTE lo[4], hi[4]; BOOL quiet; };
static LRESULT CALLBACK ip_key(HWND h, UINT m, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR up)
{
	const struct ip *p = (void *)up;
	int k = (int)id;
	if (m == WM_CHAR && wp == '.') { if (k < 3 && GetWindowTextLengthW(h)) { SetFocus(p->e[k + 1]); SendMessageW(p->e[k + 1], EM_SETSEL, 0, -1); } return 0; }
	if (m == WM_KEYDOWN && wp == VK_BACK && k && !GetWindowTextLengthW(h)) { SetFocus(p->e[k - 1]); return 0; }
	if (m == WM_NCDESTROY) RemoveWindowSubclass(h, ip_key, id);
	LRESULT r = DefSubclassProc(h, m, wp, lp);
	if (m == WM_CHAR && k < 3 && wp >= '0' && wp <= '9' && GetWindowTextLengthW(h) == 3) { SetFocus(p->e[k + 1]); SendMessageW(p->e[k + 1], EM_SETSEL, 0, -1); }
	return r;
}
static LRESULT CALLBACK ip_proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct ip *p = state_of(h);
	if (!p && m != WM_NCCREATE) return DefWindowProcW(h, m, wp, lp);
	switch (m) {
	case WM_NCCREATE: if (!(p = base_new(h, sizeof *p))) return FALSE; memset(p->hi, 255, 4); SetWindowLongPtrW(h, GWL_EXSTYLE, GetWindowLongPtrW(h, GWL_EXSTYLE) | WS_EX_CLIENTEDGE); break;
	case WM_CREATE: for (int i = 0; i < 4; i++) { p->e[i] = CreateWindowExW(0, L"Edit", NULL, WS_CHILD | WS_VISIBLE | ES_CENTER | ES_NUMBER, 0, 0, 0, 0, h, (HMENU)(INT_PTR)(i + 1), self, NULL); SendMessageW(p->e[i], EM_LIMITTEXT, 3, 0); SetWindowSubclass(p->e[i], ip_key, (UINT_PTR)i, (DWORD_PTR)p); SendMessageW(p->e[i], WM_SETFONT, (WPARAM)font_of(&p->b), 0); } return 0;
	case WM_NCDESTROY: base_free(p); return 0;
	case WM_SIZE: { int w = LOWORD(lp), d = scale(4), k = (w - 3 * d) / 4; for (int i = 0; i < 4; i++) MoveWindow(p->e[i], i * (k + d), 1, k, HIWORD(lp) - 1, TRUE); return 0; }
	case WM_SETFONT: for (int i = 0; i < 4; i++) SendMessageW(p->e[i], WM_SETFONT, wp, lp); break;
	case WM_SETFOCUS: SetFocus(p->e[0]); return 0;
	case WM_ENABLE: for (int i = 0; i < 4; i++) EnableWindow(p->e[i], wp != 0); break;
	case WM_ERASEBKGND: { RECT r; GetClientRect(h, &r); fill((HDC)wp, &r, SYS(WINDOW)); return 1; }
	case WM_PAINT: { PAINTSTRUCT s; HDC dc = BeginPaint(h, &s); RECT r; GetClientRect(h, &r); int d = scale(4), k = (r.right - 3 * d) / 4; HGDIOBJ o = SelectObject(dc, font_of(&p->b)); SetBkMode(dc, TRANSPARENT); for (int i = 0; i < 3; i++) TextOutW(dc, (i + 1) * k + i * d, 1, L".", 1); SelectObject(dc, o); EndPaint(h, &s); return 0; }
	case WM_COMMAND:
		if (HIWORD(wp) == EN_CHANGE && !p->quiet) {
			int i = LOWORD(wp) - 1, v = (int)GetDlgItemInt(h, i + 1, NULL, FALSE);
			if (GetWindowTextLengthW(p->e[i]) && (v > p->hi[i])) { NMIPADDRESS n = { .iField = i, .iValue = p->hi[i] }; notify(&p->b, IPN_FIELDCHANGED, &n); p->quiet = TRUE; SetDlgItemInt(h, i + 1, (UINT)n.iValue, FALSE); p->quiet = FALSE; }
			SendMessageW(GetParent(h), WM_COMMAND, MAKEWPARAM(GetWindowLongPtrW(h, GWLP_ID), EN_CHANGE), (LPARAM)h);
		}
		return 0;
	case IPM_CLEARADDRESS: for (int i = 0; i < 4; i++) SetWindowTextW(p->e[i], L""); return 0;
	case IPM_SETADDRESS: for (int i = 0; i < 4; i++) SetDlgItemInt(h, i + 1, (UINT)(lp >> (24 - 8 * i) & 255), FALSE); return 0;
	case IPM_GETADDRESS: { DWORD v = 0; int n = 0; for (int i = 0; i < 4; i++) { v = v << 8 | (GetDlgItemInt(h, i + 1, NULL, FALSE) & 255); n += GetWindowTextLengthW(p->e[i]) > 0; } if (lp) *(DWORD *)lp = v; return n; }
	case IPM_SETRANGE: if (wp > 3) return FALSE; p->lo[wp] = LOBYTE(lp); p->hi[wp] = HIBYTE(lp); return TRUE;
	case IPM_SETFOCUS: SetFocus(p->e[min((int)wp, 3)]); return 0;
	case IPM_ISBLANK: for (int i = 0; i < 4; i++) if (GetWindowTextLengthW(p->e[i])) return FALSE; return TRUE;
	}
	return base_proc(&p->b, h, m, wp, lp);
}

/* ---- a window onto a longer one ------------------------------------------------------------------------------------------------------------------ */

struct pager { struct base b; HWND c; int pos, button, border; COLORREF bk; };
static void pg_place(struct pager *p, int pos)
{
	RECT r;
	GetClientRect(p->b.h, &r);
	if (!p->c) return;
	BOOL flat = style_of(p->b.h) & PGS_HORZ;
	NMPGCALCSIZE n = { .dwFlag = flat ? PGF_CALCWIDTH : PGF_CALCHEIGHT, .iWidth = r.right, .iHeight = r.bottom };
	notify(&p->b, PGN_CALCSIZE, &n);
	int len = flat ? n.iWidth : n.iHeight, room = flat ? r.right : r.bottom;
	p->pos = min(max(pos, 0), max(len - room, 0));
	SetWindowPos(p->c, NULL, flat ? -p->pos : 0, flat ? 0 : -p->pos, flat ? max(len, room) : r.right, flat ? r.bottom : max(len, room), SWP_NOZORDER | SWP_NOACTIVATE);
}
static LRESULT CALLBACK pg_proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct pager *p = state_of(h);
	if (!p && m != WM_NCCREATE) return DefWindowProcW(h, m, wp, lp);
	switch (m) {
	case WM_NCCREATE: if (!(p = base_new(h, sizeof *p))) return FALSE; p->button = scale(12); p->bk = SYS(BTNFACE); break;
	case WM_NCDESTROY: base_free(p); return 0;
	case WM_SIZE: pg_place(p, p->pos); return 0;
	case WM_MOUSEWHEEL: pg_place(p, p->pos - GET_WHEEL_DELTA_WPARAM(wp) / 4); return 0;
	case WM_COMMAND: case WM_NOTIFY: return SendMessageW(GetParent(h), m, wp, lp);
	case PGM_SETCHILD: p->c = (HWND)lp; SetParent(p->c, h); pg_place(p, 0); return 0;
	case PGM_RECALCSIZE: pg_place(p, p->pos); return 0;
	case PGM_FORWARDMOUSE: return 0;
	case PGM_SETBKCOLOR: { COLORREF o = p->bk; p->bk = (COLORREF)lp; return o; }
	case PGM_GETBKCOLOR: return p->bk;
	case PGM_SETBORDER: { int o = p->border; p->border = (int)lp; return o; }
	case PGM_GETBORDER: return p->border;
	case PGM_SETPOS: pg_place(p, (int)lp); return 0;
	case PGM_GETPOS: return p->pos;
	case PGM_SETBUTTONSIZE: { int o = p->button; p->button = (int)lp; return o; }
	case PGM_GETBUTTONSIZE: return p->button;
	case PGM_GETBUTTONSTATE: return PGF_INVISIBLE;
	}
	return base_proc(&p->b, h, m, wp, lp);
}

void progress_init(void) { cc_class(PROGRESS_CLASSW, prog_proc, 0, 32512); }
void updown_init(void) { cc_class(UPDOWN_CLASSW, ud_proc, CS_DBLCLKS, 32512); }
void track_init(void) { cc_class(TRACKBAR_CLASSW, tr_proc, 0, 32512); }
void link_init(void) { cc_class(WC_LINK, lk_proc, 0, 32512); }
void nativefont_init(void) { cc_class(WC_NATIVEFONTCTLW, nf_proc, 0, 32512); }
void hotkey_init(void) { cc_class(HOTKEY_CLASSW, hk_proc, 0, 32512); }
void ip_init(void) { cc_class(WC_IPADDRESSW, ip_proc, 0, 32513); }
void pager_init(void) { cc_class(WC_PAGESCROLLERW, pg_proc, 0, 32512); }
