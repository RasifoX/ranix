/* SPDX-License-Identifier: EUPL-1.2 */
/* edit.c: fields to type text into, of one line and of many */
#include "user.h"
#include "names.h"
#include "combo.h"

#ifndef EM_SETCUEBANNER
#define EM_SETCUEBANNER 0x1501
#define EM_GETCUEBANNER 0x1502
#endif
#define DRAGTIMER 0xfffd

/* a line on the screen; soft: the paragraph goes on in the next one */
struct line { int at, n, w; BOOL soft; };

struct edit {
	WCHAR *t;                               /* the text, a 0 behind it */
	int n, room;
	int a, b;                               /* selection: where it began, where the caret is */
	struct line *l;
	int nl, lroom;
	HFONT font;
	int lh, avg;                            /* height of a line, average width of a character */
	int left, right;                        /* margins */
	RECT f;                                 /* where the text goes */
	BOOL ownrect;
	int x, y;                               /* scrolled by: pixels, lines */
	int wantx;                              /* where the caret goes in lines above and below; -1 = where it is */
	UINT limit;
	WCHAR pass;
	int *tabs, ntabs;
	BOOL focus, modified, drag, words;
	int worda, wordb;                       /* the word a double click began with */
	WCHAR *ut;                              /* one step back: these come again ... */
	int un, uat, uput;                      /* ... at uat, in place of uput others; un -1 = nothing to undo */
	BOOL typing;                            /* the step is a run of typed letters */
	WCHAR *cue;
	BOOL cuefocus;
	EDITWORDBREAKPROCW wb;
	HLOCAL handle;
};

static BOOL multi(const struct wnd *w) { return (w->style & ES_MULTILINE) != 0; }
static BOOL wraps(const struct wnd *w) { return multi(w) && !(w->style & ES_AUTOHSCROLL) && !(w->style & WS_HSCROLL); }
static void tell(struct wnd *w, UINT code) { if (w->parent) SendMessageW(w->parent->h, WM_COMMAND, MAKEWPARAM(w->id, code), (LPARAM)w->h); }

static HDC dc_of(const struct edit *e, HGDIOBJ *old)
{
	HDC dc = CreateCompatibleDC(NULL);
	*old = SelectObject(dc, e->font ? e->font : GetStockObject(SYSTEM_FONT));
	return dc;
}
static void dc_end(HDC dc, HGDIOBJ old) { SelectObject(dc, old); DeleteDC(dc); }

/* ---- where the characters are ----------------------------------------------------------------------------------------- */

static int next_tab(const struct edit *e, int x)
{
	int every = 8 * e->avg;
	if (e->ntabs == 1) every = max(e->tabs[0] * e->avg / 4, 1);
	for (int i = 0; e->ntabs > 1 && i < e->ntabs; i++) if (e->tabs[i] * e->avg / 4 > x) return e->tabs[i] * e->avg / 4;
	return (x / every + 1) * every;
}

/* left edges of n characters from `at`, and the right edge of the last: n + 1 numbers; free them with mem_put */
static int *edges(const struct edit *e, HDC dc, int at, int n)
{
	int *x = mem_get(((SIZE_T)n + 1) * sizeof *x);
	if (!x) return NULL;
	if (e->pass) {
		SIZE s = { 0, 0 };
		GetTextExtentPoint32W(dc, &e->pass, 1, &s);
		for (int i = 0; i <= n; i++) x[i] = i * s.cx;
		return x;
	}
	for (int i = 0, from = 0; i < n; i = from) {
		int k = i;
		while (k < n && e->t[at + k] != '\t') k++;
		if (k > i) {
			SIZE s;
			GetTextExtentExPointW(dc, e->t + at + i, k - i, 0, NULL, x + i + 1, &s);
			for (int j = i + 1; j <= k; j++) x[j] += x[i];
		}
		if (k < n) { x[k + 1] = next_tab(e, x[k]); k++; }
		from = k;
	}
	return x;
}

static BOOL line_add(struct line **l, int *n, int *room, struct line v)
{
	if (*n == *room) {
		int r = max(*room * 2, 16);
		struct line *p = mem_grow(*l, (SIZE_T)r * sizeof *p);
		if (!p) return FALSE;
		*l = p;
		*room = r;
	}
	(*l)[(*n)++] = v;
	return TRUE;
}

/* the paragraph [p, q) as lines */
static void split(struct wnd *w, const struct edit *e, HDC dc, int p, int q, struct line **l, int *n, int *room)
{
	int width = rc_w(&e->f), at = p;
	int *x = edges(e, dc, p, q - p);
	if (!x) { line_add(l, n, room, (struct line){ p, q - p, 0, FALSE }); return; }
	BOOL tabs = FALSE;
	for (int i = p; i < q && !tabs; i++) tabs = e->t[i] == '\t';
	if (!wraps(w) || x[q - p] <= width || width <= 0) { line_add(l, n, room, (struct line){ p, q - p, x[q - p], FALSE }); mem_put(x); return; }
	int base = p;                           /* x belongs to the characters from here */
	while (at < q) {
		int zero = x[at - base], k = at;
		while (k < q && x[k + 1 - base] - zero <= width) k++;
		if (k >= q) { line_add(l, n, room, (struct line){ at, q - at, x[q - base] - zero, FALSE }); break; }
		/* back to the end of a word; the blanks behind it stay on this line */
		int cut = k;
		while (cut > at && e->t[cut] != ' ' && e->t[cut] != '\t' && e->t[cut - 1] != ' ' && e->t[cut - 1] != '\t') cut--;
		if (cut == at) { cut = max(k, at + 1); if (cut < q && IS_LOW_SURROGATE(e->t[cut]) && cut > at + 1) cut--; }
		while (cut < q && (e->t[cut] == ' ' || e->t[cut] == '\t')) cut++;
		if (cut >= q) { line_add(l, n, room, (struct line){ at, q - at, x[q - base] - zero, FALSE }); break; }
		line_add(l, n, room, (struct line){ at, cut - at, x[cut - base] - zero, TRUE });
		at = cut;
		if (tabs) { mem_put(x); x = edges(e, dc, at, q - at); base = at; if (!x) { line_add(l, n, room, (struct line){ at, q - at, 0, FALSE }); return; } }
	}
	mem_put(x);
}

static int line_of(const struct edit *e, int c)
{
	int lo = 0, hi = e->nl - 1;
	while (lo < hi) { int m = (lo + hi + 1) / 2; if (e->l[m].at <= c) lo = m; else hi = m - 1; }
	return lo;
}

