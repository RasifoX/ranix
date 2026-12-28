/* SPDX-License-Identifier: EUPL-1.2 */
/* tree.c: items below items */
#include "cc.h"

#define NODE 0x45444f4eu
struct node { DWORD magic; struct node *up, *child, *last, *next, *prev; WCHAR *text; int image, sel, expd, kids, tall; UINT state; LPARAM data; int row, level; };      /* row: place among the lines, -1 = not to be seen */
struct tree {
	struct base b;
	struct node root, *sel, *top_, *hot, *drop, *mark, *press;
	struct node **row; int nrow, room, count;
	BOOL stale, quiet;
	HIMAGELIST il, state;
	int h, indent, first, x, width;
	COLORREF bk, fg, line, ins;
	BOOL hset;
	HWND edit, tip; struct node *edited; WCHAR *edtext;
	DWORD ex;
	POINT at; UINT button;
	WCHAR find[64]; DWORD findtime;
	BOOL focus, insafter;
};
static struct node *node_of(struct tree *t, HTREEITEM i) { struct node *n = (struct node *)i; if (i == TVI_ROOT || !i) return i ? &t->root : NULL; return !((ULONG_PTR)n & 7) && n->magic == NODE ? n : NULL; }
static HTREEITEM item(struct tree *t, struct node *n) { return n == &t->root ? NULL : (HTREEITEM)n; }

static void lines(struct tree *t)
{
	/* the open part of the tree as a list */
	if (!t->stale) return;
	t->stale = FALSE;
	for (int i = 0; i < t->nrow; i++) if (t->row[i]->magic == NODE) t->row[i]->row = -1;
	t->nrow = 0;
	int y = 0, level = 0;
	for (struct node *n = t->root.child; n; ) {
		if (t->nrow == t->room) { void *g = mem_grow(t->row, (SIZE_T)(t->room * 2 + 64) * sizeof *t->row); if (!g) return; t->row = g; t->room = t->room * 2 + 64; }
		n->row = t->nrow; n->level = level;
		t->row[t->nrow++] = n;
		y += max(n->tall, 1);
		if (n->child && n->state & TVIS_EXPANDED) { n = n->child; level++; continue; }
		while (n && !n->next) { n = n->up; level--; if (n == &t->root) n = NULL; }
		if (n) n = n->next;
	}
}
static const WCHAR *text_of(struct tree *t, struct node *n, WCHAR *buf, int max);
static int image_of(struct tree *t, struct node *n, BOOL sel);
static BOOL kids_of(struct tree *t, struct node *n);
static BOOL ask(struct tree *t, struct node *n, UINT mask, NMTVDISPINFOW *d, WCHAR *buf, int max)
{
	*d = (NMTVDISPINFOW){ .item = { .mask = mask, .hItem = item(t, n), .state = n->state, .lParam = n->data, .pszText = buf, .cchTextMax = max } };
	if (t->b.ansi && mask & TVIF_TEXT) {
		char a[512] = "";
		d->item.pszText = (LPWSTR)a;
		d->item.cchTextMax = COUNT(a);
		notify(&t->b, TVN_GETDISPINFOA, d);
		MultiByteToWideChar(CP_ACP, 0, (char *)d->item.pszText, -1, buf, max);
		d->item.pszText = buf;
	} else notify(&t->b, t->b.ansi ? TVN_GETDISPINFOA : TVN_GETDISPINFOW, d);
	return TRUE;
}
static const WCHAR *text_of(struct tree *t, struct node *n, WCHAR *buf, int max) { NMTVDISPINFOW d; if (!IS_CB(n->text)) return txt(n->text); *buf = 0; ask(t, n, TVIF_TEXT, &d, buf, max); return d.item.pszText ? d.item.pszText : L""; }
static int image_of(struct tree *t, struct node *n, BOOL sel) { NMTVDISPINFOW d; int v = sel ? n->sel : n->image; WCHAR b[4]; if (v != I_IMAGECALLBACK) return v; ask(t, n, sel ? TVIF_SELECTEDIMAGE : TVIF_IMAGE, &d, b, 0); return sel ? d.item.iSelectedImage : d.item.iImage; }
static BOOL kids_of(struct tree *t, struct node *n) { NMTVDISPINFOW d; WCHAR b[4]; if (n->kids == I_CHILDRENCALLBACK) { ask(t, n, TVIF_CHILDREN, &d, b, 0); return d.item.cChildren > 0; } return n->child || n->kids > 0; }

static int row_y(const struct tree *t, int r) { int y = 0; if (r >= t->first) for (int i = t->first; i < r && i < t->nrow; i++) y += max(t->row[i]->tall, 1); else for (int i = r; i < t->first; i++) y -= max(t->row[i]->tall, 1); return y * t->h; }
static int page(const struct tree *t) { RECT r; GetClientRect(t->b.h, &r); return max(r.bottom / max(t->h, 1), 1); }
static BOOL at_root(const struct tree *t) { DWORD s = style_of(t->b.h); return (s & TVS_LINESATROOT) != 0 && s & (TVS_HASLINES | TVS_HASBUTTONS); }
static BOOL has_state(const struct tree *t, const struct node *n) { return t->state && n->state >> 12 & 15; }
static int text_x(const struct tree *t, const struct node *n) { return (n->level + at_root(t)) * t->indent - t->x + (has_state(t, n) ? il_size(t->state).cx + scale(3) : 0) + (t->il ? il_size(t->il).cx + scale(3) : 0); }
static RECT text_rect(struct tree *t, struct node *n)
{
	WCHAR b[512];
	const WCHAR *s = text_of(t, n, b, COUNT(b));
	int x = text_x(t, n), y = row_y(t, n->row);
	HFONT f = font_of(&t->b);
	int w = *s ? text_size(f, s, -1).cx : 0;
	if (n->state & TVIS_BOLD) w += w / 12 + 2;
	return (RECT){ x, y, x + w + scale(6), y + t->h * max(n->tall, 1) };
}
static void bars(struct tree *t)
{
	HWND h = t->b.h;
	lines(t);
	if (style_of(h) & TVS_NOSCROLL) return;
	int p = page(t), w = 0;
	t->first = min(max(t->first, 0), max(t->nrow - p, 0));
	SCROLLINFO s = { .cbSize = sizeof s, .fMask = SIF_ALL, .nMax = max(t->nrow - 1, 0), .nPage = (UINT)p, .nPos = t->first };
	SetScrollInfo(h, SB_VERT, &s, TRUE);
	if (style_of(h) & TVS_NOHSCROLL) return;
	RECT c;
	GetClientRect(h, &c);
	int k = t->x;
	t->x = 0;
	for (int i = 0; i < t->nrow; i++) if (t->row[i]->text && !IS_CB(t->row[i]->text)) w = max(w, (int)text_rect(t, t->row[i]).right);
	t->width = w;
	t->x = min(k, max(w - c.right, 0));
	s = (SCROLLINFO){ .cbSize = sizeof s, .fMask = SIF_ALL, .nMax = max(w - 1, 0), .nPage = (UINT)max(c.right, 0), .nPos = t->x };
	SetScrollInfo(h, SB_HORZ, &s, TRUE);
}
static void again(struct tree *t) { t->stale = TRUE; if (t->quiet) return; bars(t); InvalidateRect(t->b.h, NULL, FALSE); }
static void redraw(struct tree *t, struct node *n) { RECT r; if (!n || n->row < 0) return; GetClientRect(t->b.h, &r); r.top = row_y(t, n->row); r.bottom = r.top + t->h * max(n->tall, 1); InvalidateRect(t->b.h, &r, FALSE); }

