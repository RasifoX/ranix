/* SPDX-License-Identifier: EUPL-1.2 */
/* toolbar.c: rows of buttons with pictures and text */
#include "cc.h"

struct tbtn { int image, id, cx; BYTE state, style; DWORD_PTR data; WCHAR *text; RECT r; };
struct bar {
	struct base b;
	struct tbtn *v;
	int n, room, hot, down, bw, bh, iw, ih, minw, maxw, indent, padx, pady, gapx, gapy, rows, textrows;
	BOOL arrowdown, fixedsize, inited, anchor;
	HIMAGELIST il[4], hotil[4], offil[4];
	HWND tip, parent;
	DWORD ex, fmask, fmt;
	UINT cmd;
	int mark; DWORD markf;
	COLORREF markc;
	COLORSCHEME cs;
	struct { WCHAR **s; int n; } pool;
	BOOL ownil;
	int nbmp;
};
#define ARROW scale(13)
static BOOL sep(const struct tbtn *b) { return (b->style & BTNS_SEP) != 0; }
static BOOL below(const struct bar *t) { return !(style_of(t->b.h) & TBSTYLE_LIST); }
static int index_of(const struct bar *t, WPARAM id) { for (int i = 0; i < t->n; i++) if (t->v[i].id == (int)id) return i; return -1; }
static HIMAGELIST list_of(const HIMAGELIST *l, int image) { int k = HIWORD(image); return image >= 0 && k < 4 ? l[k] : NULL; }
static HWND owner(const struct bar *t) { return t->parent ? t->parent : GetParent(t->b.h); }
static LRESULT tell(struct bar *t, UINT code, void *n) { return notify_to(owner(t), &t->b, code, n); }
static const WCHAR *text_of(const struct bar *t, const struct tbtn *b) { UNUSED(t); return b->text && !IS_CB(b->text) ? b->text : NULL; }
/* in a list with TBSTYLE_EX_MIXEDBUTTONS only some say what they are */
static const WCHAR *shown_text(const struct bar *t, const struct tbtn *b) { return !below(t) && t->ex & TBSTYLE_EX_MIXEDBUTTONS && !(b->style & BTNS_SHOWTEXT) ? NULL : t->textrows ? text_of(t, b) : NULL; }
static BOOL has_arrow(const struct bar *t, const struct tbtn *b) { return (b->style & BTNS_DROPDOWN && t->ex & TBSTYLE_EX_DRAWDDARROWS) || b->style & BTNS_WHOLEDROPDOWN; }

static SIZE image_size(const struct bar *t) { SIZE s = il_size(t->il[0]); return s.cx ? s : (SIZE){ t->iw, t->ih }; }
static int width_of(const struct bar *t, const struct tbtn *b)
{
	const WCHAR *s = shown_text(t, b);
	SIZE im = image_size(t);
	int w;
	if (sep(b)) return b->cx ? b->cx : b->image > 0 ? b->image : scale(8);
	if (b->cx) return b->cx;
	int tw = s ? text_size(font_of(&t->b), s, -1).cx : 0;
	if (below(t)) w = max(im.cx + t->padx, tw ? tw + t->padx : 0);
	else w = (b->image == I_IMAGENONE ? 0 : im.cx) + t->padx + (tw ? tw + scale(4) : 0);
	if (!(b->style & BTNS_AUTOSIZE) && !(t->ex & TBSTYLE_EX_MIXEDBUTTONS) && below(t)) w = max(w, t->bw);
	else if (t->fixedsize && !(b->style & BTNS_AUTOSIZE)) w = max(w, t->bw);
	if (has_arrow(t, b)) w += ARROW;
	if (t->maxw) w = min(w, t->maxw);
	return max(w, t->minw);
}
static int height_of(const struct bar *t)
{
	SIZE im = image_size(t);
	int h = im.cy + t->pady, th = 0;
	for (int i = 0; i < t->n && !th; i++) if (!sep(&t->v[i]) && shown_text(t, &t->v[i])) th = font_height(font_of(&t->b));
	if (th) h = below(t) ? h + th * max(t->textrows, 1) : max(h, th + t->pady);
	return max(h, t->bh);
}
static void layout(struct bar *t)
{
	RECT c;
	HWND h = t->b.h;
	DWORD st = style_of(h);
	GetClientRect(h, &c);
	int hh = height_of(t), x = t->indent, y = 0;
	BOOL vert = st & CCS_VERT;
	/* buttons of one bar are as wide as the widest, where the program did not say */
	if (below(t) && !t->fixedsize) { t->bw = 0; for (int i = 0; i < t->n; i++) if (!sep(&t->v[i]) && !(t->v[i].style & BTNS_AUTOSIZE) && !(t->v[i].state & TBSTATE_HIDDEN)) { int w = width_of(t, &t->v[i]); if (has_arrow(t, &t->v[i])) w -= ARROW; t->bw = max(t->bw, w); } }
	t->rows = 1;
	for (int i = 0; i < t->n; i++) {
		struct tbtn *b = &t->v[i];
		if (b->state & TBSTATE_HIDDEN) { b->r = (RECT){ x, y, x, y }; continue; }
		int w = width_of(t, b);
		if (st & TBSTYLE_WRAPABLE && !vert && x > t->indent && x + (sep(b) ? 0 : w) > c.right && c.right > 0) {
			/* a separator where the row ends becomes the space between two rows */
			x = t->indent; y += hh; t->rows++;
			if (sep(b)) { b->r = (RECT){ 0, y, 0, y }; continue; }
		}
		if (vert && sep(b)) { b->r = (RECT){ 0, y, c.right, y + w }; y += w; continue; }
		b->r = (RECT){ x, y, x + w, y + hh };
		if (vert) y += hh; else x += w;
		if (b->state & TBSTATE_WRAP && !vert) { x = t->indent; y += hh; if (sep(b)) { y += w * 2 / 3; } t->rows++; }
	}
}
static int total_height(const struct bar *t) { int h = height_of(t); for (int i = 0; i < t->n; i++) h = max(h, (int)t->v[i].r.bottom); return h; }
static SIZE used(const struct bar *t) { SIZE s = { 0, 0 }; for (int i = 0; i < t->n; i++) if (!(t->v[i].state & TBSTATE_HIDDEN)) { s.cx = max(s.cx, t->v[i].r.right); s.cy = max(s.cy, t->v[i].r.bottom); } if (!s.cy) s.cy = height_of(t); return s; }
static void tips(struct bar *t)
{
	if (!t->tip) return;
	for (;;) { TTTOOLINFOW i = { .cbSize = sizeof i }; if (!SendMessageW(t->tip, TTM_ENUMTOOLSW, 0, (LPARAM)&i)) break; SendMessageW(t->tip, TTM_DELTOOLW, 0, (LPARAM)&i); }
	for (int k = 0; k < t->n; k++) if (!sep(&t->v[k]) && !(t->v[k].state & TBSTATE_HIDDEN)) { TTTOOLINFOW i = { .cbSize = sizeof i, .hwnd = t->b.h, .uId = (UINT_PTR)t->v[k].id, .rect = t->v[k].r, .lpszText = LPSTR_TEXTCALLBACKW }; SendMessageW(t->tip, TTM_ADDTOOLW, 0, (LPARAM)&i); }
}
static void again(struct bar *t) { layout(t); tips(t); InvalidateRect(t->b.h, NULL, TRUE); }
static void autosize(struct bar *t)
{
	HWND h = t->b.h, p = GetParent(h);
	DWORD st = style_of(h);
	RECT r, q;
	layout(t);
	if (st & CCS_NORESIZE || !p) { again(t); return; }
	GetClientRect(p, &r);
	GetWindowRect(h, &q);
	MapWindowPoints(NULL, p, (POINT *)&q, 2);
	int edge = st & CCS_NODIVIDER ? 0 : 2, w = r.right;
	/* the width decides about the rows, the rows about the height */
	if (!(st & CCS_NOPARENTALIGN)) SetWindowPos(h, NULL, 0, 0, w, rc_h(&q), SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW); else w = rc_w(&q);
	layout(t);
	int k = total_height(t) + edge + (st & WS_BORDER ? 2 : 0) + (st & CCS_NOPARENTALIGN ? 0 : 2), y = (st & 3) == CCS_BOTTOM ? r.bottom - k : (st & 3) == CCS_NOMOVEY || st & CCS_NOPARENTALIGN ? q.top : 0;
	if (st & CCS_VERT) { SetWindowPos(h, NULL, st & CCS_NOPARENTALIGN ? q.left : 0, q.top, t->bw + edge, rc_h(&q), SWP_NOZORDER | SWP_NOACTIVATE); again(t); return; }
	SetWindowPos(h, NULL, st & CCS_NOPARENTALIGN ? q.left : 0, y, w, k, SWP_NOZORDER | SWP_NOACTIVATE);
	again(t);
}
static int hit(const struct bar *t, POINT p)
{
	/* what is not on a button is the negative number of the one before, less one */
	int last = 0;
	for (int i = 0; i < t->n; i++) { const struct tbtn *b = &t->v[i]; if (b->state & TBSTATE_HIDDEN) continue; if (PtInRect(&b->r, p)) return sep(b) ? -1 - i : i; if (p.x >= b->r.right) last = i; }
	return -1 - last;
}
static void redraw(struct bar *t, int i) { if (i >= 0 && i < t->n) InvalidateRect(t->b.h, &t->v[i].r, TRUE); }