/* `cut` characters at `at` made room for `put` others: the lines of the paragraphs around them anew; first and last changed line */
static void layout(struct wnd *w, struct edit *e, int at, int cut, int put, int *from, int *to)
{
	HGDIOBJ old;
	HDC dc = dc_of(e, &old);
	struct line *l = NULL;
	int n = 0, room = 0, first = 0, last = max(e->nl - 1, 0), was = e->n - put + cut;
	if (!multi(w)) {
		int *x = edges(e, dc, 0, e->n);
		e->nl = 0;
		line_add(&e->l, &e->nl, &e->lroom, (struct line){ 0, e->n, x ? x[e->n] : 0, FALSE });
		mem_put(x);
		dc_end(dc, old);
		*from = *to = 0;
		return;
	}
	if (e->nl && cut < was) {
		first = line_of(e, at);
		if (first) first--;
		while (first && e->l[first - 1].soft) first--;
		last = line_of(e, at + cut);
		while (last < e->nl - 1 && e->l[last].soft) last++;
		if (last < e->nl - 1) last++;
		while (last < e->nl - 1 && e->l[last].soft) last++;
	}
	int p = e->nl ? e->l[first].at : 0, end = last < e->nl - 1 ? e->l[last + 1].at + put - cut : e->n, had = e->nl;
	for (;;) {
		int q = p;
		while (q < end && !(e->t[q] == '\r' && e->t[q + 1] == '\n')) q++;
		split(w, e, dc, p, q, &l, &n, &room);
		if (q >= end) break;
		p = q + 2;
		if (p >= end && end < e->n) break;
	}
	dc_end(dc, old);
	int tail = had ? had - 1 - last : 0, total = first + n + tail;
	if (total > e->lroom) { struct line *k = mem_grow(e->l, (SIZE_T)(total + 64) * sizeof *k); if (!k) { mem_put(l); return; } e->l = k; e->lroom = total + 64; }
	if (tail) memmove(e->l + first + n, e->l + last + 1, (SIZE_T)tail * sizeof *l);
	memcpy(e->l + first, l, (SIZE_T)n * sizeof *l);
	mem_put(l);
	for (int i = first + n; i < total; i++) e->l[i].at += put - cut;
	e->nl = total;
	*from = first;
	*to = total == had ? first + n - 1 : 1 << 30;
}

/* where the text of a line begins, with its place on the line and the scrolling */
static int line_x(const struct wnd *w, const struct edit *e, int i)
{
	int room = rc_w(&e->f), lw = e->l[i].w;
	UINT s = w->style & 3;
	int o = lw < room ? s == ES_CENTER ? (room - lw) / 2 : s == ES_RIGHT ? room - lw - 1 : 0 : 0;
	return e->f.left + o - e->x;
}
static POINT place_of(struct wnd *w, struct edit *e, int c)
{
	int i = line_of(e, c), k = min(c - e->l[i].at, e->l[i].n);
	HGDIOBJ old;
	HDC dc = dc_of(e, &old);
	int *x = edges(e, dc, e->l[i].at, e->l[i].n);
	POINT p = { line_x(w, e, i) + (x ? x[k] : 0), e->f.top + (i - e->y) * e->lh };
	mem_put(x);
	dc_end(dc, old);
	return p;
}
static int char_in(struct wnd *w, struct edit *e, int i, int px)
{
	HGDIOBJ old;
	HDC dc = dc_of(e, &old);
	const struct line *l = &e->l[i];
	int *x = edges(e, dc, l->at, l->n), k = 0, n = l->n;
	px -= line_x(w, e, i);
	if (l->soft && n) n--;                  /* behind the last blank would be the next line */
	if (x) while (k < n && (x[k] + x[k + 1]) / 2 < px) k++;
	if (k && k < l->n && IS_LOW_SURROGATE(e->t[l->at + k])) k--;
	mem_put(x);
	dc_end(dc, old);
	return l->at + k;
}
static int char_at(struct wnd *w, struct edit *e, POINT p)
{
	int d = p.y - e->f.top, i = e->y + (d < 0 ? -((-d + e->lh - 1) / e->lh) : d / e->lh);
	return char_in(w, e, min(max(i, 0), e->nl - 1), p.x);
}

/* ---- what is seen ----------------------------------------------------------------------------------------------------- */

static int rows(const struct edit *e) { return max(rc_h(&e->f) / e->lh, 1); }
static int widest(const struct edit *e) { int m = 0; for (int i = 0; i < e->nl; i++) m = max(m, e->l[i].w); return m; }

static void bars(struct wnd *w, struct edit *e)
{
	if (w->style & WS_VSCROLL) { SCROLLINFO s = { sizeof s, SIF_ALL | SIF_DISABLENOSCROLL, 0, e->nl - 1, (UINT)rows(e), e->y, 0 }; SetScrollInfo(w->h, SB_VERT, &s, TRUE); }
	if (w->style & WS_HSCROLL) { SCROLLINFO s = { sizeof s, SIF_ALL | SIF_DISABLENOSCROLL, 0, max(widest(e), 0), (UINT)max(rc_w(&e->f), 1), e->x, 0 }; SetScrollInfo(w->h, SB_HORZ, &s, TRUE); }
}

static void dirty_lines(struct wnd *w, const struct edit *e, int from, int to)
{
	RECT r = { 0, e->f.top + (from - e->y) * e->lh, rc_w(&w->c), to >= 1 << 29 ? rc_h(&w->c) : e->f.top + (to + 1 - e->y) * e->lh };
	if (r.top < 0) r.top = 0;
	if (r.top < r.bottom) InvalidateRect(w->h, &r, FALSE);
}

static void caret_put(struct wnd *w, struct edit *e)
{
	if (!e->focus) return;
	POINT p = place_of(w, e, e->b);
	SetCaretPos(p.x, p.y);
}

static void scroll_to(struct wnd *w, struct edit *e, int x, int y)
{
	int my = max(e->nl - rows(e), 0), mx = max(widest(e) + 2 - rc_w(&e->f), 0);
	x = min(max(x, 0), mx);
	y = multi(w) ? min(max(y, 0), my) : 0;
	if (x == e->x && y == e->y) return;
	int dy = (e->y - y) * e->lh, dx = e->x - x;
	BOOL v = y != e->y, h = x != e->x;
	e->x = x;
	e->y = y;
	RECT c = e->f;
	c.left = 0; c.right = rc_w(&w->c);
	if (!h && !w->update) { c.bottom = c.top + rows(e) * e->lh; ScrollWindowEx(w->h, 0, dy, &c, &c, NULL, NULL, SW_INVALIDATE); c.top = c.bottom; c.bottom = rc_h(&w->c); InvalidateRect(w->h, &c, FALSE); }
	else InvalidateRect(w->h, NULL, FALSE);
	UNUSED(dx);
	bars(w, e);
	caret_put(w, e);
	if (v) tell(w, EN_VSCROLL);
	if (h && multi(w) && wnd_peek(w->h)) tell(w, EN_HSCROLL);
}

