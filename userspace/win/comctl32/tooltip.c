/* SPDX-License-Identifier: EUPL-1.2 */
/* tooltip.c: a few words beside what the pointer rests on */
#include "cc.h"

struct tool { UINT flags; HWND h; UINT_PTR id; RECT r; HINSTANCE inst; WCHAR *text; UINT res; LPARAM data; };
struct tips { struct base b; struct tool *v; int n, room, now, cand; BOOL active, up, track; POINT pt; int show, reshow, pop, maxw; COLORREF bg, fg; WCHAR *text, *title; int icon; RECT margin; DWORD hidden; SIZE z; BOOL placed; };
enum { T_SHOW = 1, T_POP, T_LOOK };

static int find(const struct tips *t, HWND h, UINT_PTR id) { for (int i = 0; i < t->n; i++) if (t->v[i].h == h && t->v[i].id == id) return i; return -1; }
static HWND area(const struct tool *a) { return a->flags & TTF_IDISHWND ? (HWND)a->id : a->h; }
static int from_point(const struct tips *t, HWND h, POINT p)
{
	for (int i = 0; i < t->n; i++) { const struct tool *a = &t->v[i]; if (a->flags & TTF_IDISHWND ? (HWND)a->id == h : a->h == h && PtInRect(&a->r, p)) return i; }
	return -1;
}
/* what it says: known, in the resources, or the owner is asked */
static WCHAR *words(struct tips *t, int i)
{
	struct tool *a = &t->v[i];
	WCHAR b[1024];
	if (a->res) return LoadStringW(a->inst, a->res, b, COUNT(b)) > 0 ? wcs_dup(b) : NULL;
	if (a->text != LPSTR_TEXTCALLBACKW) return a->text ? wcs_dup(a->text) : NULL;
	HWND o = a->h;
	BOOL ansi = SendMessageW(o, WM_NOTIFYFORMAT, (WPARAM)t->b.h, NF_QUERY) == NFR_ANSI;
	UINT_PTR id = a->id;
	WCHAR *r = NULL;
	if (ansi) {
		NMTTDISPINFOA d = { .hdr = { t->b.h, id, TTN_GETDISPINFOA }, .uFlags = a->flags, .lParam = a->data };
		d.lpszText = d.szText;
		SendMessageW(o, WM_NOTIFY, id, (LPARAM)&d);
		if (d.hinst && IS_INTRESOURCE(d.lpszText)) { if (LoadStringW(d.hinst, LOWORD(d.lpszText), b, COUNT(b)) > 0) r = wcs_dup(b); }
		else if (d.lpszText && *d.lpszText) r = text_in(d.lpszText, TRUE);
	} else {
		NMTTDISPINFOW d = { .hdr = { t->b.h, id, TTN_GETDISPINFOW }, .uFlags = a->flags, .lParam = a->data };
		d.lpszText = d.szText;
		SendMessageW(o, WM_NOTIFY, id, (LPARAM)&d);
		if (d.hinst && IS_INTRESOURCE(d.lpszText)) { if (LoadStringW(d.hinst, LOWORD(d.lpszText), b, COUNT(b)) > 0) r = wcs_dup(b); }
		else if (d.lpszText && !IS_INTRESOURCE(d.lpszText) && *d.lpszText) r = wcs_dup(d.lpszText);
	}
	if (r && !*r) { mem_put(r); r = NULL; }
	return r;
}
static UINT format(const struct tips *t) { return DT_EXPANDTABS | (style_of(t->b.h) & TTS_NOPREFIX ? DT_NOPREFIX : 0) | (t->maxw > 0 ? DT_WORDBREAK : 0); }
static HFONT bold(const struct tips *t) { static HFONT f; if (!f) { LOGFONTW l; GetObjectW(font_of(&t->b), sizeof l, &l); l.lfWeight = 700; f = CreateFontIndirectW(&l); } return f; }
static SIZE measure(struct tips *t)
{
	HDC dc = CreateCompatibleDC(NULL);
	HGDIOBJ o = SelectObject(dc, font_of(&t->b));
	RECT r = { 0, 0, t->maxw > 0 ? t->maxw : 32767, 0 };
	if (t->text) DrawTextW(dc, t->text, -1, &r, format(t) | DT_CALCRECT);
	if (t->title) { RECT q = { 0, 0, 0, 0 }; SelectObject(dc, bold(t)); DrawTextW(dc, t->title, -1, &q, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX); r.right = max(r.right, q.right); r.bottom += q.bottom + scale(4); }
	SelectObject(dc, o);
	DeleteDC(dc);
	return (SIZE){ r.right + scale(10) + t->margin.left + t->margin.right, r.bottom + scale(6) + t->margin.top + t->margin.bottom };
}
static void hide(struct tips *t)
{
	KillTimer(t->b.h, T_POP); KillTimer(t->b.h, T_LOOK);
	if (!t->up) return;
	t->up = FALSE;
	t->hidden = GetTickCount();
	if (t->now >= 0 && t->now < t->n) { NMHDR n = { t->b.h, t->v[t->now].id, TTN_POP }; HWND o = t->v[t->now].h; SendMessageW(o, WM_NOTIFY, n.idFrom, (LPARAM)&n); }
	ShowWindow(t->b.h, SW_HIDE);
}
static void show(struct tips *t, int i)
{
	HWND h = t->b.h;
	POINT p;
	WCHAR *s = words(t, i);
	mem_put(t->text);
	t->text = s;
	if (!s || i >= t->n) { hide(t); return; }
	struct tool *a = &t->v[i];
	t->now = i;
	t->z = measure(t);
	GetCursorPos(&p);
	int x = p.x, y = p.y + scale(20);
	if (a->flags & TTF_TRACK) { x = t->pt.x; y = t->pt.y; if (style_of(h) & TTS_BALLOON && !(a->flags & TTF_ABSOLUTE)) y -= t->z.cy; }
	else if (a->flags & TTF_CENTERTIP) { RECT r = a->r; if (a->flags & TTF_IDISHWND) GetWindowRect((HWND)a->id, &r); else MapWindowPoints(a->h, NULL, (POINT *)&r, 2); x = (r.left + r.right - t->z.cx) / 2; y = r.bottom + 2; }
	/* on one monitor, and not under the pointer */
	MONITORINFO mi = { .cbSize = sizeof mi };
	if (GetMonitorInfoW(MonitorFromPoint((POINT){ x, y }, MONITOR_DEFAULTTONEAREST), &mi)) {
		if (x + t->z.cx > mi.rcWork.right) x = mi.rcWork.right - t->z.cx;
		if (x < mi.rcWork.left) x = mi.rcWork.left;
		if (y + t->z.cy > mi.rcWork.bottom) y = a->flags & TTF_TRACK ? mi.rcWork.bottom - t->z.cy : p.y - t->z.cy - 2;
	}
	SetWindowPos(h, HWND_TOPMOST, x, y, t->z.cx, t->z.cy, SWP_NOACTIVATE);
	NMHDR n = { h, a->id, TTN_SHOW };
	SendMessageW(a->h, WM_NOTIFY, n.idFrom, (LPARAM)&n);
	t->up = TRUE;
	SetWindowPos(h, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
	InvalidateRect(h, NULL, TRUE);
	UpdateWindow(h);
	if (!(a->flags & TTF_TRACK)) { SetTimer(h, T_POP, (UINT)t->pop, NULL); SetTimer(h, T_LOOK, 100, NULL); }
}
static void relay(struct tips *t, const MSG *g)
{
	HWND h = t->b.h;
	switch (g->message) {
	case WM_MOUSEMOVE: case WM_NCMOUSEMOVE: {
		if (!t->active || t->track) return;
		int i = from_point(t, g->hwnd, pt_of(g->lParam));
		if (i < 0) { KillTimer(h, T_SHOW); t->cand = -1; hide(t); return; }
		if (t->up && i == t->now) return;
		if (i == t->cand) return;
		BOOL soon = t->up || GetTickCount() - t->hidden < 200;
		hide(t);
		t->cand = i;
		SetTimer(h, T_SHOW, (UINT)max(soon ? t->reshow : t->show, 1), NULL);
		return;
	}
	case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: case WM_LBUTTONUP: case WM_RBUTTONUP: case WM_MBUTTONUP: case WM_KEYDOWN: case WM_MOUSEWHEEL:
		if (!t->track) { KillTimer(h, T_SHOW); hide(t); }
	}
}
static LRESULT CALLBACK listen(HWND h, UINT m, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR refs)
{
	UNUSED(refs);
	if (IsWindow((HWND)id)) { if ((m >= WM_MOUSEFIRST && m <= WM_MOUSELAST) || m == WM_KEYDOWN) { MSG g = { h, m, wp, lp, 0, { 0, 0 } }; SendMessageW((HWND)id, TTM_RELAYEVENT, 0, (LPARAM)&g); } }
	if (m == WM_NCDESTROY) RemoveWindowSubclass(h, listen, id);
	return DefSubclassProc(h, m, wp, lp);
}
static void copy_in(struct tool *a, const TTTOOLINFOW *i, BOOL ansi)
{
	a->flags = i->uFlags; a->h = i->hwnd; a->id = i->uId; a->r = i->rect; a->inst = i->hinst; a->res = 0;
	if (i->cbSize >= offsetof(TTTOOLINFOW, lParam) + sizeof(LPARAM)) a->data = i->lParam;
	WCHAR *o = a->text;
	if (i->lpszText && IS_INTRESOURCE(i->lpszText)) { a->res = LOWORD(i->lpszText); a->text = NULL; } else a->text = text_in(i->lpszText, ansi);
	text_free(o);
}
static void copy_out(const struct tool *a, TTTOOLINFOW *i, BOOL ansi, BOOL text)
{
	i->uFlags = a->flags; i->hwnd = a->h; i->uId = a->id; i->rect = a->r; i->hinst = a->inst;
	if (i->cbSize >= offsetof(TTTOOLINFOW, lParam) + sizeof(LPARAM)) i->lParam = a->data;
	if (text && i->lpszText && !IS_CB(i->lpszText)) text_out(a->text, i->lpszText, 80, ansi);
}
static void paint(struct tips *t, HDC given)
{
	struct buf b;
	HDC dc = buf_begin(&b, t->b.h, given);
	if (dc) {
		fill(dc, &b.r, t->bg);
		frame(dc, &b.r, RGB(118, 118, 118));
		RECT r = { scale(5) + t->margin.left, scale(3) + t->margin.top, b.r.right - scale(5) + 1 - t->margin.right, b.r.bottom };
		SetTextColor(dc, t->fg);
		HGDIOBJ o = SelectObject(dc, font_of(&t->b));
		if (t->title) { SelectObject(dc, bold(t)); DrawTextW(dc, t->title, -1, &r, DT_SINGLELINE | DT_NOPREFIX); r.top += font_height(bold(t)) + scale(4); SelectObject(dc, font_of(&t->b)); }
		NMTTCUSTOMDRAW n = { .nmcd = { .dwDrawStage = CDDS_PREPAINT, .hdc = dc, .rc = r }, .uDrawFlags = format(t) };
		HWND w = t->now >= 0 && t->now < t->n ? t->v[t->now].h : NULL;
		LRESULT c = 0;
		if (w) { n.nmcd.hdr = (NMHDR){ t->b.h, t->v[t->now].id, NM_CUSTOMDRAW }; c = SendMessageW(w, WM_NOTIFY, n.nmcd.hdr.idFrom, (LPARAM)&n); }
		if (t->text && !(c & CDRF_SKIPDEFAULT)) DrawTextW(dc, t->text, -1, &r, n.uDrawFlags);
		if (w && c & CDRF_NOTIFYPOSTPAINT) { n.nmcd.dwDrawStage = CDDS_POSTPAINT; SendMessageW(w, WM_NOTIFY, n.nmcd.hdr.idFrom, (LPARAM)&n); }
		SelectObject(dc, o);
	}
	buf_end(&b);
}
static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct tips *t = state_of(h);
	TTTOOLINFOW *ti = (TTTOOLINFOW *)lp;
	int i;
	if (!t && m != WM_NCCREATE) return DefWindowProcW(h, m, wp, lp);
	#define FIND() (ti ? find(t, ti->hwnd, ti->uId) : -1)
	switch (m) {
	case WM_NCCREATE:
		if (!(t = base_new(h, sizeof *t))) return FALSE;
		t->now = t->cand = -1;
		t->active = TRUE;
		i = (int)GetDoubleClickTime();
		t->show = i; t->reshow = i / 5; t->pop = i * 10; t->maxw = -1;
		t->bg = SYS(INFOBK); t->fg = SYS(INFOTEXT);
		SetWindowLongPtrW(h, GWL_STYLE, (LONG_PTR)((style_of(h) & ~(DWORD)(WS_CHILD | WS_CAPTION | WS_THICKFRAME | WS_BORDER | WS_VISIBLE)) | WS_POPUP));
		SetWindowLongPtrW(h, GWL_EXSTYLE, GetWindowLongPtrW(h, GWL_EXSTYLE) | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE);
		return TRUE;
	case WM_CREATE: return 0;
	case WM_NCDESTROY: for (i = 0; i < t->n; i++) text_free(t->v[i].text); mem_put(t->v); mem_put(t->text); mem_put(t->title); base_free(t); return 0;
	case WM_ERASEBKGND: return 1;
	case WM_PAINT: case WM_PRINTCLIENT: paint(t, (HDC)wp); return 0;
	case WM_NCHITTEST: return HTTRANSPARENT;
	case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
	case WM_TIMER:
		if (wp == T_SHOW) { KillTimer(h, T_SHOW); i = t->cand; t->cand = -1; if (t->active && i >= 0 && i < t->n && (style_of(h) & TTS_ALWAYSTIP || IsWindowEnabled(GetAncestor(t->v[i].h, GA_ROOT)))) { POINT p; GetCursorPos(&p); HWND a = area(&t->v[i]); RECT r; GetWindowRect(a, &r); if (PtInRect(&r, p)) show(t, i); } }
		else if (wp == T_POP) hide(t);
		else if (wp == T_LOOK && t->up && t->now >= 0 && t->now < t->n) { POINT p; RECT r; const struct tool *a = &t->v[t->now]; GetCursorPos(&p); GetWindowRect(area(a), &r); if (!(a->flags & TTF_IDISHWND)) { RECT q = a->r; MapWindowPoints(a->h, NULL, (POINT *)&q, 2); r = q; } if (!PtInRect(&r, p)) hide(t); }
		return 0;
	case TTM_ACTIVATE: t->active = wp != 0; if (!wp) hide(t); return 0;
	case TTM_SETDELAYTIME: {
		int d = (int)GetDoubleClickTime(), v = (short)LOWORD(lp);
		switch (wp) {
		case TTDT_AUTOMATIC: if (v < 0) v = d; t->show = v; t->reshow = v / 5; t->pop = v * 10; break;
		case TTDT_INITIAL: t->show = v < 0 ? d : v; break;
		case TTDT_RESHOW: t->reshow = v < 0 ? d / 5 : v; break;
		case TTDT_AUTOPOP: t->pop = v < 0 ? d * 10 : v; break;
		}
		return 0;
	}
	case TTM_GETDELAYTIME: return wp == TTDT_RESHOW ? t->reshow : wp == TTDT_AUTOPOP ? t->pop : t->show;
	case TTM_ADDTOOLW: case TTM_ADDTOOLA:
		if (!ti || ti->cbSize < offsetof(TTTOOLINFOW, lParam)) return FALSE;
		if ((i = FIND()) < 0) { if (t->n == t->room) { void *g = mem_grow(t->v, (SIZE_T)(t->room + 16) * sizeof *t->v); if (!g) return FALSE; t->v = g; t->room += 16; } i = t->n++; t->v[i] = (struct tool){ 0 }; }
		copy_in(&t->v[i], ti, m == TTM_ADDTOOLA);
		if (ti->uFlags & TTF_SUBCLASS) SetWindowSubclass(area(&t->v[i]), listen, (UINT_PTR)h, 0);
		return TRUE;
	case TTM_DELTOOLW: case TTM_DELTOOLA:
		if ((i = FIND()) < 0) return 0;
		if (t->now == i) { hide(t); t->now = -1; } else if (t->now > i) t->now--;
		if (t->cand == i) t->cand = -1; else if (t->cand > i) t->cand--;
		{
			struct tool a = t->v[i];
			text_free(a.text);
			memmove(&t->v[i], &t->v[i + 1], (SIZE_T)(t->n - i - 1) * sizeof *t->v);
			t->n--;
			BOOL more = FALSE;
			for (int k = 0; k < t->n; k++) more |= t->v[k].flags & TTF_SUBCLASS && area(&t->v[k]) == area(&a);
			if (a.flags & TTF_SUBCLASS && !more) RemoveWindowSubclass(area(&a), listen, (UINT_PTR)h);
		}
		return 0;
	case TTM_NEWTOOLRECTW: case TTM_NEWTOOLRECTA: if ((i = FIND()) >= 0) t->v[i].r = ti->rect; return 0;
	case TTM_RELAYEVENT: if (lp) relay(t, (MSG *)lp); return 0;
	case TTM_GETTOOLINFOW: case TTM_GETTOOLINFOA: if ((i = FIND()) < 0) return FALSE; copy_out(&t->v[i], ti, m == TTM_GETTOOLINFOA, TRUE); return TRUE;
	case TTM_SETTOOLINFOW: case TTM_SETTOOLINFOA: if ((i = FIND()) >= 0) { copy_in(&t->v[i], ti, m == TTM_SETTOOLINFOA); if (t->up && t->now == i) show(t, i); } return 0;
	case TTM_HITTESTW: case TTM_HITTESTA: { TTHITTESTINFOW *o = (TTHITTESTINFOW *)lp; if ((i = from_point(t, o->hwnd, o->pt)) < 0) return FALSE; copy_out(&t->v[i], &o->ti, m == TTM_HITTESTA, TRUE); return TRUE; }
	case TTM_GETTEXTW: case TTM_GETTEXTA: if ((i = FIND()) >= 0 && ti->lpszText) text_out(t->v[i].text, ti->lpszText, wp ? (int)wp : 80, m == TTM_GETTEXTA); return 0;
	case TTM_UPDATETIPTEXTW: case TTM_UPDATETIPTEXTA: if ((i = FIND()) >= 0) { struct tool *a = &t->v[i]; text_free(a->text); a->inst = ti->hinst; a->res = 0; a->text = NULL; if (ti->lpszText && IS_INTRESOURCE(ti->lpszText)) a->res = LOWORD(ti->lpszText); else a->text = text_in(ti->lpszText, m == TTM_UPDATETIPTEXTA); if (t->up && t->now == i) show(t, i); } return 0;
	case TTM_GETTOOLCOUNT: return t->n;
	case TTM_ENUMTOOLSW: case TTM_ENUMTOOLSA: if (wp >= (WPARAM)t->n) return FALSE; if (ti) copy_out(&t->v[wp], ti, m == TTM_ENUMTOOLSA, TRUE); return TRUE;
	case TTM_GETCURRENTTOOLW: case TTM_GETCURRENTTOOLA: if (!t->up || t->now < 0) return FALSE; if (ti) copy_out(&t->v[t->now], ti, m == TTM_GETCURRENTTOOLA, TRUE); return TRUE;
	case TTM_WINDOWFROMPOINT: return (LRESULT)WindowFromPoint(*(POINT *)lp);
	case TTM_TRACKACTIVATE: i = FIND(); if (wp && i >= 0) { t->track = TRUE; t->now = i; show(t, i); } else { t->track = FALSE; hide(t); } return 0;
	case TTM_TRACKPOSITION: { POINT p = { (short)LOWORD(lp), (short)HIWORD(lp) }; if (p.x == t->pt.x && p.y == t->pt.y && t->up) return 0; t->pt = p; if (t->track && t->up && t->now >= 0 && t->now < t->n) { int y = p.y; if (style_of(h) & TTS_BALLOON && !(t->v[t->now].flags & TTF_ABSOLUTE)) y -= t->z.cy; SetWindowPos(h, NULL, p.x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE); } return 0; }
	case TTM_SETTIPBKCOLOR: t->bg = (COLORREF)wp; InvalidateRect(h, NULL, FALSE); return 0;
	case TTM_SETTIPTEXTCOLOR: t->fg = (COLORREF)wp; InvalidateRect(h, NULL, FALSE); return 0;
	case TTM_GETTIPBKCOLOR: return t->bg;
	case TTM_GETTIPTEXTCOLOR: return t->fg;
	case TTM_SETMAXTIPWIDTH: { int o = t->maxw; t->maxw = (int)lp; return o; }
	case TTM_GETMAXTIPWIDTH: return t->maxw;
	case TTM_SETMARGIN: if (lp) t->margin = *(RECT *)lp; return 0;
	case TTM_GETMARGIN: if (lp) *(RECT *)lp = t->margin; return 0;
	case TTM_POP: hide(t); return 0;
	case TTM_POPUP: if (t->now >= 0 && t->now < t->n) show(t, t->now); return TRUE;
	case TTM_UPDATE: InvalidateRect(h, NULL, FALSE); return 0;
	case TTM_GETBUBBLESIZE: { if ((i = FIND()) < 0) return 0; WCHAR *s = words(t, i), *o = t->text; t->text = s; SIZE z = measure(t); t->text = o; mem_put(s); return MAKELRESULT(z.cx, z.cy); }
	case TTM_ADJUSTRECT: { RECT *r = (RECT *)lp; int x = scale(5), y = scale(3), k = wp ? 1 : -1; if (!r) return FALSE; r->left -= k * x; r->right += k * x; r->top -= k * y; r->bottom += k * y; return TRUE; }
	case TTM_SETTITLEW: case TTM_SETTITLEA: mem_put(t->title); t->title = lp ? text_in((void *)lp, m == TTM_SETTITLEA) : NULL; if (t->title && !*t->title) { mem_put(t->title); t->title = NULL; } t->icon = (int)wp; return TRUE;
	case TTM_GETTITLE: { TTGETTITLE *o = (TTGETTITLE *)lp; o->uTitleBitmap = (UINT)t->icon; text_out(t->title, o->pszTitle, (int)o->cch, FALSE); return TRUE; }
	}
	return base_proc(&t->b, h, m, wp, lp);
}
void tooltip_init(void) { cc_class(TOOLTIPS_CLASSW, proc, CS_DBLCLKS | CS_DROPSHADOW, 32512); }