static void button_paint(struct bar *t, HDC dc, int i)
{
	struct tbtn *b = &t->v[i];
	DWORD st = style_of(t->b.h);
	RECT r = b->r;
	if (b->state & TBSTATE_HIDDEN) return;
	if (sep(b)) {
		if (b->style & 0 || (b->state & TBSTATE_WRAP)) return;
		if (st & (TBSTYLE_FLAT | TBSTYLE_CUSTOMERASE)) { if (st & CCS_VERT) hline(dc, r.left + 2, r.right - 2, (r.top + r.bottom) / 2, RGB(200, 200, 200)); else vline(dc, (r.left + r.right) / 2, r.top + 2, r.bottom - 2, RGB(200, 200, 200)); }
		return;
	}
	BOOL off = !(b->state & TBSTATE_ENABLED) || st & WS_DISABLED, on = (b->state & TBSTATE_CHECKED) != 0, press = (b->state & TBSTATE_PRESSED) != 0, hot = i == t->hot && !off, marked = (b->state & TBSTATE_MARKED) != 0;
	NMTBCUSTOMDRAW n = { .nmcd = { .dwDrawStage = CDDS_ITEMPREPAINT, .hdc = dc, .rc = r, .dwItemSpec = (DWORD_PTR)b->id, .lItemlParam = (LPARAM)b->data,
		.uItemState = (off ? CDIS_DISABLED : 0) | (on ? CDIS_CHECKED : 0) | (press ? CDIS_SELECTED : 0) | (hot ? CDIS_HOT : 0) | (marked ? CDIS_MARKED : 0) },
		.clrText = SYS(BTNTEXT), .clrMark = SYS(HIGHLIGHT), .clrTextHighlight = SYS(HIGHLIGHTTEXT), .clrBtnFace = SYS(BTNFACE), .clrBtnHighlight = SYS(BTNHIGHLIGHT), .clrHighlightHotTrack = SYS(HIGHLIGHT), .nStringBkMode = TRANSPARENT, .nHLStringBkMode = OPAQUE, .rcText = { 0, 0, rc_w(&r), rc_h(&r) }, .iListGap = scale(4) };
	HGDIOBJ of = SelectObject(dc, font_of(&t->b));
	LRESULT cd = tell(t, NM_CUSTOMDRAW, &n);
	if (cd & CDRF_SKIPDEFAULT) { SelectObject(dc, of); return; }
	r = n.nmcd.rc;
	BOOL flat = st & TBSTYLE_FLAT || TRUE;
	UNUSED(flat);
	if (!(cd & TBCDRF_NOBACKGROUND)) {
		if (press || on) { fill(dc, &r, cd & TBCDRF_USECDCOLORS && hot ? n.clrHighlightHotTrack : press ? RGB(178, 215, 243) : SELBACK); if (!(cd & TBCDRF_NOEDGES)) frame(dc, &r, RGB(98, 162, 228)); }
		else if (hot) { fill(dc, &r, cd & (TBCDRF_USECDCOLORS | TBCDRF_HILITEHOTTRACK) ? n.clrHighlightHotTrack : HOTBACK); if (!(cd & TBCDRF_NOEDGES)) frame(dc, &r, HOTEDGE); }
		else if (!(st & TBSTYLE_FLAT) && !(st & TBSTYLE_TRANSPARENT)) { fill(dc, &r, RGB(244, 244, 244)); frame(dc, &r, RGB(220, 220, 220)); }
	}
	RECT body = r;
	if (has_arrow(t, b)) {
		RECT a = r;
		a.left = a.right - ARROW;
		body.right = a.left;
		if ((hot || press) && b->style & BTNS_DROPDOWN) vline(dc, a.left, a.top, a.bottom, HOTEDGE);
		arrow(dc, &a, 1, off ? SYS(GRAYTEXT) : n.clrText);
	}
	int d = press && !(cd & TBCDRF_NOOFFSET) ? 0 : 0;
	const WCHAR *s = shown_text(t, b);
	SIZE im = image_size(t), z = s ? text_size(font_of(&t->b), s, -1) : (SIZE){ 0, 0 };
	int image = b->image;
	if (image == I_IMAGECALLBACK) { NMTBDISPINFOW q = { .dwMask = TBNF_IMAGE, .idCommand = b->id, .lParam = b->data, .iImage = -1 }; tell(t, TBN_GETDISPINFOW, &q); image = q.iImage; }
	int x, y;
	if (below(t)) { x = (body.left + body.right - im.cx) / 2; y = s ? r.top + t->pady / 2 : (r.top + r.bottom - im.cy) / 2; }
	else { x = body.left + t->padx / 2; if (!s) x = (body.left + body.right - im.cx) / 2; y = (r.top + r.bottom - im.cy) / 2; }
	if (image >= 0) {
		HIMAGELIST l = list_of(t->il, image), g = NULL;
		BOOL grey = off;
		if (off && (g = list_of(t->offil, image))) grey = FALSE;
		else if (hot || press) g = list_of(t->hotil, image);
		if (g) l = g;
		if (il_ok(l)) il_draw(l, LOWORD(image), dc, x + d, y + d, ILD_TRANSPARENT, grey);
	}
	if (s) {
		RECT q = r;
		UINT f = DT_SINGLELINE | (st & TBSTYLE_LIST ? DT_VCENTER : 0) | (b->style & BTNS_NOPREFIX ? DT_NOPREFIX : 0) | DT_END_ELLIPSIS;
		if (below(t)) { q.top = image >= 0 || im.cy ? y + im.cy + 1 : r.top; f |= DT_CENTER; q.right = body.right; }
		else { q.left = image == I_IMAGENONE ? body.left + t->padx / 2 : x + im.cx + scale(4); q.right = body.right; }
		UNUSED(z);
		SetTextColor(dc, off ? SYS(GRAYTEXT) : n.clrText);
		SetBkMode(dc, TRANSPARENT);
		DrawTextW(dc, s, -1, &q, f);
	}
	SelectObject(dc, of);
	if (cd & CDRF_NOTIFYPOSTPAINT) { n.nmcd.dwDrawStage = CDDS_ITEMPOSTPAINT; tell(t, NM_CUSTOMDRAW, &n); }
}
/* what is behind the buttons: the bar's own colour, or what the parent shows there */
static void back(struct bar *t, HDC dc, const RECT *r)
{
	HWND h = t->b.h, p = GetParent(h);
	if (style_of(h) & (TBSTYLE_TRANSPARENT | TBSTYLE_FLAT) && p) {
		POINT o = { 0, 0 }, was;
		MapWindowPoints(h, p, &o, 1);
		int s = SaveDC(dc);
		IntersectClipRect(dc, r->left, r->top, r->right, r->bottom);
		OffsetWindowOrgEx(dc, o.x, o.y, &was);
		LRESULT ok = SendMessageW(p, WM_ERASEBKGND, (WPARAM)dc, 0);
		RestoreDC(dc, s);
		if (ok) return;
	}
	fill(dc, r, SYS(BTNFACE));
}
static void paint(struct bar *t, HDC given)
{
	struct buf b;
	HDC dc = buf_begin(&b, t->b.h, given);
	DWORD st = style_of(t->b.h);
	if (dc) {
		NMTBCUSTOMDRAW n = { .nmcd = { .dwDrawStage = CDDS_PREERASE, .hdc = dc, .rc = b.r } };
		BOOL erased = st & TBSTYLE_CUSTOMERASE && tell(t, NM_CUSTOMDRAW, &n) & CDRF_SKIPDEFAULT;
		if (!erased) back(t, dc, &b.r);
		n.nmcd.dwDrawStage = CDDS_PREPAINT;
		LRESULT cd = tell(t, NM_CUSTOMDRAW, &n);
		if (!(cd & CDRF_SKIPDEFAULT)) {
			if (!(st & CCS_NODIVIDER) && !(st & CCS_NORESIZE)) hline(dc, 0, b.r.right, 0, RGB(215, 215, 215));
			for (int i = 0; i < t->n; i++) {
				if (t->ex & TBSTYLE_EX_HIDECLIPPEDBUTTONS && t->v[i].r.right > b.r.right) continue;
				if (RectVisible(dc, &t->v[i].r)) button_paint(t, dc, i);
			}
			if (t->mark >= 0 && t->mark < t->n) { const RECT *r = &t->v[t->mark].r; int x = t->markf & TBIMHT_AFTER ? r->right : r->left; fill(dc, &(RECT){ x - 1, r->top, x + 1, r->bottom }, t->markc); }
		}
		if (cd & CDRF_NOTIFYPOSTPAINT) { n.nmcd.dwDrawStage = CDDS_POSTPAINT; tell(t, NM_CUSTOMDRAW, &n); }
	}
	buf_end(&b);
}