static void show_caret(struct wnd *w, struct edit *e)
{
	POINT p = place_of(w, e, e->b);
	int x = e->x, y = e->y, i = line_of(e, e->b), r = rows(e), room = rc_w(&e->f);
	if (i < y) y = i; else if (i >= y + r) y = i - r + 1;
	if (!wraps(w)) {
		if (p.x < e->f.left) x -= e->f.left - p.x + room / 3;
		else if (p.x >= e->f.right) x += p.x - e->f.right + 1 + (e->b == e->l[i].at + e->l[i].n ? 0 : room / 3);
	}
	scroll_to(w, e, x, y);
	if (wnd_peek(w->h)) caret_put(w, e);
}

static void select_(struct wnd *w, struct edit *e, int a, int b, BOOL show)
{
	int o0 = min(e->a, e->b), o1 = max(e->a, e->b);
	a = min(max(a, 0), e->n);
	b = min(max(b, 0), e->n);
	int n0 = min(a, b), n1 = max(a, b);
	e->a = a;
	e->b = b;
	if ((o0 != n0 || o1 != n1) && (o0 != o1 || n0 != n1)) {
		int f = o0 == n0 ? min(o1, n1) : o1 == n1 || o0 == o1 || n0 == n1 ? min(o0, n0) : min(o0, n0), t = o1 == n1 ? max(o0, n0) : max(o1, n1);
		if (o0 == o1) { f = n0; t = n1; } else if (n0 == n1) { f = o0; t = o1; }
		dirty_lines(w, e, line_of(e, f), line_of(e, t));
	}
	if (show) show_caret(w, e); else caret_put(w, e);
}

static void place_text(struct wnd *w, struct edit *e)
{
	RECT c = { 0, 0, rc_w(&w->c), rc_h(&w->c) };
	if (!e->ownrect) {
		BOOL edge = w->style & WS_BORDER || w->ex & WS_EX_CLIENTEDGE;
		e->f = c;
		if (edge) {
			int spare = c.bottom - e->lh;
			e->f.top = multi(w) ? min(max(spare, 0), 1) : min(max(spare / 2, 0), 3);
			e->f.left++;
			e->f.right--;
		}
		e->f.left += e->left;
		e->f.right -= e->right;
		if (e->f.right < e->f.left) e->f.right = e->f.left;
	}
	if (!multi(w)) e->f.bottom = e->f.top + e->lh;
}
static void all_new(struct wnd *w, struct edit *e)
{
	int f, t;
	place_text(w, e);
	e->nl = 0;
	layout(w, e, 0, 0, e->n, &f, &t);
	e->y = min(e->y, max(e->nl - rows(e), 0));
	bars(w, e);
	InvalidateRect(w->h, NULL, FALSE);
}

static void font_new(struct wnd *w, struct edit *e, HFONT f)
{
	HGDIOBJ old;
	TEXTMETRICW m;
	e->font = f;
	HDC dc = dc_of(e, &old);
	GetTextMetricsW(dc, &m);
	dc_end(dc, old);
	e->lh = max(m.tmHeight, 1);
	e->avg = max(m.tmAveCharWidth, 1);
	e->left = e->right = f ? max(e->avg / 3, 1) : 0;
	if (e->focus) { DestroyCaret(); CreateCaret(w->h, NULL, 1, e->lh); ShowCaret(w->h); }
	all_new(w, e);
	caret_put(w, e);
}

static void line_draw(struct wnd *w, struct edit *e, HDC dc, int i)
{
	const struct line *l = &e->l[i];
	int y = e->f.top + (i - e->y) * e->lh, x0 = line_x(w, e, i), s0 = min(e->a, e->b) - l->at, s1 = max(e->a, e->b) - l->at;
	int *x = edges(e, dc, l->at, l->n);
	if (!x || !l->n) { mem_put(x); return; }
	const WCHAR *t = e->t + l->at;
	AUTOFREE WCHAR *stars = NULL;
	if (e->pass) { stars = mem_raw((SIZE_T)l->n * 2); if (stars) for (int k = 0; k < l->n; k++) stars[k] = e->pass; t = stars; }
	BOOL shown = e->focus || w->style & ES_NOHIDESEL;
	s0 = min(max(s0, 0), l->n);
	s1 = shown ? min(max(s1, 0), l->n) : s0;
	COLORREF fg = GetTextColor(dc), bg = GetBkColor(dc);
	for (int k = 0; t && k < l->n;) {
		int m = k;
		while (m < l->n && (e->pass || t[m] != '\t')) m++;
		/* what cannot be seen is left out: lines may be long */
		int a = k, b = m;
		while (b - a > 256 && x0 + x[a + 128] < 0) a += 128;
		while (b - a > 256 && x0 + x[b - 128] > e->f.right) b -= 128;
		RECT r = { max(x0 + x[k], e->f.left), y, min(x0 + x[m], e->f.right), y + e->lh };
		if (b > a && r.left < r.right) ExtTextOutW(dc, x0 + x[a], y, ETO_CLIPPED, &r, t + a, (UINT)(b - a), NULL);
		int p = max(s0, k), q = min(s1, m < l->n ? m + 1 : m);
		if (p < q) {
			r = (RECT){ max(x0 + x[p], e->f.left), y, min(x0 + x[q], e->f.right), y + e->lh };
			SetTextColor(dc, GetSysColor(COLOR_HIGHLIGHTTEXT));
			SetBkColor(dc, GetSysColor(COLOR_HIGHLIGHT));
			if (r.left < r.right) ExtTextOutW(dc, x0 + x[a], y, ETO_CLIPPED | ETO_OPAQUE, &r, t + a, (UINT)(b - a), NULL);
			SetTextColor(dc, fg);
			SetBkColor(dc, bg);
		}
		k = m < l->n ? m + 1 : m;
	}
	mem_put(x);
}

static void paint(struct wnd *w, struct edit *e, HDC dc, const RECT *what)
{
	BOOL off = (w->style & WS_DISABLED) != 0;
	HWND h = w->h;
	RECT c = { 0, 0, rc_w(&w->c), rc_h(&w->c) };
	HGDIOBJ of = SelectObject(dc, e->font ? e->font : GetStockObject(SYSTEM_FONT));
	HBRUSH b = (HBRUSH)SendMessageW(HND(w->parent), off || w->style & ES_READONLY ? WM_CTLCOLORSTATIC : WM_CTLCOLOREDIT, (WPARAM)dc, (LPARAM)h);
	if (!wnd_peek(h)) return;
	FillRect(dc, &c, b ? b : GetSysColorBrush(COLOR_WINDOW));
	SetBkMode(dc, TRANSPARENT);
	SetTextAlign(dc, TA_LEFT | TA_TOP);
	if (off) SetTextColor(dc, GetSysColor(COLOR_GRAYTEXT));
	if (!e->n && e->cue && (!e->focus || e->cuefocus)) {
		RECT r = e->f;
		SetTextColor(dc, GetSysColor(COLOR_GRAYTEXT));
		DrawTextW(dc, e->cue, -1, &r, DT_SINGLELINE | DT_NOPREFIX | ((w->style & 3) == ES_CENTER ? DT_CENTER : (w->style & 3) == ES_RIGHT ? DT_RIGHT : 0));
	}
	for (int i = max(e->y, 0); i < e->nl; i++) {
		int y = e->f.top + (i - e->y) * e->lh;
		if (y >= e->f.bottom || y >= what->bottom) break;
		/* a line that fits only in part is not shown, except the only one */
		if (multi(w) && i > e->y && y + e->lh > e->f.bottom) break;
		if (y + e->lh > what->top) line_draw(w, e, dc, i);
	}
	SelectObject(dc, of);
}

