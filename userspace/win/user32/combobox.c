/* SPDX-License-Identifier: EUPL-1.2 */
/* combobox.c: a field with a list that drops out of it, or stays below it */
#include "user.h"
#include "names.h"
#include "combo.h"

#ifndef CB_SETMINVISIBLE
#define CB_SETMINVISIBLE 0x1701
#define CB_GETMINVISIBLE 0x1702
#endif
#define CB_SETCUE 0x1703
#define CB_GETCUE 0x1704

struct combo {
	HWND edit, list;
	HFONT font;
	int itemh;                              /* height of the field without its border */
	int dropw, droph;                       /* size asked for the list */
	int minvis;                             /* so many items are seen when the program asks for less than one */
	BOOL open, focus, hot, ext, quiet;      /* quiet: the text changes because of the list */
	int before;                             /* chosen when it was opened */
	BOOL ready;
};

static LRESULT CALLBACK combo_proc(HWND, UINT, WPARAM, LPARAM);
static UINT kind(const struct wnd *w) { return w->style & 3; }
static BOOL drawn(const struct wnd *w) { return (w->style & (CBS_OWNERDRAWFIXED | CBS_OWNERDRAWVARIABLE)) != 0; }
static BOOL texts(const struct wnd *w) { return !drawn(w) || w->style & CBS_HASSTRINGS; }
static void tell(struct wnd *w, int code) { SendMessageW(HND(w->parent), WM_COMMAND, MAKEWPARAM(w->id, code), (LPARAM)w->h); }
static LRESULT list(const struct combo *c, UINT m, WPARAM a, LPARAM b) { return SendMessageW(c->list, m, a, b); }
static int box_height(const struct combo *c) { return c->itemh + 6; }
static RECT button_rect(const struct wnd *w, const struct combo *c)
{
	int t = metric(SM_CXVSCROLL);
	return (RECT){ rc_w(&w->c) - t - 1, 1, rc_w(&w->c) - 1, box_height(c) - 1 };
}
static struct combo *of_edit(const struct wnd *e, struct wnd **w)
{
	struct wnd *p = e->parent;
	if (!p || !p->ctl || e->id != CB_EDITID || p->cls->proc != combo_proc) return NULL;
	*w = p;
	return p->ctl;
}

static void again(struct wnd *w, const struct combo *c) { RECT r = { 0, 0, rc_w(&w->c), box_height(c) }; InvalidateRect(w->h, &r, FALSE); }

/* the field shows what is chosen in the list */
static void field_from_list(struct wnd *w, struct combo *c)
{
	int i = (int)list(c, LB_GETCURSEL, 0, 0);
	if (!c->edit) { again(w, c); return; }
	if (i < 0 || !texts(w)) return;
	int n = (int)list(c, LB_GETTEXTLEN, i, 0);
	AUTOFREE WCHAR *s = mem_get(((SIZE_T)max(n, 0) + 1) * 2);
	if (!s || n < 0) return;
	list(c, LB_GETTEXT, i, (LPARAM)s);
	c->quiet = TRUE;
	SetWindowTextW(c->edit, s);
	if (GetFocus() == c->edit) SendMessageW(c->edit, EM_SETSEL, 0, -1);
	c->quiet = FALSE;
}

/* ---- out and in ------------------------------------------------------------------------------------------------------- */

