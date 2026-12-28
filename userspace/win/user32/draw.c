/* SPDX-License-Identifier: EUPL-1.2 */
/* draw.c: colours, rectangles, edges and the small pictures of the surface, flat as in Windows 10 */
#include "user.h"
#include "names.h"

/* ---- colours ------------------------------------------------------------------------------------------------ */

static COLORREF colours[31] = {
	RGB(200, 200, 200), RGB(0, 0, 0), RGB(153, 180, 209), RGB(191, 205, 219), RGB(240, 240, 240), RGB(255, 255, 255), RGB(100, 100, 100), RGB(0, 0, 0), RGB(0, 0, 0), RGB(0, 0, 0), RGB(180, 180, 180),
	RGB(244, 247, 252), RGB(171, 171, 171), RGB(0, 120, 215), RGB(255, 255, 255), RGB(240, 240, 240), RGB(160, 160, 160), RGB(109, 109, 109), RGB(0, 0, 0), RGB(0, 0, 0), RGB(255, 255, 255), RGB(105, 105, 105),
	RGB(227, 227, 227), RGB(0, 0, 0), RGB(255, 255, 225), RGB(180, 180, 180), RGB(0, 102, 204), RGB(185, 209, 234), RGB(215, 228, 242), RGB(0, 120, 215), RGB(240, 240, 240),
};
static HBRUSH brushes[31];
static HPEN pens[31];