static void item_out(struct tree *t, struct node *n, TVITEMW *o) { memset(o, 0, sizeof *o); if (!n) return; o->mask = TVIF_HANDLE | TVIF_PARAM | TVIF_STATE | TVIF_IMAGE | TVIF_SELECTEDIMAGE; o->hItem = item(t, n); o->lParam = n->data; o->state = n->state; o->stateMask = ~0u; o->iImage = n->image; o->iSelectedImage = n->sel; o->cChildren = n->kids; }
static LRESULT tell(struct tree *t, UINT w, UINT a, UINT action, struct node *was, struct node *now, POINT p)
{
	NMTREEVIEWW n = { .action = action, .ptDrag = p };
	item_out(t, was, &n.itemOld);
	item_out(t, now, &n.itemNew);
	return notify(&t->b, t->b.ansi ? a : w, &n);
}
static struct node *opened_parent(struct node *n, const struct node *root) { struct node *r = NULL; for (struct node *u = n->up; u && u != root; u = u->up) if (!(u->state & TVIS_EXPANDED)) r = u; return r; }

static BOOL expand(struct tree *t, struct node *n, UINT what, BOOL user)
{
	BOOL open = (n->state & TVIS_EXPANDED) != 0, want = (what & 3) == TVE_TOGGLE ? !open : (what & 3) == TVE_EXPAND;
	HWND h = t->b.h;
	if (n == &t->root) return FALSE;
	if (want == open && !(what & TVE_COLLAPSERESET)) return FALSE;
	/* told the first time only, unless the user does it */
	if (user || !(n->state & TVIS_EXPANDEDONCE) || !want) {
		if (tell(t, TVN_ITEMEXPANDINGW, TVN_ITEMEXPANDINGA, want ? TVE_EXPAND : TVE_COLLAPSE, NULL, n, (POINT){ 0, 0 }) || !IsWindow(h)) return FALSE;
	}
	if (want && !n->child) return FALSE;
	n->state = want ? n->state | TVIS_EXPANDED | TVIS_EXPANDEDONCE : n->state & ~(UINT)TVIS_EXPANDED;
	if (!want) for (struct node *s = t->sel; s; s = s->up) if (s->up == n) { PostMessageW(h, WM_APP + 0x3f10, 0, 0); break; }
	if (what & TVE_COLLAPSERESET && !want) { while (n->child) { SendMessageW(h, TVM_DELETEITEM, 0, (LPARAM)n->child); } n->state &= ~(UINT)TVIS_EXPANDEDONCE; }
	again(t);
	tell(t, TVN_ITEMEXPANDEDW, TVN_ITEMEXPANDEDA, want ? TVE_EXPAND : TVE_COLLAPSE, NULL, n, (POINT){ 0, 0 });
	return TRUE;
}
static void see(struct tree *t, struct node *n)
{
	for (struct node *u; (u = opened_parent(n, &t->root)); ) if (!expand(t, u, TVE_EXPAND, FALSE)) { u->state |= TVIS_EXPANDED; again(t); }
	lines(t);
	if (n->row < 0) return;
	int p = page(t), o = t->first;
	if (n->row < t->first) t->first = n->row; else if (n->row >= t->first + p) t->first = n->row - p + 1;
	if (o != t->first) { bars(t); InvalidateRect(t->b.h, NULL, FALSE); }
}
static BOOL choose(struct tree *t, struct node *n, UINT why)
{
	struct node *o = t->sel;
	HWND h = t->b.h;
	if (n == o) { if (n) see(t, n); return TRUE; }
	if (tell(t, TVN_SELCHANGINGW, TVN_SELCHANGINGA, why, o, n, (POINT){ 0, 0 }) || !IsWindow(h)) return FALSE;
	if (n && n->magic != NODE) return FALSE;
	if (o) { o->state &= ~(UINT)TVIS_SELECTED; redraw(t, o); }
	t->sel = n;
	if (n) { n->state |= TVIS_SELECTED; see(t, n); redraw(t, n); if (style_of(h) & TVS_SINGLEEXPAND && why == TVC_BYMOUSE && n->child) expand(t, n, TVE_TOGGLE, TRUE); }
	tell(t, TVN_SELCHANGEDW, TVN_SELCHANGEDA, why, o, n, (POINT){ 0, 0 });
	return TRUE;
}

/* ---- building -------------------------------------------------------------------------------------------------------------------- */