static void open_(struct wnd *w, struct combo *c)
{
	HWND h = w->h;
	if (c->open || kind(w) == CBS_SIMPLE) return;
	tell(w, CBN_DROPDOWN);
	if (!wnd_peek(h) || c->open) return;
	int n = (int)list(c, LB_GETCOUNT, 0, 0), lh = max((int)list(c, LB_GETITEMHEIGHT, 0, 0), 1), room = c->droph - box_height(c) - 2;
	int all = 0;
	if (w->style & CBS_OWNERDRAWVARIABLE) for (int i = 0; i < n && all < 4000; i++) all += max((int)list(c, LB_GETITEMHEIGHT, i, 0), 0);
	else all = n * lh;
	if (room < lh) room = c->minvis * lh;
	if (!(w->style & CBS_NOINTEGRALHEIGHT) && !(w->style & CBS_OWNERDRAWVARIABLE)) room -= room % lh;
	int cy = max(min(all, room), lh) + 2;
	RECT r = wnd_screen(w), o;
	int cx = max(rc_w(&r), c->dropw);
	MONITORINFO m = { .cbSize = sizeof m };
	GetMonitorInfoW(MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST), &m);
	o = (RECT){ r.left, r.bottom, r.left + cx, r.bottom + cy };
	if (o.bottom > m.rcWork.bottom) {
		if (r.top - cy >= m.rcWork.top) o = rc_move(o, 0, r.top - cy - o.top);
		else if (r.top - m.rcWork.top > m.rcWork.bottom - r.bottom) { int k = (r.top - m.rcWork.top - 2) / lh * lh + 2; o.top = r.top - k; o.bottom = r.top; }
		else o.bottom = o.top + (m.rcWork.bottom - r.bottom - 2) / lh * lh + 2;
	}
	if (o.right > m.rcWork.right) o = rc_move(o, max(m.rcWork.right - o.right, m.rcWork.left - o.left), 0);
	c->before = (int)list(c, LB_GETCURSEL, 0, 0);
	/* what was typed is looked up */
	if (c->edit && texts(w)) {
		WCHAR s[256];
		GetWindowTextW(c->edit, s, COUNT(s));
		int i = *s ? (int)list(c, LB_FINDSTRINGEXACT, (WPARAM)-1, (LPARAM)s) : -1;
		if (i < 0 && *s) i = (int)list(c, LB_FINDSTRING, (WPARAM)-1, (LPARAM)s);
		if (i != c->before) list(c, LB_SETCURSEL, i, 0);
	}
	c->open = TRUE;
	SetWindowPos(c->list, HWND_TOPMOST, o.left, o.top, rc_w(&o), rc_h(&o), SWP_NOACTIVATE);
	int cur = (int)list(c, LB_GETCURSEL, 0, 0);
	if (cur >= 0) list(c, LB_SETTOPINDEX, max(min(cur, n - (cy - 2) / lh), 0), 0);
	ShowWindow(c->list, SW_SHOWNA);
	if (!wnd_peek(h) || !c->open) return;
	struct wnd *l = wnd_peek(c->list);
	if (l) set_capture(l, 0);
	again(w, c);
	UpdateWindow(c->list);
}

void combo_close(HWND h, BOOL take, BOOL telling)
{
	struct wnd *w = wnd_peek(h);
	struct combo *c = w ? w->ctl : NULL;
	if (!c || !c->open) return;
	c->open = FALSE;
	int now_ = (int)list(c, LB_GETCURSEL, 0, 0);
	BOOL changed = take && now_ != c->before;
	if (GetCapture() == c->list) ReleaseCapture();
	if (!take && now_ != c->before) list(c, LB_SETCURSEL, c->before, 0);
	if (telling) tell(w, take ? CBN_SELENDOK : CBN_SELENDCANCEL);
	if (!wnd_peek(h)) return;
	ShowWindow(c->list, SW_HIDE);
	if (take) field_from_list(w, c);
	again(w, c);
	tell(w, CBN_CLOSEUP);
	if (wnd_peek(h) && (changed || (take && c->edit))) tell(w, CBN_SELCHANGE);
}

static void move_to(struct wnd *w, struct combo *c, int i)
{
	HWND h = w->h;
	int n = (int)list(c, LB_GETCOUNT, 0, 0), o = (int)list(c, LB_GETCURSEL, 0, 0);
	if (!n) return;
	i = min(max(i, 0), n - 1);
	if (i == o) return;
	list(c, LB_SETCURSEL, i, 0);
	field_from_list(w, c);
	if (!c->open) tell(w, CBN_SELENDOK);
	if (wnd_peek(h)) tell(w, CBN_SELCHANGE);
	if (wnd_peek(h)) again(w, c);
}