EXPORT DWORD WINAPI GetSysColor(int i) { return i >= 0 && i < 31 ? colours[i] : 0; }
EXPORT HBRUSH WINAPI GetSysColorBrush(int i)
{
	if (i < 0 || i >= 31) return NULL;
	if (!brushes[i]) brushes[i] = CreateSolidBrush(colours[i]);
	return brushes[i];
}
static HPEN sys_pen(int i) { if (!pens[i]) pens[i] = CreatePen(PS_SOLID, 1, colours[i]); return pens[i]; }
EXPORT WINBOOL WINAPI SetSysColors(int n, const INT *what, const COLORREF *c)
{
	for (int i = 0; i < n; i++) if (what[i] >= 0 && what[i] < 31) {
		colours[what[i]] = c[i] & 0xffffff;
		if (brushes[what[i]]) { DeleteObject(brushes[what[i]]); brushes[what[i]] = NULL; }
		if (pens[what[i]]) { DeleteObject(pens[what[i]]); pens[what[i]] = NULL; }
	}
	PostMessageW(HWND_BROADCAST, WM_SYSCOLORCHANGE, 0, 0);
	RedrawWindow(NULL, NULL, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
	return TRUE;
}

/* ---- rectangles ----------------------------------------------------------------------------------------------- */

EXPORT WINBOOL WINAPI SetRect(LPRECT r, int a, int b, int c, int d) { if (!r) return FALSE; *r = (RECT){ a, b, c, d }; return TRUE; }
EXPORT WINBOOL WINAPI SetRectEmpty(LPRECT r) { if (!r) return FALSE; *r = (RECT){ 0, 0, 0, 0 }; return TRUE; }
EXPORT WINBOOL WINAPI CopyRect(LPRECT d, const RECT *s) { if (!d || !s) return FALSE; *d = *s; return TRUE; }
EXPORT WINBOOL WINAPI InflateRect(LPRECT r, int x, int y) { if (!r) return FALSE; r->left -= x; r->top -= y; r->right += x; r->bottom += y; return TRUE; }
EXPORT WINBOOL WINAPI OffsetRect(LPRECT r, int x, int y) { if (!r) return FALSE; *r = rc_move(*r, x, y); return TRUE; }
EXPORT WINBOOL WINAPI IntersectRect(LPRECT d, const RECT *a, const RECT *b) { if (!d || !a || !b) return FALSE; if (rc_empty(a) || rc_empty(b)) { *d = (RECT){ 0, 0, 0, 0 }; return FALSE; } return rc_and(d, a, b); }
EXPORT WINBOOL WINAPI UnionRect(LPRECT d, const RECT *a, const RECT *b)
{
	if (!d || !a || !b) return FALSE;
	RECT r = rc_empty(a) ? (RECT){ 0, 0, 0, 0 } : *a;
	rc_or(&r, b);
	*d = r;
	return !rc_empty(&r);
}
EXPORT WINBOOL WINAPI SubtractRect(LPRECT d, const RECT *a, const RECT *b)
{
	RECT r, i;
	if (!d || !a || !b) return FALSE;
	r = *a;
	if (rc_and(&i, a, b)) {
		/* only a cut from side to side leaves a rectangle */
		if (i.top == r.top && i.bottom == r.bottom) { if (i.left == r.left) r.left = i.right; else if (i.right == r.right) r.right = i.left; }
		else if (i.left == r.left && i.right == r.right) { if (i.top == r.top) r.top = i.bottom; else if (i.bottom == r.bottom) r.bottom = i.top; }
	}
	*d = rc_empty(&r) ? (RECT){ 0, 0, 0, 0 } : r;
	return !rc_empty(&r);
}
EXPORT WINBOOL WINAPI IsRectEmpty(const RECT *r) { return !r || rc_empty(r); }
EXPORT WINBOOL WINAPI EqualRect(const RECT *a, const RECT *b) { return a && b && !memcmp(a, b, sizeof *a); }
EXPORT WINBOOL WINAPI PtInRect(const RECT *r, POINT p) { return r && rc_has(r, p); }

/* ---- filling and framing ---------------------------------------------------------------------------------------- */

static HBRUSH real_brush(HBRUSH b) { return (ULONG_PTR)b - 1 < 31 ? GetSysColorBrush((int)(ULONG_PTR)b - 1) : b; }

EXPORT int WINAPI FillRect(HDC dc, const RECT *r, HBRUSH b)
{
	if (!r) return 0;
	HGDIOBJ o = SelectObject(dc, real_brush(b));
	if (!o) return 0;
	PatBlt(dc, r->left, r->top, rc_w(r), rc_h(r), PATCOPY);
	SelectObject(dc, o);
	return 1;
}
EXPORT int WINAPI FrameRect(HDC dc, const RECT *r, HBRUSH b)
{
	if (!r || rc_empty(r)) return 0;
	HGDIOBJ o = SelectObject(dc, real_brush(b));
	if (!o) return 0;
	PatBlt(dc, r->left, r->top, 1, rc_h(r), PATCOPY);
	PatBlt(dc, r->right - 1, r->top, 1, rc_h(r), PATCOPY);
	PatBlt(dc, r->left, r->top, rc_w(r), 1, PATCOPY);
	PatBlt(dc, r->left, r->bottom - 1, rc_w(r), 1, PATCOPY);
	SelectObject(dc, o);
	return 1;
}
EXPORT WINBOOL WINAPI InvertRect(HDC dc, const RECT *r) { return r && PatBlt(dc, r->left, r->top, rc_w(r), rc_h(r), DSTINVERT); }
EXPORT WINBOOL WINAPI DrawFocusRect(HDC dc, const RECT *r)
{
	/* every second pixel turned over: twice is as before */
	static const WORD dots[8] = { 0x5555, 0xaaaa, 0x5555, 0xaaaa, 0x5555, 0xaaaa, 0x5555, 0xaaaa };
	if (!r) return FALSE;
	HBITMAP b = CreateBitmap(8, 8, 1, 1, dots);
	HBRUSH h = CreatePatternBrush(b);
	HGDIOBJ o = SelectObject(dc, h);
	COLORREF t = SetTextColor(dc, 0), k = SetBkColor(dc, 0xffffff);
	PatBlt(dc, r->left, r->top, rc_w(r), 1, PATINVERT);
	PatBlt(dc, r->left, r->bottom - 1, rc_w(r), 1, PATINVERT);
	PatBlt(dc, r->left, r->top + 1, 1, rc_h(r) - 2, PATINVERT);
	PatBlt(dc, r->right - 1, r->top + 1, 1, rc_h(r) - 2, PATINVERT);
	SetTextColor(dc, t);
	SetBkColor(dc, k);
	SelectObject(dc, o);
	DeleteObject(h);
	DeleteObject(b);
	return TRUE;
}

/* ---- edges ----------------------------------------------------------------------------------------------------------- */

EXPORT WINBOOL WINAPI DrawEdge(HDC dc, LPRECT rc, UINT edge, UINT f)
{
	/* colours of the upper left and the lower right side: raised outer, sunken outer, raised inner, sunken inner */
	static const BYTE plain[4][2] = { { COLOR_3DLIGHT, COLOR_3DDKSHADOW }, { COLOR_BTNSHADOW, COLOR_BTNHIGHLIGHT }, { COLOR_BTNHIGHLIGHT, COLOR_BTNSHADOW }, { COLOR_3DDKSHADOW, COLOR_3DLIGHT } };
	static const BYTE soft[4][2] = { { COLOR_BTNHIGHLIGHT, COLOR_3DDKSHADOW }, { COLOR_3DDKSHADOW, COLOR_BTNHIGHLIGHT }, { COLOR_3DLIGHT, COLOR_BTNSHADOW }, { COLOR_BTNSHADOW, COLOR_3DLIGHT } };
	if (!rc) return FALSE;
	RECT r = *rc;
	for (int in = 0; in < 2; in++) {
		int k = in ? (edge & BDR_RAISEDINNER ? 2 : edge & BDR_SUNKENINNER ? 3 : -1) : edge & BDR_RAISEDOUTER ? 0 : edge & BDR_SUNKENOUTER ? 1 : -1;
		if (k < 0) continue;
		int a = (f & BF_SOFT ? soft : plain)[k][0], b = (f & BF_SOFT ? soft : plain)[k][1];
		if (f & BF_MONO) a = b = in ? COLOR_WINDOW : COLOR_WINDOWFRAME;
		else if (f & BF_FLAT) a = b = in ? COLOR_BTNFACE : COLOR_BTNSHADOW;
		if (f & BF_DIAGONAL) {
			HGDIOBJ o = SelectObject(dc, sys_pen(f & BF_BOTTOM ? b : a));
			BOOL up = (f & (BF_TOP | BF_RIGHT)) == (BF_TOP | BF_RIGHT) || (f & (BF_BOTTOM | BF_LEFT)) == (BF_BOTTOM | BF_LEFT);
			if (up) { MoveToEx(dc, r.left, r.bottom - 1, NULL); LineTo(dc, r.right, r.top - 1); } else { MoveToEx(dc, r.left, r.top, NULL); LineTo(dc, r.right, r.bottom); }
			SelectObject(dc, o);
		} else {
			HGDIOBJ o = SelectObject(dc, GetSysColorBrush(a));
			if (f & BF_LEFT) PatBlt(dc, r.left, r.top, 1, rc_h(&r), PATCOPY);
			if (f & BF_TOP) PatBlt(dc, r.left, r.top, rc_w(&r), 1, PATCOPY);
			SelectObject(dc, GetSysColorBrush(b));
			if (f & BF_RIGHT) PatBlt(dc, r.right - 1, r.top, 1, rc_h(&r), PATCOPY);
			if (f & BF_BOTTOM) PatBlt(dc, r.left, r.bottom - 1, rc_w(&r), 1, PATCOPY);
			SelectObject(dc, o);
		}
		if (f & BF_LEFT) r.left++;
		if (f & BF_TOP) r.top++;
		if (f & BF_RIGHT) r.right--;
		if (f & BF_BOTTOM) r.bottom--;
	}
	if (f & BF_MIDDLE && !rc_empty(&r)) FillRect(dc, &r, GetSysColorBrush(f & BF_MONO ? COLOR_WINDOW : COLOR_BTNFACE));
	if (f & BF_ADJUST) *rc = r;
	return TRUE;
}

/* ---- small pictures: lines and shapes that fit any size ------------------------------------------------------------------ */

static void fill_with(HDC dc, const RECT *r, COLORREF c)
{
	COLORREF o = SetBkColor(dc, c);
	ExtTextOutW(dc, 0, 0, ETO_OPAQUE, r, NULL, 0, NULL);
	SetBkColor(dc, o);
}
static void line(HDC dc, const POINT *p, int n, COLORREF c, int w)
{
	HPEN pen = CreatePen(PS_SOLID, w, c);
	HGDIOBJ o = SelectObject(dc, pen);
	Polyline(dc, p, n);
	SelectObject(dc, o);
	DeleteObject(pen);
}

/* an arrow head: 0 up 1 down 2 left 3 right */
void draw_arrow(HDC dc, const RECT *r, int dir, COLORREF c)
{
	int w = rc_w(r), h = rc_h(r), s = max(min(w, h) / 4, 2), x = r->left + w / 2, y = r->top + h / 2;
	HBRUSH b = CreateSolidBrush(c);
	HGDIOBJ o = SelectObject(dc, b);
	/* rows of falling length */
	for (int i = 0; i < s; i++) {
		int l = 2 * i + 1;
		switch (dir) {
		case 0: PatBlt(dc, x - i, y - s / 2 + i, l, 1, PATCOPY); break;
		case 1: PatBlt(dc, x - i, y + s / 2 - i, l, 1, PATCOPY); break;
		case 2: PatBlt(dc, x - s / 2 + i, y - i, 1, l, PATCOPY); break;
		default: PatBlt(dc, x + s / 2 - i, y - i, 1, l, PATCOPY); break;
		}
	}
	SelectObject(dc, o);
	DeleteObject(b);
}
void draw_check(HDC dc, const RECT *r, COLORREF c)
{
	int s = min(rc_w(r), rc_h(r)), x = r->left + (rc_w(r) - s) / 2, y = r->top + (rc_h(r) - s) / 2;
	POINT p[3] = { { x + s * 22 / 100, y + s * 50 / 100 }, { x + s * 42 / 100, y + s * 70 / 100 }, { x + s * 80 / 100, y + s * 28 / 100 } };
	line(dc, p, 3, c, max(s / 8, 1));
}
static void draw_dot(HDC dc, const RECT *r, COLORREF c, int part)
{
	int s = min(rc_w(r), rc_h(r)) * part / 100, x = r->left + (rc_w(r) - s) / 2, y = r->top + (rc_h(r) - s) / 2;
	HBRUSH b = CreateSolidBrush(c);
	HGDIOBJ o = SelectObject(dc, b), p = SelectObject(dc, GetStockObject(NULL_PEN));
	Ellipse(dc, x, y, x + s + 1, y + s + 1);
	SelectObject(dc, o);
	SelectObject(dc, p);
	DeleteObject(b);
}

/* face and border of a push button */
void draw_push(HDC dc, const RECT *r, UINT f, BOOL deflt)
{
	COLORREF face = f & DFCS_INACTIVE ? RGB(204, 204, 204) : f & (DFCS_PUSHED | DFCS_CHECKED) ? RGB(204, 228, 247) : f & DFCS_HOT ? RGB(229, 241, 251) : RGB(225, 225, 225);
	COLORREF edge = f & DFCS_INACTIVE ? RGB(191, 191, 191) : f & (DFCS_PUSHED | DFCS_CHECKED) ? RGB(0, 84, 153) : f & DFCS_HOT || deflt ? RGB(0, 120, 215) : RGB(173, 173, 173);
	RECT q = *r;
	HBRUSH b = CreateSolidBrush(edge);
	FrameRect(dc, &q, b);
	InflateRect(&q, -1, -1);
	if (deflt && !(f & (DFCS_PUSHED | DFCS_HOT | DFCS_INACTIVE))) { FrameRect(dc, &q, b); InflateRect(&q, -1, -1); }
	DeleteObject(b);
	fill_with(dc, &q, face);
}
void draw_mark(HDC dc, const RECT *r, UINT f)
{
	/* check boxes and radio buttons: a square of 13 at 96 dpi, in the middle of the rectangle */
	int s = min(rc_w(r), rc_h(r));
	RECT q = { r->left + (rc_w(r) - s) / 2, r->top + (rc_h(r) - s) / 2, 0, 0 };
	q.right = q.left + s;
	q.bottom = q.top + s;
	BOOL round = f & (DFCS_BUTTONRADIO | DFCS_BUTTONRADIOIMAGE | DFCS_BUTTONRADIOMASK) && !(f & DFCS_BUTTON3STATE & ~DFCS_BUTTONRADIO);
	COLORREF edge = f & DFCS_INACTIVE ? RGB(204, 204, 204) : f & DFCS_PUSHED ? RGB(0, 84, 153) : f & DFCS_HOT ? RGB(0, 120, 215) : RGB(51, 51, 51);
	COLORREF face = f & DFCS_PUSHED ? RGB(204, 228, 247) : f & DFCS_INACTIVE ? RGB(240, 240, 240) : RGB(255, 255, 255), mark = f & DFCS_INACTIVE ? RGB(204, 204, 204) : RGB(51, 51, 51);
	HBRUSH b = CreateSolidBrush(face);
	HPEN p = CreatePen(PS_SOLID, 1, edge);
	HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, p);
	if (round) Ellipse(dc, q.left, q.top, q.right, q.bottom); else Rectangle(dc, q.left, q.top, q.right, q.bottom);
	SelectObject(dc, ob);
	SelectObject(dc, op);
	DeleteObject(b);
	DeleteObject(p);
	if (!(f & DFCS_CHECKED)) return;
	if (round) draw_dot(dc, &q, mark, 46);
	else if ((f & 0xff) == DFCS_BUTTON3STATE) { InflateRect(&q, -max(s / 4, 2), -max(s / 4, 2)); fill_with(dc, &q, mark); }
	else draw_check(dc, &q, mark);
}

