/* SPDX-License-Identifier: EUPL-1.2 */
/* listbox.c: lists to choose from; the same window drops out of a combo box */
#include "user.h"
#include "names.h"
#include "combo.h"

#define DRAGTIMER 0xfffc

struct item { WCHAR *s; ULONG_PTR data; int h; BOOL sel; };

struct list {
	struct item *i;
	int n, room;
	int cur;                                /* the chosen one of a list with one choice; -1 = none */
	int caret, anchor;                      /* where the keyboard is, where a range began */
	int top;                                /* first one seen */
	int lh;                                 /* height of an item, or of the letters where items differ */
	HFONT font;
	int x, extent, colw;                    /* scrolled sideways, how far one can, width of a column */
	int *tabs, ntabs;
	BOOL focus, vsb, drag, moved, was;      /* vsb: made with a scroll bar; moved: chosen since the button went down */
	int before;                             /* chosen when the button went down */
	HWND combo;                             /* belongs to this combo box */
	LCID loc;
	BOOL freeze;                            /* while the control changes its own size */
};

static BOOL many(const struct wnd *w) { return (w->style & (LBS_MULTIPLESEL | LBS_EXTENDEDSEL)) != 0; }
static BOOL cols(const struct wnd *w) { return (w->style & LBS_MULTICOLUMN) != 0; }
static BOOL drawn(const struct wnd *w) { return (w->style & (LBS_OWNERDRAWFIXED | LBS_OWNERDRAWVARIABLE)) != 0; }
static BOOL varies(const struct wnd *w) { return (w->style & LBS_OWNERDRAWVARIABLE) != 0; }
static BOOL texts(const struct wnd *w) { return !drawn(w) || w->style & LBS_HASSTRINGS; }

/* who is told: the parent, or for the list of a combo box the parent of that */
static HWND owner(const struct wnd *w, const struct list *l) { return l->combo ? GetParent(l->combo) : HND(w->parent); }
static void tell(struct wnd *w, struct list *l, int code)
{
	if (l->combo) { SendMessageW(l->combo, WM_COMMAND, MAKEWPARAM(CB_LISTID, code), (LPARAM)w->h); return; }
	if (w->style & LBS_NOTIFY || code == LBN_ERRSPACE) SendMessageW(HND(w->parent), WM_COMMAND, MAKEWPARAM(w->id, code), (LPARAM)w->h);
}

/* ---- where the items are -------------------------------------------------------------------------------------------- */

static int height(const struct wnd *w, const struct list *l, int i) { return varies(w) && i >= 0 && i < l->n ? l->i[i].h : l->lh; }
static int rows(const struct wnd *w, const struct list *l) { return max(rc_h(&w->c) / max(l->lh, 1), 1); }
static int page(const struct wnd *w, const struct list *l)
{
	if (cols(w)) return rows(w, l) * max(rc_w(&w->c) / max(l->colw, 1), 1);
	if (!varies(w)) return rows(w, l);
	int y = 0, k = l->top;
	while (k < l->n && (y += height(w, l, k)) <= rc_h(&w->c)) k++;
	return max(k - l->top, 1);
}
/* the first item when the last one is at the bottom */
static int last_top(const struct wnd *w, const struct list *l)
{
	if (cols(w)) { int r = rows(w, l), c = max(rc_w(&w->c) / max(l->colw, 1), 1), have = (l->n + r - 1) / r; return max(have - c, 0) * r; }
	if (!varies(w)) return max(l->n - rows(w, l), 0);
	int y = 0, k = l->n;
	while (k > 0 && (y += height(w, l, k - 1)) <= rc_h(&w->c)) k--;
	return min(k, max(l->n - 1, 0));
}
static RECT place(const struct wnd *w, const struct list *l, int i)
{
	RECT r = { -l->x, 0, rc_w(&w->c), 0 };
	if (cols(w)) {
		int n = rows(w, l), d = i - l->top, c = d >= 0 ? d / n : -((-d + n - 1) / n);
		r.left = c * l->colw;
		r.right = r.left + l->colw;
		r.top = (d - c * n) * l->lh;
		r.bottom = r.top + l->lh;
		return r;
	}
	if (l->x) r.right = max(r.right, l->extent - l->x);
	if (!varies(w)) { r.top = (i - l->top) * l->lh; r.bottom = r.top + l->lh; return r; }
	if (i >= l->top) for (int k = l->top; k < i; k++) r.top += height(w, l, k);
	else for (int k = i; k < l->top; k++) r.top -= height(w, l, k);
	r.bottom = r.top + height(w, l, i);
	return r;
}
/* the item at a point or next to it; -1 in an empty list */
static int item_at(const struct wnd *w, const struct list *l, POINT p, BOOL *outside)
{
	RECT c = { 0, 0, rc_w(&w->c), rc_h(&w->c) };
	int i;
	*outside = !rc_has(&c, p);
	if (!l->n) { *outside = TRUE; return -1; }
	if (cols(w)) {
		int r = rows(w, l), x = p.x < 0 ? -1 : p.x / max(l->colw, 1), y = min(max(p.y / l->lh, 0), r - 1);
		i = l->top + x * r + y;
	} else if (varies(w)) {
		int y = 0;
		if (p.y < 0) i = l->top - 1;
		else for (i = l->top; i < l->n; i++) { y += height(w, l, i); if (p.y < y) break; }
	} else i = l->top + (p.y < 0 ? -1 : p.y / l->lh);
	if (i < 0) i = 0;
	if (i >= l->n) { i = l->n - 1; *outside = TRUE; }
	return i;
}

static void bars(struct wnd *w, struct list *l)
{
	if (w->style & LBS_NOREDRAW && !(w->style & WS_VISIBLE)) return;
	BOOL keep = (w->style & LBS_DISABLENOSCROLL) != 0;
	if (cols(w)) {
		int r = rows(w, l);
		if (w->style & WS_HSCROLL || l->x == -1) { SCROLLINFO s = { sizeof s, SIF_ALL | (keep ? SIF_DISABLENOSCROLL : 0), 0, (l->n - 1) / r, (UINT)max(rc_w(&w->c) / max(l->colw, 1), 1), l->top / r, 0 }; SetScrollInfo(w->h, SB_HORZ, &s, TRUE); }
		return;
	}
	if (l->vsb) { SCROLLINFO s = { sizeof s, SIF_ALL | (keep ? SIF_DISABLENOSCROLL : 0), 0, l->n - 1, (UINT)page(w, l), l->top, 0 }; SetScrollInfo(w->h, SB_VERT, &s, TRUE); }
	if (l->extent) { SCROLLINFO s = { sizeof s, SIF_ALL | (keep ? SIF_DISABLENOSCROLL : 0), 0, l->extent - 1, (UINT)max(rc_w(&w->c), 1), l->x, 0 }; SetScrollInfo(w->h, SB_HORZ, &s, TRUE); }
}