static BOOL key(struct wnd *w, struct combo *c, UINT m, WPARAM k)
{
	int i = (int)list(c, LB_GETCURSEL, 0, 0);
	if (m == WM_SYSKEYDOWN) {
		if (k != VK_DOWN && k != VK_UP) return FALSE;
		if (kind(w) == CBS_SIMPLE) return FALSE;
		if (c->open) combo_close(w->h, TRUE, TRUE); else open_(w, c);
		return TRUE;
	}
	switch (k) {
	case VK_F4: if (kind(w) == CBS_SIMPLE || c->ext) return FALSE; if (c->open) combo_close(w->h, TRUE, TRUE); else open_(w, c); return TRUE;
	case VK_RETURN: if (!c->open) return FALSE; combo_close(w->h, TRUE, TRUE); return TRUE;
	case VK_ESCAPE: if (!c->open) return FALSE; combo_close(w->h, FALSE, TRUE); return TRUE;
	case VK_DOWN: if (c->ext && !c->open && kind(w) != CBS_SIMPLE) open_(w, c); else move_to(w, c, i + 1); return TRUE;
	case VK_UP: move_to(w, c, i < 0 ? 0 : i - 1); return TRUE;
	case VK_NEXT: move_to(w, c, i + max(c->open ? (int)list(c, LB_GETLISTBOXINFO, 0, 0) - 1 : 5, 1)); return TRUE;
	case VK_PRIOR: move_to(w, c, i - max(c->open ? (int)list(c, LB_GETLISTBOXINFO, 0, 0) - 1 : 5, 1)); return TRUE;
	case VK_HOME: case VK_LEFT: if (c->edit) return FALSE; move_to(w, c, k == VK_HOME ? 0 : i - 1); return TRUE;
	case VK_END: case VK_RIGHT: if (c->edit) return FALSE; move_to(w, c, k == VK_END ? 1 << 28 : i + 1); return TRUE;
	}
	return FALSE;
}
BOOL combo_edit_key(struct wnd *e, UINT m, WPARAM k) { struct wnd *w; struct combo *c = of_edit(e, &w); return c && key(w, c, m, k); }
BOOL combo_edit_wants(const struct wnd *e, WPARAM k) { struct wnd *w; const struct combo *c = of_edit(e, &w); return c && c->open && (k == VK_RETURN || k == VK_ESCAPE); }

/* ---- sizes ---------------------------------------------------------------------------------------------------------------- */

static void arrange(struct wnd *w, struct combo *c)
{
	int cx = rc_w(&w->c), cy = rc_h(&w->c);
	RECT b = button_rect(w, c);
	if (kind(w) == CBS_SIMPLE) {
		if (c->edit) MoveWindow(c->edit, 3, 3, max(cx - 6, 0), c->itemh, TRUE);
		MoveWindow(c->list, 0, box_height(c), cx, max(cy - box_height(c), 0), TRUE);
	} else if (c->edit) MoveWindow(c->edit, 3, 3, max((int)b.left - 3, 0), c->itemh, TRUE);
	InvalidateRect(w->h, NULL, FALSE);
}
static void fit(struct wnd *w, const struct combo *c)
{
	if (kind(w) != CBS_SIMPLE && rc_h(&w->r) != box_height(c)) SetWindowPos(w->h, NULL, 0, 0, rc_w(&w->r), box_height(c), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | 0x0400 /* SWP_NOSENDCHANGING */);
}
static void measure(struct wnd *w, struct combo *c)
{
	if (!drawn(w)) {
		HDC dc = CreateCompatibleDC(NULL);
		TEXTMETRICW m;
		HGDIOBJ o = SelectObject(dc, c->font ? c->font : GetStockObject(SYSTEM_FONT));
		GetTextMetricsW(dc, &m);
		SelectObject(dc, o);
		DeleteDC(dc);
		c->itemh = m.tmHeight + 2;
		return;
	}
	MEASUREITEMSTRUCT m = { .CtlType = ODT_COMBOBOX, .CtlID = (UINT)w->id, .itemID = (UINT)-1, .itemWidth = (UINT)rc_w(&w->c), .itemHeight = 16 };
	SendMessageW(HND(w->parent), WM_MEASUREITEM, w->id, (LPARAM)&m);
	c->itemh = max((int)(m.itemHeight & 0xffff), 1);
}

/* ---- drawing ---------------------------------------------------------------------------------------------------------------- */

