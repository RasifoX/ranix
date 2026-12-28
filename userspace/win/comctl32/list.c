/* SPDX-License-Identifier: EUPL-1.2 */
/* list.c: many items, as lines with columns, as a list, or as pictures with names */
#include "cc.h"

struct cell { WCHAR *text; int image; };
struct item { struct cell *c; int nc; UINT state; LPARAM data; int indent; POINT pos; };
struct list {
	struct base b;
	struct item *v;                         /* NULL when the owner keeps the data */
	BYTE *vsel;                             /* then: LVIS_* of each */
	int n, room, focus, mark, hot, top_, x;
	HWND head, edit;
	HIMAGELIST il, small, state;
	BOOL ownstate, quiet, hasfocus, free_, cdsub;
	COLORREF bk, fg, tbk;
	DWORD ex;
	int h, sx, sy;                          /* height of a line; distance of icons */
	int colw;                               /* of LVS_LIST */
	int edited;
	LONG moved;                             /* counts what gives lines other numbers */
	RECT band; BOOL banding;
	WCHAR find[64]; DWORD findtime;
	int sortcol;
	HWND tip;
	UINT cb;                                /* state bits the owner keeps */
	WCHAR *empty;
};
enum { REPORT = LVS_REPORT, LIST = LVS_LIST, ICON = LVS_ICON, SMALL = LVS_SMALLICON };
static int mode(const struct list *t) { return (int)(style_of(t->b.h) & LVS_TYPEMASK); }
static BOOL owned(const struct list *t) { return (style_of(t->b.h) & LVS_OWNERDATA) != 0; }
static int cols(const struct list *t) { return t->head ? (int)SendMessageW(t->head, HDM_GETITEMCOUNT, 0, 0) : 0; }
static RECT col_rect(const struct list *t, int i) { RECT r = { 0, 0, 0, 0 }; if (t->head) SendMessageW(t->head, HDM_GETITEMRECT, (WPARAM)i, (LPARAM)&r); return r; }
static int head_h(const struct list *t) { RECT r; if (!t->head || mode(t) != REPORT || style_of(t->b.h) & LVS_NOCOLUMNHEADER) return 0; GetWindowRect(t->head, &r); return rc_h(&r); }
static RECT area(const struct list *t) { RECT r; GetClientRect(t->b.h, &r); r.top += head_h(t); return r; }
static UINT state_get(const struct list *t, int i) { return i < 0 || i >= t->n ? 0 : t->v ? t->v[i].state : t->vsel ? t->vsel[i] : 0; }

static LRESULT tell(struct list *t, UINT code, int i, int sub, UINT now, UINT was, UINT changed, POINT p)
{
	NMLISTVIEW n = { .iItem = i, .iSubItem = sub, .uNewState = now, .uOldState = was, .uChanged = changed, .ptAction = p, .lParam = t->v && i >= 0 && i < t->n ? t->v[i].data : 0 };
	return notify(&t->b, code, &n);
}

/* ---- what an item shows ---------------------------------------------------------------------------------------------------------- */

static void ask(struct list *t, int i, int sub, UINT mask, NMLVDISPINFOW *d, WCHAR *buf, int max)
{
	*d = (NMLVDISPINFOW){ .item = { .mask = mask, .iItem = i, .iSubItem = sub, .pszText = buf, .cchTextMax = max, .iImage = 0, .stateMask = mask & LVIF_STATE ? t->cb | LVIS_STATEIMAGEMASK : 0, .lParam = t->v ? t->v[i].data : 0 } };
	if (buf && max) *buf = 0;
	if (t->b.ansi && mask & LVIF_TEXT) {
		char a[1024] = "";
		d->item.pszText = (LPWSTR)a;
		d->item.cchTextMax = COUNT(a);
		notify(&t->b, LVN_GETDISPINFOA, d);
		if (d->item.pszText && !IS_CB(d->item.pszText)) MultiByteToWideChar(CP_ACP, 0, (char *)d->item.pszText, -1, buf, max);
		d->item.pszText = buf;
	} else notify(&t->b, t->b.ansi ? LVN_GETDISPINFOA : LVN_GETDISPINFOW, d);
}
static const struct cell *cell(const struct list *t, int i, int sub) { return t->v && i < t->n && sub < t->v[i].nc ? &t->v[i].c[sub] : NULL; }
static const WCHAR *text_of(struct list *t, int i, int sub, WCHAR *buf, int max)
{
	NMLVDISPINFOW d;
	const struct cell *c = cell(t, i, sub);
	/* an item that asks for its text is also asked for the columns nobody gave a text */
	if (sub && !(c && c->text)) { const struct cell *f = cell(t, i, 0); if (f && IS_CB(f->text)) c = f; }
	if (t->v && !(c && IS_CB(c->text))) return c ? txt(c->text) : L"";
	ask(t, i, sub, LVIF_TEXT, &d, buf, max);
	return d.item.pszText ? d.item.pszText : L"";
}
static int image_of(struct list *t, int i, int sub)
{
	NMLVDISPINFOW d;
	WCHAR b[4];
	const struct cell *c = cell(t, i, sub);
	if (t->v && !(c && c->image == I_IMAGECALLBACK)) return c ? c->image : sub ? -1 : 0;
	if (sub && !(t->ex & LVS_EX_SUBITEMIMAGES)) return -1;
	ask(t, i, sub, LVIF_IMAGE, &d, b, 0);
	return d.item.iImage;
}
static UINT full_state(struct list *t, int i)
{
	UINT s = state_get(t, i);
	if (t->cb) { NMLVDISPINFOW d; WCHAR b[4]; ask(t, i, 0, LVIF_STATE, &d, b, 0); s = (s & ~t->cb) | (d.item.state & t->cb); }
	return s;
}

/* ---- places ------------------------------------------------------------------------------------------------------------------------- */