/* ---- buttons ------------------------------------------------------------------------------------------------------------------- */

static WCHAR *own_text(struct bar *t, INT_PTR s, BOOL ansi)
{
	if (s == -1) return (WCHAR *)s;
	/* small numbers are places in the pool, or a resource for the older programs */
	if (IS_INTRESOURCE(s)) return s >= 0 && s < t->pool.n ? wcs_dup(t->pool.s[s]) : NULL;
	return text_in((void *)s, ansi);
}
static BOOL insert(struct bar *t, int at, const TBBUTTON *v, int n, BOOL ansi)
{
	if (t->n + n > t->room) { void *g = mem_grow(t->v, (SIZE_T)(t->n + n + 16) * sizeof *t->v); if (!g) return FALSE; t->v = g; t->room = t->n + n + 16; }
	at = min(max(at, 0), t->n);
	memmove(&t->v[at + n], &t->v[at], (SIZE_T)(t->n - at) * sizeof *t->v);
	for (int i = 0; i < n; i++) t->v[at + i] = (struct tbtn){ .image = v[i].iBitmap, .id = v[i].idCommand, .state = v[i].fsState, .style = v[i].fsStyle, .data = v[i].dwData, .text = own_text(t, v[i].iString, ansi) };
	t->n += n;
	if (t->hot >= at) t->hot += n;
	again(t);
	return TRUE;
}
static LRESULT pool_add(struct bar *t, HINSTANCE inst, LPARAM lp, BOOL ansi)
{
	int first = t->pool.n;
	AUTOFREE WCHAR *all = NULL;
	if (inst) {
		/* one resource with all the names, the first letter says what stands between them */
		if (!(all = mem_get(8192 * 2))) return -1;
		int k = LoadStringW(inst, LOWORD(lp), all, 8190);
		if (k <= 0) return -1;
		WCHAR sepc = all[0];
		for (int i = 0; i < k; i++) if (all[i] == sepc) all[i] = 0;
		lp = (LPARAM)(all + 1);
		ansi = FALSE;
	}
	while (ansi ? *(const char *)lp : *(const WCHAR *)lp) {
		WCHAR *s = text_in((void *)lp, ansi);
		void *g = mem_grow(t->pool.s, (SIZE_T)(t->pool.n + 1) * sizeof *t->pool.s);
		if (!s || !g) return -1;
		t->pool.s = g;
		t->pool.s[t->pool.n++] = s;
		lp += ansi ? (LPARAM)strlen((char *)lp) + 1 : ((LPARAM)wcslen((WCHAR *)lp) + 1) * 2;
	}
	return first;
}
static void drop(struct bar *t, int i)
{
	NMTOOLBARW n = { .iItem = t->v[i].id, .tbButton = { .iBitmap = t->v[i].image, .idCommand = t->v[i].id, .fsState = t->v[i].state, .fsStyle = t->v[i].style, .dwData = t->v[i].data } };
	tell(t, TBN_DELETINGBUTTON, &n);
	text_free(t->v[i].text);
	memmove(&t->v[i], &t->v[i + 1], (SIZE_T)(t->n - i - 1) * sizeof *t->v);
	t->n--;
	if (t->hot == i) t->hot = -1; else if (t->hot > i) t->hot--;
}
static void state_set(struct bar *t, int i, BYTE s)
{
	BYTE o = t->v[i].state;
	if (o == s) return;
	t->v[i].state = s;
	if ((o ^ s) & (TBSTATE_HIDDEN | TBSTATE_WRAP)) again(t); else redraw(t, i);
}
static void check(struct bar *t, int i, BOOL on)
{
	struct tbtn *b = &t->v[i];
	if (on && b->style & BTNS_GROUP) {
		for (int k = i - 1; k >= 0 && t->v[k].style & BTNS_GROUP && !sep(&t->v[k]); k--) state_set(t, k, t->v[k].state & ~TBSTATE_CHECKED);
		for (int k = i + 1; k < t->n && t->v[k].style & BTNS_GROUP && !sep(&t->v[k]); k++) state_set(t, k, t->v[k].state & ~TBSTATE_CHECKED);
	}
	state_set(t, i, (BYTE)(on ? b->state | TBSTATE_CHECKED : b->state & ~TBSTATE_CHECKED));
}
static void hot_set(struct bar *t, int i, DWORD why)
{
	if (i >= t->n || (i >= 0 && (sep(&t->v[i]) || !(t->v[i].state & TBSTATE_ENABLED)))) i = -1;
	if (i == t->hot) return;
	NMTBHOTITEM n = { .idOld = t->hot >= 0 ? t->v[t->hot].id : 0, .idNew = i >= 0 ? t->v[i].id : 0, .dwFlags = why | (t->hot < 0 ? HICF_ENTERING : 0) | (i < 0 ? HICF_LEAVING : 0) };
	if (tell(t, TBN_HOTITEMCHANGE, &n)) return;
	redraw(t, t->hot);
	t->hot = i;
	redraw(t, i);
	if (i >= 0) track_leave(t->b.h);
}
static BOOL on_arrow(const struct bar *t, int i, POINT p) { const struct tbtn *b = &t->v[i]; return b->style & BTNS_WHOLEDROPDOWN || (b->style & BTNS_DROPDOWN && (!(t->ex & TBSTYLE_EX_DRAWDDARROWS) || p.x >= b->r.right - ARROW)); }
static void press(struct bar *t, int i, POINT p)
{
	HWND h = t->b.h;
	struct tbtn *b = &t->v[i];
	if (on_arrow(t, i, p)) {
		NMTOOLBARW n = { .iItem = b->id, .rcButton = b->r };
		int id = b->id;
		state_set(t, i, b->state | TBSTATE_PRESSED);
		UpdateWindow(h);
		LRESULT r = tell(t, TBN_DROPDOWN, &n);
		if (!IsWindow(h)) return;
		if ((i = index_of(t, (WPARAM)id)) < 0) return;
		state_set(t, i, t->v[i].state & ~TBSTATE_PRESSED);
		if (r != TBDDRET_TREATPRESSED) return;
	}
	t->down = i;
	SetCapture(h);
	state_set(t, i, t->v[i].state | TBSTATE_PRESSED);
	NMTOOLBARW n = { .iItem = t->v[i].id };
	tell(t, TBN_BEGINDRAG, &n);
}
static void release(struct bar *t, POINT p)
{
	HWND h = t->b.h;
	int i = t->down;
	if (i < 0) return;
	t->down = -1;
	ReleaseCapture();
	if (i >= t->n) return;
	BOOL in = PtInRect(&t->v[i].r, p) && t->v[i].state & TBSTATE_ENABLED;
	int id = t->v[i].id;
	state_set(t, i, t->v[i].state & ~TBSTATE_PRESSED);
	if (in && t->v[i].style & BTNS_CHECK) { if (!(t->v[i].style & BTNS_GROUP)) check(t, i, !(t->v[i].state & TBSTATE_CHECKED)); else check(t, i, TRUE); }
	UpdateWindow(h);
	NMTOOLBARW n = { .iItem = id };
	tell(t, TBN_ENDDRAG, &n);
	if (!in || !IsWindow(h)) return;
	SendMessageW(owner(t), WM_COMMAND, MAKEWPARAM(id, BN_CLICKED), (LPARAM)h);
	if (IsWindow(h)) { NMMOUSE m = { .dwItemSpec = (DWORD_PTR)id, .pt = p }; tell(t, NM_CLICK, &m); }
}
static LRESULT info_get(struct bar *t, WPARAM wp, TBBUTTONINFOW *o, BOOL ansi)
{
	int i = o->dwMask & TBIF_BYINDEX ? (int)wp : index_of(t, wp);
	if (i < 0 || i >= t->n) return -1;
	const struct tbtn *b = &t->v[i];
	if (o->dwMask & TBIF_IMAGE) o->iImage = b->image;
	if (o->dwMask & TBIF_COMMAND) o->idCommand = b->id;
	if (o->dwMask & TBIF_STATE) o->fsState = b->state;
	if (o->dwMask & TBIF_STYLE) o->fsStyle = b->style;
	if (o->dwMask & TBIF_SIZE) o->cx = (WORD)(b->cx ? b->cx : rc_w(&b->r));
	if (o->dwMask & TBIF_LPARAM) o->lParam = b->data;
	if (o->dwMask & TBIF_TEXT) text_out(b->text, o->pszText, o->cchText, ansi);
	return i;
}
static LRESULT info_set(struct bar *t, WPARAM wp, const TBBUTTONINFOW *o, BOOL ansi)
{
	int i = o->dwMask & TBIF_BYINDEX ? (int)wp : index_of(t, wp);
	if (i < 0 || i >= t->n) return FALSE;
	struct tbtn *b = &t->v[i];
	if (o->dwMask & TBIF_IMAGE) b->image = o->iImage;
	if (o->dwMask & TBIF_COMMAND) b->id = o->idCommand;
	if (o->dwMask & TBIF_STATE) b->state = o->fsState;
	if (o->dwMask & TBIF_STYLE) b->style = o->fsStyle;
	if (o->dwMask & TBIF_SIZE) b->cx = o->cx;
	if (o->dwMask & TBIF_LPARAM) b->data = o->lParam;
	if (o->dwMask & TBIF_TEXT) { text_free(b->text); b->text = text_in(o->pszText, ansi); }
	if (o->dwMask & (TBIF_SIZE | TBIF_STYLE | TBIF_STATE | TBIF_TEXT | TBIF_COMMAND)) again(t); else redraw(t, i);
	return TRUE;
}
/* the text of a tip: the program is asked, a button's own text stands in for it */
static LRESULT tip_text(struct bar *t, NMHDR *n)
{
	NMTTDISPINFOW *d = (NMTTDISPINFOW *)n;
	int i = index_of(t, n->idFrom);
	if (i < 0) return 0;
	WCHAR buf[1024] = L"";
	NMTBGETINFOTIPW g = { .pszText = buf, .cchTextMax = COUNT(buf), .iItem = t->v[i].id, .lParam = (LPARAM)t->v[i].data };
	char a[1024] = "";
	NMTBGETINFOTIPA ga = { .pszText = a, .cchTextMax = COUNT(a), .iItem = t->v[i].id, .lParam = (LPARAM)t->v[i].data };
	if (t->b.ansi) { tell(t, TBN_GETINFOTIPA, &ga); if (*a) MultiByteToWideChar(CP_ACP, 0, a, -1, buf, COUNT(buf)); } else tell(t, TBN_GETINFOTIPW, &g);
	if (*buf) { static WCHAR *keep; mem_put(keep); keep = wcs_dup(buf); d->lpszText = keep; return 0; }
	SendMessageW(owner(t), WM_NOTIFY, n->idFrom, (LPARAM)n);
	if ((!d->lpszText || !*d->lpszText) && !*d->szText && !d->hinst && text_of(t, &t->v[i]) && !shown_text(t, &t->v[i])) d->lpszText = (LPWSTR)text_of(t, &t->v[i]);
	return 0;
}
static int next_hot(const struct bar *t, int i, int dir) { for (int k = 0; k < t->n; k++) { i = (i + dir + t->n) % t->n; if (!sep(&t->v[i]) && !(t->v[i].state & TBSTATE_HIDDEN) && t->v[i].state & TBSTATE_ENABLED) return i; } return -1; }