/* ---- changes ----------------------------------------------------------------------------------------------------------- */

static void undo_clear(struct edit *e) { mem_put(e->ut); e->ut = NULL; e->un = -1; e->typing = FALSE; }

static BOOL room_for(struct edit *e, int n)
{
	if (n < e->room) return TRUE;
	int r = max(n + 1, e->room + e->room / 2 + 32);
	WCHAR *t = mem_grow(e->t, (SIZE_T)r * 2);
	if (!t) return FALSE;
	e->t = t;
	e->room = r;
	return TRUE;
}

/* the text itself: [a, b) becomes s[0..n) */
static BOOL put(struct wnd *w, struct edit *e, int a, int b, const WCHAR *s, int n)
{
	int f = 0, t = 0;
	if (!room_for(e, e->n - (b - a) + n)) { tell(w, EN_ERRSPACE); return FALSE; }
	memmove(e->t + a + n, e->t + b, (SIZE_T)(e->n - b) * 2);
	memcpy(e->t + a, s, (SIZE_T)n * 2);
	e->n += n - (b - a);
	e->t[e->n] = 0;
	layout(w, e, a, b - a, n, &f, &t);
	dirty_lines(w, e, f, t);
	return TRUE;
}

/* a change as the user makes it: it can be taken back, the parent hears of it */
static BOOL change(struct wnd *w, struct edit *e, int a, int b, const WCHAR *s, int n, BOOL undo, BOOL typed)
{
	HWND h = w->h;
	if (a == b && !n) return TRUE;
	if (undo) {
		if (typed && e->typing && e->un >= 0 && a == b && a == e->uat + e->uput) e->uput += n;
		else {
			WCHAR *o = mem_raw(((SIZE_T)(b - a) + 1) * 2);
			if (o) memcpy(o, e->t + a, (SIZE_T)(b - a) * 2);
			mem_put(e->ut);
			e->ut = o;
			e->un = o ? b - a : -1;
			e->uat = a;
			e->uput = n;
			e->typing = typed;
		}
	} else undo_clear(e);
	if (!put(w, e, a, b, s, n)) return FALSE;
	e->a = e->b = a + n;
	e->modified = TRUE;
	e->wantx = -1;
	bars(w, e);
	show_caret(w, e);
	if (!wnd_peek(h)) return TRUE;
	tell(w, EN_UPDATE);
	if (!wnd_peek(h)) return TRUE;
	UpdateWindow(h);
	if (wnd_peek(h)) { NotifyWinEvent(EVENT_OBJECT_VALUECHANGE, h, OBJID_CLIENT, 0); tell(w, EN_CHANGE); }
	return TRUE;
}

static void undo(struct wnd *w, struct edit *e)
{
	if (e->un < 0) return;
	WCHAR *s = e->ut;
	int n = e->un, at = e->uat, cut = e->uput;
	HWND h = w->h;
	e->ut = NULL;
	e->un = -1;
	e->typing = FALSE;
	change(w, e, at, at + cut, s, n, TRUE, FALSE);
	if (wnd_peek(h)) select_(w, e, at, at + n, TRUE);
	mem_put(s);
}

/* in place of the selection, as much as the limit leaves room for */
static void insert(struct wnd *w, struct edit *e, const WCHAR *s, int n, BOOL undo_, BOOL typed)
{
	int a = min(e->a, e->b), b = max(e->a, e->b);
	HWND h = w->h;
	AUTOFREE WCHAR *t = NULL;
	if (!multi(w)) for (int i = 0; i < n; i++) if (s[i] == '\r' || s[i] == '\n') { n = i; break; }
	if (w->style & (ES_UPPERCASE | ES_LOWERCASE) && n) {
		t = mem_raw((SIZE_T)n * 2);
		if (!t) return;
		memcpy(t, s, (SIZE_T)n * 2);
		if (w->style & ES_UPPERCASE) CharUpperBuffW(t, (DWORD)n); else CharLowerBuffW(t, (DWORD)n);
		s = t;
	}
	UINT rest = (UINT)(e->n - (b - a));
	BOOL full = FALSE;
	if ((UINT)n > (e->limit > rest ? e->limit - rest : 0)) { n = (int)(e->limit > rest ? e->limit - rest : 0); full = TRUE; if (n && IS_HIGH_SURROGATE(s[n - 1])) n--; }
	if (!multi(w) && !(w->style & ES_AUTOHSCROLL) && n) {
		/* no scrolling: only what fits */
		HGDIOBJ old;
		HDC dc = dc_of(e, &old);
		for (;;) {
			WCHAR *all = mem_raw(((SIZE_T)rest + (SIZE_T)n + 1) * 2);
			SIZE z = { 0, 0 };
			if (!all) break;
			memcpy(all, e->t, (SIZE_T)a * 2);
			memcpy(all + a, s, (SIZE_T)n * 2);
			memcpy(all + a + n, e->t + b, (SIZE_T)(e->n - b) * 2);
			if (e->pass) for (int i = 0; i < (int)rest + n; i++) all[i] = e->pass;
			GetTextExtentPoint32W(dc, all, (int)rest + n, &z);
			mem_put(all);
			if (z.cx <= rc_w(&e->f) || !n) break;
			n--;
			full = TRUE;
		}
		dc_end(dc, old);
	}
	if (n || a != b) change(w, e, a, b, s, n, undo_, typed);
	if (full && wnd_peek(h)) { if (typed) MessageBeep(0); tell(w, EN_MAXTEXT); }
}

static void text_set(struct wnd *w, struct edit *e, const WCHAR *s)
{
	HWND h = w->h;
	int n = s ? (int)wcslen(s) : 0;
	if (!multi(w)) for (int i = 0; i < n; i++) if (s[i] == '\n' || (s[i] == '\r' && s[i + 1] == '\n')) { n = i; break; }
	if (!room_for(e, n)) return;
	memcpy(e->t, s, (SIZE_T)n * 2);
	e->t[n] = 0;
	if (w->style & ES_UPPERCASE) CharUpperBuffW(e->t, (DWORD)n); else if (w->style & ES_LOWERCASE) CharLowerBuffW(e->t, (DWORD)n);
	e->n = n;
	e->a = e->b = e->x = e->y = 0;
	e->modified = FALSE;
	e->wantx = -1;
	undo_clear(e);
	all_new(w, e);
	caret_put(w, e);
	if (multi(w)) return;
	tell(w, EN_UPDATE);
	if (wnd_peek(h)) tell(w, EN_CHANGE);
}