static void dirty(struct wnd *w, const struct list *l, int i)
{
	if (i < l->top || i >= l->n) return;
	RECT r = place(w, l, i);
	r.left = max(r.left, 0);
	InvalidateRect(w->h, &r, FALSE);
}

static void top_set(struct wnd *w, struct list *l, int t)
{
	t = min(max(t, 0), last_top(w, l));
	if (cols(w)) t -= t % rows(w, l);
	if (t == l->top) return;
	int d = place(w, l, t).top;
	l->top = t;
	if (cols(w) || w->update || !wnd_visible(w)) InvalidateRect(w->h, NULL, FALSE);
	else { ScrollWindowEx(w->h, 0, -d, NULL, NULL, NULL, NULL, SW_INVALIDATE); UpdateWindow(w->h); }
	bars(w, l);
}
static void show(struct wnd *w, struct list *l, int i)
{
	if (i < 0 || i >= l->n) return;
	if (i < l->top) { top_set(w, l, i); return; }
	if (cols(w)) { int r = rows(w, l), c = max(rc_w(&w->c) / max(l->colw, 1), 1); while (i >= l->top + r * c && l->top < last_top(w, l)) top_set(w, l, l->top + r); return; }
	RECT q = place(w, l, i);
	if (q.bottom <= rc_h(&w->c)) return;
	if (!varies(w)) { top_set(w, l, i - rows(w, l) + 1); return; }
	int t = l->top, over = q.bottom - rc_h(&w->c);
	while (over > 0 && t < i) over -= height(w, l, t++);
	top_set(w, l, t);
}

/* ---- drawing ------------------------------------------------------------------------------------------------------------ */

static void item_draw(struct wnd *w, struct list *l, HDC dc, int i, UINT action)
{
	RECT r = place(w, l, i);
	struct item *t = &l->i[i];
	BOOL sel = (many(w) ? t->sel : i == l->cur) && !(w->style & LBS_NOSEL), focus = l->focus && i == l->caret, off = (w->style & WS_DISABLED) != 0;
	if (drawn(w)) {
		DRAWITEMSTRUCT d = { .CtlType = l->combo ? ODT_COMBOBOX : ODT_LISTBOX, .CtlID = (UINT)(l->combo ? GetDlgCtrlID(l->combo) : (int)w->id), .itemID = (UINT)i, .itemAction = action,
			.itemState = (sel ? ODS_SELECTED : 0) | (focus ? ODS_FOCUS : 0) | (off ? ODS_DISABLED : 0), .hwndItem = l->combo ? l->combo : w->h, .hDC = dc, .rcItem = r,
			.itemData = texts(w) ? t->data : t->data };
		COLORREF fg = SetTextColor(dc, GetSysColor(off ? COLOR_GRAYTEXT : sel ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT)), bg = GetBkColor(dc);
		if (sel) SetBkColor(dc, GetSysColor(COLOR_HIGHLIGHT));
		int s = SaveDC(dc);
		SendMessageW(owner(w, l), WM_DRAWITEM, d.CtlID, (LPARAM)&d);
		RestoreDC(dc, s);
		SetTextColor(dc, fg);
		SetBkColor(dc, bg);
		return;
	}
	COLORREF fg = GetTextColor(dc), bg = GetBkColor(dc);
	if (sel) { SetTextColor(dc, GetSysColor(COLOR_HIGHLIGHTTEXT)); SetBkColor(dc, GetSysColor(COLOR_HIGHLIGHT)); }
	else if (off) SetTextColor(dc, GetSysColor(COLOR_GRAYTEXT));
	int n = t->s ? (int)wcslen(t->s) : 0;
	RECT q = r;
	q.left = max(q.left, cols(w) ? q.left : 0);
	if (sel) ExtTextOutW(dc, r.left + 2, r.top, ETO_OPAQUE | ETO_CLIPPED, &q, w->style & LBS_USETABSTOPS ? NULL : t->s, w->style & LBS_USETABSTOPS ? 0 : (UINT)n, NULL);
	else if (!(w->style & LBS_USETABSTOPS)) ExtTextOutW(dc, r.left + 2, r.top, ETO_CLIPPED, &q, t->s, (UINT)n, NULL);
	if (w->style & LBS_USETABSTOPS && n) {
		TEXTMETRICW m;
		GetTextMetricsW(dc, &m);
		int stop[32], k = min(l->ntabs, 32), one = 32 * m.tmAveCharWidth / 4;
		for (int j = 0; j < k; j++) stop[j] = l->tabs[j] * m.tmAveCharWidth / 4;
		TabbedTextOutW(dc, r.left + 2, r.top, t->s, n, k ? k : 1, k ? stop : &one, r.left + 2);
	}
	SetTextColor(dc, fg);
	SetBkColor(dc, bg);
	if (focus && !l->combo) { SetTextColor(dc, 0); SetBkColor(dc, 0xffffff); DrawFocusRect(dc, &q); SetTextColor(dc, fg); SetBkColor(dc, bg); }
}

static void paint(struct wnd *w, struct list *l, HDC dc, const RECT *what)
{
	HWND h = w->h;
	RECT c = { 0, 0, rc_w(&w->c), rc_h(&w->c) };
	HGDIOBJ of = l->font ? SelectObject(dc, l->font) : NULL;
	HBRUSH b = (HBRUSH)SendMessageW(l->combo ? l->combo : HND(w->parent), w->style & WS_DISABLED ? WM_CTLCOLORSTATIC : WM_CTLCOLORLISTBOX, (WPARAM)dc, (LPARAM)h);
	if (!wnd_peek(h)) return;
	SetBkMode(dc, OPAQUE);
	int end = 0;
	FillRect(dc, &c, b ? b : GetSysColorBrush(COLOR_WINDOW));
	SetBkMode(dc, TRANSPARENT);
	for (int i = l->top; i < l->n; i++) {
		RECT r = place(w, l, i);
		if (cols(w) ? r.left >= c.right : r.top >= c.bottom) break;
		RECT q;
		if (rc_and(&q, &r, what)) item_draw(w, l, dc, i, ODA_DRAWENTIRE);
		if (!wnd_peek(h)) return;
		end = r.bottom;
	}
	UNUSED(end);
	if (!l->n && l->focus && !l->combo) { RECT r = { 0, 0, c.right, l->lh }; DrawFocusRect(dc, &r); }
	if (of) SelectObject(dc, of);
}

/* ---- the items ------------------------------------------------------------------------------------------------------------- */

static void font_new(struct wnd *w, struct list *l, HFONT f)
{
	TEXTMETRICW m;
	HDC dc = CreateCompatibleDC(NULL);
	l->font = f;
	HGDIOBJ o = SelectObject(dc, f ? f : GetStockObject(SYSTEM_FONT));
	GetTextMetricsW(dc, &m);
	SelectObject(dc, o);
	DeleteDC(dc);
	if (!drawn(w)) l->lh = m.tmHeight;
	if (!l->colw) l->colw = m.tmAveCharWidth * 15;
}