static void paint(struct wnd *w, struct combo *c, HDC dc)
{
	HWND h = w->h, p = HND(w->parent);
	BOOL off = (w->style & WS_DISABLED) != 0, plain = kind(w) == CBS_DROPDOWNLIST && !drawn(w), lit = !off && (c->hot || c->open || (c->focus && !plain));
	RECT r = { 0, 0, rc_w(&w->c), box_height(c) }, b = button_rect(w, c), t = r;
	HGDIOBJ of = SelectObject(dc, c->font ? c->font : GetStockObject(SYSTEM_FONT));
	HBRUSH back = (HBRUSH)SendMessageW(p, off ? WM_CTLCOLORSTATIC : kind(w) == CBS_DROPDOWNLIST ? WM_CTLCOLORLISTBOX : WM_CTLCOLOREDIT, (WPARAM)dc, (LPARAM)h);
	if (!wnd_peek(h)) return;
	COLORREF line = off ? RGB(204, 204, 204) : lit ? RGB(0, 120, 215) : plain ? RGB(173, 173, 173) : RGB(122, 122, 122), face = off ? RGB(204, 204, 204) : c->open ? RGB(204, 228, 247) : lit ? RGB(229, 241, 251) : RGB(225, 225, 225);
	HBRUSH bl = CreateSolidBrush(line), bf = CreateSolidBrush(face);
	FrameRect(dc, &t, bl);
	InflateRect(&t, -1, -1);
	FillRect(dc, &t, plain ? bf : back ? back : GetSysColorBrush(COLOR_WINDOW));
	if (kind(w) != CBS_SIMPLE) {
		if (!plain && (c->hot || c->open) && !off) { FillRect(dc, &b, bf); RECT s = { b.left, b.top, b.left + 1, b.bottom }; FillRect(dc, &s, bl); }
		draw_arrow(dc, &b, 1, off ? RGB(131, 131, 131) : RGB(64, 64, 64));
	}
	DeleteObject(bl);
	DeleteObject(bf);
	if (!c->edit) {
		int i = (int)list(c, LB_GETCURSEL, 0, 0);
		RECT q = { 3, 3, b.left, 3 + c->itemh };
		if (drawn(w)) {
			DRAWITEMSTRUCT d = { .CtlType = ODT_COMBOBOX, .CtlID = (UINT)w->id, .itemID = (UINT)i, .itemAction = ODA_DRAWENTIRE, .hwndItem = h, .hDC = dc, .rcItem = q,
				.itemState = ODS_COMBOBOXEDIT | (c->focus && !c->open ? ODS_SELECTED | ODS_FOCUS : 0) | (off ? ODS_DISABLED : 0), .itemData = i >= 0 ? (ULONG_PTR)list(c, LB_GETITEMDATA, i, 0) : 0 };
			if (i >= 0) {
				int s = SaveDC(dc);
				IntersectClipRect(dc, q.left, q.top, q.right, q.bottom);
				if (c->focus && !c->open) { SetTextColor(dc, GetSysColor(COLOR_HIGHLIGHTTEXT)); SetBkColor(dc, GetSysColor(COLOR_HIGHLIGHT)); }
				SendMessageW(p, WM_DRAWITEM, w->id, (LPARAM)&d);
				RestoreDC(dc, s);
			}
		} else if (i >= 0) {
			int n = (int)list(c, LB_GETTEXTLEN, i, 0);
			AUTOFREE WCHAR *s = mem_get(((SIZE_T)max(n, 0) + 1) * 2);
			if (s) list(c, LB_GETTEXT, i, (LPARAM)s);
			SetBkMode(dc, TRANSPARENT);
			SetTextColor(dc, GetSysColor(off ? COLOR_GRAYTEXT : COLOR_WINDOWTEXT));
			if (s) ExtTextOutW(dc, q.left + 1, q.top + 1, ETO_CLIPPED, &q, s, (UINT)n, NULL);
		}
		if (c->focus && !c->open && plain) { SetTextColor(dc, 0); SetBkColor(dc, 0xffffff); DrawFocusRect(dc, &q); }
	}
	SelectObject(dc, of);
}