static void copy(struct wnd *w, const struct edit *e)
{
	int a = min(e->a, e->b), n = max(e->a, e->b) - a;
	if (e->pass) { MessageBeep(0); return; }
	if (!n || !OpenClipboard(w->h)) return;
	HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, ((SIZE_T)n + 1) * 2);
	WCHAR *t = g ? GlobalLock(g) : NULL;
	if (t) {
		memcpy(t, e->t + a, (SIZE_T)n * 2);
		t[n] = 0;
		GlobalUnlock(g);
		EmptyClipboard();
		if (!SetClipboardData(CF_UNICODETEXT, g)) GlobalFree(g);
	}
	CloseClipboard();
}
static void paste(struct wnd *w, struct edit *e)
{
	if (w->style & ES_READONLY || !OpenClipboard(w->h)) return;
	HANDLE g = GetClipboardData(CF_UNICODETEXT);
	const WCHAR *t = g ? GlobalLock(g) : NULL;
	AUTOFREE WCHAR *c = NULL;
	if (t) {
		SIZE_T most = GlobalSize(g) / 2, n = 0;
		while (n < most && t[n]) n++;
		c = mem_raw((n + 1) * 2);
		if (c) { memcpy(c, t, n * 2); c[n] = 0; }
		GlobalUnlock(g);
	}
	CloseClipboard();
	if (!c) return;
	int n = (int)wcslen(c);
	if (w->style & ES_NUMBER) for (int i = 0; i < n; i++) if (c[i] < '0' || c[i] > '9') { MessageBeep(0); return; }
	insert(w, e, c, n, TRUE, FALSE);
}

/* ---- moving about ------------------------------------------------------------------------------------------------------ */

static int step(const struct wnd *w, const struct edit *e, int c, int dir)
{
	if (dir > 0) {
		if (c >= e->n) return e->n;
		if (multi(w) && e->t[c] == '\r' && e->t[c + 1] == '\n') return c + 2;
		return IS_HIGH_SURROGATE(e->t[c]) && IS_LOW_SURROGATE(e->t[c + 1]) ? c + 2 : c + 1;
	}
	if (c <= 0) return 0;
	if (multi(w) && c > 1 && e->t[c - 1] == '\n' && e->t[c - 2] == '\r') return c - 2;
	return c > 1 && IS_LOW_SURROGATE(e->t[c - 1]) && IS_HIGH_SURROGATE(e->t[c - 2]) ? c - 2 : c - 1;
}
static BOOL blank(WCHAR c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == 0x3000; }
/* begin of the word at or before c, or of the next one */
static int word(const struct edit *e, int c, int dir)
{
	if (e->pass) return dir < 0 ? 0 : e->n;
	if (e->wb) return min(max(e->wb(e->t, c, e->n, dir < 0 ? WB_LEFT : WB_RIGHT), 0), e->n);
	if (dir < 0) {
		while (c > 0 && blank(e->t[c - 1])) c--;
		while (c > 0 && !blank(e->t[c - 1])) c--;
	} else {
		while (c < e->n && !blank(e->t[c])) c++;
		while (c < e->n && blank(e->t[c])) c++;
	}
	return c;
}

static void go(struct wnd *w, struct edit *e, int c, BOOL extend) { select_(w, e, extend ? e->a : c, c, TRUE); }

static void updown(struct wnd *w, struct edit *e, int by, BOOL extend)
{
	int i = line_of(e, e->b), to = min(max(i + by, 0), e->nl - 1);
	int x = e->wantx >= 0 ? e->wantx : place_of(w, e, e->b).x + e->x;
	if (to == i) { go(w, e, e->b, extend); return; }
	go(w, e, char_in(w, e, to, x - e->x), extend);
	e->wantx = x;
}

static BOOL key(struct wnd *w, struct edit *e, WPARAM k)
{
	BOOL shift = GetKeyState(VK_SHIFT) < 0, ctrl = GetKeyState(VK_CONTROL) < 0, ro = (w->style & ES_READONLY) != 0;
	int lo = min(e->a, e->b), hi = max(e->a, e->b), i;
	HWND h = w->h;
	if (GetKeyState(VK_MENU) < 0 && k != VK_BACK) return FALSE;
	if (k != VK_UP && k != VK_DOWN && k != VK_PRIOR && k != VK_NEXT && k != VK_SHIFT && k != VK_CONTROL) e->wantx = -1;
	if (k == VK_UP || k == VK_DOWN) { if (!multi(w)) k = k == VK_UP ? VK_LEFT : VK_RIGHT; }
	switch (k) {
	case VK_LEFT: go(w, e, !shift && !ctrl && lo != hi ? lo : ctrl ? word(e, e->b, -1) : step(w, e, e->b, -1), shift); return TRUE;
	case VK_RIGHT: go(w, e, !shift && !ctrl && lo != hi ? hi : ctrl ? word(e, e->b, 1) : step(w, e, e->b, 1), shift); return TRUE;
	case VK_UP: updown(w, e, -1, shift); return TRUE;
	case VK_DOWN: updown(w, e, 1, shift); return TRUE;
	case VK_PRIOR: case VK_NEXT: if (multi(w)) { int d = (k == VK_PRIOR ? -1 : 1) * max(rows(e) - 1, 1); int y = e->y + d; updown(w, e, d, shift); if (wnd_peek(h)) { scroll_to(w, e, e->x, y); } } return TRUE;
	case VK_HOME: go(w, e, ctrl ? 0 : e->l[line_of(e, e->b)].at, shift); return TRUE;
	case VK_END: i = line_of(e, e->b); go(w, e, ctrl ? e->n : e->l[i].at + e->l[i].n - (e->l[i].soft && e->l[i].n), shift); return TRUE;
	case VK_DELETE:
		if (ro) return TRUE;
		if (shift && lo != hi) { copy(w, e); change(w, e, lo, hi, L"", 0, TRUE, FALSE); return TRUE; }
		if (lo == hi) { if (shift) return TRUE; hi = ctrl ? word(e, hi, 1) : step(w, e, hi, 1); }
		change(w, e, lo, hi, L"", 0, TRUE, FALSE);
		return TRUE;
	case VK_INSERT: if (ctrl) copy(w, e); else if (shift) paste(w, e); return TRUE;
	}
	return FALSE;
}