static int compare(struct wnd *w, struct list *l, const struct item *a, int ia, const WCHAR *s, ULONG_PTR data, int ib)
{
	if (!texts(w)) {
		COMPAREITEMSTRUCT c = { .CtlType = l->combo ? ODT_COMBOBOX : ODT_LISTBOX, .CtlID = (UINT)(l->combo ? GetDlgCtrlID(l->combo) : (int)w->id), .hwndItem = l->combo ? l->combo : w->h,
			.itemID1 = (UINT)ia, .itemData1 = a->data, .itemID2 = (UINT)ib, .itemData2 = data, .dwLocaleId = l->loc };
		return (int)SendMessageW(owner(w, l), WM_COMPAREITEM, c.CtlID, (LPARAM)&c);
	}
	return CompareStringW(l->loc, NORM_IGNORECASE, a->s ? a->s : L"", -1, s, -1) - 2;
}

static int insert(struct wnd *w, struct list *l, int at, LPARAM what)
{
	if (l->n == l->room) {
		int r = max(l->room * 2, 32);
		struct item *p = mem_grow(l->i, (SIZE_T)r * sizeof *p);
		if (!p) { tell(w, l, LBN_ERRSPACE); return LB_ERRSPACE; }
		l->i = p;
		l->room = r;
	}
	struct item t = { .h = l->lh };
	if (texts(w)) { t.s = wcs_dup(what ? (const WCHAR *)what : L""); if (!t.s) return LB_ERRSPACE; } else t.data = (ULONG_PTR)what;
	memmove(l->i + at + 1, l->i + at, (SIZE_T)(l->n - at) * sizeof t);
	l->i[at] = t;
	l->n++;
	if (l->cur >= at) l->cur++;
	if (l->caret >= at && l->n > 1) l->caret++;
	if (l->anchor >= at) l->anchor++;
	if (varies(w)) {
		MEASUREITEMSTRUCT m = { .CtlType = l->combo ? ODT_COMBOBOX : ODT_LISTBOX, .CtlID = (UINT)(l->combo ? GetDlgCtrlID(l->combo) : (int)w->id), .itemID = (UINT)at, .itemHeight = (UINT)l->lh, .itemData = t.data, .itemWidth = (UINT)rc_w(&w->c) };
		SendMessageW(owner(w, l), WM_MEASUREITEM, m.CtlID, (LPARAM)&m);
		if (at < l->n) l->i[at].h = max((int)(m.itemHeight & 0xffff), 1);
	}
	if (at >= l->top) { RECT r = place(w, l, at), c = { 0, 0, rc_w(&w->c), rc_h(&w->c) }, q; r.bottom = c.bottom; if (cols(w)) r = c; r.left = 0; if (rc_and(&q, &r, &c)) InvalidateRect(w->h, &q, FALSE); }
	bars(w, l);
	return at;
}
static int add(struct wnd *w, struct list *l, LPARAM what)
{
	if (!(w->style & LBS_SORT)) return insert(w, l, l->n, what);
	int lo = 0, hi = l->n;
	while (lo < hi) { int m = (lo + hi) / 2; if (compare(w, l, &l->i[m], m, (const WCHAR *)what, (ULONG_PTR)what, -1) <= 0) lo = m + 1; else hi = m; }
	return insert(w, l, lo, what);
}

static void item_gone(struct wnd *w, struct list *l, int i)
{
	struct item *t = &l->i[i];
	if (drawn(w) || t->data) {
		DELETEITEMSTRUCT d = { .CtlType = l->combo ? ODT_COMBOBOX : ODT_LISTBOX, .CtlID = (UINT)(l->combo ? GetDlgCtrlID(l->combo) : (int)w->id), .itemID = (UINT)i, .hwndItem = l->combo ? l->combo : w->h, .itemData = t->data };
		SendMessageW(owner(w, l), WM_DELETEITEM, d.CtlID, (LPARAM)&d);
	}
	mem_put(t->s);
	t->s = NULL;
}
static void clear(struct wnd *w, struct list *l)
{
	for (int i = l->n - 1; i >= 0; i--) if (drawn(w) || l->i[i].data || l->i[i].s) item_gone(w, l, i);
	mem_put(l->i);
	l->i = NULL;
	l->n = l->room = l->top = l->caret = 0;
	l->x = 0;
	l->cur = l->anchor = -1;
}
static LRESULT delete_(struct wnd *w, struct list *l, int i)
{
	if (i < 0 || i >= l->n) return LB_ERR;
	item_gone(w, l, i);
	memmove(l->i + i, l->i + i + 1, (SIZE_T)(l->n - i - 1) * sizeof *l->i);
	l->n--;
	if (l->cur == i) l->cur = -1; else if (l->cur > i) l->cur--;
	if (l->caret > i || (l->caret == l->n && l->caret)) l->caret--;
	if (l->anchor > i) l->anchor--;
	if (l->top > last_top(w, l)) l->top = last_top(w, l);
	InvalidateRect(w->h, NULL, FALSE);
	bars(w, l);
	return l->n;
}

static int find(struct wnd *w, struct list *l, int after, const WCHAR *s, BOOL whole)
{
	int n = s ? (int)wcslen(s) : 0;
	if (!l->n) return LB_ERR;
	if (after < -1 || after >= l->n) after = -1;
	if (!texts(w)) {
		for (int k = 1; k <= l->n; k++) { int i = (after + k) % l->n; if (w->style & LBS_SORT ? !compare(w, l, &l->i[i], i, NULL, (ULONG_PTR)s, -1) : l->i[i].data == (ULONG_PTR)s) return i; }
		return LB_ERR;
	}
	for (int k = 1; k <= l->n; k++) {
		int i = (after + k) % l->n;
		const WCHAR *t = l->i[i].s ? l->i[i].s : L"";
		int m = (int)wcslen(t);
		if (whole ? m == n && CompareStringW(l->loc, NORM_IGNORECASE, t, m, s, n) == CSTR_EQUAL : m >= n && CompareStringW(l->loc, NORM_IGNORECASE, t, n, s, n) == CSTR_EQUAL) return i;
	}
	return LB_ERR;
}

/* ---- choosing ----------------------------------------------------------------------------------------------------------------- */

static void caret_to(struct wnd *w, struct list *l, int i, BOOL see)
{
	int o = l->caret;
	if (i < 0) i = 0;
	l->caret = i;
	if (l->focus && o != i) { dirty(w, l, o); dirty(w, l, i); }
	if (see) show(w, l, i);
}
static void cur_set(struct wnd *w, struct list *l, int i)
{
	int o = l->cur;
	if (o == i) return;
	l->cur = i;
	dirty(w, l, o);
	dirty(w, l, i);
}
static void sel_set(struct wnd *w, struct list *l, int i, BOOL on) { if (i >= 0 && i < l->n && l->i[i].sel != on) { l->i[i].sel = on; dirty(w, l, i); } }
/* exactly these, or these in addition */
static void range(struct wnd *w, struct list *l, int a, int b, BOOL on, BOOL only)
{
	int lo = min(a, b), hi = max(a, b);
	for (int i = 0; i < l->n; i++) if (i >= lo && i <= hi) sel_set(w, l, i, on); else if (only) sel_set(w, l, i, FALSE);
}