static void create(struct wnd *w, struct combo *c, const CREATESTRUCTW *s)
{
	HWND h = w->h;
	UINT k = kind(w);
	measure(w, c);
	DWORD ls = LBS_NOTIFY | LBS_COMBOBOX | WS_CLIPSIBLINGS | WS_BORDER;
	if (w->style & CBS_SORT) ls |= LBS_SORT;
	if (w->style & CBS_OWNERDRAWFIXED) ls |= LBS_OWNERDRAWFIXED;
	if (w->style & CBS_OWNERDRAWVARIABLE) ls |= LBS_OWNERDRAWVARIABLE;
	if (w->style & CBS_HASSTRINGS) ls |= LBS_HASSTRINGS;
	if (w->style & CBS_NOINTEGRALHEIGHT || k != CBS_SIMPLE) ls |= LBS_NOINTEGRALHEIGHT;
	if (w->style & CBS_DISABLENOSCROLL) ls |= LBS_DISABLENOSCROLL;
	if (w->style & WS_VSCROLL || k != CBS_SIMPLE) ls |= WS_VSCROLL;
	w->style &= ~(DWORD)(WS_VSCROLL | WS_HSCROLL);
	c->list = CreateWindowExW(k == CBS_SIMPLE ? 0 : WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE, L"ComboLBox", NULL, ls | (k == CBS_SIMPLE ? WS_CHILD | WS_VISIBLE : WS_POPUP), 0, 0, max(s->cx, 0), 20, h, k == CBS_SIMPLE ? (HMENU)CB_LISTID : NULL, w->inst, h);
	if (k != CBS_DROPDOWNLIST)
		c->edit = CreateWindowExW(0, L"Edit", NULL, WS_CHILD | WS_VISIBLE | ES_NOHIDESEL | (w->style & CBS_AUTOHSCROLL ? ES_AUTOHSCROLL : 0) | (w->style & CBS_UPPERCASE ? ES_UPPERCASE : 0) | (w->style & CBS_LOWERCASE ? ES_LOWERCASE : 0) | (w->style & WS_DISABLED), 0, 0, 0, 0, h, (HMENU)CB_EDITID, w->inst, NULL);
	if (c->edit) SetWindowLongW(c->edit, GWL_STYLE, GetWindowLongW(c->edit, GWL_STYLE) & ~ES_NOHIDESEL);
	if (c->edit) SendMessageW(c->edit, EM_SETLIMITTEXT, 0, 0);
	c->droph = s->cy;
	c->ready = TRUE;
	fit(w, c);
	arrange(w, c);
}