static void measure(struct list *t)
{
	HFONT f = font_of(&t->b);
	int k = font_height(f) + scale(4);
	if (t->small) k = max(k, (int)il_size(t->small).cy + scale(1));
	if (t->state && t->ex & LVS_EX_CHECKBOXES) k = max(k, (int)il_size(t->state).cy);
	if (style_of(t->b.h) & LVS_OWNERDRAWFIXED && mode(t) == REPORT) { MEASUREITEMSTRUCT m = { .CtlType = ODT_LISTVIEW, .CtlID = (UINT)GetWindowLongPtrW(t->b.h, GWLP_ID), .itemHeight = (UINT)k }; SendMessageW(GetParent(t->b.h), WM_MEASUREITEM, m.CtlID, (LPARAM)&m); k = (int)m.itemHeight; }
	t->h = max(k, 1);
	SIZE z = t->il ? il_size(t->il) : (SIZE){ GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON) };
	if (!t->sx) t->sx = max((int)z.cx + scale(43), scale(75));
	if (!t->sy) t->sy = z.cy + scale(43);
	if (!t->colw) t->colw = scale(120);
}
static int page(const struct list *t) { RECT r = area(t); return max(rc_h(&r) / t->h, 1); }
static int across(const struct list *t) { RECT r = area(t); return max(rc_w(&r) / (mode(t) == ICON ? t->sx : t->colw), 1); }
static int icon_x0(const struct list *t) { UNUSED(t); return 0; }
/* the whole place of an item */
static RECT item_rect(const struct list *t, int i)
{
	RECT a = area(t);
	switch (mode(t)) {
	case REPORT: { int w = 0, n = cols(t); for (int k = 0; k < n; k++) w = max(w, (int)col_rect(t, k).right); int y = a.top + (i - t->top_) * t->h; return (RECT){ -t->x, y, w - t->x, y + t->h }; }
	case LIST: { int p = page(t), c = i / p - t->top_ / p; return (RECT){ c * t->colw, a.top + i % p * t->h, (c + 1) * t->colw, a.top + (i % p + 1) * t->h }; }
	case SMALL: { int k = across(t), y = a.top + (i / k) * t->h - t->top_; return (RECT){ i % k * t->colw, y, (i % k + 1) * t->colw, y + t->h }; }
	}
	int k = across(t), x = icon_x0(t) + i % k * t->sx, y = a.top + i / k * t->sy - t->top_;
	if (t->free_ && t->v) { x = t->v[i].pos.x - t->x; y = t->v[i].pos.y - t->top_; }
	return (RECT){ x, y, x + t->sx, y + t->sy };
}
static int checks(const struct list *t, int i) { return t->state && (t->ex & LVS_EX_CHECKBOXES || state_get(t, i) & LVIS_STATEIMAGEMASK || t->cb & LVIS_STATEIMAGEMASK) ? (int)il_size(t->state).cx + scale(2) : 0; }
/* LVIR_*: picture, name, both, all */
static RECT part_rect(struct list *t, int i, int what)
{
	RECT r = item_rect(t, i);
	int m = mode(t);
	WCHAR b[1024];
	if (m == ICON) {
		SIZE z = t->il ? il_size(t->il) : (SIZE){ GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON) };
		RECT pic = { r.left + (t->sx - z.cx) / 2, r.top + scale(4), 0, 0 };
		pic.right = pic.left + z.cx; pic.bottom = pic.top + z.cy;
		if (what == LVIR_ICON) { InflateRect(&pic, scale(4), scale(2)); return pic; }
		RECT q = { 0, 0, t->sx - scale(8), 0 };
		HDC dc = CreateCompatibleDC(NULL);
		HGDIOBJ o = SelectObject(dc, font_of(&t->b));
		DrawTextW(dc, text_of(t, i, 0, b, COUNT(b)), -1, &q, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX | DT_CENTER);
		SelectObject(dc, o);
		DeleteDC(dc);
		int w = min((int)q.right + scale(4), t->sx - scale(2)), hh = min((int)q.bottom, r.bottom - pic.bottom - scale(3));
		RECT l = { r.left + (t->sx - w) / 2, pic.bottom + scale(3), 0, 0 };
		l.right = l.left + w; l.bottom = l.top + max(hh, font_height(font_of(&t->b)));
		if (what == LVIR_LABEL) return l;
		return (RECT){ min(l.left, pic.left), pic.top, max(l.right, pic.right), l.bottom };
	}
	RECT col = m == REPORT ? col_rect(t, 0) : r;
	if (m == REPORT) { col.left -= t->x; col.right -= t->x; }
	int x = col.left + scale(m == REPORT ? 4 : 2) + checks(t, i), iw = il_size(t->small).cx;
	if (t->v) x += t->v[i].indent * iw;
	RECT pic = { x, r.top, x + iw, r.bottom };
	if (what == LVIR_ICON) return pic;
	RECT l = { pic.right + (iw ? scale(2) : 0), r.top, col.right, r.bottom };
	if (what == LVIR_LABEL || what == LVIR_SELECTBOUNDS) {
		if (m != REPORT || !(t->ex & LVS_EX_FULLROWSELECT)) { SIZE z = text_size(font_of(&t->b), text_of(t, i, 0, b, COUNT(b)), -1); l.right = min((int)l.right, (int)l.left + z.cx + scale(8)); }
		if (what == LVIR_LABEL) return l;
		return t->ex & LVS_EX_FULLROWSELECT && m == REPORT ? (RECT){ r.left, r.top, r.right, r.bottom } : (RECT){ pic.left, r.top, l.right, r.bottom };
	}
	return r;
}
static RECT sub_rect(struct list *t, int i, int sub, int what)
{
	RECT r = item_rect(t, i), c = col_rect(t, sub);
	if (!sub && what != LVIR_BOUNDS) return part_rect(t, i, what);
	RECT o = { c.left - t->x, r.top, c.right - t->x, r.bottom };
	if (what == LVIR_ICON) o.right = o.left + (image_of(t, i, sub) >= 0 ? il_size(t->small).cx + scale(2) : 0);
	else if (what == LVIR_LABEL && image_of(t, i, sub) >= 0 && t->ex & LVS_EX_SUBITEMIMAGES) o.left += il_size(t->small).cx + scale(2);
	return o;
}
static void bars(struct list *t)
{
	HWND h = t->b.h;
	if (t->quiet || !t->h) return;
	DWORD st = style_of(h);
	int m = mode(t);
	for (int turn = 0; turn < 2; turn++) {
		RECT a;
		GetClientRect(h, &a);
		if (m == REPORT && t->head) {
			HDLAYOUT l;
			WINDOWPOS w;
			RECT q = a;
			q.left = 0;
			int total = 0, n = cols(t);
			for (int i = 0; i < n; i++) total = max(total, (int)col_rect(t, i).right);
			l.prc = &q; l.pwpos = &w;
			SendMessageW(t->head, HDM_LAYOUT, 0, (LPARAM)&l);
			t->x = max(min(t->x, total - (int)a.right), 0);
			SetWindowPos(t->head, HWND_TOP, -t->x, 0, max(total, (int)a.right) + t->x + scale(50), w.cy, SWP_NOACTIVATE | (st & LVS_NOCOLUMNHEADER ? SWP_HIDEWINDOW : SWP_SHOWWINDOW));
			int p = page(t);
			t->top_ = max(min(t->top_, t->n - p), 0);
			if (st & LVS_NOSCROLL) return;
			SCROLLINFO s = { .cbSize = sizeof s, .fMask = SIF_ALL, .nMax = max(total - 1, 0), .nPage = (UINT)max(a.right, 0), .nPos = t->x };
			SetScrollInfo(h, SB_HORZ, &s, TRUE);
			s = (SCROLLINFO){ .cbSize = sizeof s, .fMask = SIF_ALL, .nMax = max(t->n - 1, 0), .nPage = (UINT)p, .nPos = t->top_ };
			SetScrollInfo(h, SB_VERT, &s, TRUE);
			continue;
		}
		if (t->head) ShowWindow(t->head, SW_HIDE);
		if (st & LVS_NOSCROLL) return;
		SCROLLINFO v = { .cbSize = sizeof v, .fMask = SIF_ALL }, z = v;
		if (m == LIST) {
			int p = page(t), c = (t->n + p - 1) / p, see = max((int)a.right / t->colw, 1);
			t->top_ = max(min(t->top_ / p, c - see), 0) * p;
			z.nMax = max(c - 1, 0); z.nPage = (UINT)see; z.nPos = t->top_ / p;
		} else {
			int k = across(t), high = ((t->n + k - 1) / k) * (m == ICON ? t->sy : t->h), wide = 0;
			if (t->free_ && t->v) { high = 0; for (int i = 0; i < t->n; i++) { high = max(high, (int)t->v[i].pos.y + t->sy); wide = max(wide, (int)t->v[i].pos.x + t->sx); } t->x = max(min(t->x, wide - (int)a.right), 0); z.nMax = max(wide - 1, 0); z.nPage = (UINT)a.right; z.nPos = t->x; }
			t->top_ = max(min(t->top_, high - (int)a.bottom), 0);
			v.nMax = max(high - 1, 0); v.nPage = (UINT)max(a.bottom, 0); v.nPos = t->top_;
		}
		SetScrollInfo(h, SB_VERT, &v, TRUE);
		SetScrollInfo(h, SB_HORZ, &z, TRUE);
	}
}
static void again(struct list *t) { if (t->quiet) return; bars(t); InvalidateRect(t->b.h, NULL, FALSE); }
static void redraw(struct list *t, int i) { if (i < 0 || i >= t->n || t->quiet) return; RECT r = item_rect(t, i), a = area(t); if (mode(t) == REPORT) { r.left = 0; r.right = a.right; } if (IntersectRect(&r, &r, &a)) InvalidateRect(t->b.h, &r, FALSE); }
static BOOL see(struct list *t, int i, BOOL part)
{
	UNUSED(part);
	if (i < 0 || i >= t->n) return FALSE;
	int o = t->top_, m = mode(t);
	if (m == REPORT) { int p = page(t); if (i < t->top_) t->top_ = i; else if (i >= t->top_ + p) t->top_ = i - p + 1; }
	else if (m == LIST) { int p = page(t), c = i / p, f = t->top_ / p, w = across(t); if (c < f) t->top_ = c * p; else if (c >= f + w) t->top_ = (c - w + 1) * p; }
	else { RECT r = item_rect(t, i), a = area(t); if (r.top < a.top) t->top_ -= a.top - r.top; else if (r.bottom > a.bottom) t->top_ += min(r.bottom - a.bottom, r.top - a.top); }
	if (o != t->top_) { again(t); }
	return TRUE;
}

/* ---- state ------------------------------------------------------------------------------------------------------------------------------ */

static BOOL state_set(struct list *t, int i, UINT s, UINT mask)
{
	UINT o = state_get(t, i), n = (o & ~mask) | (s & mask);
	HWND h = t->b.h;
	if (i < 0 || i >= t->n) return FALSE;
	if (o == n) return TRUE;
	if (t->v && tell(t, LVN_ITEMCHANGING, i, 0, n, o, LVIF_STATE, (POINT){ 0, 0 })) return FALSE;
	if (!IsWindow(h) || i >= t->n) return FALSE;
	if (n & LVIS_FOCUSED && !(o & LVIS_FOCUSED)) { int f = t->focus; t->focus = i; if (f >= 0 && f != i) state_set(t, f, 0, LVIS_FOCUSED); }
	if (!(n & LVIS_FOCUSED) && t->focus == i) t->focus = -1;
	if (n & LVIS_SELECTED && !(o & LVIS_SELECTED) && style_of(h) & LVS_SINGLESEL) for (int k = 0; k < t->n; k++) if (k != i && state_get(t, k) & LVIS_SELECTED) state_set(t, k, 0, LVIS_SELECTED);
	if (t->v) t->v[i].state = n; else if (t->vsel) t->vsel[i] = (BYTE)n;
	redraw(t, i);
	tell(t, LVN_ITEMCHANGED, i, 0, n, o, LVIF_STATE, (POINT){ 0, 0 });
	return TRUE;
}
static void only(struct list *t, int i) { HWND h = t->b.h; for (int k = 0; k < t->n; k++) if (k != i && state_get(t, k) & LVIS_SELECTED) { state_set(t, k, 0, LVIS_SELECTED); if (!IsWindow(h)) return; } if (i >= 0) state_set(t, i, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED); }
static void range(struct list *t, int a, int b) { if (a > b) { int k = a; a = b; b = k; } for (int k = 0; k < t->n; k++) { UINT want = k >= a && k <= b ? LVIS_SELECTED : 0; if ((state_get(t, k) & LVIS_SELECTED) != want) state_set(t, k, want, LVIS_SELECTED); } }

/* ---- items ------------------------------------------------------------------------------------------------------------------------------- */