static void choose(struct wnd *w, struct list *l, int i, BOOL shift, BOOL ctrl)
{
	if (i < 0 || i >= l->n || w->style & LBS_NOSEL) return;
	if (w->style & LBS_EXTENDEDSEL) {
		if (shift && l->anchor >= 0) range(w, l, l->anchor, i, l->i[l->anchor].sel || !ctrl, !ctrl);
		else if (ctrl) { sel_set(w, l, i, !l->i[i].sel); l->anchor = i; }
		else { range(w, l, i, i, TRUE, TRUE); l->anchor = i; }
	} else if (w->style & LBS_MULTIPLESEL) { sel_set(w, l, i, !l->i[i].sel); l->anchor = i; }
	else cur_set(w, l, i);
	caret_to(w, l, i, TRUE);
}

static BOOL key(struct wnd *w, struct list *l, WPARAM k)
{
	BOOL shift = GetKeyState(VK_SHIFT) < 0, ctrl = GetKeyState(VK_CONTROL) < 0;
	HWND h = w->h;
	int i = many(w) ? l->caret : l->cur >= 0 ? l->cur : -1, r = rows(w, l), to;
	if (w->style & LBS_WANTKEYBOARDINPUT) {
		LRESULT v = SendMessageW(owner(w, l), WM_VKEYTOITEM, MAKEWPARAM(k, l->caret), (LPARAM)h);
		if (!wnd_peek(h) || v == -2) return TRUE;
		if (v >= 0) { choose(w, l, (int)v, FALSE, FALSE); tell(w, l, LBN_SELCHANGE); return TRUE; }
	}
	switch (k) {
	case VK_UP: to = i - 1; if (i < 0) to = 0; break;
	case VK_DOWN: to = i + 1; break;
	case VK_LEFT: if (cols(w)) to = i - r; else if (l->extent) { SendMessageW(h, WM_HSCROLL, SB_LINEUP, 0); return TRUE; } else to = i - 1; break;
	case VK_RIGHT: if (cols(w)) to = i + r; else if (l->extent) { SendMessageW(h, WM_HSCROLL, SB_LINEDOWN, 0); return TRUE; } else to = i + 1; break;
	case VK_HOME: to = 0; break;
	case VK_END: to = l->n - 1; break;
	case VK_PRIOR: to = i > l->top ? l->top : i - max(page(w, l) - 1, 1); break;
	case VK_NEXT: { int b = l->top + page(w, l) - 1; to = i < b ? b : i + max(page(w, l) - 1, 1); break; }
	case VK_SPACE:
		if (!many(w)) { if (l->caret < l->n) { cur_set(w, l, l->caret); tell(w, l, LBN_SELCHANGE); } return TRUE; }
		if (w->style & LBS_EXTENDEDSEL && !ctrl && !shift) choose(w, l, l->caret, FALSE, FALSE); else choose(w, l, l->caret, shift, ctrl || w->style & LBS_MULTIPLESEL);
		tell(w, l, LBN_SELCHANGE);
		return TRUE;
	default: return FALSE;
	}
	if (!l->n) return TRUE;
	to = min(max(to, 0), l->n - 1);
	if (w->style & LBS_EXTENDEDSEL) {
		if (ctrl && !shift) { caret_to(w, l, to, TRUE); return TRUE; }
		choose(w, l, to, shift, FALSE);
	} else if (w->style & LBS_MULTIPLESEL) { caret_to(w, l, to, TRUE); return TRUE; }
	else { if (to == l->cur) { show(w, l, to); return TRUE; } choose(w, l, to, FALSE, FALSE); }
	tell(w, l, LBN_SELCHANGE);
	return TRUE;
}
static void letter(struct wnd *w, struct list *l, WCHAR c)
{
	if (c < ' ') return;
	if (w->style & LBS_WANTKEYBOARDINPUT) {
		HWND h = w->h;
		LRESULT v = SendMessageW(owner(w, l), WM_CHARTOITEM, MAKEWPARAM(c, l->caret), (LPARAM)h);
		if (!wnd_peek(h) || v == -2) return;
		if (v >= 0) { choose(w, l, (int)v, FALSE, FALSE); tell(w, l, LBN_SELCHANGE); return; }
	}
	if (!texts(w)) return;
	WCHAR s[2] = { c, 0 };
	int i = find(w, l, many(w) ? l->caret : l->cur, s, FALSE);
	if (i < 0 || (!many(w) && i == l->cur)) return;
	if (w->style & LBS_MULTIPLESEL) { caret_to(w, l, i, TRUE); return; }
	choose(w, l, i, FALSE, FALSE);
	tell(w, l, LBN_SELCHANGE);
}

static void mouse_end(struct wnd *w, struct list *l)
{
	if (!l->drag) return;
	l->drag = FALSE;
	timer_kill(w->h, DRAGTIMER, TRUE);
	if (!l->combo && w->q->in->capture == w) set_capture(NULL, 0);
}
static void pull(struct wnd *w, struct list *l, POINT p)
{
	BOOL out;
	int i = item_at(w, l, p, &out);
	RECT c = { 0, 0, rc_w(&w->c), rc_h(&w->c) };
	if (i < 0) return;
	if (out && !rc_has(&c, p)) {
		/* past the edge: one further, as the timer goes */
		if (p.y < 0 || (cols(w) && p.x < 0)) i = max(l->top - 1, 0); else if (p.y >= c.bottom) i = min(l->top + page(w, l), l->n - 1); else return;
	}
	if (w->style & LBS_MULTIPLESEL && !(w->style & LBS_EXTENDEDSEL)) return;
	if (i == l->caret && (many(w) || l->cur == i)) return;
	if (w->style & LBS_EXTENDEDSEL) { if (l->anchor < 0) l->anchor = i; range(w, l, l->anchor, i, l->i[l->anchor].sel, GetKeyState(VK_CONTROL) >= 0); }
	else if (!(w->style & LBS_NOSEL)) cur_set(w, l, i);
	caret_to(w, l, i, TRUE);
	l->moved = TRUE;
}