static void link_after(struct node *up, struct node *n, struct node *after)
{
	n->up = up;
	n->prev = after;
	n->next = after ? after->next : up->child;
	if (after) after->next = n; else up->child = n;
	if (n->next) n->next->prev = n; else up->last = n;
}
static void set(struct tree *t, struct node *n, const TVITEMEXW *i, BOOL ansi)
{
	UNUSED(t);
	if (i->mask & TVIF_TEXT) { text_free(n->text); n->text = text_in(i->pszText, ansi); }
	if (i->mask & TVIF_IMAGE) n->image = i->iImage;
	if (i->mask & TVIF_SELECTEDIMAGE) n->sel = i->iSelectedImage;
	if (i->mask & TVIF_EXPANDEDIMAGE) n->expd = i->iExpandedImage;
	if (i->mask & TVIF_CHILDREN) n->kids = i->cChildren;
	if (i->mask & TVIF_PARAM) n->data = i->lParam;
	if (i->mask & TVIF_STATE) n->state = (n->state & ~i->stateMask) | (i->state & i->stateMask);
	if (i->mask & TVIF_INTEGRAL) n->tall = max(i->iIntegral, 1);
}
static LRESULT insert(struct tree *t, const TVINSERTSTRUCTW *i, BOOL ansi)
{
	struct node *up = i->hParent ? node_of(t, i->hParent) : &t->root, *n = up ? mem_get(sizeof *n) : NULL, *after = NULL;
	if (!n) return 0;
	*n = (struct node){ .magic = NODE, .row = -1, .tall = 1 };
	set(t, n, &i->itemex, ansi);
	if (style_of(t->b.h) & TVS_CHECKBOXES && !(n->state & TVIS_STATEIMAGEMASK)) n->state |= INDEXTOSTATEIMAGEMASK(1);
	HTREEITEM a = i->hInsertAfter;
	if (a == TVI_FIRST) after = NULL;
	else if (a == TVI_SORT) { WCHAR b[512], c[512]; for (struct node *k = up->child; k && lstrcmpiW(text_of(t, k, b, 512), text_of(t, n, c, 512)) <= 0; k = k->next) after = k; }
	else { after = a && a != TVI_LAST && a != TVI_ROOT ? node_of(t, a) : up->last; if (after && after->up != up) after = up->last; }
	link_after(up, n, after);
	t->count++;
	/* what stands inside a closed item changes nothing that can be seen */
	if (up == &t->root || (up->state & TVIS_EXPANDED) || up->child == n) again(t);
	return (LRESULT)n;
}
static void kill(struct tree *t, struct node *n)
{
	for (struct node *k = n->child, *x; k; k = x) { x = k->next; kill(t, k); }
	n->child = n->last = NULL;
	if (n == &t->root) return;
	tell(t, TVN_DELETEITEMW, TVN_DELETEITEMA, 0, n, NULL, (POINT){ 0, 0 });
	if (t->sel == n) t->sel = NULL;
	if (t->hot == n) t->hot = NULL;
	if (t->drop == n) t->drop = NULL;
	if (t->mark == n) t->mark = NULL;
	if (t->press == n) t->press = NULL;
	if (t->edited == n) t->edited = NULL;
	if (n->row >= 0 && n->row < t->nrow && t->row[n->row] == n) { t->nrow = 0; t->stale = TRUE; for (int i = 0; i < 0; i++) { } }
	text_free(n->text);
	n->magic = 0;
	t->count--;
	mem_put(n);
}
static BOOL delete(struct tree *t, struct node *n)
{
	if (!n) return FALSE;
	/* the list of lines points into what goes */
	lines(t);
	for (int i = 0; i < t->nrow; i++) t->row[i]->row = -1;
	t->nrow = 0;
	t->stale = TRUE;
	if (n == &t->root) { kill(t, n); t->first = 0; again(t); return TRUE; }
	struct node *to = NULL;
	for (struct node *s = t->sel; s; s = s->up) if (s == n) to = n->next ? n->next : n->prev ? n->prev : n->up;
	if (to == &t->root) to = NULL;
	BOOL was = to != NULL;
	struct node *up = n->up, *p = n->prev, *x = n->next;
	if (was) { if (t->sel) t->sel->state &= ~(UINT)TVIS_SELECTED; }
	struct node *old = was ? t->sel : NULL;
	UNUSED(old);
	kill(t, n);
	if (p) p->next = x; else up->child = x;
	if (x) x->prev = p; else up->last = p;
	if (was) choose(t, to, TVC_UNKNOWN);
	again(t);
	return TRUE;
}
static void sort(struct tree *t, struct node *up, const TVSORTCB *cb, BOOL deep)
{
	/* insertion into a new chain; stable */
	struct node *list = up->child, *next;
	WCHAR a[512], b[512];
	up->child = up->last = NULL;
	for (struct node *n = list; n; n = next) {
		next = n->next;
		struct node *after = up->last;
		while (after && (cb ? cb->lpfnCompare(after->data, n->data, cb->lParam) : lstrcmpiW(text_of(t, after, a, 512), text_of(t, n, b, 512))) > 0) after = after->prev;
		link_after(up, n, after);
		if (deep && n->child) sort(t, n, cb, TRUE);
	}
	again(t);
}

/* ---- drawing ------------------------------------------------------------------------------------------------------------------------ */