/* buttons of a title bar that we draw ourselves: 0 close 1 minimize 2 maximize 3 restore 4 help */
void draw_caption_button(HDC dc, const RECT *r, int which, UINT f)
{
	COLORREF face = f & DFCS_PUSHED ? (which ? RGB(202, 202, 203) : RGB(241, 112, 122)) : f & DFCS_HOT ? (which ? RGB(229, 229, 229) : RGB(232, 17, 35)) : RGB(255, 255, 255);
	COLORREF c = f & DFCS_INACTIVE ? RGB(153, 153, 153) : f & (DFCS_HOT | DFCS_PUSHED) && !which ? RGB(255, 255, 255) : RGB(0, 0, 0);
	if (!(f & DFCS_TRANSPARENT)) fill_with(dc, r, face);
	int s = max(min(rc_w(r), rc_h(r)) * 10 / 23, 5), x = r->left + (rc_w(r) - s) / 2, y = r->top + (rc_h(r) - s) / 2;
	HBRUSH b = CreateSolidBrush(c);
	RECT q = { x, y, x + s, y + s };
	switch (which) {
	case 0: { POINT a[2] = { { x, y }, { x + s, y + s } }, d[2] = { { x, y + s - 1 }, { x + s, y - 1 } }; line(dc, a, 2, c, 1); line(dc, d, 2, c, 1); break; }
	case 1: q.top = y + s / 2; q.bottom = q.top + 1; FillRect(dc, &q, b); break;
	case 2: FrameRect(dc, &q, b); break;
	case 3: { int d = max(s / 5, 2); RECT i = { x + d, y, x + s, y + s - d }, k = { x, y + d, x + s - d, y + s }; FrameRect(dc, &i, b); fill_with(dc, &k, face); FrameRect(dc, &k, b); break; }
	case 4: { int m = SetBkMode(dc, TRANSPARENT); COLORREF o = SetTextColor(dc, c); q = *r; DrawTextW(dc, L"?", 1, &q, DT_CENTER | DT_VCENTER | DT_SINGLELINE); SetTextColor(dc, o); SetBkMode(dc, m); break; }
	}
	DeleteObject(b);
}
/* scroll bar buttons: DFCS_SCROLLUP and so on */
void draw_scroll_button(HDC dc, const RECT *r, UINT f)
{
	static const BYTE dir[4] = { 0, 1, 2, 3 };
	COLORREF face = f & DFCS_INACTIVE ? RGB(240, 240, 240) : f & DFCS_PUSHED ? RGB(96, 96, 96) : f & DFCS_HOT ? RGB(218, 218, 218) : RGB(240, 240, 240);
	COLORREF c = f & DFCS_INACTIVE ? RGB(191, 191, 191) : f & DFCS_PUSHED ? RGB(255, 255, 255) : f & DFCS_HOT ? RGB(0, 0, 0) : RGB(96, 96, 96);
	int k = (f & 0xff) == DFCS_SCROLLCOMBOBOX ? 1 : dir[f & 3];
	fill_with(dc, r, face);
	draw_arrow(dc, r, k, c);
}