/* the list of a combo box follows the mouse; a click outside closes it */
static LRESULT combo_mouse(struct wnd *w, struct list *l, UINT m, POINT p)
{
	RECT c = { 0, 0, rc_w(&w->c), rc_h(&w->c) };
	HWND h = w->h;
	BOOL out, in = rc_has(&c, p);
	int i = item_at(w, l, p, &out);
	switch (m) {
	case WM_MOUSEMOVE:
		if (in && !out && i != l->cur) { cur_set(w, l, i); caret_to(w, l, i, FALSE); }
		else if (!in && l->drag) pull(w, l, p);
		return 0;
	case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {
		if (in) { l->drag = TRUE; timer_set(h, DRAGTIMER, 80, NULL, TRUE); if (!out) { cur_set(w, l, i); caret_to(w, l, i, FALSE); } return 0; }
		/* on our own scroll bar? */
		POINT s = p;
		ClientToScreen(h, &s);
		RECT f = wnd_screen(w), v = scroll_rect(w, SB_VERT);
		if (!rc_empty(&v)) { v = rc_move(v, f.left, f.top); if (rc_has(&v, s)) { l->freeze = TRUE; scroll_track(w, SB_VERT, s); if (wnd_peek(h)) { l->freeze = FALSE; if (IsWindowVisible(h)) set_capture(w, 0); } return 0; } }
		combo_close(l->combo, FALSE, TRUE);
		return 0;
	}
	case WM_LBUTTONUP:
		timer_kill(h, DRAGTIMER, TRUE);
		if (in && !out) { l->drag = FALSE; cur_set(w, l, i); combo_close(l->combo, TRUE, TRUE); }
		l->drag = FALSE;
		return 0;
	case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: if (!in) combo_close(l->combo, FALSE, TRUE); return 0;
	}
	return 0;
}