static struct cell *cell_make(struct item *a, int sub)
{
	if (sub >= a->nc) { void *g = mem_grow(a->c, (SIZE_T)(sub + 1) * sizeof *a->c); if (!g) return NULL; a->c = g; for (int k = a->nc; k <= sub; k++) a->c[k] = (struct cell){ NULL, k ? -1 : 0 }; a->nc = sub + 1; }
	return &a->c[sub];
}
static BOOL set(struct list *t, const LVITEMW *o, BOOL ansi)
{
	int i = o->iItem;
	if (i < 0 || i >= t->n || o->iSubItem < 0 || !t->v) return FALSE;
	struct item *a = &t->v[i];
	struct cell *c = o->mask & (LVIF_TEXT | LVIF_IMAGE) ? cell_make(a, o->iSubItem) : NULL;
	if (o->mask & (LVIF_TEXT | LVIF_IMAGE) && !c) return FALSE;
	if (o->mask & LVIF_TEXT) { text_free(c->text); c->text = text_in(o->pszText, ansi); }
	if (o->mask & LVIF_IMAGE) c->image = o->iImage;
	if (o->mask & LVIF_PARAM && !o->iSubItem) a->data = o->lParam;
	if (o->mask & LVIF_INDENT) a->indent = o->iIndent;
	return TRUE;
}
static void item_free(struct item *a) { for (int i = 0; i < a->nc; i++) text_free(a->c[i].text); mem_put(a->c); }
static int insert(struct list *t, const LVITEMW *o, BOOL ansi)
{
	if (owned(t) || o->iSubItem) return -1;
	if (t->n == t->room) { int r = t->room * 3 / 2 + 32; void *g = mem_grow(t->v, (SIZE_T)r * sizeof *t->v); if (!g) return -1; t->v = g; t->room = r; }
	int i = min(max(o->iItem, 0), t->n);
	DWORD st = style_of(t->b.h);
	if (st & (LVS_SORTASCENDING | LVS_SORTDESCENDING) && o->mask & LVIF_TEXT && !IS_CB(o->pszText)) {
		AUTOFREE WCHAR *s = text_in(o->pszText, ansi);
		WCHAR b[512];
		int lo = 0, hi = t->n, d = st & LVS_SORTASCENDING ? 1 : -1;
		while (lo < hi) { int m = (lo + hi) / 2; if (lstrcmpiW(text_of(t, m, 0, b, 512), txt(s)) * d <= 0) lo = m + 1; else hi = m; }
		i = lo;
	}
	memmove(&t->v[i + 1], &t->v[i], (SIZE_T)(t->n - i) * sizeof *t->v);
	t->v[i] = (struct item){ 0 };
	t->n++;
	if (t->focus >= i) t->focus++;
	if (t->mark >= i) t->mark++;
	if (t->hot >= i) t->hot = -1;
	LVITEMW c = *o;
	c.iItem = i;
	set(t, &c, ansi);
	if (t->ex & LVS_EX_CHECKBOXES) t->v[i].state |= INDEXTOSTATEIMAGEMASK(1);
	if (t->free_) { int k = across(t); t->v[i].pos = (POINT){ (t->n - 1) % k * t->sx, (t->n - 1) / k * t->sy }; }
	tell(t, LVN_INSERTITEM, i, 0, 0, 0, 0, (POINT){ 0, 0 });
	if (o->mask & LVIF_STATE) state_set(t, i, o->state, o->stateMask);
	again(t);
	return i;
}
static BOOL delete(struct list *t, int i)
{
	if (i < 0 || i >= t->n) return FALSE;
	tell(t, LVN_DELETEITEM, i, 0, 0, 0, 0, (POINT){ 0, 0 });
	if (i >= t->n) return FALSE;
	if (t->focus == i) t->focus = -1; else if (t->focus > i) t->focus--;
	if (t->mark == i) t->mark = -1; else if (t->mark > i) t->mark--;
	t->hot = -1;
	if (t->v) { item_free(&t->v[i]); memmove(&t->v[i], &t->v[i + 1], (SIZE_T)(t->n - i - 1) * sizeof *t->v); }
	else if (t->vsel) memmove(&t->vsel[i], &t->vsel[i + 1], (SIZE_T)(t->n - i - 1));
	t->n--;
	again(t);
	return TRUE;
}
static void clear(struct list *t)
{
	BOOL each = !tell(t, LVN_DELETEALLITEMS, -1, 0, 0, 0, 0, (POINT){ 0, 0 });
	for (int i = 0; t->v && i < t->n; i++) { if (each) tell(t, LVN_DELETEITEM, i, 0, 0, 0, 0, (POINT){ 0, 0 }); item_free(&t->v[i]); }
	t->n = t->top_ = t->x = 0;
	t->focus = t->mark = t->hot = -1;
	again(t);
}
struct order { PFNLVCOMPARE f; LPARAM p; BOOL index; const struct item *v; };
static int order(const struct order *o, int a, int b) { return o->index ? o->f(a, b, o->p) : o->f(o->v[a].data, o->v[b].data, o->p); }
static BOOL sort(struct list *t, PFNLVCOMPARE f, LPARAM p, BOOL index)
{
	/* merge sort of the places; stable, and a comparison may be wrong without harm */
	int n = t->n;
	if (!t->v) return FALSE;
	AUTOFREE int *a = mem_get((SIZE_T)(n + 1) * sizeof(int)), *b = mem_get((SIZE_T)(n + 1) * sizeof(int));
	AUTOFREE struct item *v = mem_get((SIZE_T)(n + 1) * sizeof *v);
	struct order o = { f, p, index, t->v };
	if (!a || !b || !v) return FALSE;
	int *s = a, *d = b;
	for (int i = 0; i < n; i++) s[i] = i;
	for (int w = 1; w < n; w *= 2) {
		for (int i = 0; i < n; i += 2 * w) { int x = i, m = min(i + w, n), y = m, e = min(i + 2 * w, n); for (int k = i; k < e; k++) d[k] = x < m && (y >= e || order(&o, s[x], s[y]) <= 0) ? s[x++] : s[y++]; }
		int *q = s; s = d; d = q;
	}
	int fo = t->focus, ma = t->mark;
	for (int i = 0; i < n; i++) { v[i] = t->v[s[i]]; if (s[i] == fo) t->focus = i; if (s[i] == ma) t->mark = i; }
	memcpy(t->v, v, (SIZE_T)n * sizeof *v);
	again(t);
	return TRUE;
}

/* ---- drawing -------------------------------------------------------------------------------------------------------------------------------- */