static void dots(HDC dc, int x0, int y0, int x1, int y1, COLORREF c) { if (y0 == y1) { for (int x = x0 | 1; x < x1; x += 2) SetPixelV(dc, x, y0, c); } else for (int y = y0 | 1; y < y1; y += 2) SetPixelV(dc, x0, y, c); }
static void row_paint(struct tree *t, HDC dc, struct node *n, int y, int width)
{
	DWORD st = style_of(t->b.h);
	int hh = t->h * max(n->tall, 1), mid = y + hh / 2, x = (n->level + at_root(t)) * t->indent - t->x;
	BOOL sel = (n->state & TVIS_SELECTED) != 0 && !(t->drop && t->drop != n), drop = n == t->drop || n->state & TVIS_DROPHILITED, focus = t->focus, off = st & WS_DISABLED;
	COLORREF fg = t->fg == (COLORREF)-1 ? SYS(WINDOWTEXT) : t->fg, bk = t->bk == (COLORREF)-1 ? SYS(WINDOW) : t->bk, lc = t->line == CLR_DEFAULT ? RGB(160, 160, 160) : t->line;
	BOOL full = st & TVS_FULLROWSELECT && !(st & TVS_HASLINES), show = sel && (focus || st & TVS_SHOWSELALWAYS);
	COLORREF tb = bk;
	if (drop || (show && focus)) { tb = SYS(HIGHLIGHT); fg = SYS(HIGHLIGHTTEXT); } else if (show) tb = SELGREY; else if (n == t->hot && st & TVS_TRACKSELECT) fg = RGB(0, 102, 204);
	if (off) fg = SYS(GRAYTEXT);
	HFONT f = font_of(&t->b), own = NULL;
	if (n->state & TVIS_BOLD) { LOGFONTW l; GetObjectW(f, sizeof l, &l); l.lfWeight = 700; f = own = CreateFontIndirectW(&l); }
	HGDIOBJ of = SelectObject(dc, f);
	SetTextColor(dc, fg);
	SetBkColor(dc, tb);
	RECT line = { 0, y, width, y + hh };
	NMTVCUSTOMDRAW cd = { .nmcd = { .dwDrawStage = CDDS_ITEMPREPAINT, .hdc = dc, .rc = line, .dwItemSpec = (DWORD_PTR)n, .lItemlParam = n->data, .uItemState = (sel ? CDIS_SELECTED : 0) | (focus && sel ? CDIS_FOCUS : 0) | (n == t->hot ? CDIS_HOT : 0) }, .clrText = fg, .clrTextBk = tb, .iLevel = n->level };
	LRESULT c = t->ex & 0x80000000 ? notify(&t->b, NM_CUSTOMDRAW, &cd) : 0;
	if (c & CDRF_SKIPDEFAULT) { SelectObject(dc, of); if (own) DeleteObject(own); return; }
	fg = cd.clrText; tb = cd.clrTextBk;
	fill(dc, &line, full && (drop || show) ? tb : bk);
	if (st & TVS_HASLINES && n->level + at_root(t) > 0) {
		int lx = x - t->indent / 2;
		dots(dc, lx, mid, x, mid, lc);
		if (n->prev || n->up != &t->root) dots(dc, lx, y, lx, mid, lc);
		if (n->next) dots(dc, lx, mid, lx, y + hh, lc);
		for (struct node *u = n->up; u && u != &t->root; u = u->up) if (u->next && u->level + at_root(t) > 0) { int ux = (u->level + at_root(t)) * t->indent - t->x - t->indent / 2; dots(dc, ux, y, ux, y + hh, lc); }
	}
	if (st & TVS_HASBUTTONS && n->level + at_root(t) > 0 && kids_of(t, n)) {
		int k = scale(9) | 1, bx = x - t->indent / 2 - k / 2, by = mid - k / 2;
		RECT b = { bx, by, bx + k, by + k };
		fill(dc, &b, RGB(255, 255, 255));
		frame(dc, &b, RGB(145, 145, 145));
		hline(dc, bx + 2, bx + k - 2, mid, RGB(64, 64, 64));
		if (!(n->state & TVIS_EXPANDED)) vline(dc, bx + k / 2, by + 2, by + k - 2, RGB(64, 64, 64));
	}
	if (has_state(t, n)) { SIZE z = il_size(t->state); il_draw(t->state, n->state >> 12 & 15, dc, x, y + (hh - z.cy) / 2, ILD_TRANSPARENT, FALSE); x += z.cx + scale(3); }
	if (t->il) {
		SIZE z = il_size(t->il);
		int i = image_of(t, n, sel);
		if (i >= 0 && i != I_IMAGENONE) il_draw(t->il, i, dc, x, y + (hh - z.cy) / 2, ILD_TRANSPARENT | (n->state & TVIS_OVERLAYMASK) | (n->state & TVIS_CUT ? ILD_BLEND50 : 0), FALSE);
		x += z.cx + scale(3);
	}
	WCHAR b[512];
	const WCHAR *s = text_of(t, n, b, COUNT(b));
	SIZE z = { 0, 0 };
	GetTextExtentPoint32W(dc, s, (int)wcslen(s), &z);
	RECT q = { x, y, x + z.cx + scale(6), y + hh };
	if (t->edited != n) {
		if (tb != bk && !full) fill(dc, &q, tb);
		SetTextColor(dc, fg);
		SetBkMode(dc, TRANSPARENT);
		RECT w = q;
		w.left += scale(3);
		DrawTextW(dc, s, -1, &w, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_NOCLIP);
		if (focus && sel && !(SendMessageW(t->b.h, WM_QUERYUISTATE, 0, 0) & UISF_HIDEFOCUS)) { SetTextColor(dc, 0); SetBkColor(dc, 0xffffff); DrawFocusRect(dc, full ? &line : &q); }
	}
	if (t->mark == n) hline(dc, x, q.right, t->insafter ? y + hh - 1 : y, t->ins == CLR_DEFAULT ? 0 : t->ins);
	SelectObject(dc, of);
	if (own) DeleteObject(own);
	if (c & CDRF_NOTIFYPOSTPAINT) { cd.nmcd.dwDrawStage = CDDS_ITEMPOSTPAINT; notify(&t->b, NM_CUSTOMDRAW, &cd); }
}
static void paint(struct tree *t, HDC given)
{
	struct buf b;
	lines(t);
	HDC dc = buf_begin(&b, t->b.h, given);
	if (dc) {
		fill(dc, &b.r, t->bk == (COLORREF)-1 ? SYS(WINDOW) : t->bk);
		NMTVCUSTOMDRAW cd = { .nmcd = { .dwDrawStage = CDDS_PREPAINT, .hdc = dc, .rc = b.r } };
		LRESULT c = notify(&t->b, NM_CUSTOMDRAW, &cd);
		if (c & CDRF_NOTIFYITEMDRAW) t->ex |= 0x80000000; else t->ex &= 0x7fffffff;
		if (!(c & CDRF_SKIPDEFAULT)) for (int i = max(t->first, 0), y = 0; i < t->nrow && y < b.r.bottom; i++) { RECT r = { 0, y, b.r.right, y + t->h * max(t->row[i]->tall, 1) }; if (RectVisible(dc, &r)) row_paint(t, dc, t->row[i], y, b.r.right); y = r.bottom; }
		if (c & CDRF_NOTIFYPOSTPAINT) { cd.nmcd.dwDrawStage = CDDS_POSTPAINT; notify(&t->b, NM_CUSTOMDRAW, &cd); }
	}
	buf_end(&b);
}

/* ---- pointer and keys ----------------------------------------------------------------------------------------------------------------- */