static void letter(struct wnd *w, struct edit *e, WCHAR c)
{
	BOOL ro = (w->style & ES_READONLY) != 0, ctrl = GetKeyState(VK_CONTROL) < 0;
	int lo = min(e->a, e->b), hi = max(e->a, e->b);
	switch (c) {
	case 1: select_(w, e, 0, e->n, FALSE); return;
	case 3: copy(w, e); return;
	case 22: paste(w, e); return;
	case 24: if (!ro && !e->pass) { copy(w, e); change(w, e, lo, hi, L"", 0, TRUE, FALSE); } return;
	case 26: if (!ro) undo(w, e); return;
	case 8: case 0x7f:
		if (ro) return;
		if (lo == hi) lo = c == 0x7f ? word(e, lo, -1) : step(w, e, lo, -1);
		change(w, e, lo, hi, L"", 0, TRUE, FALSE);
		return;
	case '\r': case '\n': if (multi(w) && !ro) insert(w, e, L"\r\n", 2, TRUE, TRUE); return;
	case '\t': if (multi(w) && !ro && !ctrl) insert(w, e, &c, 1, TRUE, TRUE); return;
	}
	if (c < ' ' || ro) return;
	if (w->style & ES_NUMBER && (c < '0' || c > '9')) { MessageBeep(0); return; }
	insert(w, e, &c, 1, TRUE, TRUE);
}

static void menu(struct wnd *w, struct edit *e, POINT p)
{
	HMENU m = CreatePopupMenu();
	BOOL ro = (w->style & ES_READONLY) != 0, sel = e->a != e->b;
	HWND h = w->h;
	if (p.x == -1 && p.y == -1) { p = place_of(w, e, e->b); p.y += e->lh; ClientToScreen(h, &p); }
	AppendMenuW(m, e->un >= 0 && !ro ? 0 : MF_GRAYED, WM_UNDO, L"&Undo");
	AppendMenuW(m, MF_SEPARATOR, 0, NULL);
	AppendMenuW(m, sel && !ro && !e->pass ? 0 : MF_GRAYED, WM_CUT, L"Cu&t");
	AppendMenuW(m, sel && !e->pass ? 0 : MF_GRAYED, WM_COPY, L"&Copy");
	AppendMenuW(m, !ro && IsClipboardFormatAvailable(CF_UNICODETEXT) ? 0 : MF_GRAYED, WM_PASTE, L"&Paste");
	AppendMenuW(m, sel && !ro ? 0 : MF_GRAYED, WM_CLEAR, L"&Delete");
	AppendMenuW(m, MF_SEPARATOR, 0, NULL);
	AppendMenuW(m, e->n && (min(e->a, e->b) || max(e->a, e->b) < e->n) ? 0 : MF_GRAYED, EM_SETSEL, L"Select &All");
	UINT c = (UINT)TrackPopupMenu(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, p.x, p.y, 0, h, NULL);
	DestroyMenu(m);
	if (c && wnd_peek(h)) SendMessageW(h, c, 0, c == EM_SETSEL ? -1 : 0);
}

static void drag(struct wnd *w, struct edit *e, POINT p)
{
	int c = char_at(w, e, p);
	if (e->words) {
		/* a double click takes whole words */
		int a = e->worda, b = e->wordb;
		if (c < a) { int s = word(e, step(w, e, c, 1), -1); select_(w, e, b, min(s, c), TRUE); }
		else if (c > b) select_(w, e, a, max(word(e, c, 1), c), TRUE);
		else select_(w, e, a, b, FALSE);
		return;
	}
	go(w, e, c, TRUE);
}

static LRESULT scroll_bar(struct wnd *w, struct edit *e, BOOL vert, UINT code)
{
	int page = vert ? rows(e) : max(rc_w(&e->f), 1), pos = vert ? e->y : e->x, was = pos, one = vert ? 1 : e->avg * 3;
	SCROLLINFO s = { .cbSize = sizeof s, .fMask = SIF_TRACKPOS };
	switch (code) {
	case SB_LINEUP: pos -= one; break;
	case SB_LINEDOWN: pos += one; break;
	case SB_PAGEUP: pos -= max(page - one, 1); break;
	case SB_PAGEDOWN: pos += max(page - one, 1); break;
	case SB_TOP: pos = 0; break;
	case SB_BOTTOM: pos = 1 << 28; break;
	case SB_THUMBTRACK: case SB_THUMBPOSITION: GetScrollInfo(w->h, vert ? SB_VERT : SB_HORZ, &s); pos = s.nTrackPos; break;
	default: return 0;
	}
	scroll_to(w, e, vert ? e->x : pos, vert ? pos : e->y);
	return MAKELONG((vert ? e->y : e->x) - was, TRUE);
}

/* ---- the window ---------------------------------------------------------------------------------------------------------- */