static COLORREF back(const struct list *t) { return t->bk == CLR_NONE || t->bk == CLR_DEFAULT ? SYS(WINDOW) : t->bk; }
static void item_paint(struct list *t, HDC dc, int i, LRESULT all, const RECT *clip)
{
	int m = mode(t);
	RECT r = item_rect(t, i);
	UINT s = full_state(t, i);
	DWORD st = style_of(t->b.h);
	BOOL sel = (s & LVIS_SELECTED) != 0, show = sel && (t->hasfocus || st & LVS_SHOWSELALWAYS), drop = (s & LVIS_DROPHILITED) != 0, hot = i == t->hot && t->ex & (LVS_EX_TRACKSELECT | LVS_EX_ONECLICKACTIVATE), foc = t->hasfocus && i == t->focus;
	COLORREF fg = t->fg == CLR_DEFAULT ? SYS(WINDOWTEXT) : t->fg, tbk = t->tbk == CLR_NONE || t->tbk == CLR_DEFAULT ? CLR_NONE : t->tbk;
	WCHAR b[1024];
	if (st & LVS_OWNERDRAWFIXED && m == REPORT) {
		RECT q = { r.left, r.top, max(r.right, clip->right * 0 + r.right), r.bottom };
		DRAWITEMSTRUCT d = { .CtlType = ODT_LISTVIEW, .CtlID = (UINT)GetWindowLongPtrW(t->b.h, GWLP_ID), .itemID = (UINT)i, .itemAction = ODA_DRAWENTIRE, .itemState = (sel ? ODS_SELECTED : 0) | (foc ? ODS_FOCUS : 0), .hwndItem = t->b.h, .hDC = dc, .rcItem = q, .itemData = t->v ? (ULONG_PTR)t->v[i].data : 0 };
		int k = SaveDC(dc);
		SendMessageW(GetParent(t->b.h), WM_DRAWITEM, d.CtlID, (LPARAM)&d);
		RestoreDC(dc, k);
		return;
	}
	NMLVCUSTOMDRAW cd = { .nmcd = { .dwDrawStage = CDDS_ITEMPREPAINT, .hdc = dc, .rc = r, .dwItemSpec = (DWORD_PTR)i, .lItemlParam = t->v ? t->v[i].data : 0, .uItemState = (show ? CDIS_SELECTED : 0) | (foc ? CDIS_FOCUS : 0) | (hot ? CDIS_HOT : 0) }, .clrText = fg, .clrTextBk = tbk };
	LRESULT c = all & CDRF_NOTIFYITEMDRAW ? notify(&t->b, NM_CUSTOMDRAW, &cd) : 0;
	if (c & CDRF_SKIPDEFAULT) return;
	COLORREF ifg = cd.clrText, ibk = cd.clrTextBk;
	if (m == ICON) {
		RECT p = part_rect(t, i, LVIR_ICON), l = part_rect(t, i, LVIR_LABEL), q = { min(p.left, l.left), p.top, max(p.right, l.right), l.bottom };
		if (show || drop) { fill(dc, &q, t->hasfocus || drop ? SELBACK : SELGREY); if (t->hasfocus) frame(dc, &q, SELEDGE); } else if (hot) fill(dc, &q, HOTBACK);
		int g = image_of(t, i, 0);
		if (t->il && g >= 0) { SIZE z = il_size(t->il); il_draw(t->il, g, dc, (p.left + p.right - z.cx) / 2, (p.top + p.bottom - z.cy) / 2, ILD_TRANSPARENT | (s & LVIS_OVERLAYMASK) | (s & LVIS_CUT ? ILD_BLEND50 : 0), FALSE); }
		SetTextColor(dc, ifg == CLR_DEFAULT ? fg : ifg);
		if (t->edited != i) DrawTextW(dc, text_of(t, i, 0, b, COUNT(b)), -1, &l, DT_WORDBREAK | DT_CENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
		if (foc && !(SendMessageW(t->b.h, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS)) { SetTextColor(dc, 0); SetBkColor(dc, 0xffffff); DrawFocusRect(dc, &q); }
	} else {
		BOOL full = m == REPORT && t->ex & LVS_EX_FULLROWSELECT;
		int n = m == REPORT ? cols(t) : 1;
		RECT hi = full ? r : part_rect(t, i, LVIR_LABEL);
		COLORREF hb = drop || (show && t->hasfocus) ? SELBACK : show ? SELGREY : hot ? HOTBACK : CLR_NONE;
		if (full && hb != CLR_NONE) fill(dc, &hi, hb);
		for (int k = 0; k < n; k++) {
			RECT q = m == REPORT ? col_rect(t, k) : r;
			if (m == REPORT) q = (RECT){ q.left - t->x, r.top, q.right - t->x, r.bottom };
			if (q.right <= clip->left || q.left >= clip->right || rc_empty(&q)) continue;
			COLORREF f = ifg, g = ibk;
			LRESULT cs = 0;
			HGDIOBJ of = GetCurrentObject(dc, OBJ_FONT);
			if (c & CDRF_NOTIFYSUBITEMDRAW) {
				cd.nmcd.dwDrawStage = CDDS_ITEMPREPAINT | CDDS_SUBITEM; cd.nmcd.rc = q; cd.iSubItem = k; cd.clrText = ifg; cd.clrTextBk = ibk;
				cs = notify(&t->b, NM_CUSTOMDRAW, &cd);
				f = cd.clrText; g = cd.clrTextBk;
				if (cs & CDRF_SKIPDEFAULT) continue;
			}
			if (f == CLR_DEFAULT) f = fg;
			int save = SaveDC(dc);
			IntersectClipRect(dc, q.left, q.top, q.right, q.bottom);
			if (g != CLR_NONE && g != CLR_DEFAULT && !(full && hb != CLR_NONE)) fill(dc, &q, g);
			int im = image_of(t, i, k), x = q.left;
			SIZE z = il_size(t->small);
			if (!k) {
				RECT l = part_rect(t, i, LVIR_LABEL), p = part_rect(t, i, LVIR_ICON);
				if (!full && hb != CLR_NONE) fill(dc, &l, hb);
				int cw = checks(t, i);
				if (cw && (s & LVIS_STATEIMAGEMASK) >> 12) { SIZE y = il_size(t->state); il_draw(t->state, (int)((s & LVIS_STATEIMAGEMASK) >> 12) - (t->ownstate ? 0 : 1), dc, p.left - cw, (r.top + r.bottom - y.cy) / 2, ILD_TRANSPARENT, FALSE); }
				if (z.cx && im >= 0) il_draw(t->small, im, dc, p.left, (r.top + r.bottom - z.cy) / 2, ILD_TRANSPARENT | (s & LVIS_OVERLAYMASK) | (s & LVIS_CUT ? ILD_BLEND50 : 0), FALSE);
				x = l.left - scale(2);
			} else if (z.cx && im >= 0 && t->ex & LVS_EX_SUBITEMIMAGES) { il_draw(t->small, im, dc, x + scale(2), (r.top + r.bottom - z.cy) / 2, ILD_TRANSPARENT, FALSE); x += z.cx + scale(2); }
			HDITEMW hd = { .mask = HDI_FORMAT };
			UINT just = 0;
			if (k && SendMessageW(t->head, HDM_GETITEMW, (WPARAM)k, (LPARAM)&hd)) just = (hd.fmt & HDF_JUSTIFYMASK) == HDF_RIGHT ? DT_RIGHT : (hd.fmt & HDF_JUSTIFYMASK) == HDF_CENTER ? DT_CENTER : 0;
			RECT tx = { x + scale(k ? 6 : 4), q.top, q.right - scale(k ? 6 : 2), q.bottom };
			SetTextColor(dc, st & WS_DISABLED ? SYS(GRAYTEXT) : f);
			if (!rc_empty(&tx) && !(t->edited == i && !k)) DrawTextW(dc, text_of(t, i, k, b, COUNT(b)), -1, &tx, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS | just);
			if (cs & CDRF_NOTIFYPOSTPAINT) { cd.nmcd.dwDrawStage = CDDS_ITEMPOSTPAINT | CDDS_SUBITEM; notify(&t->b, NM_CUSTOMDRAW, &cd); }
			RestoreDC(dc, save);
			SelectObject(dc, of);
		}
		if (foc && !(SendMessageW(t->b.h, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS)) { SetTextColor(dc, 0); SetBkColor(dc, 0xffffff); DrawFocusRect(dc, &hi); }
	}
	if (c & CDRF_NOTIFYPOSTPAINT) { cd.nmcd.dwDrawStage = CDDS_ITEMPOSTPAINT; notify(&t->b, NM_CUSTOMDRAW, &cd); }
}
static void visible(const struct list *t, int *a, int *z)
{
	int m = mode(t);
	*a = 0; *z = t->n;
	if (m == REPORT) { RECT r = area(t); *a = t->top_; *z = min(t->n, t->top_ + rc_h(&r) / t->h + 1); }
	else if (m == LIST) { *a = t->top_; *z = min(t->n, t->top_ + (across(t) + 1) * page(t)); }
	else if (!t->free_) { int k = across(t), hh = m == ICON ? t->sy : t->h; RECT r = area(t); *a = min(t->top_ / hh * k, t->n); *z = min(t->n, ((t->top_ + rc_h(&r)) / hh + 1) * k); }
}
static void paint(struct list *t, HDC given)
{
	struct buf b;
	HDC dc = buf_begin(&b, t->b.h, given);
	if (dc) {
		RECT clip, a = area(t);
		int from, to;
		GetClipBox(dc, &clip);
		fill(dc, &b.r, style_of(t->b.h) & WS_DISABLED ? SYS(BTNFACE) : back(t));
		HGDIOBJ of = SelectObject(dc, font_of(&t->b));
		NMLVCUSTOMDRAW cd = { .nmcd = { .dwDrawStage = CDDS_PREPAINT, .hdc = dc, .rc = b.r }, .clrText = t->fg, .clrTextBk = t->tbk };
		LRESULT c = notify(&t->b, NM_CUSTOMDRAW, &cd);
		visible(t, &from, &to);
		if (owned(t) && to > from) { NMLVCACHEHINT n = { .iFrom = from, .iTo = to - 1 }; notify(&t->b, LVN_ODCACHEHINT, &n); }
		if (!(c & CDRF_SKIPDEFAULT)) for (int i = from; i < to; i++) { RECT r = item_rect(t, i), q; if (mode(t) == REPORT) r.right = max(r.right, b.r.right); if (IntersectRect(&q, &r, &clip)) item_paint(t, dc, i, c, &clip); }
		if (t->ex & LVS_EX_GRIDLINES && mode(t) == REPORT) {
			int n = cols(t);
			for (int y = a.top + t->h - 1; y < a.bottom; y += t->h) hline(dc, 0, a.right, y, RGB(240, 240, 240));
			for (int k = 0; k < n; k++) vline(dc, col_rect(t, k).right - 1 - t->x, a.top, a.bottom, RGB(240, 240, 240));
		}
		if (t->banding) { RECT q = t->band; if (q.left > q.right) { q.left = t->band.right; q.right = t->band.left; } if (q.top > q.bottom) { q.top = t->band.bottom; q.bottom = t->band.top; } SetTextColor(dc, 0); SetBkColor(dc, 0xffffff); DrawFocusRect(dc, &q); }
		if (c & CDRF_NOTIFYPOSTPAINT) { cd.nmcd.dwDrawStage = CDDS_POSTPAINT; notify(&t->b, NM_CUSTOMDRAW, &cd); }
		SelectObject(dc, of);
	}
	buf_end(&b);
}

/* ---- pointer and keys ------------------------------------------------------------------------------------------------------------------------ */

static int hit(struct list *t, POINT p, UINT *f, int *sub)
{
	RECT c, a = area(t);
	int from, to;
	UINT dummy;
	if (!f) f = &dummy;
	*f = 0;
	if (sub) *sub = 0;
	GetClientRect(t->b.h, &c);
	if (p.y < 0) *f |= LVHT_ABOVE; else if (p.y >= c.bottom) *f |= LVHT_BELOW;
	if (p.x < 0) *f |= LVHT_TOLEFT; else if (p.x >= c.right) *f |= LVHT_TORIGHT;
	if (*f) return -1;
	*f = LVHT_NOWHERE;
	if (p.y < a.top) return -1;
	visible(t, &from, &to);
	for (int i = from; i < to; i++) {
		RECT r = item_rect(t, i), l, q;
		if (!PtInRect(&r, p)) continue;
		if (sub && mode(t) == REPORT) for (int k = 0, n = cols(t); k < n; k++) { RECT x = col_rect(t, k); if (p.x + t->x >= x.left && p.x + t->x < x.right) *sub = k; }
		q = part_rect(t, i, LVIR_ICON);
		l = part_rect(t, i, LVIR_LABEL);
		int w = checks(t, i);
		if (w && mode(t) != ICON && p.x >= q.left - w && p.x < q.left) *f = LVHT_ONITEMSTATEICON;
		else if (PtInRect(&q, p)) *f = LVHT_ONITEMICON;
		else if (PtInRect(&l, p)) *f = LVHT_ONITEMLABEL;
		else if (mode(t) == REPORT && (t->ex & LVS_EX_FULLROWSELECT || sub)) *f = t->ex & LVS_EX_FULLROWSELECT ? LVHT_ONITEMLABEL : LVHT_NOWHERE;
		else return -1;
		return *f == LVHT_NOWHERE && !sub ? -1 : i;
	}
	return -1;
}
static void check(struct list *t, int i) { int k = (int)(state_get(t, i) >> 12 & 15); state_set(t, i, INDEXTOSTATEIMAGEMASK(k == 1 ? 2u : 1u), LVIS_STATEIMAGEMASK); }
static UINT mods(void) { return (GetKeyState(VK_MENU) < 0 ? LVKF_ALT : 0) | (GetKeyState(VK_CONTROL) < 0 ? LVKF_CONTROL : 0) | (GetKeyState(VK_SHIFT) < 0 ? LVKF_SHIFT : 0); }
static LRESULT activate(struct list *t, UINT code, int i, int sub, POINT p)
{
	NMITEMACTIVATE n = { .iItem = i, .iSubItem = sub, .ptAction = p, .uKeyFlags = mods(), .lParam = t->v && i >= 0 && i < t->n ? t->v[i].data : 0 };
	return notify(&t->b, code, &n);
}
static HWND edit_begin(struct list *t, int i)
{
	WCHAR b[1024];
	if (i < 0 || i >= t->n || !(style_of(t->b.h) & LVS_EDITLABELS)) return NULL;
	see(t, i, FALSE);
	NMLVDISPINFOW d = { .item = { .iItem = i, .lParam = t->v ? t->v[i].data : 0 } };
	RECT r = part_rect(t, i, LVIR_LABEL), c = area(t);
	r.right = min(max(r.right + scale(20), r.left + scale(60)), c.right);
	if (mode(t) != ICON) r.left += scale(1);
	t->edited = i;
	t->edit = label_edit(t->b.h, &r, text_of(t, i, 0, b, COUNT(b)), font_of(&t->b));
	if (!t->edit || notify(&t->b, t->b.ansi ? LVN_BEGINLABELEDITA : LVN_BEGINLABELEDITW, &d)) { if (t->edit) DestroyWindow(t->edit); t->edited = -1; return t->edit = NULL; }
	ShowWindow(t->edit, SW_SHOW);
	SetFocus(t->edit);
	SendMessageW(t->edit, EM_SETSEL, 0, -1);
	return t->edit;
}
static void edit_done(struct list *t, BOOL take)
{
	int i = t->edited, k = GetWindowTextLengthW(t->edit) + 1;
	HWND h = t->b.h;
	AUTOFREE WCHAR *b = mem_get((SIZE_T)k * sizeof *b);
	AUTOFREE char *a = NULL;
	if (b) { *b = 0; GetWindowTextW(t->edit, b, k); }
	t->edit = NULL;
	t->edited = -1;
	if (i < 0 || i >= t->n) return;
	if (!b || (t->b.ansi && !(a = ansi_of(CP_ACP, b, -1)))) take = FALSE;
	LONG was = t->moved;
	NMLVDISPINFOW d = { .item = { .mask = LVIF_TEXT, .iItem = i, .lParam = t->v ? t->v[i].data : 0, .pszText = take ? b : NULL, .cchTextMax = k } };
	if (take && t->b.ansi) { d.item.pszText = (LPWSTR)a; d.item.cchTextMax = (int)strlen(a) + 1; }
	BOOL ok = notify(&t->b, t->b.ansi ? LVN_ENDLABELEDITA : LVN_ENDLABELEDITW, &d) != 0;
	if (!IsWindow(h)) return;
	/* the owner may have moved the lines while it was told */
	if (ok && take && t->v && i < t->n && was == t->moved) { LVITEMW s = { .mask = LVIF_TEXT, .iItem = i, .pszText = b }; set(t, &s, FALSE); }
	InvalidateRect(h, NULL, FALSE);
}
/* before lines get other numbers: the text that is being written belongs to one of them */
static void moving(struct list *t) { if (t->edit) label_end(t->edit, FALSE); t->moved++; }
static void band(struct list *t, POINT p)
{
	/* a frame pulled over the empty part takes what it touches */
	HWND h = t->b.h;
	BOOL keep = GetKeyState(VK_CONTROL) < 0;
	t->band = (RECT){ p.x, p.y, p.x, p.y };
	SetCapture(h);
	for (MSG g; GetCapture() == h && GetMessageW(&g, NULL, 0, 0) > 0; ) {
		if (g.message == WM_LBUTTONUP) break;
		if (g.message == WM_MOUSEMOVE && g.hwnd == h) {
			POINT q = pt_of(g.lParam);
			if (!t->banding && abs(q.x - p.x) < 3 && abs(q.y - p.y) < 3) continue;
			t->banding = TRUE;
			t->band.right = q.x; t->band.bottom = q.y;
			RECT r = { min(p.x, q.x), min(p.y, q.y), max(p.x, q.x) + 1, max(p.y, q.y) + 1 }, x;
			for (int i = 0; i < t->n; i++) { RECT s = part_rect(t, i, LVIR_SELECTBOUNDS); BOOL in = IntersectRect(&x, &s, &r); if (in || !keep) state_set(t, i, in ? LVIS_SELECTED : 0, LVIS_SELECTED); }
			InvalidateRect(h, NULL, FALSE);
			continue;
		}
		DispatchMessageW(&g);
		if (!IsWindow(h)) return;
	}
	if (GetCapture() == h) ReleaseCapture();
	if (t->banding) { t->banding = FALSE; InvalidateRect(h, NULL, FALSE); }
}
static LRESULT button(struct list *t, UINT m, LPARAM lp)
{
	HWND h = t->b.h;
	POINT p = pt_of(lp);
	UINT f;
	int sub, i = hit(t, p, &f, &sub);
	BOOL left = m == WM_LBUTTONDOWN || m == WM_LBUTTONDBLCLK, on = i >= 0 && f & LVHT_ONITEM, had = GetFocus() == h, ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0, single = style_of(h) & LVS_SINGLESEL;
	if (m == WM_LBUTTONDBLCLK) {
		if (on && f == LVHT_ONITEMSTATEICON && t->ex & LVS_EX_CHECKBOXES) check(t, i);
		activate(t, NM_DBLCLK, i, sub, p);
		if (IsWindow(h) && on && f != LVHT_ONITEMSTATEICON) activate(t, LVN_ITEMACTIVATE, i, sub, p);
		return 0;
	}
	SetFocus(h);
	if (!IsWindow(h)) return 0;
	if (on && f == LVHT_ONITEMSTATEICON && left && t->ex & LVS_EX_CHECKBOXES) { check(t, i); if (IsWindow(h)) activate(t, NM_CLICK, i, sub, p); return 0; }
	if (!on) {
		if (!ctrl && !shift) only(t, -1);
		if (!IsWindow(h)) return 0;
		if (left && !single) band(t, p);
		if (!IsWindow(h)) return 0;
		if (left) activate(t, NM_CLICK, -1, sub, p);
		else if (!activate(t, NM_RCLICK, -1, sub, p)) { ClientToScreen(h, &p); SendMessageW(h, WM_CONTEXTMENU, (WPARAM)h, MAKELPARAM(p.x, p.y)); }
		return 0;
	}
	BOOL was = (state_get(t, i) & LVIS_SELECTED) != 0, wasfocus = i == t->focus, later = FALSE;
	if (shift && !single && left) { if (t->mark < 0) t->mark = max(t->focus, 0); state_set(t, i, LVIS_FOCUSED, LVIS_FOCUSED); range(t, t->mark, i); }
	else if (ctrl && left && !single) { t->mark = i; state_set(t, i, (was ? 0 : LVIS_SELECTED) | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED); }
	else if (was) { later = left; t->mark = i; state_set(t, i, LVIS_FOCUSED, LVIS_FOCUSED); }
	else { t->mark = i; only(t, i); }
	if (!IsWindow(h)) return 0;
	BOOL drag = FALSE;
	SetCapture(h);
	for (MSG g; GetCapture() == h && GetMessageW(&g, NULL, 0, 0) > 0; ) {
		if (g.message == WM_MOUSEMOVE && g.hwnd == h) { POINT q = pt_of(g.lParam); if (abs(q.x - p.x) > GetSystemMetrics(SM_CXDRAG) || abs(q.y - p.y) > GetSystemMetrics(SM_CYDRAG)) { drag = TRUE; break; } continue; }
		if (g.message == WM_LBUTTONUP || g.message == WM_RBUTTONUP) break;
		DispatchMessageW(&g);
		if (!IsWindow(h)) return 0;
	}
	if (GetCapture() == h) ReleaseCapture();
	if (drag) { tell(t, left ? LVN_BEGINDRAG : LVN_BEGINRDRAG, i, sub, 0, 0, 0, p); return 0; }
	if (later && !ctrl && !shift) only(t, i);
	if (!IsWindow(h)) return 0;
	if (left) {
		if (had && was && wasfocus && f == LVHT_ONITEMLABEL && style_of(h) & LVS_EDITLABELS && !ctrl && !shift && !sub) SetTimer(h, 7, GetDoubleClickTime(), NULL);
		activate(t, NM_CLICK, i, sub, p);
		if (IsWindow(h) && t->ex & LVS_EX_ONECLICKACTIVATE) activate(t, LVN_ITEMACTIVATE, i, sub, p);
	} else if (!activate(t, NM_RCLICK, i, sub, p) && IsWindow(h)) { ClientToScreen(h, &p); SendMessageW(h, WM_CONTEXTMENU, (WPARAM)h, MAKELPARAM(p.x, p.y)); }
	return 0;
}
static int find_text(struct list *t, int from, const WCHAR *s, UINT f)
{
	WCHAR b[1024];
	SIZE_T n = wcslen(s);
	for (int k = 0; k < t->n; k++) {
		int i = from + 1 + k;
		if (i >= t->n) { if (!(f & LVFI_WRAP) && from >= 0) return -1; i %= t->n; }
		const WCHAR *x = text_of(t, i, 0, b, COUNT(b));
		if (f & (LVFI_PARTIAL | LVFI_SUBSTRING) ? !_wcsnicmp(x, s, n) : !_wcsicmp(x, s)) return i;
	}
	return -1;
}
static void key(struct list *t, WPARAM k, LPARAM lp)
{
	HWND h = t->b.h;
	NMLVKEYDOWN n = { .wVKey = (WORD)k, .flags = (UINT)lp };
	if (notify(&t->b, LVN_KEYDOWN, &n) || !IsWindow(h)) return;
	int i = t->focus, m = mode(t), p = m == REPORT ? page(t) : m == LIST ? page(t) * across(t) : across(t) * 3, up = m == REPORT || m == LIST ? 1 : across(t), side = m == LIST ? page(t) : m == REPORT ? 0 : 1;
	BOOL ctrl = GetKeyState(VK_CONTROL) < 0, shift = GetKeyState(VK_SHIFT) < 0;
	switch (k) {
	case VK_UP: i -= up; break;
	case VK_DOWN: i += up; break;
	case VK_LEFT: if (!side) { SendMessageW(h, WM_HSCROLL, SB_LINELEFT, 0); return; } i -= side; break;
	case VK_RIGHT: if (!side) { SendMessageW(h, WM_HSCROLL, SB_LINERIGHT, 0); return; } i += side; break;
	case VK_PRIOR: i = max(i - p + (m == REPORT), 0); break;
	case VK_NEXT: i = min(i + p - (m == REPORT), t->n - 1); break;
	case VK_HOME: i = 0; break;
	case VK_END: i = t->n - 1; break;
	case VK_SPACE: if (i >= 0) { if (t->ex & LVS_EX_CHECKBOXES) check(t, i); else if (ctrl) state_set(t, i, state_get(t, i) ^ LVIS_SELECTED, LVIS_SELECTED); else state_set(t, i, LVIS_SELECTED, LVIS_SELECTED); } return;
	case VK_RETURN: if (!notify(&t->b, NM_RETURN, NULL) && IsWindow(h) && i >= 0) activate(t, LVN_ITEMACTIVATE, i, 0, (POINT){ 0, 0 }); return;
	case VK_F2: edit_begin(t, i); return;
	case 'A': if (ctrl && !(style_of(h) & LVS_SINGLESEL)) range(t, 0, t->n - 1); return;
	case VK_ADD: if (ctrl && m == REPORT) for (int c = 0, z = cols(t); c < z; c++) SendMessageW(h, LVM_SETCOLUMNWIDTH, (WPARAM)c, LVSCW_AUTOSIZE); return;
	default: return;
	}
	if (!t->n) return;
	if (i < 0) i = t->focus < 0 ? 0 : t->focus;
	if (i >= t->n) i = t->focus >= 0 && up > 1 ? t->focus : t->n - 1;
	if (shift && !(style_of(h) & LVS_SINGLESEL)) { if (t->mark < 0) t->mark = max(t->focus, 0); state_set(t, i, LVIS_FOCUSED, LVIS_FOCUSED); range(t, t->mark, i); }
	else if (ctrl) state_set(t, i, LVIS_FOCUSED, LVIS_FOCUSED);
	else { t->mark = i; only(t, i); }
	if (IsWindow(h)) see(t, i, FALSE);
}
static void typed(struct list *t, WCHAR c)
{
	DWORD now = GetTickCount();
	int k = now - t->findtime < 1000 ? (int)wcslen(t->find) : 0, i;
	if (c < ' ' || (c == ' ' && !k) || k + 1 >= COUNT(t->find) || !t->n) return;
	t->find[k] = c; t->find[k + 1] = 0;
	t->findtime = now;
	if (owned(t)) { NMLVFINDITEMW n = { .iStart = max(t->focus, 0), .lvfi = { .flags = LVFI_STRING | LVFI_PARTIAL | LVFI_WRAP, .psz = t->find } }; i = (int)notify(&t->b, LVN_ODFINDITEMW, &n); }
	else i = find_text(t, k ? max(t->focus, 0) - 1 : t->focus, t->find, LVFI_PARTIAL | LVFI_WRAP);
	if (i >= 0 && i < t->n) { t->mark = i; only(t, i); see(t, i, FALSE); }
}
static void scroll_to(struct list *t, int x, int y)
{
	int ox = t->x, oy = t->top_;
	if (t->edit) label_end(t->edit, TRUE);
	t->x = max(x, 0); t->top_ = max(y, 0);
	bars(t);
	if (ox == t->x && oy == t->top_) return;
	InvalidateRect(t->b.h, NULL, FALSE);
	if (t->head) UpdateWindow(t->head);
	NMLVSCROLL n = { .dx = t->x - ox, .dy = t->top_ - oy };
	notify(&t->b, LVN_ENDSCROLL, &n);
}
static void scroll(struct list *t, WPARAM wp, BOOL v)
{
	int m = mode(t), at = v ? t->top_ : t->x, line = v ? (m == REPORT ? 1 : m == ICON ? t->sy / 3 : t->h) : scale(16), big;
	RECT a = area(t);
	SCROLLINFO s = { .cbSize = sizeof s, .fMask = SIF_ALL };
	GetScrollInfo(t->b.h, v ? SB_VERT : SB_HORZ, &s);
	if (m == LIST && !v) { at = t->top_ / page(t); line = 1; big = across(t); } else big = v ? (m == REPORT ? page(t) : rc_h(&a)) : rc_w(&a);
	switch (LOWORD(wp)) {
	case SB_LINEUP: at -= line; break;
	case SB_LINEDOWN: at += line; break;
	case SB_PAGEUP: at -= big; break;
	case SB_PAGEDOWN: at += big; break;
	case SB_THUMBTRACK: case SB_THUMBPOSITION: at = s.nTrackPos; break;
	case SB_TOP: at = 0; break;
	case SB_BOTTOM: at = s.nMax; break;
	default: return;
	}
	if (m == LIST && !v) scroll_to(t, 0, max(at, 0) * page(t)); else if (v) scroll_to(t, t->x, at); else scroll_to(t, at, t->top_);
}
static HIMAGELIST boxes(void)
{
	int k = GetSystemMetrics(SM_CXSMICON);
	HIMAGELIST l = ImageList_Create(k, k, ILC_COLOR32 | ILC_MASK, 3, 1);
	HDC s = GetDC(NULL), dc = CreateCompatibleDC(s);
	HBITMAP b = CreateCompatibleBitmap(s, k * 3, k);
	HGDIOBJ o = SelectObject(dc, b);
	RECT r = { 0, 0, k * 3, k };
	fill(dc, &r, RGB(255, 0, 255));
	for (int i = 1; i < 3; i++) { int d = (k - scale(13)) / 2; r = (RECT){ i * k + d, d, i * k + d + scale(13), d + scale(13) }; DrawFrameControl(dc, &r, DFC_BUTTON, DFCS_BUTTONCHECK | (i == 2 ? DFCS_CHECKED : 0)); }
	SelectObject(dc, o);
	DeleteDC(dc);
	ReleaseDC(NULL, s);
	ImageList_AddMasked(l, b, RGB(255, 0, 255));
	DeleteObject(b);
	return l;
}
static void header_make(struct list *t)
{
	if (t->head) return;
	DWORD st = style_of(t->b.h);
	t->head = CreateWindowExW(0, WC_HEADERW, NULL, WS_CHILD | WS_CLIPSIBLINGS | HDS_HORZ | HDS_FULLDRAG | (st & LVS_NOSORTHEADER ? 0 : HDS_BUTTONS) | (t->ex & LVS_EX_HEADERDRAGDROP ? HDS_DRAGDROP : 0), 0, 0, 0, 0, t->b.h, NULL, self, NULL);
	SendMessageW(t->head, WM_SETFONT, (WPARAM)font_of(&t->b), 0);
	SendMessageW(t->head, CCM_SETUNICODEFORMAT, TRUE, 0);
}
static int col_width(struct list *t, int c, int want)
{
	WCHAR b[1024];
	int w = 0;
	HFONT f = font_of(&t->b);
	if (want >= 0) return want;
	if (want == LVSCW_AUTOSIZE_USEHEADER) {
		HDITEMW h = { .mask = HDI_TEXT, .pszText = b, .cchTextMax = COUNT(b) };
		*b = 0;
		SendMessageW(t->head, HDM_GETITEMW, (WPARAM)c, (LPARAM)&h);
		w = text_size(f, b, -1).cx + scale(16);
		if (c == cols(t) - 1) { RECT a = area(t); w = max(w, (int)(a.right - col_rect(t, c).left)); }
	}
	for (int i = 0; i < t->n; i++) {
		int k = text_size(f, text_of(t, i, c, b, COUNT(b)), -1).cx + scale(14);
		if (!c) { k += checks(t, i) + il_size(t->small).cx + (t->v ? t->v[i].indent * il_size(t->small).cx : 0); }
		w = max(w, k);
	}
	return w;
}
static HDITEMW col_head(const LVCOLUMNW *c)
{
	HDITEMW h = { 0 };
	if (c->mask & LVCF_FMT) { h.mask |= HDI_FORMAT; h.fmt = (c->fmt & LVCFMT_JUSTIFYMASK) | HDF_STRING | (c->fmt & (LVCFMT_IMAGE | LVCFMT_BITMAP_ON_RIGHT | LVCFMT_FIXED_WIDTH)); }
	if (c->mask & LVCF_WIDTH) { h.mask |= HDI_WIDTH; h.cxy = max(c->cx, 0); }
	if (c->mask & LVCF_TEXT) { h.mask |= HDI_TEXT; h.pszText = c->pszText; }
	if (c->mask & LVCF_IMAGE) { h.mask |= HDI_IMAGE; h.iImage = c->iImage; }
	if (c->mask & LVCF_ORDER) { h.mask |= HDI_ORDER; h.iOrder = c->iOrder; }
	return h;
}
static LRESULT from_header(struct list *t, NMHDR *n)
{
	const NMHEADERW *d = (NMHEADERW *)n;
	HWND h = t->b.h;
	LRESULT r;
	switch (n->code) {
	case HDN_ITEMCHANGEDW: case HDN_ITEMCHANGEDA: again(t); break;
	case HDN_ITEMCLICKW: case HDN_ITEMCLICKA: tell(t, LVN_COLUMNCLICK, -1, d->iItem, 0, 0, 0, (POINT){ 0, 0 }); return 0;
	case HDN_DIVIDERDBLCLICKW: case HDN_DIVIDERDBLCLICKA: SendMessageW(h, LVM_SETCOLUMNWIDTH, (WPARAM)d->iItem, LVSCW_AUTOSIZE); break;
	case HDN_ENDDRAG: PostMessageW(h, WM_APP + 0x3f11, 0, 0); break;
	}
	r = SendMessageW(GetParent(h), WM_NOTIFY, n->idFrom, (LPARAM)n);
	return r;
}
static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct list *t = state_of(h);
	int i = (int)wp;
	WCHAR b[1024];
	if (!t && m != WM_NCCREATE) return DefWindowProcW(h, m, wp, lp);
	#define VALID (i >= 0 && i < t->n)
	switch (m) {
	case WM_NCCREATE:
		if (!(t = base_new(h, sizeof *t))) return FALSE;
		t->focus = t->mark = t->hot = t->edited = -1;
		t->bk = SYS(WINDOW); t->fg = CLR_DEFAULT; t->tbk = CLR_DEFAULT;
		break;
	case WM_CREATE: if (mode(t) == REPORT) header_make(t); measure(t); bars(t); return 0;
	case WM_DESTROY: t->quiet = TRUE; if (t->v) clear(t); break;
	case WM_NCDESTROY: mem_put(t->v); mem_put(t->vsel); if (t->ownstate) ImageList_Destroy(t->state); if (!(style_of(h) & LVS_SHAREIMAGELISTS)) { if (il_ok(t->il)) ImageList_Destroy(t->il); if (t->small != t->il && il_ok(t->small)) ImageList_Destroy(t->small); } base_free(t); return 0;
	case WM_ERASEBKGND: return 1;
	case WM_PAINT: case WM_PRINTCLIENT: paint(t, (HDC)wp); return 0;
	case WM_SIZE: again(t); return 0;
	case WM_SETFONT: t->b.font = (HFONT)wp; if (t->head) SendMessageW(t->head, WM_SETFONT, wp, lp); measure(t); again(t); return 0;
	case WM_STYLECHANGED: if (wp == (WPARAM)GWL_STYLE) { if (mode(t) == REPORT) header_make(t); measure(t); again(t); } return 0;
	case WM_SETREDRAW: DefWindowProcW(h, m, wp, lp); t->quiet = !wp; if (wp) again(t); return 0;
	case WM_GETDLGCODE: return DLGC_WANTARROWS | DLGC_WANTCHARS;
	case WM_SETFOCUS: case WM_KILLFOCUS: t->hasfocus = m == WM_SETFOCUS; InvalidateRect(h, NULL, FALSE); notify(&t->b, t->hasfocus ? NM_SETFOCUS : NM_KILLFOCUS, NULL); return 0;
	case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_LBUTTONDBLCLK: KillTimer(h, 7); return button(t, m, lp);
	case WM_RBUTTONDBLCLK: { UINT f; int s; i = hit(t, pt_of(lp), &f, &s); activate(t, NM_RDBLCLK, i, s, pt_of(lp)); return 0; }
	case WM_MOUSEMOVE: { UINT f; int k = hit(t, pt_of(lp), &f, NULL); if (k != t->hot) { int o = t->hot; t->hot = k; if (t->ex & (LVS_EX_TRACKSELECT | LVS_EX_ONECLICKACTIVATE)) { redraw(t, o); redraw(t, k); } track_leave(h); } return 0; }
	case WM_MOUSELEAVE: i = t->hot; t->hot = -1; redraw(t, i); return 0;
	case WM_MOUSEWHEEL: { UINT k = 3; SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &k, 0); int d = GET_WHEEL_DELTA_WPARAM(wp) * (int)k / WHEEL_DELTA; if (mode(t) == LIST) scroll_to(t, 0, t->top_ - (d > 0 ? 1 : -1) * page(t)); else scroll_to(t, t->x, t->top_ - d * (mode(t) == REPORT ? 1 : t->h)); return 0; }
	case WM_KEYDOWN: key(t, wp, lp); return 0;
	case WM_CHAR: typed(t, (WCHAR)wp); return 0;
	case WM_VSCROLL: if (!lp) scroll(t, wp, TRUE); return 0;
	case WM_HSCROLL: if (!lp) scroll(t, wp, FALSE); return 0;
	case WM_TIMER: if (wp == 7) { KillTimer(h, 7); edit_begin(t, t->focus); } return 0;
	case WM_CC_EDITED: edit_done(t, wp != 0); return 0;
	case WM_APP + 0x3f11: again(t); return 0;
	case WM_COMMAND: return 0;
	case WM_NOTIFY: { NMHDR *n = (NMHDR *)lp; if (t->head && n->hwndFrom == t->head) return from_header(t, n); return 0; }

	case LVM_GETITEMCOUNT: return t->n;
	case LVM_SETITEMCOUNT:
		if (!owned(t)) return TRUE;
		moving(t);
		{
			int n = max(i, 0);
			if (n > t->room) { void *g = mem_grow(t->vsel, (SIZE_T)n + 256); if (!g) return FALSE; t->vsel = g; t->room = n + 256; }
			if (n > t->n) memset(t->vsel + t->n, 0, (SIZE_T)(n - t->n));
			t->n = n;
			if (t->focus >= n) t->focus = -1;
			if (t->mark >= n) t->mark = -1;
			if (lp & LVSICF_NOSCROLL) { int o = t->top_; again(t); t->top_ = min(o, max(n - page(t), 0)); }
			again(t);
			return TRUE;
		}
	case LVM_INSERTITEMW: case LVM_INSERTITEMA: moving(t); return insert(t, (LVITEMW *)lp, m == LVM_INSERTITEMA);
	case LVM_DELETEITEM: moving(t); return delete(t, i);
	case LVM_DELETEALLITEMS: moving(t); clear(t); return TRUE;
	case LVM_SETITEMW: case LVM_SETITEMA: {
		const LVITEMW *o = (LVITEMW *)lp;
		if (!set(t, o, m == LVM_SETITEMA)) return FALSE;
		if (o->mask & LVIF_STATE) state_set(t, o->iItem, o->state, o->stateMask);
		redraw(t, o->iItem);
		return TRUE;
	}
	case LVM_SETITEMTEXTW: case LVM_SETITEMTEXTA: { LVITEMW o = *(LVITEMW *)lp; o.mask = LVIF_TEXT; o.iItem = i; if (!set(t, &o, m == LVM_SETITEMTEXTA)) return FALSE; redraw(t, i); return TRUE; }
	case LVM_GETITEMTEXTW: case LVM_GETITEMTEXTA: { LVITEMW *o = (LVITEMW *)lp; if (!VALID) return 0; return text_out(text_of(t, i, o->iSubItem, b, COUNT(b)), o->pszText, o->cchTextMax, m == LVM_GETITEMTEXTA); }
	case LVM_GETITEMW: case LVM_GETITEMA: {
		LVITEMW *o = (LVITEMW *)lp;
		i = o->iItem;
		if (!VALID) return FALSE;
		if (o->mask & LVIF_TEXT) text_out(text_of(t, i, o->iSubItem, b, COUNT(b)), o->pszText, o->cchTextMax, m == LVM_GETITEMA);
		if (o->mask & LVIF_IMAGE) o->iImage = image_of(t, i, o->iSubItem);
		if (o->mask & LVIF_PARAM) o->lParam = t->v ? t->v[i].data : 0;
		if (o->mask & LVIF_STATE) o->state = full_state(t, i) & o->stateMask;
		if (o->mask & LVIF_INDENT) o->iIndent = t->v ? t->v[i].indent : 0;
		return TRUE;
	}
	case LVM_SETITEMSTATE: { const LVITEMW *o = (LVITEMW *)lp; if (i == -1) { for (int k = 0; k < t->n; k++) state_set(t, k, o->state & ~(UINT)LVIS_FOCUSED, o->stateMask); return TRUE; } return state_set(t, i, o->state, o->stateMask); }
	case LVM_GETITEMSTATE: return VALID ? full_state(t, i) & (UINT)lp : 0;
	case LVM_GETNEXTITEM: {
		UINT f = LOWORD(lp);
		UINT want = (f & LVNI_SELECTED ? LVIS_SELECTED : 0) | (f & LVNI_FOCUSED ? LVIS_FOCUSED : 0) | (f & LVNI_CUT ? LVIS_CUT : 0) | (f & LVNI_DROPHILITED ? LVIS_DROPHILITED : 0);
		int step = 1;
		if (f & LVNI_ABOVE) step = mode(t) == REPORT || mode(t) == LIST ? -1 : -across(t);
		else if (f & LVNI_BELOW) step = mode(t) == REPORT || mode(t) == LIST ? 1 : across(t);
		else if (f & LVNI_TOLEFT) step = mode(t) == LIST ? -page(t) : -1;
		else if (f & LVNI_TORIGHT) step = mode(t) == LIST ? page(t) : 1;
		if (want == LVIS_FOCUSED && i < 0) return t->focus;
		for (int k = i < 0 && step == 1 ? 0 : i + step; k >= 0 && k < t->n; k += step) if ((state_get(t, k) & want) == want) return k;
		return -1;
	}
	case LVM_GETSELECTEDCOUNT: { int n = 0; for (int k = 0; k < t->n; k++) n += (state_get(t, k) & LVIS_SELECTED) != 0; return n; }
	case LVM_GETSELECTIONMARK: return t->mark;
	case LVM_SETSELECTIONMARK: { int o = t->mark; t->mark = (int)lp; return o; }
	case LVM_FINDITEMW: case LVM_FINDITEMA: {
		const LVFINDINFOW *f = (LVFINDINFOW *)lp;
		if (f->flags & LVFI_PARAM) { for (int k = i + 1; k < t->n; k++) if (t->v && t->v[k].data == f->lParam) return k; return -1; }
		if (!(f->flags & (LVFI_STRING | LVFI_PARTIAL | LVFI_SUBSTRING))) return -1;
		AUTOFREE WCHAR *s = text_in(f->psz, m == LVM_FINDITEMA);
		return find_text(t, i, txt(s), f->flags);
	}
	case LVM_ENSUREVISIBLE: return see(t, i, (BOOL)lp);
	case LVM_SCROLL: scroll_to(t, t->x + i, t->top_ + (mode(t) == REPORT ? (int)lp / t->h : (int)lp)); return TRUE;
	case LVM_GETTOPINDEX: return mode(t) == REPORT || mode(t) == LIST ? t->top_ : 0;
	case LVM_GETCOUNTPERPAGE: return mode(t) == REPORT ? page(t) : mode(t) == LIST ? page(t) * across(t) : t->n;
	case LVM_REDRAWITEMS: for (int k = max(i, 0); k <= (int)lp && k < t->n; k++) redraw(t, k); return TRUE;
	case LVM_UPDATE: redraw(t, i); return TRUE;
	case LVM_GETITEMRECT: { RECT *r = (RECT *)lp; if (!VALID || !r) return FALSE; *r = part_rect(t, i, r->left); return TRUE; }
	case LVM_GETSUBITEMRECT: { RECT *r = (RECT *)lp; if (!VALID || !r || mode(t) != REPORT) return FALSE; *r = sub_rect(t, i, r->top, r->left); return TRUE; }
	case LVM_HITTEST: { LVHITTESTINFO *o = (LVHITTESTINFO *)lp; o->iItem = hit(t, o->pt, &o->flags, NULL); return o->iItem; }
	case LVM_SUBITEMHITTEST: { LVHITTESTINFO *o = (LVHITTESTINFO *)lp; o->iItem = hit(t, o->pt, &o->flags, &o->iSubItem); return o->iItem; }
	case LVM_GETITEMPOSITION: { RECT r; if (!VALID || !lp) return FALSE; r = part_rect(t, i, mode(t) == ICON ? LVIR_ICON : LVIR_BOUNDS); *(POINT *)lp = (POINT){ r.left, r.top }; return TRUE; }
	case LVM_SETITEMPOSITION: case LVM_SETITEMPOSITION32: {
		if (!VALID || !t->v || mode(t) != ICON || style_of(h) & LVS_AUTOARRANGE) return FALSE;
		if (!t->free_) { for (int k = 0, a = across(t); k < t->n; k++) t->v[k].pos = (POINT){ k % a * t->sx, k / a * t->sy }; t->free_ = TRUE; }
		t->v[i].pos = m == LVM_SETITEMPOSITION ? (POINT){ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) } : *(POINT *)lp;
		again(t);
		return TRUE;
	}
	case LVM_GETORIGIN: *(POINT *)lp = (POINT){ t->x, mode(t) == ICON ? t->top_ : 0 }; return TRUE;
	case LVM_GETVIEWRECT: { RECT r = area(t); if (mode(t) == REPORT) { r.right = 0; for (int k = 0, n = cols(t); k < n; k++) r.right = max(r.right, col_rect(t, k).right); r.bottom = r.top + t->n * t->h; } *(RECT *)lp = r; return TRUE; }
	case LVM_ARRANGE: t->free_ = FALSE; again(t); return TRUE;
	case LVM_GETSTRINGWIDTHW: case LVM_GETSTRINGWIDTHA: { AUTOFREE WCHAR *s = text_in((void *)lp, m == LVM_GETSTRINGWIDTHA); return text_size(font_of(&t->b), txt(s), -1).cx; }
	case LVM_SETICONSPACING: { LRESULT o = MAKELONG(t->sx, t->sy); if ((short)LOWORD(lp) == -1) t->sx = t->sy = 0; else { t->sx = LOWORD(lp) ? LOWORD(lp) : t->sx; t->sy = HIWORD(lp) ? HIWORD(lp) : t->sy; } measure(t); again(t); return o; }
	case LVM_GETITEMSPACING: return MAKELONG(wp ? t->colw : t->sx, wp ? t->h : t->sy);
	case LVM_SETIMAGELIST: { HIMAGELIST *l = wp == LVSIL_NORMAL ? &t->il : wp == LVSIL_SMALL ? &t->small : wp == LVSIL_STATE ? &t->state : NULL, o; if (!l) return 0; o = *l; if (l == &t->state && t->ownstate) { ImageList_Destroy(o); o = NULL; t->ownstate = FALSE; } *l = (HIMAGELIST)lp; if (l == &t->il) t->sx = t->sy = 0; measure(t); again(t); return (LRESULT)o; }
	case LVM_GETIMAGELIST: return (LRESULT)(wp == LVSIL_NORMAL ? t->il : wp == LVSIL_SMALL ? t->small : wp == LVSIL_STATE ? t->state : NULL);
	case LVM_GETBKCOLOR: return t->bk;
	case LVM_SETBKCOLOR: t->bk = (COLORREF)lp; InvalidateRect(h, NULL, FALSE); return TRUE;
	case LVM_GETTEXTCOLOR: return t->fg == CLR_DEFAULT ? SYS(WINDOWTEXT) : t->fg;
	case LVM_SETTEXTCOLOR: t->fg = (COLORREF)lp; InvalidateRect(h, NULL, FALSE); return TRUE;
	case LVM_GETTEXTBKCOLOR: return t->tbk;
	case LVM_SETTEXTBKCOLOR: t->tbk = (COLORREF)lp; InvalidateRect(h, NULL, FALSE); return TRUE;
	case LVM_GETCALLBACKMASK: return t->cb;
	case LVM_SETCALLBACKMASK: t->cb = (UINT)wp; return TRUE;
	case LVM_GETHEADER: return (LRESULT)t->head;
	case LVM_INSERTCOLUMNW: case LVM_INSERTCOLUMNA: { const LVCOLUMNW *c = (LVCOLUMNW *)lp; header_make(t); HDITEMW d = col_head(c); if (!(d.mask & HDI_FORMAT)) { d.mask |= HDI_FORMAT; d.fmt = HDF_LEFT | HDF_STRING; } if (!(d.mask & HDI_WIDTH)) { d.mask |= HDI_WIDTH; d.cxy = scale(10); } int at = (int)SendMessageW(t->head, m == LVM_INSERTCOLUMNA ? HDM_INSERTITEMA : HDM_INSERTITEMW, wp, (LPARAM)&d); for (int k = 0; at >= 0 && t->v && k < t->n; k++) if (at < t->v[k].nc && at < cols(t) - 1) { struct item *a = &t->v[k]; cell_make(a, a->nc); memmove(&a->c[at + 1], &a->c[at], (SIZE_T)(a->nc - 1 - at) * sizeof *a->c); a->c[at] = (struct cell){ NULL, -1 }; } again(t); return at; }
	case LVM_DELETECOLUMN: if (!t->head || !SendMessageW(t->head, HDM_DELETEITEM, wp, 0)) return FALSE; for (int k = 0; t->v && k < t->n; k++) if (i < t->v[k].nc) { struct item *a = &t->v[k]; text_free(a->c[i].text); memmove(&a->c[i], &a->c[i + 1], (SIZE_T)(a->nc - i - 1) * sizeof *a->c); a->nc--; } again(t); return TRUE;
	case LVM_SETCOLUMNW: case LVM_SETCOLUMNA: { HDITEMW d = col_head((LVCOLUMNW *)lp); if (!t->head) return FALSE; if (d.mask & HDI_FORMAT) { HDITEMW o = { .mask = HDI_FORMAT }; SendMessageW(t->head, HDM_GETITEMW, wp, (LPARAM)&o); d.fmt |= o.fmt & (HDF_SORTUP | HDF_SORTDOWN); } LRESULT r = SendMessageW(t->head, m == LVM_SETCOLUMNA ? HDM_SETITEMA : HDM_SETITEMW, wp, (LPARAM)&d); again(t); return r; }
	case LVM_GETCOLUMNW: case LVM_GETCOLUMNA: {
		LVCOLUMNW *c = (LVCOLUMNW *)lp;
		HDITEMW d = { .mask = HDI_FORMAT | HDI_WIDTH | HDI_IMAGE | HDI_ORDER | (c->mask & LVCF_TEXT ? HDI_TEXT : 0), .pszText = c->pszText, .cchTextMax = c->cchTextMax };
		if (!t->head || !SendMessageW(t->head, m == LVM_GETCOLUMNA ? HDM_GETITEMA : HDM_GETITEMW, wp, (LPARAM)&d)) return FALSE;
		if (c->mask & LVCF_FMT) c->fmt = d.fmt & HDF_JUSTIFYMASK;
		if (c->mask & LVCF_WIDTH) c->cx = d.cxy;
		if (c->mask & LVCF_IMAGE) c->iImage = d.iImage;
		if (c->mask & LVCF_ORDER) c->iOrder = d.iOrder;
		if (c->mask & LVCF_SUBITEM) c->iSubItem = i;
		return TRUE;
	}
	case LVM_GETCOLUMNWIDTH: { HDITEMW d = { .mask = HDI_WIDTH }; if (mode(t) == LIST) return t->colw; return t->head && SendMessageW(t->head, HDM_GETITEMW, wp, (LPARAM)&d) ? d.cxy : 0; }
	case LVM_SETCOLUMNWIDTH: {
		int w = (short)LOWORD(lp);
		if (lp > 0 && lp < 0x7fffffff) w = (int)lp;
		if (mode(t) == LIST) { if (w > 0) t->colw = w; again(t); return TRUE; }
		if (!t->head) return FALSE;
		HDITEMW d = { .mask = HDI_WIDTH, .cxy = col_width(t, i, w) };
		return SendMessageW(t->head, HDM_SETITEMW, wp, (LPARAM)&d);
	}
	case LVM_SETCOLUMNORDERARRAY: { LRESULT r = t->head ? SendMessageW(t->head, HDM_SETORDERARRAY, wp, lp) : FALSE; again(t); return r; }
	case LVM_GETCOLUMNORDERARRAY: return t->head ? SendMessageW(t->head, HDM_GETORDERARRAY, wp, lp) : FALSE;
	case LVM_SETSELECTEDCOLUMN: t->sortcol = i; return 0;
	case LVM_GETSELECTEDCOLUMN: return (UINT)t->sortcol;
	case LVM_SORTITEMS: moving(t); return sort(t, (PFNLVCOMPARE)lp, (LPARAM)wp, FALSE);
	case LVM_SORTITEMSEX: moving(t); return sort(t, (PFNLVCOMPARE)lp, (LPARAM)wp, TRUE);
	case LVM_EDITLABELW: case LVM_EDITLABELA: if (i < 0) { if (t->edit) label_end(t->edit, FALSE); return 0; } SetFocus(h); return (LRESULT)edit_begin(t, i);
	case LVM_GETEDITCONTROL: return (LRESULT)t->edit;
	case LVM_CANCELEDITLABEL: if (t->edit) label_end(t->edit, FALSE); return 0;
	case LVM_SETEXTENDEDLISTVIEWSTYLE: {
		DWORD o = t->ex;
		t->ex = wp ? (o & ~(DWORD)wp) | ((DWORD)lp & (DWORD)wp) : (DWORD)lp;
		if ((t->ex ^ o) & LVS_EX_CHECKBOXES) {
			if (t->ex & LVS_EX_CHECKBOXES) { if (!t->state) { t->state = boxes(); t->ownstate = TRUE; } for (int k = 0; t->v && k < t->n; k++) if (!(t->v[k].state & LVIS_STATEIMAGEMASK)) t->v[k].state |= INDEXTOSTATEIMAGEMASK(1); }
			else { if (t->ownstate) ImageList_Destroy(t->state); t->state = NULL; t->ownstate = FALSE; for (int k = 0; t->v && k < t->n; k++) t->v[k].state &= ~(UINT)LVIS_STATEIMAGEMASK; }
		}
		if ((t->ex ^ o) & LVS_EX_HEADERDRAGDROP && t->head) { DWORD s = style_of(t->head); SetWindowLongPtrW(t->head, GWL_STYLE, (LONG_PTR)(t->ex & LVS_EX_HEADERDRAGDROP ? s | HDS_DRAGDROP : s & ~(DWORD)HDS_DRAGDROP)); }
		measure(t);
		again(t);
		return o;
	}
	case LVM_GETEXTENDEDLISTVIEWSTYLE: return t->ex;
	case LVM_GETHOTITEM: return t->hot;
	case LVM_SETHOTITEM: { int o = t->hot; t->hot = i; redraw(t, o); redraw(t, i); return o; }
	case LVM_SETHOTCURSOR: case LVM_GETHOTCURSOR: case LVM_SETHOVERTIME: case LVM_GETHOVERTIME: case LVM_SETWORKAREAS: case LVM_GETNUMBEROFWORKAREAS: return 0;
	case LVM_GETTOOLTIPS: return (LRESULT)t->tip;
	case LVM_SETTOOLTIPS: { HWND o = t->tip; t->tip = (HWND)wp; return (LRESULT)o; }
	case LVM_GETVIEW: return mode(t) == REPORT ? LV_VIEW_DETAILS : mode(t) == LIST ? LV_VIEW_LIST : mode(t) == SMALL ? LV_VIEW_SMALLICON : LV_VIEW_ICON;
	case LVM_SETVIEW: { static const BYTE v[5] = { LVS_ICON, LVS_REPORT, LVS_SMALLICON, LVS_LIST, LVS_ICON }; if (i < 0 || i > 4) return -1; SetWindowLongPtrW(h, GWL_STYLE, (LONG_PTR)((style_of(h) & ~(DWORD)LVS_TYPEMASK) | v[i])); return 1; }
	case LVM_ISITEMVISIBLE: { RECT r, a = area(t), q; if (!VALID) return FALSE; r = item_rect(t, i); return IntersectRect(&q, &r, &a); }
	case LVM_APPROXIMATEVIEWRECT: { int n = i < 0 ? t->n : i, w = 0; for (int k = 0, c = cols(t); k < c; k++) w = max(w, (int)col_rect(t, k).right); return MAKELRESULT(w, head_h(t) + n * t->h); }
	case LVM_MAPINDEXTOID: return i;
	case LVM_MAPIDTOINDEX: return i;
	/* groups, tiles and pictures behind the items: not there */
	case LVM_ENABLEGROUPVIEW: case LVM_ISGROUPVIEWENABLED: return 0;
	case LVM_INSERTGROUP: case LVM_SETGROUPINFO: case LVM_GETGROUPINFO: case LVM_REMOVEGROUP: return -1;
	}
	return base_proc(&t->b, h, m, wp, lp);
}
void list_init(void) { cc_class(WC_LISTVIEWW, proc, CS_DBLCLKS, 32512); }