static LRESULT image_list(HIMAGELIST *l, WPARAM k, LPARAM n, struct bar *t) { HIMAGELIST o; if (k > 3) return 0; o = l[k]; l[k] = (HIMAGELIST)n; again(t); return (LRESULT)o; }
static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct bar *t = state_of(h);
	int i;
	if (!t && m != WM_NCCREATE) return DefWindowProcW(h, m, wp, lp);
	#define BYID(f) do { i = index_of(t, wp); if (i < 0) return f; } while (0)
	#define BIT(bit) do { BYID(FALSE); state_set(t, i, (BYTE)(LOWORD(lp) ? t->v[i].state | (bit) : t->v[i].state & ~(bit))); return TRUE; } while (0)
	switch (m) {
	case WM_NCCREATE:
		if (!(t = base_new(h, sizeof *t))) return FALSE;
		t->hot = t->down = t->mark = -1;
		t->iw = 16; t->ih = 15; t->padx = scale(7); t->pady = scale(6);
		t->textrows = 1;
		t->markc = 0;
		if (!(style_of(h) & (CCS_TOP | CCS_NOMOVEY | CCS_BOTTOM))) SetWindowLongPtrW(h, GWL_STYLE, (LONG_PTR)(style_of(h) | CCS_TOP));
		break;
	case WM_CREATE:
		if (style_of(h) & TBSTYLE_TOOLTIPS) { t->tip = CreateWindowExW(0, TOOLTIPS_CLASSW, NULL, WS_POPUP | TTS_NOPREFIX, 0, 0, 0, 0, h, NULL, self, NULL); NMTOOLTIPSCREATED n = { .hwndToolTips = t->tip }; notify(&t->b, NM_TOOLTIPSCREATED, &n); }
		autosize(t);
		return 0;
	case WM_DESTROY: if (t->tip) DestroyWindow(t->tip); t->tip = NULL; break;
	case WM_NCDESTROY: for (i = 0; i < t->n; i++) text_free(t->v[i].text); for (i = 0; i < t->pool.n; i++) mem_put(t->pool.s[i]); mem_put(t->pool.s); mem_put(t->v); if (t->ownil) ImageList_Destroy(t->il[0]); base_free(t); return 0;
	case WM_ERASEBKGND: return 1;
	case WM_PAINT: case WM_PRINTCLIENT: paint(t, (HDC)wp); return 0;
	case WM_SIZE: if (style_of(h) & CCS_NORESIZE) again(t); else { layout(t); InvalidateRect(h, NULL, TRUE); tips(t); } return 0;
	case WM_SETFONT: t->b.font = (HFONT)wp; again(t); return 0;
	case WM_STYLECHANGED: again(t); return 0;
	case WM_GETDLGCODE: return DLGC_WANTARROWS | DLGC_WANTCHARS;
	case WM_MOUSEMOVE:
		if (t->tip) { MSG g = { h, m, wp, lp, 0, { 0, 0 } }; SendMessageW(t->tip, TTM_RELAYEVENT, 0, (LPARAM)&g); }
		if (t->down >= 0 && t->down < t->n) { BOOL in = PtInRect(&t->v[t->down].r, pt_of(lp)); state_set(t, t->down, (BYTE)(in ? t->v[t->down].state | TBSTATE_PRESSED : t->v[t->down].state & ~TBSTATE_PRESSED)); return 0; }
		i = hit(t, pt_of(lp));
		if (i >= 0 || !t->anchor) hot_set(t, i, HICF_MOUSE);
		return 0;
	case WM_MOUSELEAVE: if (!t->anchor) hot_set(t, -1, HICF_MOUSE); return 0;
	case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK:
		if (t->tip) { MSG g = { h, m, wp, lp, 0, { 0, 0 } }; SendMessageW(t->tip, TTM_RELAYEVENT, 0, (LPARAM)&g); }
		i = hit(t, pt_of(lp));
		if (i >= 0 && t->v[i].state & TBSTATE_ENABLED) press(t, i, pt_of(lp));
		else if (m == WM_LBUTTONDBLCLK && style_of(h) & CCS_ADJUSTABLE) SendMessageW(h, TB_CUSTOMIZE, 0, 0);
		return 0;
	case WM_LBUTTONUP: release(t, pt_of(lp)); return 0;
	case WM_CAPTURECHANGED: if (t->down >= 0 && t->down < t->n) { i = t->down; t->down = -1; state_set(t, i, t->v[i].state & ~TBSTATE_PRESSED); } return 0;
	case WM_RBUTTONUP: case WM_RBUTTONDBLCLK: { i = hit(t, pt_of(lp)); NMMOUSE n = { .dwItemSpec = i >= 0 ? (DWORD_PTR)t->v[i].id : (DWORD_PTR)-1, .pt = pt_of(lp) }; if (!tell(t, NM_RCLICK, &n)) return DefWindowProcW(h, m, wp, lp); return 0; }
	case WM_KEYDOWN:
		if (wp == VK_LEFT || wp == VK_UP) hot_set(t, next_hot(t, t->hot < 0 ? 0 : t->hot, -1), HICF_ARROWKEYS);
		else if (wp == VK_RIGHT || wp == VK_DOWN) hot_set(t, next_hot(t, t->hot, 1), HICF_ARROWKEYS);
		else if ((wp == VK_RETURN || wp == VK_SPACE) && t->hot >= 0) SendMessageW(owner(t), WM_COMMAND, MAKEWPARAM(t->v[t->hot].id, BN_CLICKED), (LPARAM)h);
		return 0;
	case WM_NOTIFY: {
		NMHDR *n = (NMHDR *)lp;
		if (n->hwndFrom == t->tip && n->code == TTN_GETDISPINFOW) return tip_text(t, n);
		return SendMessageW(owner(t), m, wp, lp);
	}
	case WM_COMMAND: return SendMessageW(owner(t), m, wp, lp);              /* of controls that stand in the bar */
	case WM_SYSCOLORCHANGE: InvalidateRect(h, NULL, TRUE); return 0;

	case TB_BUTTONSTRUCTSIZE: return 0;
	case TB_ADDBUTTONSW: case TB_ADDBUTTONSA: return insert(t, t->n, (TBBUTTON *)lp, (int)wp, m == TB_ADDBUTTONSA);
	case TB_INSERTBUTTONW: case TB_INSERTBUTTONA: return insert(t, (int)wp < 0 ? t->n : (int)wp, (TBBUTTON *)lp, 1, m == TB_INSERTBUTTONA);
	case TB_DELETEBUTTON: if (wp >= (WPARAM)t->n) return FALSE; drop(t, (int)wp); again(t); return TRUE;
	case TB_BUTTONCOUNT: return t->n;
	case TB_GETBUTTON: { TBBUTTON *o = (TBBUTTON *)lp; if (wp >= (WPARAM)t->n || !o) return FALSE; const struct tbtn *b = &t->v[wp]; *o = (TBBUTTON){ .iBitmap = b->image, .idCommand = b->id, .fsState = b->state, .fsStyle = b->style, .dwData = b->data, .iString = (INT_PTR)b->text }; return TRUE; }
	case TB_COMMANDTOINDEX: return index_of(t, wp);
	case TB_SETCMDID: if (wp >= (WPARAM)t->n) return FALSE; t->v[wp].id = (int)lp; tips(t); return TRUE;
	case TB_ENABLEBUTTON: BIT(TBSTATE_ENABLED);
	case TB_PRESSBUTTON: BIT(TBSTATE_PRESSED);
	case TB_HIDEBUTTON: BIT(TBSTATE_HIDDEN);
	case TB_INDETERMINATE: BIT(TBSTATE_INDETERMINATE);
	case TB_MARKBUTTON: BIT(TBSTATE_MARKED);
	case TB_CHECKBUTTON: BYID(FALSE); check(t, i, LOWORD(lp) != 0); return TRUE;
	#define ASK(bit) BYID(-1); return (t->v[i].state & (bit)) != 0
	case TB_ISBUTTONENABLED: ASK(TBSTATE_ENABLED);
	case TB_ISBUTTONCHECKED: ASK(TBSTATE_CHECKED);
	case TB_ISBUTTONPRESSED: ASK(TBSTATE_PRESSED);
	case TB_ISBUTTONHIDDEN: ASK(TBSTATE_HIDDEN);
	case TB_ISBUTTONINDETERMINATE: ASK(TBSTATE_INDETERMINATE);
	case TB_ISBUTTONHIGHLIGHTED: ASK(TBSTATE_MARKED);
	case TB_SETSTATE: BYID(FALSE); state_set(t, i, (BYTE)lp); return TRUE;
	case TB_GETSTATE: BYID(-1); return t->v[i].state;
	case TB_CHANGEBITMAP: BYID(FALSE); t->v[i].image = (int)lp; redraw(t, i); return TRUE;
	case TB_GETBITMAP: BYID(0); return t->v[i].image;
	case TB_GETBUTTONINFOW: case TB_GETBUTTONINFOA: return info_get(t, wp, (TBBUTTONINFOW *)lp, m == TB_GETBUTTONINFOA);
	case TB_SETBUTTONINFOW: case TB_SETBUTTONINFOA: return info_set(t, wp, (TBBUTTONINFOW *)lp, m == TB_SETBUTTONINFOA);
	case TB_GETBUTTONTEXTW: case TB_GETBUTTONTEXTA: BYID(-1); if (!lp) return (LRESULT)wcslen(txt(t->v[i].text)); return text_out(t->v[i].text, (void *)lp, 32767, m == TB_GETBUTTONTEXTA);
	case TB_GETITEMRECT: if (wp >= (WPARAM)t->n || t->v[wp].state & TBSTATE_HIDDEN) return FALSE; *(RECT *)lp = t->v[wp].r; return TRUE;
	case TB_GETRECT: BYID(FALSE); *(RECT *)lp = t->v[i].r; return TRUE;
	case TB_HITTEST: return hit(t, *(POINT *)lp);
	case TB_SETBUTTONSIZE: t->bw = LOWORD(lp); t->bh = HIWORD(lp); t->fixedsize = t->bw != 0; again(t); return TRUE;
	case TB_GETBUTTONSIZE: { int w = t->bw; if (!w) w = image_size(t).cx + t->padx; return MAKELONG(w, height_of(t)); }
	case TB_SETBUTTONWIDTH: t->minw = LOWORD(lp); t->maxw = HIWORD(lp); again(t); return TRUE;
	case TB_SETBITMAPSIZE: t->iw = LOWORD(lp); t->ih = HIWORD(lp); again(t); return TRUE;
	case TB_AUTOSIZE: autosize(t); return 0;
	case TB_SETIMAGELIST: return image_list(t->il, wp, lp, t);
	case TB_SETHOTIMAGELIST: return image_list(t->hotil, wp, lp, t);
	case TB_SETDISABLEDIMAGELIST: return image_list(t->offil, wp, lp, t);
	case TB_GETIMAGELIST: return (LRESULT)(wp < 4 ? t->il[wp] : NULL);
	case TB_GETHOTIMAGELIST: return (LRESULT)(wp < 4 ? t->hotil[wp] : NULL);
	case TB_GETDISABLEDIMAGELIST: return (LRESULT)(wp < 4 ? t->offil[wp] : NULL);
	case TB_GETIMAGELISTCOUNT: { int n = 0; for (i = 0; i < 4; i++) n += t->il[i] != NULL; return n; }
	case TB_ADDBITMAP: {
		/* the pictures Windows brings itself are not here: their places stay empty */
		const TBADDBITMAP *a = (TBADDBITMAP *)lp;
		int first = t->nbmp;
		if (!t->il[0]) { t->il[0] = ImageList_Create(t->iw, t->ih, ILC_COLOR32 | ILC_MASK, (int)wp, 8); t->ownil = TRUE; }
		HBITMAP b = a->hInst == HINST_COMMCTRL ? NULL : a->hInst ? LoadBitmapW(a->hInst, MAKEINTRESOURCEW(a->nID)) : (HBITMAP)a->nID;
		if (!b && a->hInst != HINST_COMMCTRL) return -1;
		int had = ImageList_GetImageCount(t->il[0]);
		if (b) ImageList_AddMasked(t->il[0], b, RGB(192, 192, 192));
		if (a->hInst && b) DeleteObject(b);
		int now = ImageList_GetImageCount(t->il[0]), want = had + max((int)wp, a->hInst == HINST_COMMCTRL ? 15 : 0);
		if (now < want) ImageList_SetImageCount(t->il[0], (UINT)want);
		t->nbmp = ImageList_GetImageCount(t->il[0]);
		again(t);
		return first;
	}
	case TB_LOADIMAGES: return 0;
	case TB_ADDSTRINGW: case TB_ADDSTRINGA: return pool_add(t, (HINSTANCE)wp, lp, m == TB_ADDSTRINGA);
	case TB_GETSTRINGW: case TB_GETSTRINGA: return HIWORD(wp) < t->pool.n ? text_out(t->pool.s[HIWORD(wp)], (void *)lp, LOWORD(wp), m == TB_GETSTRINGA) : -1;
	case TB_SETPARENT: { HWND o = owner(t); t->parent = (HWND)wp; return (LRESULT)o; }
	case TB_SETROWS: { if (lp) { RECT r; layout(t); SIZE s = used(t); GetClientRect(h, &r); *(RECT *)lp = (RECT){ 0, 0, s.cx, s.cy }; } return 0; }
	case TB_GETROWS: return t->rows;
	case TB_GETBITMAPFLAGS: return dpi_now() >= 120 ? TBBF_LARGE : 0;
	case TB_GETTOOLTIPS: return (LRESULT)t->tip;
	case TB_SETTOOLTIPS: t->tip = (HWND)wp; tips(t); return 0;
	case TB_GETHOTITEM: return t->hot;
	case TB_SETHOTITEM: { int o = t->hot; hot_set(t, (int)wp, HICF_OTHER); return o; }
	case TB_SETHOTITEM2: { int o = t->hot; hot_set(t, (int)wp, (DWORD)lp); return o; }
	case TB_SETANCHORHIGHLIGHT: { BOOL o = t->anchor; t->anchor = wp != 0; return o; }
	case TB_GETANCHORHIGHLIGHT: return t->anchor;
	case TB_SETINDENT: t->indent = (int)wp; again(t); return TRUE;
	case TB_SETEXTENDEDSTYLE: { DWORD o = t->ex; t->ex = wp ? (o & ~(DWORD)wp) | ((DWORD)lp & (DWORD)wp) : (DWORD)lp; again(t); return o; }
	case TB_GETEXTENDEDSTYLE: return t->ex;
	case TB_GETSTYLE: return style_of(h);
	case TB_SETSTYLE: SetWindowLongPtrW(h, GWL_STYLE, lp); again(t); return 0;
	case TB_GETPADDING: return MAKELONG(t->padx, t->pady);
	case TB_SETPADDING: { LRESULT o = MAKELONG(t->padx, t->pady); if ((short)LOWORD(lp) >= 0) t->padx = LOWORD(lp); if ((short)HIWORD(lp) >= 0) t->pady = HIWORD(lp); again(t); return o; }
	case TB_GETMETRICS: { TBMETRICS *o = (TBMETRICS *)lp; if (o->dwMask & TBMF_PAD) { o->cxPad = t->padx; o->cyPad = t->pady; } if (o->dwMask & TBMF_BARPAD) o->cxBarPad = o->cyBarPad = 0; if (o->dwMask & TBMF_BUTTONSPACING) { o->cxButtonSpacing = t->gapx; o->cyButtonSpacing = t->gapy; } return 0; }
	case TB_SETMETRICS: { const TBMETRICS *o = (TBMETRICS *)lp; if (o->dwMask & TBMF_PAD) { t->padx = o->cxPad; t->pady = o->cyPad; } if (o->dwMask & TBMF_BUTTONSPACING) { t->gapx = o->cxButtonSpacing; t->gapy = o->cyButtonSpacing; } again(t); return 0; }
	case TB_SETMAXTEXTROWS: t->textrows = (int)wp; again(t); return TRUE;
	case TB_GETTEXTROWS: return t->textrows;
	case TB_GETMAXSIZE: { layout(t); *(SIZE *)lp = used(t); return TRUE; }
	case TB_GETIDEALSIZE: { SIZE *s = (SIZE *)lp, u; layout(t); u = used(t); if (wp) s->cy = u.cy; else s->cx = u.cx; return TRUE; }
	case TB_SETDRAWTEXTFLAGS: { DWORD o = t->fmt; t->fmask = (DWORD)wp; t->fmt = (DWORD)lp; return o; }
	case TB_SETCOLORSCHEME: t->cs = *(COLORSCHEME *)lp; return 0;
	case TB_GETCOLORSCHEME: *(COLORSCHEME *)lp = t->cs; return TRUE;
	case TB_GETINSERTMARK: *(TBINSERTMARK *)lp = (TBINSERTMARK){ t->mark, t->markf }; return 0;
	case TB_SETINSERTMARK: t->mark = ((TBINSERTMARK *)lp)->iButton; t->markf = ((TBINSERTMARK *)lp)->dwFlags; InvalidateRect(h, NULL, TRUE); return 0;
	case TB_SETINSERTMARKCOLOR: { COLORREF o = t->markc; t->markc = (COLORREF)lp; return o; }
	case TB_GETINSERTMARKCOLOR: return t->markc;
	case TB_INSERTMARKHITTEST: { const POINT *p = (POINT *)wp; TBINSERTMARK *o = (TBINSERTMARK *)lp; i = hit(t, *p); if (i < 0) { o->iButton = -1; o->dwFlags = TBIMHT_BACKGROUND; return FALSE; } o->iButton = i; o->dwFlags = p->x > (t->v[i].r.left + t->v[i].r.right) / 2 ? TBIMHT_AFTER : 0; return TRUE; }
	case TB_MOVEBUTTON: { int to = (int)lp; if (wp >= (WPARAM)t->n) return FALSE; struct tbtn b = t->v[wp]; to = min(max(to, 0), t->n - 1); memmove(&t->v[wp], &t->v[wp + 1], ((SIZE_T)t->n - wp - 1) * sizeof b); memmove(&t->v[to + 1], &t->v[to], (SIZE_T)(t->n - 1 - to) * sizeof b); t->v[to] = b; again(t); return TRUE; }
	case TB_MAPACCELERATORW: case TB_MAPACCELERATORA: for (i = 0; i < t->n; i++) { const WCHAR *s = text_of(t, &t->v[i]); for (; s && *s; s++) if (*s == '&' && s[1] != '&') { if ((WCHAR)(ULONG_PTR)CharUpperW((LPWSTR)(ULONG_PTR)s[1]) == (WCHAR)(ULONG_PTR)CharUpperW((LPWSTR)(ULONG_PTR)LOWORD(wp))) { *(UINT *)lp = (UINT)t->v[i].id; return TRUE; } break; } } return FALSE;
	case TB_CUSTOMIZE: case TB_SAVERESTOREW: case TB_SAVERESTOREA: return 0;
	}
	return base_proc(&t->b, h, m, wp, lp);
}
EXPORT HWND WINAPI CreateToolbarEx(HWND p, DWORD st, UINT id, int nb, HINSTANCE inst, UINT_PTR bmp, LPCTBBUTTON v, int n, int bw, int bh, int iw, int ih, UINT size)
{
	HWND h = CreateWindowExW(0, TOOLBARCLASSNAMEW, NULL, st | WS_CHILD, 0, 0, 100, 30, p, (HMENU)(UINT_PTR)id, self, NULL);
	if (!h) return NULL;
	SendMessageW(h, TB_BUTTONSTRUCTSIZE, size, 0);
	if (iw || ih) SendMessageW(h, TB_SETBITMAPSIZE, 0, MAKELPARAM(iw ? iw : 16, ih ? ih : 15));
	if (bw || bh) SendMessageW(h, TB_SETBUTTONSIZE, 0, MAKELPARAM(bw, bh));
	if (nb || bmp) SendMessageW(h, TB_ADDBITMAP, (WPARAM)nb, (LPARAM)&(TBADDBITMAP){ inst, bmp });
	if (v && n) SendMessageW(h, TB_ADDBUTTONSW, (WPARAM)n, (LPARAM)v);
	return h;
}
void toolbar_init(void) { cc_class(TOOLBARCLASSNAMEW, proc, CS_DBLCLKS, 32512); }