static LRESULT CALLBACK edit_proc(HWND h, UINT m, WPARAM wp, LPARAM lp)
{
	struct wnd *w = wnd_peek(h);
	if (!w) return 0;
	struct edit *e = w->ctl;
	POINT p = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
	if (!e && m != WM_NCCREATE) return DefWindowProcW(h, m, wp, lp);
	switch (m) {
	case WM_NCCREATE:
		if (!(e = mem_get(sizeof *e)) || !room_for(e, 0)) { mem_put(e); return 0; }
		w->ctl = e;
		e->limit = 30000;
		e->un = e->wantx = -1;
		e->lh = 16;
		e->avg = 7;
		if (w->style & ES_PASSWORD) e->pass = 0x25cf;
		if (w->style & ES_RIGHT && w->style & ES_CENTER) w->style &= ~(DWORD)ES_RIGHT;
		if (multi(w)) e->limit = 65535;
		return DefWindowProcW(h, m, wp, 0);
	case WM_CREATE: {
		const CREATESTRUCTW *c = (const CREATESTRUCTW *)lp;
		font_new(w, e, NULL);
		if (c->lpszName && *c->lpszName) {
			int n = (int)wcslen(c->lpszName);
			if (room_for(e, n)) { memcpy(e->t, c->lpszName, ((SIZE_T)n + 1) * 2); e->n = n; if (w->style & ES_UPPERCASE) CharUpperW(e->t); else if (w->style & ES_LOWERCASE) CharLowerW(e->t); all_new(w, e); }
		}
		return 0;
	}
	case WM_NCDESTROY:
		w->ctl = NULL;
		mem_put(e->t); mem_put(e->l); mem_put(e->tabs); mem_put(e->ut); mem_put(e->cue);
		if (e->handle) LocalFree(e->handle);
		mem_put(e);
		return 0;
	case WM_GETDLGCODE: {
		const MSG *q = (const MSG *)lp;
		LRESULT r = DLGC_HASSETSEL | DLGC_WANTCHARS | DLGC_WANTARROWS;
		if (!multi(w)) return q && q->message == WM_KEYDOWN && combo_edit_wants(w, q->wParam) ? r | DLGC_WANTMESSAGE : r;
		if (q && (q->message == WM_KEYDOWN || q->message == WM_CHAR)) {
			BOOL ctrl = GetKeyState(VK_CONTROL) < 0;
			if (q->wParam == VK_ESCAPE || (q->wParam == VK_TAB && !ctrl) || (q->wParam == VK_RETURN && !(w->style & ES_WANTRETURN) && !ctrl)) return r;
		}
		return r | DLGC_WANTALLKEYS;
	}
	case WM_ERASEBKGND: return 1;
	case WM_PAINT: case WM_PRINTCLIENT: {
		PAINTSTRUCT s = { .rcPaint = { 0, 0, rc_w(&w->c), rc_h(&w->c) } };
		HDC dc = wp ? (HDC)wp : BeginPaint(h, &s);
		if (dc) paint(w, e, dc, &s.rcPaint);
		if (!wp) EndPaint(h, &s);
		return 0;
	}
	case WM_SIZE:
		if (wraps(w) || !e->nl) { int top = e->nl ? e->l[min(e->y, e->nl - 1)].at : 0; all_new(w, e); e->y = min(line_of(e, top), max(e->nl - rows(e), 0)); bars(w, e); }
		else { place_text(w, e); e->y = min(e->y, max(e->nl - rows(e), 0)); bars(w, e); InvalidateRect(h, NULL, FALSE); }
		caret_put(w, e);
		return 0;
	case WM_SETFONT: font_new(w, e, (HFONT)wp); return 0;
	case WM_GETFONT: return (LRESULT)e->font;
	case WM_ENABLE: InvalidateRect(h, NULL, FALSE); return 0;
	case WM_STYLECHANGED: return 0;
	case WM_SETTEXT: text_set(w, e, (const WCHAR *)lp); return TRUE;
	case WM_GETTEXT: { int n = wp ? min((int)wp - 1, e->n) : 0; if (!wp || !lp) return 0; memcpy((WCHAR *)lp, e->t, (SIZE_T)n * 2); ((WCHAR *)lp)[n] = 0; return n; }
	case WM_GETTEXTLENGTH: return e->n;
	case WM_SETFOCUS:
		e->focus = TRUE;
		CreateCaret(h, NULL, 1, e->lh);
		caret_put(w, e);
		ShowCaret(h);
		if (e->a != e->b || e->cue) InvalidateRect(h, NULL, FALSE);
		tell(w, EN_SETFOCUS);
		return 0;
	case WM_KILLFOCUS:
		e->focus = FALSE;
		e->typing = FALSE;
		DestroyCaret();
		if (e->a != e->b || e->cue) InvalidateRect(h, NULL, FALSE);
		tell(w, EN_KILLFOCUS);
		return 0;
	case WM_KEYDOWN: if (combo_edit_key(w, m, wp) || key(w, e, wp)) return 0; break;
	case WM_CHAR: letter(w, e, (WCHAR)wp); return 0;
	case WM_SYSKEYDOWN: if (combo_edit_key(w, m, wp)) return 0; if (wp == VK_BACK) { if (!(w->style & ES_READONLY)) undo(w, e); return 0; } break;
	case WM_SYSCHAR: if (wp == 8) return 0; break;
	case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: {
		e->drag = TRUE;
		e->words = FALSE;
		e->wantx = -1;
		e->typing = FALSE;
		set_capture(w, 0);
		if (w->q->in->focus != w) SetFocus(h);
		if (!wnd_peek(h)) return 0;
		int c = char_at(w, e, p);
		if (m == WM_LBUTTONDBLCLK && !e->pass) {
			int a = c, b = c;
			if (c < e->n && !blank(e->t[c])) { a = word(e, step(w, e, c, 1), -1); b = word(e, c, 1); }
			else { a = word(e, c, -1); b = word(e, a, 1); }
			while (b > a && (e->t[b - 1] == '\n' || e->t[b - 1] == '\r')) b--;
			e->words = TRUE;
			e->worda = a;
			e->wordb = b;
			select_(w, e, a, b, TRUE);
		} else if (m == WM_LBUTTONDBLCLK) select_(w, e, 0, e->n, TRUE);
		else go(w, e, c, (wp & MK_SHIFT) != 0);
		timer_set(h, DRAGTIMER, 60, NULL, TRUE);
		return 0;
	}
	case WM_MOUSEMOVE: if (e->drag) drag(w, e, p); return 0;
	case WM_SYSTIMER:
		if (wp != DRAGTIMER) break;
		if (!e->drag) { timer_kill(h, DRAGTIMER, TRUE); return 0; }
		GetCursorPos(&p);
		ScreenToClient(h, &p);
		if (!rc_has(&e->f, p)) drag(w, e, p);
		return 0;
	case WM_LBUTTONUP: if (e->drag) { e->drag = FALSE; timer_kill(h, DRAGTIMER, TRUE); if (w->q->in->capture == w) set_capture(NULL, 0); } return 0;
	case WM_CAPTURECHANGED: e->drag = FALSE; timer_kill(h, DRAGTIMER, TRUE); return 0;
	case WM_CONTEXTMENU: if (w->q->in->focus != w) SetFocus(h); if (wnd_peek(h)) menu(w, e, p); return 0;
	case WM_MOUSEWHEEL: {
		UINT n = 3;
		if (!multi(w) && w->parent && w->id == CB_EDITID) return SendMessageW(w->parent->h, m, wp, lp);
		if (!multi(w) || LOWORD(wp) & (MK_CONTROL | MK_SHIFT) || e->nl <= rows(e)) break;
		SystemParametersInfoW(SPI_GETWHEELSCROLLLINES, 0, &n, 0);
		scroll_to(w, e, e->x, e->y - (short)HIWORD(wp) * (int)(n == WHEEL_PAGESCROLL ? (UINT)rows(e) : n) / WHEEL_DELTA);
		return 0;
	}
	case WM_VSCROLL: if (multi(w)) scroll_bar(w, e, TRUE, LOWORD(wp)); return 0;
	case WM_HSCROLL: scroll_bar(w, e, FALSE, LOWORD(wp)); return 0;
	case WM_CUT: if (!e->pass) { copy(w, e); if (!(w->style & ES_READONLY)) change(w, e, min(e->a, e->b), max(e->a, e->b), L"", 0, TRUE, FALSE); } return 0;
	case WM_COPY: { int n = abs(e->a - e->b); copy(w, e); return n; }
	case WM_PASTE: paste(w, e); return 0;
	case WM_CLEAR: change(w, e, min(e->a, e->b), max(e->a, e->b), L"", 0, TRUE, FALSE); return 0;
	case WM_UNDO: case EM_UNDO: { BOOL k = e->un >= 0; undo(w, e); return !multi(w) || k; }
	case EM_CANUNDO: return e->un >= 0;
	case EM_EMPTYUNDOBUFFER: undo_clear(e); return 0;
	case EM_GETSEL: { DWORD a = (DWORD)min(e->a, e->b), b = (DWORD)max(e->a, e->b); if (wp) *(DWORD *)wp = a; if (lp) *(DWORD *)lp = b; return a > 0xffff || b > 0xffff ? -1 : (LRESULT)MAKELONG(a, b); }
	case EM_SETSEL: { int a = (int)wp, b = (int)lp; e->wantx = -1; e->typing = FALSE; if (a == -1) select_(w, e, e->b, e->b, FALSE); else select_(w, e, a, b == -1 ? e->n : b, !multi(w)); return 0; }
	case EM_REPLACESEL: insert(w, e, lp ? (const WCHAR *)lp : L"", lp ? (int)wcslen((const WCHAR *)lp) : 0, wp != 0, FALSE); return 1;
	case EM_GETMODIFY: return e->modified;
	case EM_SETMODIFY: e->modified = wp != 0; return 0;
	case EM_GETRECT: *(RECT *)lp = e->f; return 0;
	case EM_SETRECT: case EM_SETRECTNP:
		if (!multi(w)) return 0;
		e->ownrect = lp != 0;
		if (lp) { RECT r = *(const RECT *)lp; e->f = wp == 1 ? rc_move(r, e->f.left, e->f.top) : r; }
		all_new(w, e);
		caret_put(w, e);
		return 0;
	case EM_SCROLL: return multi(w) ? scroll_bar(w, e, TRUE, (UINT)wp) : 0;
	case EM_LINESCROLL: if (!multi(w)) return FALSE; scroll_to(w, e, e->x + (int)wp * e->avg, e->y + (int)lp); return TRUE;
	case EM_SCROLLCARET: show_caret(w, e); return 1;
	case EM_GETLINECOUNT: return e->nl;
	case EM_LINEINDEX: { int i = (int)wp == -1 ? line_of(e, e->b) : (int)wp; return i < 0 || i >= e->nl ? -1 : e->l[i].at; }
	case EM_LINEFROMCHAR: return line_of(e, (int)wp == -1 ? min(e->a, e->b) : min(max((int)wp, 0), e->n));
	case EM_LINELENGTH: {
		if (!multi(w)) return e->n;
		if ((int)wp == -1) { int a = min(e->a, e->b), b = max(e->a, e->b), i = line_of(e, a), k = line_of(e, b); return a - e->l[i].at + max(e->l[k].at + e->l[k].n - b, 0); }
		return (int)wp > e->n ? 0 : e->l[line_of(e, (int)wp)].n;
	}
	case EM_GETLINE: {
		int i = multi(w) ? (int)wp : 0, n = *(WORD *)lp;
		if (i < 0 || i >= e->nl) return 0;
		int k = min(e->l[i].n, n);
		memcpy((WCHAR *)lp, e->t + e->l[i].at, (SIZE_T)k * 2);
		if (k < n) ((WCHAR *)lp)[k] = 0;
		return k;
	}
	case EM_GETFIRSTVISIBLELINE: return multi(w) ? e->y : char_in(w, e, 0, e->f.left);
	case EM_SETLIMITTEXT: e->limit = wp ? (UINT)min(wp, (WPARAM)0x7ffffffe) : multi(w) ? 0xffffffff : 0x7ffffffe; return 0;
	case EM_GETLIMITTEXT: return e->limit;
	case EM_SETREADONLY: if (wp) w->style |= ES_READONLY; else w->style &= ~(DWORD)ES_READONLY; InvalidateRect(h, NULL, FALSE); return 1;
	case EM_SETPASSWORDCHAR: e->pass = (WCHAR)wp; if (wp) w->style |= ES_PASSWORD; else w->style &= ~(DWORD)ES_PASSWORD; if (multi(w)) e->pass = 0; all_new(w, e); caret_put(w, e); return 1;
	case EM_GETPASSWORDCHAR: return e->pass;
	case EM_SETTABSTOPS: {
		if (!multi(w)) return FALSE;
		mem_put(e->tabs);
		e->tabs = NULL;
		e->ntabs = 0;
		if (wp && lp && (e->tabs = mem_raw(wp * sizeof(int)))) { memcpy(e->tabs, (const void *)lp, wp * sizeof(int)); e->ntabs = (int)wp; }
		all_new(w, e);
		return TRUE;
	}
	case EM_SETMARGINS: {
		BOOL font = LOWORD(lp) == EC_USEFONTINFO && wp == EC_USEFONTINFO;
		int f = max(e->avg / 3, 1);
		if (wp & EC_LEFTMARGIN || font) e->left = font || LOWORD(lp) == EC_USEFONTINFO ? f : LOWORD(lp);
		if (wp & EC_RIGHTMARGIN || font) e->right = font || HIWORD(lp) == EC_USEFONTINFO ? f : HIWORD(lp);
		all_new(w, e);
		caret_put(w, e);
		return 0;
	}
	case EM_GETMARGINS: return MAKELONG(e->left, e->right);
	case EM_POSFROMCHAR: { if ((int)wp < 0 || (int)wp > e->n || ((int)wp == e->n && e->n)) return -1; p = place_of(w, e, (int)wp); return MAKELONG(p.x, p.y); }
	case EM_CHARFROMPOS: { int c = char_at(w, e, p); return MAKELONG(c, line_of(e, c)); }
	case EM_SETWORDBREAKPROC: e->wb = (EDITWORDBREAKPROCW)lp; if (wraps(w)) all_new(w, e); return 0;
	case EM_GETWORDBREAKPROC: return (LRESULT)e->wb;
	case EM_FMTLINES: return (LRESULT)wp;
	case EM_GETTHUMB: return e->y;
	case EM_GETHANDLE: {
		/* programs read the text through it: they get a copy of what is there now */
		if (!multi(w)) return 0;
		SIZE_T z = ((SIZE_T)e->n + 1) * 2;
		HLOCAL g = e->handle ? LocalReAlloc(e->handle, z, LMEM_MOVEABLE) : LocalAlloc(LMEM_MOVEABLE, z);
		WCHAR *t = g ? LocalLock(g) : NULL;
		if (t) { memcpy(t, e->t, z); LocalUnlock(g); e->handle = g; }
		return (LRESULT)g;
	}
	case EM_SETHANDLE: {
		if (!multi(w) || !wp) return 0;
		const WCHAR *t = LocalLock((HLOCAL)wp);
		if (!t) return 0;
		text_set(w, e, t);
		LocalUnlock((HLOCAL)wp);
		e->handle = (HLOCAL)wp;                 /* the old one belongs to the program */
		return 0;
	}
	case EM_SETIMESTATUS: case EM_GETIMESTATUS: return 0;
	case EM_SETCUEBANNER: if (multi(w)) return FALSE; mem_put(e->cue); e->cue = wcs_dup((const WCHAR *)lp); e->cuefocus = wp != 0; InvalidateRect(h, NULL, FALSE); return TRUE;
	case EM_GETCUEBANNER: if (!e->cue || !wp) return FALSE; wcs_copy((WCHAR *)wp, e->cue, (SIZE_T)lp); return TRUE;
	}
	return DefWindowProcW(h, m, wp, lp);
}

void edits_register(void)
{
	class_system(L"Edit", CS_DBLCLKS | CS_PARENTDC, edit_proc, sizeof(void *), (HCURSOR)(ULONG_PTR)32513, NULL);
}