EXPORT WINBOOL WINAPI DrawFrameControl(HDC dc, LPRECT r, UINT type, UINT f)
{
	if (!r) return FALSE;
	switch (type) {
	case DFC_BUTTON:
		if (f & DFCS_BUTTONPUSH) { draw_push(dc, r, f, FALSE); if (f & DFCS_ADJUSTRECT) InflateRect(r, -2, -2); }
		else draw_mark(dc, r, f);
		return TRUE;
	case DFC_CAPTION: {
		static const BYTE which[5] = { 0, 1, 2, 3, 4 };
		if ((f & 0xff) > 4) return FALSE;
		draw_caption_button(dc, r, which[f & 0xff], f);
		return TRUE;
	}
	case DFC_SCROLL:
		if (f & DFCS_SCROLLSIZEGRIP) {
			for (int i = 0; i < 3; i++) for (int k = 0; k <= i; k++) { RECT q = { r->right - 3 - 3 * k, r->bottom - 9 + 3 * i, 0, 0 }; q.right = q.left + 2; q.bottom = q.top + 2; fill_with(dc, &q, RGB(191, 191, 191)); }
			return TRUE;
		}
		draw_scroll_button(dc, r, f);
		return TRUE;
	case DFC_MENU: case DFC_POPUPMENU: {
		/* a mask: black on white */
		COLORREF c = type == DFC_MENU ? 0 : f & DFCS_INACTIVE ? GetSysColor(COLOR_GRAYTEXT) : GetSysColor(COLOR_MENUTEXT);
		if (type == DFC_MENU && !(f & DFCS_TRANSPARENT)) fill_with(dc, r, 0xffffff);
		if (f & DFCS_MENUCHECK) draw_check(dc, r, c); else if (f & DFCS_MENUBULLET) draw_dot(dc, r, c, 40); else draw_arrow(dc, r, f & DFCS_MENUARROWRIGHT ? 2 : 3, c);
		return TRUE;
	}
	}
	return FALSE;
}