static LRESULT CALLBACK combo_proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct wnd *w = wnd_peek(h);
	if (!w) return 0;
	struct combo *c = w->ctl;
	int i = (int)wp;
	if (!c && m != WM_NCCREATE) return DefWindowProcW(h, m, wp, lp);
	switch (m) {
	case WM_NCCREATE:
		if (!(c = mem_get(sizeof *c))) return FALSE;
		w->ctl = c;
		c->minvis = 30;
		if (!kind(w)) w->style |= CBS_SIMPLE;
		w->ex &= ~(DWORD)WS_EX_CLIENTEDGE;
		w->style &= ~(DWORD)WS_BORDER;
		return DefWindowProcW(h, m, wp, 0);
	case WM_CREATE: create(w, c, (const CREATESTRUCTW *)lp); return c->list ? 0 : -1;
	case WM_DESTROY: if (c->list && kind(w) != CBS_SIMPLE) DestroyWindow(c->list); return 0;
	case WM_NCDESTROY: w->ctl = NULL; mem_put(c); return 0;
	case WM_GETDLGCODE: {
		const MSG *q = (const MSG *)lp;
		return DLGC_WANTARROWS | DLGC_WANTCHARS | (q && c->open && q->message == WM_KEYDOWN && (q->wParam == VK_RETURN || q->wParam == VK_ESCAPE) ? DLGC_WANTMESSAGE : 0);
	}
	case WM_ERASEBKGND: return 1;
	case WM_PAINT: case WM_PRINTCLIENT: {
		PAINTSTRUCT s;
		HDC dc = wp ? (HDC)wp : BeginPaint(h, &s);
		if (dc) paint(w, c, dc);
		if (!wp) EndPaint(h, &s);
		return 0;
	}
	case WM_WINDOWPOSCHANGING: {
		WINDOWPOS *q = (WINDOWPOS *)lp;
		/* the height somebody gives is that with the list out */
		if (!c->ready || kind(w) == CBS_SIMPLE || q->flags & SWP_NOSIZE) return 0;
		if (q->cy != box_height(c)) { c->droph = q->cy; q->cy = box_height(c); }
		return 0;
	}
	case WM_SIZE: if (c->ready) { if (c->open) combo_close(h, FALSE, TRUE); arrange(w, c); } return 0;
	case WM_SETFONT:
		c->font = (HFONT)wp;
		if (c->edit) SendMessageW(c->edit, WM_SETFONT, wp, lp);
		list(c, WM_SETFONT, wp, lp);
		if (!drawn(w)) measure(w, c);
		fit(w, c);
		arrange(w, c);
		return 0;
	case WM_GETFONT: return (LRESULT)c->font;
	case WM_ENABLE: if (c->edit) EnableWindow(c->edit, wp != 0); if (kind(w) == CBS_SIMPLE) EnableWindow(c->list, wp != 0); InvalidateRect(h, NULL, FALSE); return 0;
	case WM_SETREDRAW: if (c->edit) SendMessageW(c->edit, m, wp, lp); list(c, m, wp, lp); break;
	case WM_SETTEXT: if (!c->edit) return CB_ERR; { LRESULT r = SendMessageW(c->edit, m, wp, lp); return r; }
	case WM_GETTEXT: case WM_GETTEXTLENGTH: {
		if (c->edit) return SendMessageW(c->edit, m, wp, lp);
		int k = (int)list(c, LB_GETCURSEL, 0, 0);
		if (m == WM_GETTEXT && wp && lp) *(WCHAR *)lp = 0;
		if (k < 0 || !texts(w)) return 0;
		int n = (int)list(c, LB_GETTEXTLEN, k, 0);
		if (m == WM_GETTEXTLENGTH || !wp || !lp) return max(n, 0);
		AUTOFREE WCHAR *s = mem_get(((SIZE_T)max(n, 0) + 1) * 2);
		if (!s) return 0;
		list(c, LB_GETTEXT, k, (LPARAM)s);
		wcs_copy((WCHAR *)lp, s, wp);
		return (LRESULT)wcslen((WCHAR *)lp);
	}
	case WM_CUT: case WM_COPY: case WM_PASTE: case WM_CLEAR: case WM_UNDO: return c->edit ? SendMessageW(c->edit, m, wp, lp) : 0;
	case WM_CTLCOLOREDIT: case WM_CTLCOLORLISTBOX: case WM_CTLCOLORSTATIC: case WM_CTLCOLORSCROLLBAR: return SendMessageW(HND(w->parent), m, wp, lp);
	case WM_SETFOCUS:
		if (c->edit) { SetFocus(c->edit); if (wnd_peek(h)) SendMessageW(c->edit, EM_SETSEL, 0, -1); return 0; }
		c->focus = TRUE;
		again(w, c);
		tell(w, CBN_SETFOCUS);
		return 0;
	case WM_KILLFOCUS:
		if (c->edit || !c->focus) return 0;
		c->focus = FALSE;
		if (c->open) combo_close(h, FALSE, TRUE);
		if (!wnd_peek(h)) return 0;
		again(w, c);
		tell(w, CBN_KILLFOCUS);
		return 0;
	case WM_COMMAND:
		if (LOWORD(wp) == CB_EDITID && (HWND)lp == c->edit && c->ready) {
			switch (HIWORD(wp)) {
			case EN_SETFOCUS: if (!c->focus) { c->focus = TRUE; again(w, c); tell(w, CBN_SETFOCUS); } break;
			case EN_KILLFOCUS:
				if (GetFocus() == c->list || !c->focus) break;
				c->focus = FALSE;
				if (c->open) combo_close(h, FALSE, TRUE);
				if (wnd_peek(h)) { again(w, c); tell(w, CBN_KILLFOCUS); }
				break;
			case EN_UPDATE: if (!c->quiet) tell(w, CBN_EDITUPDATE); break;
			case EN_CHANGE: if (!c->quiet) { WCHAR s[2]; UNUSED(s); tell(w, CBN_EDITCHANGE); } break;
			case EN_ERRSPACE: tell(w, CBN_ERRSPACE); break;
			}
			return 0;
		}
		if (LOWORD(wp) == CB_LISTID && (HWND)lp == c->list) {
			/* only a list that is always there reports by itself */
			switch ((short)HIWORD(wp)) {
			case LBN_ERRSPACE: tell(w, CBN_ERRSPACE); break;
			case LBN_SELCHANGE: if (kind(w) == CBS_SIMPLE) { field_from_list(w, c); tell(w, CBN_SELENDOK); if (wnd_peek(h)) tell(w, CBN_SELCHANGE); if (wnd_peek(h) && c->edit) { SetFocus(c->edit); SendMessageW(c->edit, EM_SETSEL, 0, -1); } } break;
			case LBN_DBLCLK: if (kind(w) == CBS_SIMPLE) tell(w, CBN_DBLCLK); break;
			case LBN_KILLFOCUS: if (kind(w) == CBS_SIMPLE && GetFocus() != c->edit && c->focus) { c->focus = FALSE; tell(w, CBN_KILLFOCUS); } break;
			}
			return 0;
		}
		return 0;
	case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {
		POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
		RECT b = button_rect(w, c);
		HWND f = GetFocus();
		if (f != h && f != c->edit) SetFocus(h);
		if (!wnd_peek(h) || kind(w) == CBS_SIMPLE) return 0;
		if (c->edit && p.x < b.left) return 0;
		if (c->open) combo_close(h, TRUE, TRUE); else open_(w, c);
		return 0;
	}
	case WM_MOUSEMOVE: if (!c->hot) { TRACKMOUSEEVENT t = { sizeof t, TME_LEAVE, h, 0 }; if (TrackMouseEvent(&t)) { c->hot = TRUE; again(w, c); } } return 0;
	case WM_MOUSELEAVE: c->hot = FALSE; again(w, c); return 0;
	case WM_MOUSEWHEEL: if (c->open) return list(c, m, wp, lp); if (c->focus && !(wp & (MK_CONTROL | MK_SHIFT))) { int k = (int)list(c, LB_GETCURSEL, 0, 0); move_to(w, c, k + ((short)HIWORD(wp) > 0 ? -1 : 1)); return 0; } break;
	case WM_KEYDOWN: case WM_SYSKEYDOWN: if (key(w, c, m, wp)) return 0; break;
	case WM_CHAR: {
		WCHAR s[2] = { (WCHAR)wp, 0 };
		if (c->edit || wp < ' ' || !texts(w)) return 0;
		int k = (int)list(c, LB_FINDSTRING, (WPARAM)list(c, LB_GETCURSEL, 0, 0), (LPARAM)s);
		if (k >= 0) move_to(w, c, k);
		return 0;
	}
	case WM_COMPAREITEM: case WM_DELETEITEM: case WM_DRAWITEM: case WM_MEASUREITEM: return SendMessageW(HND(w->parent), m, wp, lp);

	case CB_ADDSTRING: return list(c, LB_ADDSTRING, wp, lp);
	case CB_INSERTSTRING: return list(c, LB_INSERTSTRING, wp, lp);
	case CB_DELETESTRING: { LRESULT r = list(c, LB_DELETESTRING, wp, lp); if (!c->edit) again(w, c); return r; }
	case CB_RESETCONTENT: list(c, LB_RESETCONTENT, 0, 0); if (c->edit) { c->quiet = TRUE; SetWindowTextW(c->edit, L""); c->quiet = FALSE; } else again(w, c); return 0;
	case CB_DIR: return list(c, LB_DIR, wp, lp);
	case CB_GETCOUNT: return list(c, LB_GETCOUNT, 0, 0);
	case CB_GETCURSEL: return list(c, LB_GETCURSEL, 0, 0);
	case CB_SETCURSEL: { LRESULT r = list(c, LB_SETCURSEL, wp, 0); if (r < 0 && c->edit) { c->quiet = TRUE; SetWindowTextW(c->edit, L""); c->quiet = FALSE; } else field_from_list(w, c); if (!c->edit) again(w, c); return r; }
	case CB_SELECTSTRING: { LRESULT r = list(c, LB_SELECTSTRING, wp, lp); if (r >= 0) field_from_list(w, c); return r; }
	case CB_GETLBTEXT: return list(c, LB_GETTEXT, wp, lp);
	case CB_GETLBTEXTLEN: return list(c, LB_GETTEXTLEN, wp, lp);
	case CB_FINDSTRING: return list(c, LB_FINDSTRING, wp, lp);
	case CB_FINDSTRINGEXACT: return list(c, LB_FINDSTRINGEXACT, wp, lp);
	case CB_GETITEMDATA: return list(c, LB_GETITEMDATA, wp, lp);
	case CB_SETITEMDATA: return list(c, LB_SETITEMDATA, wp, lp);
	case CB_GETTOPINDEX: return list(c, LB_GETTOPINDEX, 0, 0);
	case CB_SETTOPINDEX: return list(c, LB_SETTOPINDEX, wp, 0);
	case CB_GETHORIZONTALEXTENT: return list(c, LB_GETHORIZONTALEXTENT, 0, 0);
	case CB_SETHORIZONTALEXTENT: return list(c, LB_SETHORIZONTALEXTENT, wp, 0);
	case CB_GETLOCALE: return list(c, LB_GETLOCALE, 0, 0);
	case CB_SETLOCALE: return list(c, LB_SETLOCALE, wp, 0);
	case CB_INITSTORAGE: return list(c, LB_INITSTORAGE, wp, lp);
	case CB_GETEDITSEL: return c->edit ? SendMessageW(c->edit, EM_GETSEL, wp, lp) : CB_ERR;
	case CB_SETEDITSEL: if (!c->edit) return CB_ERR; SendMessageW(c->edit, EM_SETSEL, (WPARAM)(short)LOWORD(lp), (short)HIWORD(lp)); return TRUE;
	case CB_LIMITTEXT: if (c->edit) SendMessageW(c->edit, EM_SETLIMITTEXT, wp, 0); return TRUE;
	case CB_SHOWDROPDOWN: if (wp) open_(w, c); else if (c->open) combo_close(h, TRUE, TRUE); return TRUE;
	case CB_GETDROPPEDSTATE: return c->open || kind(w) == CBS_SIMPLE;
	case CB_SETEXTENDEDUI: c->ext = wp != 0 && kind(w) != CBS_SIMPLE; return 0;
	case CB_GETEXTENDEDUI: return c->ext;
	case CB_SETDROPPEDWIDTH: c->dropw = max(i, 0); /* fall through */
	case CB_GETDROPPEDWIDTH: return max(rc_w(&w->r), c->dropw);
	case CB_GETDROPPEDCONTROLRECT: { RECT r = wnd_screen(w); if (kind(w) != CBS_SIMPLE) { r.right = max(r.right, r.left + c->dropw); r.bottom = r.top + max(c->droph, box_height(c)); } *(RECT *)lp = r; return TRUE; }
	case CB_GETITEMHEIGHT: return i == -1 ? c->itemh : list(c, LB_GETITEMHEIGHT, wp, 0);
	case CB_SETITEMHEIGHT:
		if (i != -1) return list(c, LB_SETITEMHEIGHT, w->style & CBS_OWNERDRAWVARIABLE ? wp : 0, lp);
		if (LOWORD(lp) < 1) return CB_ERR;
		c->itemh = LOWORD(lp);
		fit(w, c);
		arrange(w, c);
		return 0;
	case CB_SETMINVISIBLE: c->minvis = max(i, 1); return TRUE;
	case CB_GETMINVISIBLE: return c->minvis;
	case CB_SETCUE: return c->edit ? SendMessageW(c->edit, 0x1501, FALSE, lp) : FALSE;
	case CB_GETCUE: return c->edit ? SendMessageW(c->edit, 0x1502, wp, lp) : FALSE;
	case CB_GETCOMBOBOXINFO: {
		COMBOBOXINFO *o = (COMBOBOXINFO *)lp;
		if (!o || o->cbSize < sizeof *o) return fail(ERROR_INVALID_PARAMETER);
		RECT b = button_rect(w, c);
		o->rcItem = (RECT){ 3, 3, kind(w) == CBS_SIMPLE ? rc_w(&w->c) - 3 : b.left, 3 + c->itemh };
		o->rcButton = kind(w) == CBS_SIMPLE ? (RECT){ 0, 0, 0, 0 } : b;
		o->stateButton = kind(w) == CBS_SIMPLE ? STATE_SYSTEM_INVISIBLE : c->open ? STATE_SYSTEM_PRESSED : 0;
		o->hwndCombo = h;
		o->hwndItem = c->edit ? c->edit : h;
		o->hwndList = c->list;
		return TRUE;
	}
	}
	return DefWindowProcW(h, m, wp, lp);
}
EXPORT WINBOOL WINAPI GetComboBoxInfo(HWND h, PCOMBOBOXINFO i) { return wnd_get(h) ? (WINBOOL)SendMessageW(h, CB_GETCOMBOBOXINFO, 0, (LPARAM)i) : FALSE; }

void combos_register(void) { class_system(L"ComboBox", CS_DBLCLKS | CS_PARENTDC, combo_proc, sizeof(void *), (HCURSOR)(ULONG_PTR)32512, NULL); }