static void fit_height(struct wnd *w, struct list *l)
{
	/* only whole items are shown, unless it was told otherwise */
	if (w->style & (LBS_NOINTEGRALHEIGHT | LBS_OWNERDRAWVARIABLE) || l->freeze || !l->lh || l->combo) return;
	int over = rc_h(&w->c) % l->lh;
	if (!over || rc_h(&w->c) < l->lh) return;
	l->freeze = TRUE;
	SetWindowPos(w->h, NULL, 0, 0, rc_w(&w->r), rc_h(&w->r) - over, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
	l->freeze = FALSE;
}

LRESULT dir_fill(HWND, UINT attr, const WCHAR *spec);

/* ---- the window ---------------------------------------------------------------------------------------------------------------- */

static LRESULT CALLBACK list_proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct wnd *w = wnd_peek(h);
	if (!w) return 0;
	struct list *l = w->ctl;
	POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
	int i = (int)wp;
	if (!l && m != WM_NCCREATE) return DefWindowProcW(h, m, wp, lp);
	switch (m) {
	case WM_NCCREATE: {
		const CREATESTRUCTW *c = (const CREATESTRUCTW *)lp;
		if (!(l = mem_get(sizeof *l))) return FALSE;
		w->ctl = l;
		l->cur = l->anchor = -1;
		l->loc = GetThreadLocale();
		if (w->style & LBS_COMBOBOX) l->combo = c->lpCreateParams;
		if (w->style & LBS_OWNERDRAWVARIABLE && cols(w)) w->style &= ~(DWORD)LBS_OWNERDRAWVARIABLE;
		l->vsb = (w->style & WS_VSCROLL) != 0;
		/* the bar comes when there is something to scroll */
		if (!(w->style & LBS_DISABLENOSCROLL)) w->style &= ~(DWORD)WS_VSCROLL;
		return DefWindowProcW(h, m, wp, 0);
	}
	case WM_CREATE:
		font_new(w, l, NULL);
		if (drawn(w)) {
			l->lh = 16;
			if (!varies(w)) {
				MEASUREITEMSTRUCT s = { .CtlType = l->combo ? ODT_COMBOBOX : ODT_LISTBOX, .CtlID = (UINT)(l->combo ? GetDlgCtrlID(l->combo) : (int)w->id), .itemHeight = (UINT)l->lh, .itemWidth = (UINT)rc_w(&w->c) };
				SendMessageW(owner(w, l), WM_MEASUREITEM, s.CtlID, (LPARAM)&s);
				l->lh = max((int)(s.itemHeight & 0xffff), 1);
			}
		}
		fit_height(w, l);
		return 0;
	case WM_DESTROY: clear(w, l); return 0;
	case WM_NCDESTROY: w->ctl = NULL; for (i = 0; i < l->n; i++) mem_put(l->i[i].s); mem_put(l->i); mem_put(l->tabs); mem_put(l); return 0;
	case WM_GETDLGCODE: return DLGC_WANTARROWS | DLGC_WANTCHARS;
	case WM_ERASEBKGND: return 1;
	case WM_PAINT: case WM_PRINTCLIENT: {
		PAINTSTRUCT s = { .rcPaint = { 0, 0, rc_w(&w->c), rc_h(&w->c) } };
		HDC dc = wp ? (HDC)wp : BeginPaint(h, &s);
		if (dc) paint(w, l, dc, &s.rcPaint);
		if (!wp) EndPaint(h, &s);
		return 0;
	}
	case WM_SIZE:
		fit_height(w, l);
		if (l->top > last_top(w, l)) l->top = last_top(w, l);
		bars(w, l);
		InvalidateRect(h, NULL, FALSE);
		return 0;
	case WM_SETFONT: font_new(w, l, (HFONT)wp); fit_height(w, l); if (lp) InvalidateRect(h, NULL, FALSE); return 0;
	case WM_GETFONT: return (LRESULT)l->font;
	case WM_ENABLE: InvalidateRect(h, NULL, FALSE); return 0;
	case WM_SETREDRAW: { LRESULT r = DefWindowProcW(h, m, wp, lp); if (wp) { bars(w, l); InvalidateRect(h, NULL, FALSE); } return r; }
	case WM_SETFOCUS: l->focus = TRUE; if (l->n) dirty(w, l, l->caret); else InvalidateRect(h, NULL, FALSE); tell(w, l, LBN_SETFOCUS); return 0;
	case WM_KILLFOCUS: l->focus = FALSE; if (l->n) dirty(w, l, l->caret); else InvalidateRect(h, NULL, FALSE); mouse_end(w, l); tell(w, l, LBN_KILLFOCUS); return 0;
	case WM_KEYDOWN: if (key(w, l, wp)) return 0; break;
	case WM_CHAR: letter(w, l, (WCHAR)wp); return 0;
	case WM_NCHITTEST: if (l->combo) return DefWindowProcW(h, m, wp, lp); break;
	case WM_MOUSEACTIVATE: if (l->combo && !(w->style & WS_CHILD)) return MA_NOACTIVATE; break;
	case WM_LBUTTONDOWN: {
		BOOL out;
		if (l->combo && w->style & WS_POPUP) return combo_mouse(w, l, m, p);
		if (w->q->in->focus != w) SetFocus(h);
		if (!wnd_peek(h)) return 0;
		i = item_at(w, l, p, &out);
		l->drag = TRUE;
		l->moved = FALSE;
		l->before = l->cur;
		set_capture(w, 0);
		if (!out && i >= 0) { choose(w, l, i, (wp & MK_SHIFT) != 0, (wp & MK_CONTROL) != 0); l->moved = TRUE; }
		timer_set(h, DRAGTIMER, 80, NULL, TRUE);
		return 0;
	}
	case WM_LBUTTONDBLCLK: {
		if (l->combo && w->style & WS_POPUP) return combo_mouse(w, l, m, p);
		BOOL out;
		i = item_at(w, l, p, &out);
		if (!out && i >= 0) { if (!many(w)) cur_set(w, l, i); else if (w->style & LBS_MULTIPLESEL && !(w->style & LBS_EXTENDEDSEL)) sel_set(w, l, i, !l->i[i].sel); tell(w, l, LBN_DBLCLK); }
		return 0;
	}
	case WM_MOUSEMOVE:
		if (l->combo && w->style & WS_POPUP) return combo_mouse(w, l, m, p);
		if (l->drag) pull(w, l, p);
		return 0;
	case WM_RBUTTONDOWN: case WM_MBUTTONDOWN: if (l->combo && w->style & WS_POPUP) return combo_mouse(w, l, m, p); break;
	case WM_SYSTIMER:
		if (wp != DRAGTIMER) break;
		GetCursorPos(&p);
		ScreenToClient(h, &p);
		{ RECT c = { 0, 0, rc_w(&w->c), rc_h(&w->c) }; if (l->drag && !rc_has(&c, p)) pull(w, l, p); else if (!l->drag) timer_kill(h, DRAGTIMER, TRUE); }
		return 0;
	case WM_LBUTTONUP:
		if (l->combo && w->style & WS_POPUP) return combo_mouse(w, l, m, p);
		if (!l->drag) return 0;
		mouse_end(w, l);
		if (l->moved) tell(w, l, LBN_SELCHANGE);
		return 0;
	case WM_CAPTURECHANGED: if (l->combo && w->style & WS_POPUP) { if (!l->freeze && IsWindowVisible(h)) combo_close(l->combo, FALSE, TRUE); return 0; } l->drag = FALSE; timer_kill(h, DRAGTIMER, TRUE); return 0;
	case WM_MOUSEWHEEL: {
		UINT n = 3;
		if (cols(w) || (l->n <= page(w, l) && !l->combo)) break;
		SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &n, 0);
		top_set(w, l, l->top - (short)HIWORD(wp) * (int)(n == WHEEL_PAGESCROLL ? (UINT)page(w, l) : n) / WHEEL_DELTA);
		return 0;
	}
	case WM_VSCROLL: case WM_HSCROLL: {
		SCROLLINFO s = { .cbSize = sizeof s, .fMask = SIF_TRACKPOS };
		BOOL side = m == WM_HSCROLL && !cols(w);
		if (m == WM_VSCROLL && cols(w)) return 0;
		int unit = cols(w) ? rows(w, l) : 1, t = side ? l->x : l->top, pg = side ? rc_w(&w->c) : max(page(w, l) - 1, 1), one = side ? 8 : unit;
		switch (LOWORD(wp)) {
		case SB_LINEUP: t -= one; break;
		case SB_LINEDOWN: t += one; break;
		case SB_PAGEUP: t -= pg; break;
		case SB_PAGEDOWN: t += pg; break;
		case SB_TOP: t = 0; break;
		case SB_BOTTOM: t = side ? l->extent : l->n; break;
		case SB_THUMBTRACK: case SB_THUMBPOSITION: GetScrollInfo(h, m == WM_VSCROLL ? SB_VERT : SB_HORZ, &s); t = s.nTrackPos * (cols(w) ? unit : 1); break;
		default: return 0;
		}
		if (!side) { top_set(w, l, t); return 0; }
		t = min(max(t, 0), max(l->extent - rc_w(&w->c), 0));
		if (t != l->x) { l->x = t; bars(w, l); InvalidateRect(h, NULL, FALSE); }
		return 0;
	}

	case LB_ADDSTRING: return add(w, l, lp);
	case LB_ADDFILE: return add(w, l, lp);
	case LB_INSERTSTRING: if (i == -1) i = l->n; return i < 0 || i > l->n ? LB_ERR : insert(w, l, i, lp);
	case LB_DELETESTRING: return delete_(w, l, i);
	case LB_RESETCONTENT: clear(w, l); bars(w, l); InvalidateRect(h, NULL, FALSE); return 0;
	case LB_GETCOUNT: return l->n;
	case LB_SETCOUNT: {
		if (!(w->style & LBS_NODATA)) return LB_ERR;
		if (i < 0) return LB_ERR;
		if (i > l->room) { struct item *q = mem_grow(l->i, (SIZE_T)i * sizeof *q); if (!q) return LB_ERRSPACE; l->i = q; l->room = i; }
		for (int k = l->n; k < i; k++) l->i[k] = (struct item){ .h = l->lh };
		l->n = i;
		if (l->cur >= i) l->cur = -1;
		if (l->caret >= i) l->caret = max(i - 1, 0);
		if (l->top > last_top(w, l)) l->top = last_top(w, l);
		bars(w, l);
		InvalidateRect(h, NULL, FALSE);
		return 0;
	}
	case LB_INITSTORAGE: return max(l->room, l->n + i);
	case LB_GETTEXTLEN: if (i < 0 || i >= l->n) return LB_ERR; return texts(w) ? (LRESULT)wcslen(l->i[i].s ? l->i[i].s : L"") : (LRESULT)sizeof(ULONG_PTR);
	case LB_GETTEXT:
		if (i < 0 || i >= l->n || !lp) return LB_ERR;
		if (!texts(w)) { *(ULONG_PTR *)lp = l->i[i].data; return sizeof(ULONG_PTR); }
		wcscpy((WCHAR *)lp, l->i[i].s ? l->i[i].s : L"");
		return (LRESULT)wcslen((WCHAR *)lp);
	case LB_GETITEMDATA: if (i < 0 || i >= l->n) { SetLastError(ERROR_INVALID_INDEX); return LB_ERR; } return (LRESULT)l->i[i].data;
	case LB_SETITEMDATA: if (i == -1) { for (int k = 0; k < l->n; k++) l->i[k].data = (ULONG_PTR)lp; return 0; } if (i < 0 || i >= l->n) return LB_ERR; l->i[i].data = (ULONG_PTR)lp; return 0;
	case LB_FINDSTRING: return find(w, l, i, (const WCHAR *)lp, FALSE);
	case LB_FINDSTRINGEXACT: return find(w, l, i, (const WCHAR *)lp, TRUE);
	case LB_SELECTSTRING: { int k = find(w, l, i, (const WCHAR *)lp, FALSE); if (k < 0) return LB_ERR; if (many(w)) return LB_ERR; cur_set(w, l, k); caret_to(w, l, k, TRUE); return k; }
	case LB_SETCURSEL:
		if (many(w)) return LB_ERR;
		if (i < -1 || i >= l->n) { cur_set(w, l, -1); return LB_ERR; }
		cur_set(w, l, i);
		if (i >= 0) caret_to(w, l, i, TRUE);
		return i < 0 ? LB_ERR : i;
	case LB_GETCURSEL: return many(w) ? l->n ? l->caret : LB_ERR : l->cur;
	case LB_GETSEL: if (i < 0 || i >= l->n) return LB_ERR; return many(w) ? l->i[i].sel : i == l->cur;
	case LB_SETSEL: {
		int k = (int)lp;
		if (!many(w)) return LB_ERR;
		if (k == -1) { range(w, l, 0, l->n - 1, wp != 0, FALSE); return 0; }
		if (k < 0 || k >= l->n) return LB_ERR;
		sel_set(w, l, k, wp != 0);
		if (wp) { l->anchor = k; caret_to(w, l, k, TRUE); }
		return 0;
	}
	case LB_SELITEMRANGE: if (!many(w)) return LB_ERR; range(w, l, LOWORD(lp), min((int)HIWORD(lp), l->n - 1), wp != 0, FALSE); return 0;
	case LB_SELITEMRANGEEX: { int a = (int)wp, b = (int)lp; if (!many(w)) return LB_ERR; if (a <= b) range(w, l, a, b, TRUE, FALSE); else range(w, l, b, a, FALSE, FALSE); return 0; }
	case LB_GETSELCOUNT: { int k = 0; if (!many(w)) return LB_ERR; for (i = 0; i < l->n; i++) k += l->i[i].sel; return k; }
	case LB_GETSELITEMS: { int k = 0; if (!many(w)) return LB_ERR; for (i = 0; i < l->n && k < (int)wp; i++) if (l->i[i].sel) ((int *)lp)[k++] = i; return k; }
	case LB_GETTOPINDEX: return l->top;
	case LB_SETTOPINDEX: if (i < 0 || (i >= l->n && i)) return LB_ERR; top_set(w, l, i); return 0;
	case LB_GETANCHORINDEX: return l->anchor;
	case LB_SETANCHORINDEX: if (i < -1 || i >= l->n) return LB_ERR; l->anchor = i; return 0;
	case LB_GETCARETINDEX: return l->n ? l->caret : many(w) ? 0 : -1;
	case LB_SETCARETINDEX: if (i < 0 || i >= l->n) return LB_ERR; caret_to(w, l, i, TRUE); return 0;
	case LB_GETITEMRECT: if (i < 0 || i >= max(l->n, 1)) return LB_ERR; *(RECT *)lp = place(w, l, i); return 1;
	case LB_GETITEMHEIGHT: if (varies(w)) return i < 0 || i >= l->n ? LB_ERR : l->i[i].h; return l->lh;
	case LB_SETITEMHEIGHT:
		if (LOWORD(lp) < 1 || LOWORD(lp) > 255) return LB_ERR;
		if (varies(w)) { if (i < 0 || i >= l->n) return LB_ERR; l->i[i].h = LOWORD(lp); } else { l->lh = LOWORD(lp); fit_height(w, l); }
		bars(w, l);
		InvalidateRect(h, NULL, FALSE);
		return 0;
	case LB_ITEMFROMPOINT: { BOOL out; i = item_at(w, l, p, &out); return MAKELONG(i, out); }
	case LB_SETCOLUMNWIDTH: if (i > 0) { l->colw = i; bars(w, l); InvalidateRect(h, NULL, FALSE); } return 0;
	case LB_GETHORIZONTALEXTENT: return l->extent;
	case LB_SETHORIZONTALEXTENT: if (w->style & WS_HSCROLL || l->extent) { l->extent = max(i, 0); l->x = min(l->x, max(l->extent - rc_w(&w->c), 0)); if (!l->extent) ShowScrollBar(h, SB_HORZ, FALSE); bars(w, l); InvalidateRect(h, NULL, FALSE); } return 0;
	case LB_SETTABSTOPS:
		if (!(w->style & LBS_USETABSTOPS)) return FALSE;
		mem_put(l->tabs);
		l->tabs = NULL;
		l->ntabs = 0;
		if (i > 0 && lp && (l->tabs = mem_raw((SIZE_T)i * sizeof(int)))) { memcpy(l->tabs, (const void *)lp, (SIZE_T)i * sizeof(int)); l->ntabs = i; }
		InvalidateRect(h, NULL, FALSE);
		return TRUE;
	case LB_GETLOCALE: return l->loc;
	case LB_SETLOCALE: { LCID o = l->loc; if (!IsValidLocale((LCID)wp, LCID_INSTALLED)) return LB_ERR; l->loc = (LCID)wp; return o; }
	case LB_GETLISTBOXINFO: return rows(w, l);
	case LB_DIR: return dir_fill(h, (UINT)wp, (const WCHAR *)lp);
	}
	return DefWindowProcW(h, m, wp, lp);
}