EXPORT WINBOOL WINAPI DrawAnimatedRects(HWND h, int id, const RECT *a, const RECT *b) { UNUSED(h); UNUSED(id); UNUSED(a); UNUSED(b); return TRUE; }
EXPORT WINBOOL WINAPI PaintDesktop(HDC dc) { RECT r; GetClipBox(dc, &r); return FillRect(dc, &r, GetSysColorBrush(COLOR_BACKGROUND)); }
EXPORT WINBOOL WINAPI DrawCaption(HWND h, HDC dc, const RECT *r, UINT f)
{
	struct wnd *w = wnd_get(h);
	if (!w || !r) return FALSE;
	RECT q = *r;
	if (!(f & DC_INBUTTON)) FillRect(dc, &q, GetSysColorBrush(f & DC_ACTIVE ? COLOR_ACTIVECAPTION : COLOR_INACTIVECAPTION));
	if (f & DC_ICON && w->style & WS_SYSMENU) { int s = metric(SM_CXSMICON); HICON i = (HICON)SendMessageW(h, WM_GETICON, ICON_SMALL, 0); if (!i) i = w->cls->iconsm; if (i) { DrawIconEx(dc, q.left + 2, q.top + (rc_h(&q) - s) / 2, i, s, s, 0, NULL, DI_NORMAL); q.left += s + 4; } }
	if (f & DC_TEXT && w->text) {
		HGDIOBJ o = SelectObject(dc, gui_font(f & DC_SMALLCAP ? 2 : 1));
		int m = SetBkMode(dc, TRANSPARENT);
		COLORREF c = SetTextColor(dc, GetSysColor(f & DC_INBUTTON ? COLOR_BTNTEXT : f & DC_ACTIVE ? COLOR_CAPTIONTEXT : COLOR_INACTIVECAPTIONTEXT));
		q.left += 4;
		DrawTextW(dc, w->text, -1, &q, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
		SetTextColor(dc, c);
		SetBkMode(dc, m);
		SelectObject(dc, o);
	}
	return TRUE;
}

/* ---- pictures and text in a state (disabled and so on) --------------------------------------------------------------------------- */

static BOOL state_part(HDC dc, DRAWSTATEPROC fn, LPARAM data, WPARAM w, int cx, int cy, UINT f, UINT dt, BOOL ansi)
{
	switch (f & 15) {
	case DST_TEXT: case DST_PREFIXTEXT: {
		RECT r = { 0, 0, cx, cy };
		UINT d = dt | ((f & 15) == DST_TEXT ? DT_NOPREFIX : f & DSS_HIDEPREFIX ? DT_HIDEPREFIX : 0) | DT_NOCLIP;
		return ansi ? DrawTextA(dc, (LPCSTR)data, w ? (int)w : -1, &r, d) : DrawTextW(dc, (LPCWSTR)data, w ? (int)w : -1, &r, d);
	}
	case DST_ICON: return DrawIconEx(dc, 0, 0, (HICON)data, cx, cy, 0, NULL, DI_NORMAL);
	case DST_BITMAP: {
		HDC m = CreateCompatibleDC(dc);
		HGDIOBJ o = SelectObject(m, (HBITMAP)data);
		BOOL ok = o && BitBlt(dc, 0, 0, cx, cy, m, 0, 0, SRCCOPY);
		if (o) SelectObject(m, o);
		DeleteDC(m);
		return ok;
	}
	case DST_COMPLEX: return fn && fn(dc, data, w, cx, cy);
	}
	return FALSE;
}
static BOOL draw_state(HDC dc, HBRUSH b, DRAWSTATEPROC fn, LPARAM data, WPARAM w, int x, int y, int cx, int cy, UINT f, BOOL ansi)
{
	if (!cx || !cy) switch (f & 15) {
	case DST_TEXT: case DST_PREFIXTEXT: { RECT r = { 0, 0, 0, 0 }; UINT d = DT_CALCRECT | DT_SINGLELINE | ((f & 15) == DST_TEXT ? DT_NOPREFIX : 0); if (ansi) DrawTextA(dc, (LPCSTR)data, w ? (int)w : -1, &r, d); else DrawTextW(dc, (LPCWSTR)data, w ? (int)w : -1, &r, d); if (!cx) cx = rc_w(&r); if (!cy) cy = rc_h(&r); break; }
	case DST_ICON: { const struct icon *i = icon_get((HICON)data); if (!i) return FALSE; if (!cx) cx = i->w; if (!cy) cy = i->h; break; }
	case DST_BITMAP: { BITMAP i; if (!GetObjectW((HBITMAP)data, sizeof i, &i)) return FALSE; if (!cx) cx = i.bmWidth; if (!cy) cy = i.bmHeight; break; }
	}
	POINT o;
	if (!(f & (DSS_DISABLED | DSS_UNION | DSS_MONO))) {
		OffsetViewportOrgEx(dc, x, y, &o);
		BOOL ok = state_part(dc, fn, data, w, cx, cy, f, 0, ansi);
		SetViewportOrgEx(dc, o.x, o.y, NULL);
		return ok;
	}
	/* everything that is not white, once in the light colour a pixel further, once in the shadow */
	HDC m = CreateCompatibleDC(dc);
	HBITMAP mask = CreateBitmap(cx, cy, 1, 1, NULL);
	HGDIOBJ ob = SelectObject(m, mask), of = SelectObject(m, GetCurrentObject(dc, OBJ_FONT));
	RECT r = { 0, 0, cx, cy };
	FillRect(m, &r, GetStockObject(WHITE_BRUSH));
	SetTextColor(m, 0);
	SetBkColor(m, 0xffffff);
	BOOL ok = state_part(m, fn, data, w, cx, cy, f, 0, ansi);
	COLORREF t = SetTextColor(dc, 0), k = SetBkColor(dc, 0xffffff);
	for (int pass = f & DSS_DISABLED ? 0 : 1; pass < 2; pass++) {
		HBRUSH use = f & DSS_DISABLED ? GetSysColorBrush(pass ? COLOR_BTNSHADOW : COLOR_BTNHIGHLIGHT) : f & DSS_MONO && b ? b : GetSysColorBrush(COLOR_BTNTEXT);
		HGDIOBJ old = SelectObject(dc, use);
		int d = pass ? 0 : 1;
		BitBlt(dc, x + d, y + d, cx, cy, m, 0, 0, 0xb8074a);                    /* brush where the mask is black */
		SelectObject(dc, old);
	}
	SetTextColor(dc, t);
	SetBkColor(dc, k);
	SelectObject(m, of);
	SelectObject(m, ob);
	DeleteObject(mask);
	DeleteDC(m);
	return ok;
}
EXPORT WINBOOL WINAPI DrawStateW(HDC dc, HBRUSH b, DRAWSTATEPROC fn, LPARAM d, WPARAM w, int x, int y, int cx, int cy, UINT f) { return draw_state(dc, b, fn, d, w, x, y, cx, cy, f, FALSE); }
EXPORT WINBOOL WINAPI DrawStateA(HDC dc, HBRUSH b, DRAWSTATEPROC fn, LPARAM d, WPARAM w, int x, int y, int cx, int cy, UINT f) { return draw_state(dc, b, fn, d, w, x, y, cx, cy, f, TRUE); }
EXPORT WINBOOL WINAPI GrayStringW(HDC dc, HBRUSH b, GRAYSTRINGPROC fn, LPARAM d, int n, int x, int y, int cx, int cy)
{
	UNUSED(b); UNUSED(cx); UNUSED(cy);
	COLORREF o = SetTextColor(dc, GetSysColor(COLOR_GRAYTEXT));
	if (fn) { POINT p; OffsetViewportOrgEx(dc, x, y, &p); fn(dc, d, n); SetViewportOrgEx(dc, p.x, p.y, NULL); }
	else TextOutW(dc, x, y, (LPCWSTR)d, n ? n : (int)wcslen((LPCWSTR)d));
	SetTextColor(dc, o);
	return TRUE;
}
EXPORT WINBOOL WINAPI GrayStringA(HDC dc, HBRUSH b, GRAYSTRINGPROC fn, LPARAM d, int n, int x, int y, int cx, int cy)
{
	if (fn) return GrayStringW(dc, b, fn, d, n, x, y, cx, cy);
	AUTOFREE WCHAR *w = wide_of(CP_ACP, (LPCSTR)d, n ? n : -1);
	return GrayStringW(dc, b, NULL, (LPARAM)w, 0, x, y, cx, cy);
}