static struct node *hit(struct tree *t, POINT p, UINT *f)
{
	RECT c;
	lines(t);
	GetClientRect(t->b.h, &c);
	*f = 0;
	if (p.y < 0) *f |= TVHT_ABOVE; else if (p.y >= c.bottom) *f |= TVHT_BELOW;
	if (p.x < 0) *f |= TVHT_TOLEFT; else if (p.x >= c.right) *f |= TVHT_TORIGHT;
	if (*f) return NULL;
	for (int i = t->first, y = 0; i < t->nrow; i++) {
		struct node *n = t->row[i];
		int hh = t->h * max(n->tall, 1);
		if (p.y < y + hh) {
			int x = (n->level + at_root(t)) * t->indent - t->x;
			RECT r = text_rect(t, n);
			if (p.x < x) *f = p.x >= x - t->indent && style_of(t->b.h) & TVS_HASBUTTONS && kids_of(t, n) ? TVHT_ONITEMBUTTON : TVHT_ONITEMINDENT;
			else if (has_state(t, n) && p.x < x + il_size(t->state).cx + scale(3)) *f = TVHT_ONITEMSTATEICON;
			else *f = p.x < r.left ? TVHT_ONITEMICON : p.x < r.right ? TVHT_ONITEMLABEL : TVHT_ONITEMRIGHT;
			return n;
		}
		y += hh;
	}
	*f = TVHT_NOWHERE;
	return NULL;
}
static BOOL on_item(const struct tree *t, UINT f) { return f & TVHT_ONITEM || (style_of(t->b.h) & TVS_FULLROWSELECT && f & TVHT_ONITEMRIGHT); }
static void check(struct tree *t, struct node *n)
{
	int k = (int)(n->state >> 12 & 15), max_ = ImageList_GetImageCount(t->state) - 1;
	n->state = (n->state & ~(UINT)TVIS_STATEIMAGEMASK) | INDEXTOSTATEIMAGEMASK((UINT)(k >= max_ ? 1 : k + 1));
	redraw(t, n);
}
static HWND edit_begin(struct tree *t, struct node *n)
{
	WCHAR b[512];
	if (!n || !(style_of(t->b.h) & TVS_EDITLABELS)) return NULL;
	see(t, n);
	NMTVDISPINFOW d = { 0 };
	item_out(t, n, &d.item);
	RECT r = text_rect(t, n), c;
	GetClientRect(t->b.h, &c);
	r.right = min(max(r.right + scale(20), r.left + scale(60)), c.right);
	t->edit = label_edit(t->b.h, &r, text_of(t, n, b, COUNT(b)), font_of(&t->b));
	if (!t->edit) return NULL;
	if (notify(&t->b, t->b.ansi ? TVN_BEGINLABELEDITA : TVN_BEGINLABELEDITW, &d)) { DestroyWindow(t->edit); return t->edit = NULL; }
	t->edited = n;
	ShowWindow(t->edit, SW_SHOW);
	SetFocus(t->edit);
	SendMessageW(t->edit, EM_SETSEL, 0, -1);
	return t->edit;
}
static void edit_done(struct tree *t, BOOL take)
{
	int k = GetWindowTextLengthW(t->edit) + 1;
	AUTOFREE WCHAR *b = mem_get((SIZE_T)k * sizeof *b);
	AUTOFREE char *a = NULL;
	struct node *n = t->edited;
	HWND h = t->b.h;
	if (!n) { t->edit = NULL; return; }
	if (b) { *b = 0; GetWindowTextW(t->edit, b, k); }
	if (!b || (t->b.ansi && !(a = ansi_of(CP_ACP, b, -1)))) take = FALSE;
	t->edited = NULL;
	t->edit = NULL;
	NMTVDISPINFOW d = { 0 };
	item_out(t, n, &d.item);
	d.item.mask = TVIF_HANDLE | TVIF_PARAM | (take ? TVIF_TEXT : 0);
	d.item.pszText = take ? b : NULL;
	d.item.cchTextMax = take ? k : 0;
	if (take && t->b.ansi) { d.item.pszText = (LPWSTR)a; d.item.cchTextMax = (int)strlen(a) + 1; }
	BOOL ok = notify(&t->b, t->b.ansi ? TVN_ENDLABELEDITA : TVN_ENDLABELEDITW, &d) != 0;
	if (!IsWindow(h)) return;
	if (ok && take && n->magic == NODE && !IS_CB(n->text)) { text_free(n->text); n->text = wcs_dup(b); }
	again(t);
}
static LRESULT button(struct tree *t, UINT m, WPARAM wp, LPARAM lp)
{
	UINT f;
	HWND h = t->b.h;
	POINT p = pt_of(lp);
	struct node *n = hit(t, p, &f);
	UNUSED(wp);
	if (m == WM_LBUTTONDBLCLK) {
		if (notify(&t->b, NM_DBLCLK, NULL) || !IsWindow(h)) return 0;
		if (n && (on_item(t, f) || f & TVHT_ONITEMBUTTON)) expand(t, n, TVE_TOGGLE, TRUE);
		return 0;
	}
	BOOL had = GetFocus() == h;
	SetFocus(h);
	if (!IsWindow(h)) return 0;
	if (m == WM_LBUTTONDOWN && n && f & TVHT_ONITEMBUTTON) { expand(t, n, TVE_TOGGLE, TRUE); return 0; }
	t->press = n;
	t->at = p;
	t->button = m == WM_LBUTTONDOWN ? MK_LBUTTON : MK_RBUTTON;
	/* moved while it is down: a drag; else a click */
	BOOL drag = FALSE;
	if (n && on_item(t, f)) {
		SetCapture(h);
		for (MSG g; GetCapture() == h && GetMessageW(&g, NULL, 0, 0) > 0; ) {
			if (g.message == WM_MOUSEMOVE && g.hwnd == h) { POINT q = pt_of(g.lParam); if (abs(q.x - p.x) > GetSystemMetrics(SM_CXDRAG) || abs(q.y - p.y) > GetSystemMetrics(SM_CYDRAG)) { drag = TRUE; break; } continue; }
			if (g.message == WM_LBUTTONUP || g.message == WM_RBUTTONUP) break;
			if (g.message == WM_KEYDOWN && g.wParam == VK_ESCAPE) break;
			DispatchMessageW(&g);
			if (!IsWindow(h)) return 0;
		}
		if (GetCapture() == h) ReleaseCapture();
		if (n->magic != NODE) return 0;
		if (drag && !(style_of(h) & TVS_DISABLEDRAGDROP)) { BOOL r = m == WM_RBUTTONDOWN; tell(t, r ? TVN_BEGINRDRAGW : TVN_BEGINDRAGW, r ? TVN_BEGINRDRAGA : TVN_BEGINDRAGA, 0, NULL, n, p); return 0; }
	}
	if (m == WM_RBUTTONDOWN) {
		if (n && on_item(t, f)) { t->drop = n == t->sel ? NULL : n; redraw(t, n); redraw(t, t->sel); }
		LRESULT r = notify(&t->b, NM_RCLICK, NULL);
		if (!IsWindow(h)) return 0;
		if (t->drop) { struct node *d = t->drop; t->drop = NULL; redraw(t, d); redraw(t, t->sel); }
		if (!r) { ClientToScreen(h, &p); SendMessageW(GetParent(h), WM_CONTEXTMENU, (WPARAM)h, MAKELPARAM(p.x, p.y)); }
		return 0;
	}
	if (notify(&t->b, NM_CLICK, NULL) || !IsWindow(h) || !n || n->magic != NODE) return 0;
	if (f & TVHT_ONITEMSTATEICON && style_of(h) & TVS_CHECKBOXES) { check(t, n); return 0; }
	if (!on_item(t, f)) return 0;
	if (n == t->sel && had && f & TVHT_ONITEMLABEL && style_of(h) & TVS_EDITLABELS) SetTimer(h, 7, GetDoubleClickTime(), NULL);
	choose(t, n, TVC_BYMOUSE);
	return 0;
}
static void key(struct tree *t, WPARAM k)
{
	lines(t);
	NMTVKEYDOWN d = { .wVKey = (WORD)k };
	HWND h = t->b.h;
	if (notify(&t->b, TVN_KEYDOWN, &d) || !IsWindow(h)) return;
	struct node *s = t->sel;
	int r = s ? s->row : -1, p = page(t);
	switch (k) {
	case VK_UP: r = max(r - 1, 0); break;
	case VK_DOWN: r++; break;
	case VK_PRIOR: r = max(r - p + 1, 0); break;
	case VK_NEXT: r += p - 1; break;
	case VK_HOME: r = 0; break;
	case VK_END: r = t->nrow - 1; break;
	case VK_LEFT: if (!s) return; if (s->state & TVIS_EXPANDED && s->child) { expand(t, s, TVE_COLLAPSE, TRUE); return; } if (s->up != &t->root) choose(t, s->up, TVC_BYKEYBOARD); return;
	case VK_BACK: if (s && s->up != &t->root) choose(t, s->up, TVC_BYKEYBOARD); return;
	case VK_RIGHT: if (!s) return; if (kids_of(t, s) && !(s->state & TVIS_EXPANDED)) { expand(t, s, TVE_EXPAND, TRUE); return; } if (s->child) choose(t, s->child, TVC_BYKEYBOARD); return;
	case VK_ADD: if (s) expand(t, s, TVE_EXPAND, TRUE); return;
	case VK_SUBTRACT: if (s) expand(t, s, TVE_COLLAPSE, TRUE); return;
	case VK_MULTIPLY: if (s) for (struct node *n = s; ; ) { if (n->child || n->kids) expand(t, n, TVE_EXPAND, TRUE); if (n->child) { n = n->child; continue; } while (n != s && !n->next) n = n->up; if (n == s) break; n = n->next; } return;
	case VK_SPACE: if (s && style_of(h) & TVS_CHECKBOXES) check(t, s); return;
	case VK_RETURN: notify(&t->b, NM_RETURN, NULL); return;
	default: return;
	}
	if (t->nrow) choose(t, t->row[min(r, t->nrow - 1)], TVC_BYKEYBOARD);
}
static void typed(struct tree *t, WCHAR c)
{
	DWORD now = GetTickCount();
	int k = now - t->findtime < 1000 ? (int)wcslen(t->find) : 0;
	WCHAR b[512];
	if (c < ' ' || k + 1 >= COUNT(t->find)) return;
	t->find[k] = c; t->find[k + 1] = 0;
	t->findtime = now;
	lines(t);
	int from = t->sel ? t->sel->row + (k == 0) : 0;
	for (int i = 0; i < t->nrow; i++) { struct node *n = t->row[(from + i) % t->nrow]; if (!_wcsnicmp(text_of(t, n, b, 512), t->find, (SIZE_T)k + 1)) { choose(t, n, TVC_BYKEYBOARD); return; } }
}
static void scroll(struct tree *t, WPARAM wp, BOOL v)
{
	int p = page(t), *at = v ? &t->first : &t->x, step = v ? 1 : scale(16), o = *at;
	RECT c;
	GetClientRect(t->b.h, &c);
	int big = v ? max(p - 1, 1) : c.right;
	SCROLLINFO s = { .cbSize = sizeof s, .fMask = SIF_ALL };
	GetScrollInfo(t->b.h, v ? SB_VERT : SB_HORZ, &s);
	switch (LOWORD(wp)) {
	case SB_LINEUP: *at -= step; break;
	case SB_LINEDOWN: *at += step; break;
	case SB_PAGEUP: *at -= big; break;
	case SB_PAGEDOWN: *at += big; break;
	case SB_THUMBTRACK: case SB_THUMBPOSITION: *at = s.nTrackPos; break;
	case SB_TOP: *at = 0; break;
	case SB_BOTTOM: *at = s.nMax; break;
	default: return;
	}
	*at = max(min(*at, v ? t->nrow - p : t->width - (int)c.right), 0);
	if (*at == o) return;
	if (t->edit) label_end(t->edit, TRUE);
	bars(t);
	InvalidateRect(t->b.h, NULL, FALSE);
}
static HIMAGELIST boxes(void)
{
	/* state pictures: nothing, empty box, checked box */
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
static void height(struct tree *t) { if (t->hset) return; int k = font_height(font_of(&t->b)) + scale(3); if (t->il) k = max(k, (int)il_size(t->il).cy); t->h = style_of(t->b.h) & TVS_NONEVENHEIGHT ? k : (k + 1) & ~1; }

static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct tree *t = state_of(h);
	struct node *n;
	if (!t && m != WM_NCCREATE) return DefWindowProcW(h, m, wp, lp);
	switch (m) {
	case WM_NCCREATE:
		if (!(t = base_new(h, sizeof *t))) return FALSE;
		t->root = (struct node){ .magic = NODE, .row = -1, .state = TVIS_EXPANDED };
		t->bk = t->fg = (COLORREF)-1; t->line = t->ins = CLR_DEFAULT;
		t->indent = scale(19);
		break;
	case WM_CREATE: height(t); if (style_of(h) & TVS_CHECKBOXES) t->state = boxes(); return 0;
	case WM_DESTROY: t->quiet = TRUE; delete(t, &t->root); break;
	case WM_NCDESTROY: mem_put(t->row); base_free(t); return 0;
	case WM_ERASEBKGND: return 1;
	case WM_PAINT: case WM_PRINTCLIENT: paint(t, (HDC)wp); return 0;
	case WM_SIZE: bars(t); InvalidateRect(h, NULL, FALSE); return 0;
	case WM_SETFONT: t->b.font = (HFONT)wp; height(t); again(t); return 0;
	case WM_STYLECHANGED: if (style_of(h) & TVS_CHECKBOXES && !t->state) t->state = boxes(); again(t); return 0;
	case WM_SETREDRAW: DefWindowProcW(h, m, wp, lp); t->quiet = !wp; if (wp) again(t); return 0;
	case WM_GETDLGCODE: return DLGC_WANTARROWS | DLGC_WANTCHARS;
	case WM_SETFOCUS: case WM_KILLFOCUS: t->focus = m == WM_SETFOCUS; if (t->focus && !t->sel && t->root.child) choose(t, t->root.child, TVC_UNKNOWN); redraw(t, t->sel); notify(&t->b, t->focus ? NM_SETFOCUS : NM_KILLFOCUS, NULL); return 0;
	case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_LBUTTONDBLCLK: KillTimer(h, 7); return button(t, m, wp, lp);
	case WM_MOUSEMOVE: { UINT f; n = hit(t, pt_of(lp), &f); if (!on_item(t, f)) n = NULL; if (n != t->hot) { struct node *o = t->hot; t->hot = n; if (style_of(h) & TVS_TRACKSELECT) { redraw(t, o); redraw(t, n); } track_leave(h); } return 0; }
	case WM_MOUSELEAVE: n = t->hot; t->hot = NULL; if (style_of(h) & TVS_TRACKSELECT) redraw(t, n); return 0;
	case WM_MOUSEWHEEL: { UINT k = 3; SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &k, 0); int d = GET_WHEEL_DELTA_WPARAM(wp) * (int)k / WHEEL_DELTA, o = t->first; lines(t); t->first = max(min(t->first - d, t->nrow - page(t)), 0); if (o != t->first) { bars(t); InvalidateRect(h, NULL, FALSE); } return 0; }
	case WM_KEYDOWN: key(t, wp); return 0;
	case WM_CHAR: typed(t, (WCHAR)wp); return 0;
	case WM_VSCROLL: if (!lp) scroll(t, wp, TRUE); return 0;
	case WM_HSCROLL: if (!lp) scroll(t, wp, FALSE); return 0;
	case WM_TIMER: if (wp == 7) { KillTimer(h, 7); edit_begin(t, t->sel); } return 0;
	case WM_CC_EDITED: edit_done(t, wp != 0); return 0;
	case WM_APP + 0x3f10: if (t->sel) { struct node *u = opened_parent(t->sel, &t->root); if (u) choose(t, u, TVC_UNKNOWN); } return 0;
	case WM_COMMAND: return 0;
	case TVM_INSERTITEMW: case TVM_INSERTITEMA: return insert(t, (TVINSERTSTRUCTW *)lp, m == TVM_INSERTITEMA);
	case TVM_DELETEITEM: return delete(t, lp && (HTREEITEM)lp != TVI_ROOT ? node_of(t, (HTREEITEM)lp) : &t->root);
	case TVM_EXPAND: n = node_of(t, (HTREEITEM)lp); return n ? expand(t, n, (UINT)wp, FALSE) : FALSE;
	case TVM_GETITEMRECT: {
		RECT *r = (RECT *)lp;
		n = r ? node_of(t, *(HTREEITEM *)r) : NULL;
		lines(t);
		if (!n || n->row < 0) return FALSE;
		if (wp) *r = text_rect(t, n); else { GetClientRect(h, r); r->top = row_y(t, n->row); r->bottom = r->top + t->h * max(n->tall, 1); }
		return TRUE;
	}
	case TVM_GETCOUNT: return t->count;
	case TVM_GETINDENT: return t->indent;
	case TVM_SETINDENT: t->indent = max((int)wp, scale(5)); again(t); return 0;
	case TVM_GETIMAGELIST: return (LRESULT)(wp == TVSIL_STATE ? t->state : t->il);
	case TVM_SETIMAGELIST: { HIMAGELIST *l = wp == TVSIL_STATE ? &t->state : &t->il, o = *l; *l = (HIMAGELIST)lp; height(t); again(t); return (LRESULT)o; }
	case TVM_GETNEXTITEM: {
		n = lp ? node_of(t, (HTREEITEM)lp) : NULL;
		struct node *r = NULL;
		switch (wp) {
		case TVGN_ROOT: r = t->root.child; break;
		case TVGN_CARET: r = t->sel; break;
		case TVGN_DROPHILITE: r = t->drop; break;
		case TVGN_CHILD: r = n ? n->child : t->root.child; break;
		case TVGN_NEXT: r = n ? n->next : NULL; break;
		case TVGN_PREVIOUS: r = n ? n->prev : NULL; break;
		case TVGN_PARENT: r = n && n->up != &t->root ? n->up : NULL; break;
		case TVGN_FIRSTVISIBLE: lines(t); r = t->first < t->nrow ? t->row[t->first] : NULL; break;
		case TVGN_NEXTVISIBLE: lines(t); r = n && n->row >= 0 && n->row + 1 < t->nrow ? t->row[n->row + 1] : NULL; break;
		case TVGN_PREVIOUSVISIBLE: lines(t); r = n && n->row > 0 ? t->row[n->row - 1] : NULL; break;
		case TVGN_LASTVISIBLE: lines(t); r = t->nrow ? t->row[t->nrow - 1] : NULL; break;
		case TVGN_NEXTSELECTED: r = n ? NULL : t->sel; break;
		}
		return (LRESULT)r;
	}
	case TVM_SELECTITEM:
		n = lp ? node_of(t, (HTREEITEM)lp) : NULL;
		if (lp && !n) return FALSE;
		switch (wp & 0xff) {
		case TVGN_CARET: return choose(t, n, TVC_UNKNOWN);
		case TVGN_DROPHILITE: { struct node *o = t->drop; t->drop = n; redraw(t, o); redraw(t, n); redraw(t, t->sel); return TRUE; }
		case TVGN_FIRSTVISIBLE: if (!n) return FALSE; see(t, n); t->first = n->row; bars(t); InvalidateRect(h, NULL, FALSE); return TRUE;
		}
		return FALSE;
	case TVM_GETITEMW: case TVM_GETITEMA: {
		TVITEMEXW *i = (TVITEMEXW *)lp;
		WCHAR b[1024];
		n = i ? node_of(t, i->hItem) : NULL;
		if (!n || n == &t->root) return FALSE;
		if (i->mask & TVIF_TEXT) text_out(text_of(t, n, b, COUNT(b)), i->pszText, i->cchTextMax, m == TVM_GETITEMA);
		if (i->mask & TVIF_IMAGE) i->iImage = image_of(t, n, FALSE);
		if (i->mask & TVIF_SELECTEDIMAGE) i->iSelectedImage = image_of(t, n, TRUE);
		if (i->mask & TVIF_EXPANDEDIMAGE) i->iExpandedImage = n->expd;
		if (i->mask & TVIF_CHILDREN) i->cChildren = kids_of(t, n);
		if (i->mask & TVIF_PARAM) i->lParam = n->data;
		if (i->mask & TVIF_STATE) i->state = n->state & (i->stateMask ? i->stateMask : ~0u); else if (i->mask & TVIF_HANDLE || !i->mask) i->state = n->state;
		if (i->mask & TVIF_INTEGRAL) i->iIntegral = max(n->tall, 1);
		return TRUE;
	}
	case TVM_SETITEMW: case TVM_SETITEMA: {
		const TVITEMEXW *i = (TVITEMEXW *)lp;
		n = i ? node_of(t, i->hItem) : NULL;
		if (!n || n == &t->root) return FALSE;
		UINT o = n->state;
		set(t, n, i, m == TVM_SETITEMA);
		if ((o ^ n->state) & TVIS_EXPANDED || i->mask & (TVIF_INTEGRAL | TVIF_CHILDREN | TVIF_TEXT)) again(t); else redraw(t, n);
		return TRUE;
	}
	case TVM_GETITEMSTATE: n = node_of(t, (HTREEITEM)wp); return n ? n->state & (UINT)lp : 0;
	case TVM_EDITLABELW: case TVM_EDITLABELA: SetFocus(h); return (LRESULT)edit_begin(t, node_of(t, (HTREEITEM)lp));
	case TVM_GETEDITCONTROL: return (LRESULT)t->edit;
	case TVM_ENDEDITLABELNOW: if (!t->edit) return FALSE; label_end(t->edit, !wp); return TRUE;
	case TVM_GETVISIBLECOUNT: return page(t);
	case TVM_HITTEST: { TVHITTESTINFO *i = (TVHITTESTINFO *)lp; n = hit(t, i->pt, &i->flags); return (LRESULT)(i->hItem = (HTREEITEM)n); }
	case TVM_CREATEDRAGIMAGE: {
		if (!(n = node_of(t, (HTREEITEM)lp))) return 0;
		RECT r = text_rect(t, n);
		int w = rc_w(&r), hh = rc_h(&r);
		HIMAGELIST l = ImageList_Create(w, hh, ILC_COLOR32 | ILC_MASK, 1, 1);
		HDC s = GetDC(h), dc = CreateCompatibleDC(s);
		HBITMAP b = CreateCompatibleBitmap(s, w, hh);
		HGDIOBJ o = SelectObject(dc, b), of = SelectObject(dc, font_of(&t->b));
		WCHAR x[512];
		RECT q = { 0, 0, w, hh };
		fill(dc, &q, RGB(255, 255, 255));
		SetBkMode(dc, TRANSPARENT);
		q.left = scale(3);
		DrawTextW(dc, text_of(t, n, x, 512), -1, &q, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
		SelectObject(dc, of); SelectObject(dc, o);
		DeleteDC(dc); ReleaseDC(h, s);
		ImageList_AddMasked(l, b, RGB(255, 255, 255));
		DeleteObject(b);
		return (LRESULT)l;
	}
	case TVM_SORTCHILDREN: if (!(n = lp ? node_of(t, (HTREEITEM)lp) : &t->root)) return FALSE; sort(t, n, NULL, wp != 0); return TRUE;
	case TVM_SORTCHILDRENCB: { const TVSORTCB *c = (TVSORTCB *)lp; if (!(n = c->hParent ? node_of(t, c->hParent) : &t->root)) return FALSE; sort(t, n, c, FALSE); return TRUE; }
	case TVM_ENSUREVISIBLE: if (!(n = node_of(t, (HTREEITEM)lp))) return FALSE; { int o = t->first; see(t, n); return o != t->first; }
	case TVM_GETTOOLTIPS: return (LRESULT)t->tip;
	case TVM_SETTOOLTIPS: { HWND o = t->tip; t->tip = (HWND)wp; return (LRESULT)o; }
	case TVM_SETINSERTMARK: n = t->mark; t->mark = lp ? node_of(t, (HTREEITEM)lp) : NULL; t->insafter = wp != 0; redraw(t, n); redraw(t, t->mark); return TRUE;
	case TVM_SETINSERTMARKCOLOR: { COLORREF o = t->ins; t->ins = (COLORREF)lp; return o; }
	case TVM_GETINSERTMARKCOLOR: return t->ins;
	case TVM_SETITEMHEIGHT: { int o = t->h, v = (short)wp; t->hset = v > 0; if (v > 0) t->h = v > 1 && !(style_of(h) & TVS_NONEVENHEIGHT) ? v & ~1 : v; else height(t); again(t); return o; }
	case TVM_GETITEMHEIGHT: return t->h;
	case TVM_SETBKCOLOR: { COLORREF o = t->bk; t->bk = (COLORREF)lp; InvalidateRect(h, NULL, FALSE); return o; }
	case TVM_GETBKCOLOR: return t->bk;
	case TVM_SETTEXTCOLOR: { COLORREF o = t->fg; t->fg = (COLORREF)lp; InvalidateRect(h, NULL, FALSE); return o; }
	case TVM_GETTEXTCOLOR: return t->fg;
	case TVM_SETLINECOLOR: { COLORREF o = t->line; t->line = (COLORREF)lp; InvalidateRect(h, NULL, FALSE); return o; }
	case TVM_GETLINECOLOR: return t->line;
	case TVM_SETSCROLLTIME: case TVM_GETSCROLLTIME: return 100;
	case TVM_SETEXTENDEDSTYLE: { DWORD o = t->ex; t->ex = (o & ~(DWORD)wp) | ((DWORD)lp & (DWORD)wp); return o & 0x7fffffff; }
	case TVM_GETEXTENDEDSTYLE: return t->ex & 0x7fffffff;
	case TVM_GETSELECTEDCOUNT: return t->sel != NULL;
	case TVM_SHOWINFOTIP: case TVM_SETAUTOSCROLLINFO: return 0;
	case TVM_MAPACCIDTOHTREEITEM: case TVM_MAPHTREEITEMTOACCID: return 0;
	case TVM_GETISEARCHSTRINGW: case TVM_GETISEARCHSTRINGA: return text_out(t->find, (void *)lp, 64, m == TVM_GETISEARCHSTRINGA);
	}
	return base_proc(&t->b, h, m, wp, lp);
}
void tree_init(void) { cc_class(WC_TREEVIEWW, proc, CS_DBLCLKS, 32512); }