EXPORT DWORD WINAPI GetListBoxInfo(HWND h) { struct wnd *w = wnd_get(h); return w ? (DWORD)SendMessageW(h, LB_GETLISTBOXINFO, 0, 0) : 0; }

void lists_register(void)
{
	class_system(L"ListBox", CS_DBLCLKS | CS_PARENTDC, list_proc, sizeof(void *), (HCURSOR)(ULONG_PTR)32512, NULL);
	class_system(L"ComboLBox", CS_DBLCLKS | CS_SAVEBITS | CS_DROPSHADOW, list_proc, sizeof(void *), (HCURSOR)(ULONG_PTR)32512, NULL);
}

/* ---- files of a directory in a list ------------------------------------------------------------------------------------------- */

LRESULT dir_fill(HWND h, UINT attr, const WCHAR *spec)
{
	WIN32_FIND_DATAW f;
	LRESULT last = -1;
	WCHAR cls[16];
	GetClassNameW(h, cls, COUNT(cls));
	UINT msg = !_wcsicmp(cls, L"ComboBox") ? CB_ADDSTRING : LB_ADDSTRING;
	if (!(attr & DDL_EXCLUSIVE) || attr & (DDL_READONLY | DDL_HIDDEN | DDL_SYSTEM | DDL_ARCHIVE)) {
		HANDLE d = FindFirstFileW(spec, &f);
		if (d != INVALID_HANDLE_VALUE) {
			do {
				DWORD a = f.dwFileAttributes;
				if (a & FILE_ATTRIBUTE_DIRECTORY) continue;
				if (a & FILE_ATTRIBUTE_HIDDEN && !(attr & DDL_HIDDEN)) continue;
				if (a & FILE_ATTRIBUTE_SYSTEM && !(attr & DDL_SYSTEM)) continue;
				if (a & FILE_ATTRIBUTE_READONLY && !(attr & DDL_READONLY)) continue;
				last = SendMessageW(h, msg, 0, (LPARAM)f.cFileName);
			} while (FindNextFileW(d, &f));
			FindClose(d);
		}
	}
	if (attr & DDL_DIRECTORY) {
		WCHAR all[MAX_PATH], b[MAX_PATH + 4];
		wcs_copy(all, spec, COUNT(all));
		WCHAR *s = wcsrchr(all, '\\');
		if (!s) s = wcsrchr(all, ':');
		wcs_copy(s ? s + 1 : all, L"*", 2);
		HANDLE d = FindFirstFileW(all, &f);
		if (d != INVALID_HANDLE_VALUE) {
			do {
				if (!(f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || !wcscmp(f.cFileName, L".")) continue;
				b[0] = '[';
				wcs_copy(b + 1, f.cFileName, MAX_PATH);
				wcscat(b, L"]");
				last = SendMessageW(h, msg, 0, (LPARAM)b);
			} while (FindNextFileW(d, &f));
			FindClose(d);
		}
	}
	if (attr & DDL_DRIVES) {
		DWORD m = GetLogicalDrives();
		for (int i = 0; i < 26; i++) if (m >> i & 1) { WCHAR b[6] = { '[', '-', (WCHAR)('a' + i), '-', ']', 0 }; last = SendMessageW(h, msg, 0, (LPARAM)b); }
	}
	return last;
}

/* "C:\dir\*.txt" as the program gave it: go to the directory, keep the pattern */
static int dir_list(HWND dlg, WCHAR *path, int list, int text, UINT type, BOOL combo)
{
	WCHAR here[MAX_PATH], spec[MAX_PATH];
	HWND h = list ? GetDlgItem(dlg, list) : NULL;
	wcs_copy(spec, path && *path ? path : L"*.*", COUNT(spec));
	WCHAR *s = wcsrchr(spec, '\\');
	DWORD a = GetFileAttributesW(spec);
	if (a != INVALID_FILE_ATTRIBUTES && a & FILE_ATTRIBUTE_DIRECTORY && !wcschr(spec, '*') && !wcschr(spec, '?')) { if (!SetCurrentDirectoryW(spec)) return 0; wcs_copy(spec, L"*.*", COUNT(spec)); }
	else if (s) {
		WCHAR dir[MAX_PATH];
		wcs_copy(dir, spec, COUNT(dir));
		dir[s - spec + (s == spec || s[-1] == ':')] = 0;
		if (!SetCurrentDirectoryW(dir)) return 0;
		memmove(spec, s + 1, (wcslen(s + 1) + 1) * 2);
		if (!*spec) wcs_copy(spec, L"*.*", COUNT(spec));
	} else if (spec[0] && spec[1] == ':') { WCHAR d[3] = { spec[0], ':', 0 }; if (!SetCurrentDirectoryW(d)) return 0; memmove(spec, spec + 2, (wcslen(spec + 2) + 1) * 2); if (!*spec) wcs_copy(spec, L"*.*", COUNT(spec)); }
	if (h) {
		SendMessageW(h, combo ? CB_RESETCONTENT : LB_RESETCONTENT, 0, 0);
		dir_fill(h, type & ~(UINT)(DDL_DIRECTORY | DDL_DRIVES), spec);
		if (type & (DDL_DIRECTORY | DDL_DRIVES)) dir_fill(h, (type & (DDL_DIRECTORY | DDL_DRIVES)) | DDL_EXCLUSIVE, L"*.*");
	}
	if (text) { GetCurrentDirectoryW(COUNT(here), here); SetDlgItemTextW(dlg, text, here); }
	if (path && *path) wcscpy(path, spec);
	return 1;
}
static BOOL dir_chosen(HWND dlg, WCHAR *b, int n, int id, BOOL combo)
{
	HWND h = GetDlgItem(dlg, id);
	WCHAR s[MAX_PATH + 4];
	LRESULT i = SendMessageW(h, combo ? CB_GETCURSEL : LB_GETCURSEL, 0, 0);
	if (n > 0) b[0] = 0;
	if (i < 0 || SendMessageW(h, combo ? CB_GETLBTEXTLEN : LB_GETTEXTLEN, i, 0) >= MAX_PATH) return FALSE;
	SendMessageW(h, combo ? CB_GETLBTEXT : LB_GETTEXT, i, (LPARAM)s);
	if (*s != '[') { wcs_copy(b, s, n); if (!wcschr(s, '.') && (int)wcslen(s) + 1 < n) wcscat(b, L"."); return FALSE; }
	int k = (int)wcslen(s);
	s[k - 1] = 0;
	if (s[1] == '-') { WCHAR d[3] = { s[2], ':', 0 }; wcs_copy(b, d, n); return TRUE; }
	wcs_copy(b, s + 1, n);
	if (k < n) wcscat(b, L"\\");
	return TRUE;
}
static int dir_list_a(HWND d, LPSTR p, int l, int t, UINT ty, BOOL combo)
{
	WCHAR w[MAX_PATH] = { 0 };
	if (p) MultiByteToWideChar(CP_ACP, 0, p, -1, w, COUNT(w));
	int r = dir_list(d, w, l, t, ty, combo);
	if (r && p && *p) WideCharToMultiByte(CP_ACP, 0, w, -1, p, MAX_PATH, NULL, NULL);
	return r;
}
static BOOL dir_chosen_a(HWND d, LPSTR b, int n, int id, BOOL combo)
{
	WCHAR w[MAX_PATH];
	BOOL r = dir_chosen(d, w, COUNT(w), id, combo);
	if (n > 0) { b[0] = 0; WideCharToMultiByte(CP_ACP, 0, w, -1, b, n, NULL, NULL); b[n - 1] = 0; }
	return r;
}
EXPORT int WINAPI DlgDirListW(HWND d, LPWSTR p, int l, int t, UINT ty) { return dir_list(d, p, l, t, ty, FALSE); }
EXPORT int WINAPI DlgDirListA(HWND d, LPSTR p, int l, int t, UINT ty) { return dir_list_a(d, p, l, t, ty, FALSE); }
EXPORT int WINAPI DlgDirListComboBoxW(HWND d, LPWSTR p, int l, int t, UINT ty) { return dir_list(d, p, l, t, ty, TRUE); }
EXPORT int WINAPI DlgDirListComboBoxA(HWND d, LPSTR p, int l, int t, UINT ty) { return dir_list_a(d, p, l, t, ty, TRUE); }
EXPORT WINBOOL WINAPI DlgDirSelectExW(HWND d, LPWSTR b, int n, int id) { return dir_chosen(d, b, n, id, FALSE); }
EXPORT WINBOOL WINAPI DlgDirSelectExA(HWND d, LPSTR b, int n, int id) { return dir_chosen_a(d, b, n, id, FALSE); }
EXPORT WINBOOL WINAPI DlgDirSelectComboBoxExW(HWND d, LPWSTR b, int n, int id) { return dir_chosen(d, b, n, id, TRUE); }
EXPORT WINBOOL WINAPI DlgDirSelectComboBoxExA(HWND d, LPSTR b, int n, int id) { return dir_chosen_a(d, b, n, id, TRUE); }
