/* SPDX-License-Identifier: EUPL-1.2 */
/* tab.c: a row of tabs, or several, on any side */
#include "cc.h"

struct tab { WCHAR *text; int image; DWORD state; BYTE *extra; RECT r; int row; };              /* r: along the row and across it, before scrolling */
struct tabs {
	struct base b;
	struct tab *v;
	int n, room, sel, focus, hot, down, extra, rows, scroll, first;
	HIMAGELIST il;
	HWND tip, updown;
	int fixw, fixh, minw, padx, pady, th;
	BOOL padded, sized;
	DWORD ex;
};
static BOOL vert(const struct tabs *t) { return (style_of(t->b.h) & TCS_VERTICAL) != 0; }
static BOOL far_side(const struct tabs *t) { return (style_of(t->b.h) & TCS_BOTTOM) != 0; }           /* bottom, or right */
static BOOL buttons(const struct tabs *t) { return (style_of(t->b.h) & TCS_BUTTONS) != 0; }

static int length(const struct tabs *t) { RECT r; GetClientRect(t->b.h, &r); return vert(t) ? r.bottom : r.right; }
static void layout(struct tabs *t)
{
	DWORD st = style_of(t->b.h);
	HFONT f = font_of(&t->b);
	SIZE im = il_size(t->il);
	int lh = font_height(f), room = length(t), gap = buttons(t) ? scale(3) : 0;
	int h = max(lh, (int)(vert(t) && im.cx ? im.cx : im.cy)) + 2 * t->pady + scale(2);
	if (t->fixh && (st & TCS_OWNERDRAWFIXED || st & TCS_FIXEDWIDTH || t->sized)) h = t->fixh;
	t->th = h;
	int x = buttons(t) ? 0 : 2, row = 0, start = x;
	for (int i = 0; i < t->n; i++) {
		struct tab *a = &t->v[i];
		int w;
		if (st & TCS_FIXEDWIDTH && t->fixw) w = t->fixw;
		else {
			w = a->text ? text_size(f, a->text, -1).cx : 0;
			if (a->image >= 0 && im.cx) w += (vert(t) ? im.cy : im.cx) + (w ? t->padx : 0);          /* room around the picture as well as around the name */
			w += 2 * t->padx;
			w = max(w, t->minw >= 0 ? t->minw : scale(42));
		}
		if (st & TCS_MULTILINE && x > start && x + w > room) { x = start; row++; }
		a->row = row;
		a->r = (RECT){ x, 0, x + w, h };
		x += w + gap;
	}
	t->rows = t->n ? row + 1 : 1;
	/* several full rows reach from side to side */
	if (st & TCS_MULTILINE && !(st & (TCS_RAGGEDRIGHT | TCS_FIXEDWIDTH)) && t->rows > 1) for (int r = 0, i = 0; r < t->rows; r++) {
		int k = i;
		while (k < t->n && t->v[k].row == r) k++;
		int over = room - start - t->v[k - 1].r.right, n = k - i;
		for (int j = i, d = 0; over > 0 && j < k; j++) { int add = over * (j - i + 1) / n; t->v[j].r.left += d; t->v[j].r.right += add; d = add; }
		i = k;
	}
	/* the row of the chosen tab is the one next to the page */
	if (t->sel >= 0 && t->sel < t->n && t->rows > 1 && !buttons(t)) { int up = t->rows - 1 - t->v[t->sel].row; for (int i = 0; i < t->n; i++) t->v[i].row = (t->v[i].row + up) % t->rows; }
	/* arrows when one row is too long */
	int end = t->n ? t->v[t->n - 1].r.right : 0;
	BOOL need = !(st & TCS_MULTILINE) && end > room;
	if (need) {
		int uw = scale(34), uh = min(h, scale(20));
		RECT c;
		GetClientRect(t->b.h, &c);
		if (!t->updown) t->updown = CreateWindowExW(0, UPDOWN_CLASSW, NULL, WS_CHILD | WS_VISIBLE | (vert(t) ? 0 : UDS_HORZ), 0, 0, 0, 0, t->b.h, (HMENU)1, self, NULL);
		if (vert(t)) SetWindowPos(t->updown, HWND_TOP, far_side(t) ? c.right - uh : 0, c.bottom - uw, uh, uw, SWP_NOACTIVATE);
		else SetWindowPos(t->updown, HWND_TOP, c.right - uw, far_side(t) ? c.bottom - uh : max(h - uh, 0), uw, uh, SWP_NOACTIVATE);
		int k = t->n - 1;
		while (k > 0 && end - t->v[k - 1].r.left <= room - uw) k--;
		SendMessageW(t->updown, UDM_SETRANGE32, 0, k);
		if (t->first > k) t->first = k;
		SendMessageW(t->updown, UDM_SETPOS32, 0, t->first);
		t->scroll = t->first ? t->v[t->first].r.left - start : 0;
	} else { if (t->updown) { DestroyWindow(t->updown); t->updown = NULL; } t->first = t->scroll = 0; }
}
/* where a tab is in the window */
static RECT tab_rect(const struct tabs *t, int i)
{
	const struct tab *a = &t->v[i];
	RECT c, r = a->r;
	GetClientRect(t->b.h, &c);
	int depth = vert(t) ? c.right : c.bottom, y = a->row * t->th + (buttons(t) ? a->row * scale(3) : 2);
	r.left -= t->scroll; r.right -= t->scroll;
	if (far_side(t)) y = depth - y - t->th;
	r.top = y; r.bottom = y + t->th;
	return vert(t) ? (RECT){ r.top, r.left, r.bottom, r.right } : r;
}
static int strip(const struct tabs *t) { return t->rows * t->th + (buttons(t) ? (t->rows - 1) * scale(3) + scale(3) : 2); }
static RECT page(const struct tabs *t)
{
	RECT r;
	GetClientRect(t->b.h, &r);
	int k = strip(t);
	if (vert(t)) { if (far_side(t)) r.right -= k; else r.left += k; } else if (far_side(t)) r.bottom -= k; else r.top += k;
	return r;
}
static int hit(const struct tabs *t, POINT p, UINT *f)
{
	if (f) *f = TCHT_NOWHERE;
	for (int i = 0; i < t->n; i++) { RECT r = tab_rect(t, i); if (PtInRect(&r, p)) { if (f) *f = TCHT_ONITEM; return i; } }
	return -1;
}
static void redraw(struct tabs *t, int i)
{
	if (i < 0 || i >= t->n) return;
	RECT r = tab_rect(t, i);
	InflateRect(&r, 3, 3);
	InvalidateRect(t->b.h, &r, FALSE);
}
static void content(struct tabs *t, HDC dc, int i, RECT r)
{
	const struct tab *a = &t->v[i];
	SIZE im = a->image >= 0 ? il_size(t->il) : (SIZE){ 0, 0 };
	HFONT f = font_of(&t->b), turned = NULL;
	SIZE z = a->text ? text_size(f, a->text, -1) : (SIZE){ 0, 0 };
	int gap = im.cx && z.cx ? scale(4) : 0;
	DWORD st = style_of(t->b.h);
	SetTextColor(dc, SYS(BTNTEXT));
	if (vert(t)) {
		/* text runs upwards */
		LOGFONTW l;
		int len = z.cx + gap + im.cy, y = (r.top + r.bottom + len) / 2;
		if (im.cy) { il_draw(t->il, a->image, dc, (r.left + r.right - im.cx) / 2, y - im.cy, ILD_TRANSPARENT, FALSE); y -= im.cy + gap; }
		GetObjectW(f, sizeof l, &l);
		l.lfEscapement = l.lfOrientation = 900;
		wcscpy(l.lfFaceName, *l.lfFaceName ? l.lfFaceName : L"Arial");
		turned = CreateFontIndirectW(&l);
		HGDIOBJ o = SelectObject(dc, turned);
		if (a->text) ExtTextOutW(dc, (r.left + r.right - z.cy) / 2, y, ETO_CLIPPED, &r, a->text, (UINT)wcslen(a->text), NULL);
		SelectObject(dc, o);
		DeleteObject(turned);
		return;
	}
	int len = z.cx + gap + im.cx, x = st & TCS_FIXEDWIDTH && st & TCS_FORCELABELLEFT ? r.left + t->padx : (r.left + r.right - len) / 2;
	if (st & TCS_FIXEDWIDTH && st & TCS_FORCEICONLEFT) x = r.left + t->padx;
	x = max(x, r.left + scale(2));
	if (im.cx) { il_draw(t->il, a->image, dc, x, (r.top + r.bottom - im.cy) / 2, ILD_TRANSPARENT, FALSE); x += im.cx + gap; }
	RECT q = { x, r.top, r.right - scale(2), r.bottom };
	HGDIOBJ o = SelectObject(dc, f);
	if (a->text) DrawTextW(dc, a->text, -1, &q, DT_SINGLELINE | DT_VCENTER | DT_NOCLIP * 0);
	SelectObject(dc, o);
}
static void tab_paint(struct tabs *t, HDC dc, int i)
{
	DWORD st = style_of(t->b.h);
	RECT r = tab_rect(t, i);
	BOOL sel = i == t->sel, press = t->v[i].state & TCIS_BUTTONPRESSED || (buttons(t) && sel);
	if (!buttons(t) && sel) { if (vert(t)) InflateRect(&r, 1, 2); else InflateRect(&r, 2, 1); if (vert(t)) { if (far_side(t)) r.right++; else r.left--; } else if (far_side(t)) r.bottom++; else r.top--; }
	if (!RectVisible(dc, &r)) return;
	if (buttons(t)) {
		if (!(st & TCS_FLATBUTTONS) || press || i == t->hot) { fill(dc, &r, press ? SELBACK : HOTBACK); frame(dc, &r, press ? SELEDGE : HOTEDGE); }
	} else {
		fill(dc, &r, sel ? SYS(BTNFACE) : i == t->hot ? RGB(216, 234, 249) : RGB(226, 226, 226));
		COLORREF e = RGB(190, 190, 190);
		RECT q = r;
		/* open towards the page */
		if (sel) { if (vert(t)) { if (far_side(t)) q.left -= 2; else q.right += 2; } else if (far_side(t)) q.top -= 2; else q.bottom += 2; }
		int s = SaveDC(dc);
		IntersectClipRect(dc, r.left, r.top, r.right, r.bottom);
		frame(dc, &q, e);
		RestoreDC(dc, s);
	}
	if (st & TCS_OWNERDRAWFIXED) {
		DRAWITEMSTRUCT d = { .CtlType = ODT_TAB, .CtlID = (UINT)GetWindowLongPtrW(t->b.h, GWLP_ID), .itemID = (UINT)i, .itemAction = ODA_DRAWENTIRE, .itemState = (sel ? ODS_SELECTED : 0) | (GetFocus() == t->b.h && i == t->focus ? ODS_FOCUS : 0), .hwndItem = t->b.h, .hDC = dc, .rcItem = r };
		if (t->extra) memcpy(&d.itemData, t->v[i].extra, (SIZE_T)min(t->extra, (int)sizeof d.itemData));
		InflateRect(&d.rcItem, -1, -1);
		int s = SaveDC(dc);
		SelectObject(dc, font_of(&t->b));
		SetTextColor(dc, SYS(BTNTEXT));
		SetBkColor(dc, SYS(BTNFACE));
		SendMessageW(GetParent(t->b.h), WM_DRAWITEM, d.CtlID, (LPARAM)&d);
		RestoreDC(dc, s);
	} else {
		content(t, dc, i, r);
		if (GetFocus() == t->b.h && i == t->focus && !(SendMessageW(t->b.h, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS)) { InflateRect(&r, -3, -3); SetTextColor(dc, 0); SetBkColor(dc, 0xffffff); DrawFocusRect(dc, &r); }
	}
}
static void paint(struct tabs *t, HDC given)
{
	struct buf b;
	HDC dc = buf_begin(&b, t->b.h, given);
	if (dc) {
		HWND p = GetParent(t->b.h);
		HBRUSH br = (HBRUSH)SendMessageW(p, WM_CTLCOLORSTATIC, (WPARAM)dc, (LPARAM)t->b.h);
		FillRect(dc, &b.r, br ? br : GetSysColorBrush(COLOR_BTNFACE));
		if (!buttons(t)) { RECT r = page(t); fill(dc, &r, SYS(BTNFACE)); frame(dc, &r, RGB(190, 190, 190)); }
		for (int i = 0; i < t->n; i++) if (i != t->sel) tab_paint(t, dc, i);
		if (t->sel >= 0 && t->sel < t->n) tab_paint(t, dc, t->sel);
	}
	buf_end(&b);
}
static void tips(struct tabs *t)
{
	/* one tool for each tab */
	if (!t->tip) return;
	TTTOOLINFOW i = { .cbSize = sizeof i, .hwnd = t->b.h, .lpszText = LPSTR_TEXTCALLBACKW };
	while (SendMessageW(t->tip, TTM_ENUMTOOLSW, 0, (LPARAM)&(TTTOOLINFOW){ .cbSize = sizeof i }) && i.uId < 4096) { SendMessageW(t->tip, TTM_DELTOOLW, 0, (LPARAM)&i); i.uId++; if (i.uId > (UINT_PTR)t->n + 1) break; }
	for (int k = 0; k < t->n; k++) { i.uId = (UINT_PTR)k; i.rect = tab_rect(t, k); SendMessageW(t->tip, TTM_ADDTOOLW, 0, (LPARAM)&i); }
}
static void changed(struct tabs *t) { layout(t); tips(t); InvalidateRect(t->b.h, NULL, FALSE); }
static void show(struct tabs *t, int i)
{
	/* scroll until it can be seen */
	if (!t->updown || i < 0) return;
	int room = length(t) - scale(34);
	if (i < t->first) t->first = i;
	while (t->first < i && t->v[i].r.right - (t->first ? t->v[t->first].r.left : 0) > room) t->first++;
	layout(t);
}
static int choose(struct tabs *t, int i)
{
	int o = t->sel;
	if (i < -1 || i >= t->n) return -1;
	if (i == o) return o;
	t->sel = i;
	if (i >= 0) t->focus = i;
	if (t->rows > 1) layout(t);
	show(t, i);
	InvalidateRect(t->b.h, NULL, FALSE);
	return o;
}
static void user_choose(struct tabs *t, int i)
{
	HWND h = t->b.h;
	if (i == t->sel || i < 0 || i >= t->n) return;
	if (notify(&t->b, TCN_SELCHANGING, NULL) || !IsWindow(h)) return;
	choose(t, i);
	notify(&t->b, TCN_SELCHANGE, NULL);
}
static LRESULT item_set(struct tabs *t, int i, const TCITEMW *c, BOOL ansi)
{
	if (i < 0 || i >= t->n || !c) return FALSE;
	struct tab *a = &t->v[i];
	if (c->mask & TCIF_TEXT) { text_free(a->text); a->text = text_in(c->pszText, ansi); }
	if (c->mask & TCIF_IMAGE) a->image = c->iImage;
	if (c->mask & TCIF_STATE) a->state = (a->state & ~c->dwStateMask) | (c->dwState & c->dwStateMask);
	if (c->mask & TCIF_PARAM && t->extra) memcpy(a->extra, &c->lParam, (SIZE_T)t->extra);
	return TRUE;
}
static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct tabs *t = state_of(h);
	if (!t && m != WM_NCCREATE) return DefWindowProcW(h, m, wp, lp);
	switch (m) {
	case WM_NCCREATE:
		if (!(t = base_new(h, sizeof *t))) return FALSE;
		t->sel = t->hot = t->down = -1;
		t->extra = sizeof(LPARAM);
		t->padx = scale(6); t->pady = scale(3);
		t->minw = -1;
		break;
	case WM_CREATE:
		if (style_of(h) & TCS_TOOLTIPS) { t->tip = CreateWindowExW(0, TOOLTIPS_CLASSW, NULL, WS_POPUP | TTS_NOPREFIX, 0, 0, 0, 0, h, NULL, self, NULL); NMTOOLTIPSCREATED n = { .hwndToolTips = t->tip }; notify(&t->b, NM_TOOLTIPSCREATED, &n); }
		layout(t);
		return 0;
	case WM_NCDESTROY: for (int i = 0; i < t->n; i++) { text_free(t->v[i].text); mem_put(t->v[i].extra); } mem_put(t->v); base_free(t); return 0;
	case WM_DESTROY: if (t->tip) DestroyWindow(t->tip); t->tip = NULL; break;
	case WM_ERASEBKGND: return 1;
	case WM_PAINT: case WM_PRINTCLIENT: paint(t, (HDC)wp); return 0;
	case WM_SIZE: changed(t); return 0;
	case WM_SETFONT: t->b.font = (HFONT)wp; changed(t); return 0;
	case WM_STYLECHANGED: changed(t); return 0;
	case WM_GETDLGCODE: return DLGC_WANTARROWS | DLGC_WANTCHARS;
	case WM_SETFOCUS: case WM_KILLFOCUS: if (t->focus != t->sel && !buttons(t)) t->focus = max(t->sel, 0); redraw(t, t->focus); notify(&t->b, m == WM_SETFOCUS ? NM_SETFOCUS : NM_KILLFOCUS, NULL); return 0;
	case WM_NCHITTEST: return HTCLIENT;
	case WM_MOUSEMOVE: {
		int i = hit(t, pt_of(lp), NULL);
		if (t->tip) { MSG g = { h, m, wp, lp, 0, { 0, 0 } }; SendMessageW(t->tip, TTM_RELAYEVENT, 0, (LPARAM)&g); }
		if (i != t->hot) { redraw(t, t->hot); t->hot = i; redraw(t, i); if (i >= 0) track_leave(h); }
		return 0;
	}
	case WM_MOUSELEAVE: redraw(t, t->hot); t->hot = -1; return 0;
	case WM_LBUTTONDOWN: {
		int i = hit(t, pt_of(lp), NULL);
		if (t->tip) { MSG g = { h, m, wp, lp, 0, { 0, 0 } }; SendMessageW(t->tip, TTM_RELAYEVENT, 0, (LPARAM)&g); }
		if (style_of(h) & TCS_FOCUSONBUTTONDOWN || (i == t->sel && !(style_of(h) & TCS_FOCUSNEVER) && !buttons(t))) SetFocus(h);
		user_choose(t, i);
		if (IsWindow(h)) notify(&t->b, NM_CLICK, NULL);
		return 0;
	}
	case WM_RBUTTONDOWN: return 0;
	case WM_RBUTTONUP: if (!notify(&t->b, NM_RCLICK, NULL) && IsWindow(h)) { POINT p = pt_of(lp); ClientToScreen(h, &p); SendMessageW(h, WM_CONTEXTMENU, (WPARAM)h, MAKELPARAM(p.x, p.y)); } return 0;
	case WM_KEYDOWN: {
		NMTCKEYDOWN n = { .wVKey = (WORD)wp, .flags = (UINT)lp };
		notify(&t->b, TCN_KEYDOWN, &n);
		int i = wp == VK_LEFT || wp == VK_UP ? t->sel - 1 : wp == VK_RIGHT || wp == VK_DOWN ? t->sel + 1 : wp == VK_HOME ? 0 : wp == VK_END ? t->n - 1 : -1;
		if (i >= 0) user_choose(t, i);
		return 0;
	}
	case WM_HSCROLL: case WM_VSCROLL: if (LOWORD(wp) == SB_THUMBPOSITION) { t->first = (int)SendMessageW(t->updown, UDM_GETPOS32, 0, 0); layout(t); tips(t); InvalidateRect(h, NULL, FALSE); } return 0;
	case WM_NOTIFY: { const NMHDR *n = (NMHDR *)lp; if (n->hwndFrom == t->tip) return SendMessageW(GetParent(h), m, wp, lp); return 0; }
	case TCM_GETIMAGELIST: return (LRESULT)t->il;
	case TCM_SETIMAGELIST: { HIMAGELIST o = t->il; t->il = (HIMAGELIST)lp; changed(t); return (LRESULT)o; }
	case TCM_GETITEMCOUNT: return t->n;
	case TCM_INSERTITEMW: case TCM_INSERTITEMA: {
		int i = min((int)wp, t->n);
		if (i < 0) return -1;
		if (t->n == t->room) { void *g = mem_grow(t->v, (SIZE_T)(t->room + 16) * sizeof *t->v); if (!g) return -1; t->v = g; t->room += 16; }
		memmove(&t->v[i + 1], &t->v[i], (SIZE_T)(t->n - i) * sizeof *t->v);
		t->v[i] = (struct tab){ .image = -1, .extra = mem_get((SIZE_T)t->extra + 1) };
		t->n++;
		item_set(t, i, (TCITEMW *)lp, m == TCM_INSERTITEMA);
		if (t->sel < 0) t->sel = t->focus = i; else if (t->sel >= i) t->sel++;
		changed(t);
		return i;
	}
	case TCM_DELETEITEM: {
		int i = (int)wp;
		if (i < 0 || i >= t->n) return FALSE;
		text_free(t->v[i].text);
		mem_put(t->v[i].extra);
		memmove(&t->v[i], &t->v[i + 1], (SIZE_T)(t->n - i - 1) * sizeof *t->v);
		t->n--;
		if (t->sel == i) t->sel = -1; else if (t->sel > i) t->sel--;
		t->hot = -1;
		t->focus = max(t->sel, 0);
		changed(t);
		return TRUE;
	}
	case TCM_DELETEALLITEMS: for (int i = 0; i < t->n; i++) { text_free(t->v[i].text); mem_put(t->v[i].extra); } t->n = 0; t->sel = t->hot = -1; changed(t); return TRUE;
	case TCM_SETITEMW: case TCM_SETITEMA: { LRESULT r = item_set(t, (int)wp, (TCITEMW *)lp, m == TCM_SETITEMA); if (((TCITEMW *)lp)->mask & (TCIF_TEXT | TCIF_IMAGE)) changed(t); return r; }
	case TCM_GETITEMW: case TCM_GETITEMA: {
		TCITEMW *c = (TCITEMW *)lp;
		int i = (int)wp;
		if (i < 0 || i >= t->n || !c) return FALSE;
		const struct tab *a = &t->v[i];
		if (c->mask & TCIF_TEXT) text_out(a->text, c->pszText, c->cchTextMax, m == TCM_GETITEMA);
		if (c->mask & TCIF_IMAGE) c->iImage = a->image;
		if (c->mask & TCIF_STATE) c->dwState = a->state & c->dwStateMask;
		if (c->mask & TCIF_PARAM && t->extra) memcpy(&c->lParam, a->extra, (SIZE_T)t->extra);
		return TRUE;
	}
	case TCM_GETITEMRECT: if (wp >= (WPARAM)t->n || !lp) return FALSE; *(RECT *)lp = tab_rect(t, (int)wp); return TRUE;
	case TCM_GETCURSEL: return t->sel;
	case TCM_SETCURSEL: return choose(t, (int)wp);
	case TCM_HITTEST: { TCHITTESTINFO *i = (TCHITTESTINFO *)lp; return hit(t, i->pt, &i->flags); }
	case TCM_SETITEMEXTRA: if (t->n || (int)wp < 0) return FALSE; t->extra = (int)wp; return TRUE;
	case TCM_ADJUSTRECT: {
		RECT *r = (RECT *)lp;
		int k = strip(t), e = buttons(t) ? 0 : scale(3), s = wp ? 1 : -1;
		if (!r) return 0;
		r->left -= s * e; r->right += s * e; r->top -= s * e; r->bottom += s * e;
		if (vert(t)) { if (far_side(t)) r->right += s * k; else r->left -= s * k; } else if (far_side(t)) r->bottom += s * k; else r->top -= s * k;
		return 0;
	}
	case TCM_SETITEMSIZE: { LRESULT o = MAKELRESULT(t->fixw, t->fixh ? t->fixh : t->th); t->fixw = LOWORD(lp); t->fixh = HIWORD(lp); t->sized = t->fixh != 0; changed(t); return o; }
	case TCM_REMOVEIMAGE: if (t->il && ImageList_Remove(t->il, (int)wp)) { for (int i = 0; i < t->n; i++) { if (t->v[i].image == (int)wp) t->v[i].image = -1; else if (t->v[i].image > (int)wp) t->v[i].image--; } changed(t); } return 0;
	case TCM_SETPADDING: t->padx = LOWORD(lp); t->pady = HIWORD(lp); changed(t); return 0;
	case TCM_GETROWCOUNT: return t->rows;
	case TCM_GETTOOLTIPS: return (LRESULT)t->tip;
	case TCM_SETTOOLTIPS: t->tip = (HWND)wp; tips(t); return 0;
	case TCM_GETCURFOCUS: return t->focus;
	case TCM_SETCURFOCUS: if (buttons(t)) { redraw(t, t->focus); t->focus = (int)wp; redraw(t, t->focus); } else user_choose(t, (int)wp); return 0;
	case TCM_SETMINTABWIDTH: { int o = t->minw; t->minw = (int)lp; changed(t); return o; }
	case TCM_DESELECTALL: for (int i = 0; i < t->n; i++) if (!wp || i != t->focus) t->v[i].state &= ~(DWORD)TCIS_BUTTONPRESSED; InvalidateRect(h, NULL, FALSE); return 0;
	case TCM_HIGHLIGHTITEM: if (wp >= (WPARAM)t->n) return FALSE; if (LOWORD(lp)) t->v[wp].state |= TCIS_HIGHLIGHTED; else t->v[wp].state &= ~(DWORD)TCIS_HIGHLIGHTED; redraw(t, (int)wp); return TRUE;
	case TCM_SETEXTENDEDSTYLE: { DWORD o = t->ex; t->ex = wp ? (o & ~(DWORD)wp) | ((DWORD)lp & (DWORD)wp) : (DWORD)lp; return o; }
	case TCM_GETEXTENDEDSTYLE: return t->ex;
	}
	return base_proc(&t->b, h, m, wp, lp);
}
void tab_init(void) { cc_class(WC_TABCONTROLW, proc, CS_DBLCLKS, 32512); }
