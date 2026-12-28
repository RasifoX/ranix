/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * paint.c: what has to be painted, device contexts of windows, and the way of
 * the pixels to the desktop.
 *
 * A top-level window has one surface that it shares with the desktop. Programs
 * draw into it; what they changed is shown when their thread has nothing else
 * to do, at the latest a few milliseconds after it was drawn.
 */
#include "user.h"
#include "names.h"
#define _RXG_
#include "rxnative.h"

#define LATE 8                                  /* ms a drawing may wait for its thread to finish */

static LONG armed;                              /* the input thread looks at the clock */
static LONG news;                               /* counts drawings */
static LONG visgen = 1;                         /* counts changes of what is visible */

POINT surf_origin(const struct wnd *t) { return t->top ? (POINT){ t->r.left + t->top->frame.left, t->r.top + t->top->frame.top } : (POINT){ t->r.left, t->r.top }; }

/* ---- what is visible of a window ---------------------------------------------------------------------------- */

static void cut(HRGN g, HRGN tmp, const struct wnd *s, int dx, int dy)
{
	RECT r = rc_move(s->r, dx, dy);
	if (s->shape) { CombineRgn(tmp, s->shape, NULL, RGN_COPY); OffsetRgn(tmp, r.left, r.top); } else SetRectRgn(tmp, r.left, r.top, r.right, r.bottom);
	CombineRgn(g, g, tmp, RGN_DIFF);
}
static BOOL covers(const struct wnd *s) { return s->style & WS_VISIBLE && !(s->ex & WS_EX_TRANSPARENT); }

HRGN visible_region(struct wnd *w, DWORD f)
{
	struct wnd *t = top_of(w);
	if (!t || !t->top || !wnd_visible(w) || t->style & WS_MINIMIZE) return NULL;
	POINT so = surf_origin(t);
	RECT r = f & DCX_WINDOW ? wnd_screen(w) : cli_screen(w), all = { 0, 0, rc_w(&t->r) - t->top->frame.left - t->top->frame.right, rc_h(&t->r) - t->top->frame.top - t->top->frame.bottom };
	r = rc_move(r, -so.x, -so.y);
	if (!rc_and(&r, &r, &all)) return NULL;
	/* nothing shows outside of the client areas of its parents */
	for (const struct wnd *p = w; p != t; p = p->parent) {
		RECT c = rc_move(cli_screen(p->parent), -so.x, -so.y);
		if (p->parent->style & WS_MINIMIZE || !rc_and(&r, &r, &c)) return NULL;
	}
	HRGN g = CreateRectRgnIndirect(&r), tmp = NULL;
	for (struct wnd *p = w; p != t; p = p->parent) {
		if (!(p == w ? f & DCX_CLIPSIBLINGS : p->style & WS_CLIPSIBLINGS) || !p->prev) continue;
		POINT o = client_origin(p->parent);
		for (const struct wnd *s = p->prev; s; s = s->prev) {
			RECT q = rc_move(s->r, o.x - so.x, o.y - so.y);
			if (!covers(s) || !rc_and(&q, &q, &r)) continue;
			if (!tmp) tmp = CreateRectRgn(0, 0, 0, 0);
			cut(g, tmp, s, o.x - so.x, o.y - so.y);
		}
	}
	for (struct wnd *p = w; p != t; p = p->parent) if (p->shape) {
		RECT q = rc_move(wnd_screen(p), -so.x, -so.y);
		if (!tmp) tmp = CreateRectRgn(0, 0, 0, 0);
		CombineRgn(tmp, p->shape, NULL, RGN_COPY);
		OffsetRgn(tmp, q.left, q.top);
		CombineRgn(g, g, tmp, RGN_AND);
	}
	if (f & DCX_CLIPCHILDREN && !(w->style & WS_MINIMIZE)) {
		POINT o = client_origin(w);
		for (const struct wnd *s = w->child; s; s = s->next) {
			RECT q = rc_move(s->r, o.x - so.x, o.y - so.y);
			if (!covers(s) || !rc_and(&q, &q, &r)) continue;
			if (!tmp) tmp = CreateRectRgn(0, 0, 0, 0);
			cut(g, tmp, s, o.x - so.x, o.y - so.y);
		}
	}
	if (tmp) DeleteObject(tmp);
	return g;
}

/* ---- device contexts -------------------------------------------------------------------------------------------- */

struct wdc { struct wdc *next; HDC dc; HWND h; DWORD flags; HRGN clip; BOOL used, own; LONG gen; };
static struct wdc *dcs;

static struct wdc *wdc_of(HDC dc)
{
	struct wdc *d;
	for (d = dcs; d && d->dc != dc; d = d->next) ;
	return d;
}

/* lock held */
static void aim(struct wdc *d)
{
	struct wnd *w = wnd_peek(d->h), *t = w ? top_of(w) : NULL;
	d->gen = visgen;
	if (!w || w == desktop || !t || !t->top) {
		RECT s = w == desktop ? screen_rect() : w ? w->r : (RECT){ 0, 0, 0, 0 };
		GdiRtxAimDC(d->dc, d->h, NULL, -s.left, -s.top, rc_w(&s), rc_h(&s), NULL);
		return;
	}
	POINT so = surf_origin(t);
	RECT r = d->flags & DCX_WINDOW ? wnd_screen(w) : cli_screen(w);
	HRGN v = visible_region(w, d->flags);
	if (!v) v = CreateRectRgn(0, 0, 0, 0);
	if (d->clip) CombineRgn(v, v, d->clip, d->flags & DCX_EXCLUDERGN ? RGN_DIFF : RGN_AND);
	GdiRtxAimDC(d->dc, d->h, &t->top->surf, r.left - so.x, r.top - so.y, rc_w(&r), rc_h(&r), v);
	DeleteObject(v);
}

HDC dc_get(struct wnd *w, HRGN clip, DWORD f)
{
	BOOL own = FALSE;
	struct wdc *d = NULL;
	if (f & DCX_USESTYLE) {
		f &= ~(DWORD)DCX_USESTYLE;
		if (w->style & WS_CLIPSIBLINGS) f |= DCX_CLIPSIBLINGS;
		if (f & DCX_WINDOW) f |= DCX_CACHE;
		else {
			if (w->style & WS_CLIPCHILDREN) f |= DCX_CLIPCHILDREN;
			own = !(f & DCX_CACHE) && w->cls->style & (CS_OWNDC | CS_CLASSDC);
		}
	}
	user_lock();
	if (own && w->owndc) d = wdc_of(w->owndc);
	/* the one that was at this window before needs the least work */
	if (!own) {
		for (struct wdc *i = dcs; i; i = i->next) if (!i->used && !i->own) { if (!d || i->h == w->h) d = i; if (i->h == w->h) break; }
	}
	if (!d) {
		d = mem_get(sizeof *d);
		if (d) d->dc = GdiRtxWindowDC(w->h);
		if (!d || !d->dc) { mem_put(d); user_unlock(); if (clip) DeleteObject(clip); return NULL; }
		d->next = dcs;
		dcs = d;
		if (own) { d->own = TRUE; w->owndc = d->dc; }
	}
	d->used = TRUE;
	BOOL same = d->h == w->h && d->flags == f && d->gen == visgen && !clip && !d->clip;
	if (d->clip) DeleteObject(d->clip);
	d->clip = clip;
	d->h = w->h;
	d->flags = f;
	if (!same) aim(d);
	user_unlock();
	return d->dc;
}
BOOL dc_release(HDC dc)
{
	user_lock();
	struct wdc *d = wdc_of(dc);
	BOOL reset = d && !d->own && !(d->flags & DCX_NORESETATTRS);
	if (d && d->clip) { DeleteObject(d->clip); d->clip = NULL; d->gen = 0; if (d->own) aim(d); }
	if (reset) GdiRtxResetDC(dc);
	if (d && !d->own) d->used = FALSE;
	user_unlock();
	return d != NULL;
}
void dcs_refresh(struct wnd *t)
{
	user_lock();
	visgen++;
	for (struct wdc *d = dcs; d; d = d->next) {
		if (!d->used && !d->own) continue;
		struct wnd *w = wnd_peek(d->h);
		if (w && top_of(w) == t) aim(d);
	}
	user_unlock();
}
void dcs_forget(struct wnd *w)
{
	user_lock();
	for (struct wdc **p = &dcs; *p;) {
		struct wdc *d = *p;
		if (d->h != w->h) { p = &d->next; continue; }
		if (d->clip) DeleteObject(d->clip);
		d->clip = NULL;
		if (d->own) { *p = d->next; GdiRtxFreeDC(d->dc); mem_put(d); continue; }
		GdiRtxAimDC(d->dc, NULL, NULL, 0, 0, 0, 0, NULL);
		d->h = NULL;
		p = &d->next;
	}
	w->owndc = NULL;
	user_unlock();
}

static POINT origin_of(HWND h, HDC dc)
{
	POINT p = { 0, 0 };
	user_lock();
	const struct wnd *w = wnd_peek(h);
	const struct wdc *d = wdc_of(dc);
	if (w && w != desktop) { RECT r = d && d->flags & DCX_WINDOW ? wnd_screen(w) : cli_screen(w); p = (POINT){ r.left, r.top }; }
	user_unlock();
	return p;
}

EXPORT HDC WINAPI GetDCEx(HWND h, HRGN clip, DWORD f)
{
	struct wnd *w = h ? wnd_get(h) : desktop;
	if (!w) return NULL;
	if (!drv) desk_open();
	HRGN g = NULL;
	if (clip && f & (DCX_INTERSECTRGN | DCX_EXCLUDERGN)) {
		/* given in screen coordinates; it is ours from now on */
		struct wnd *t = top_of(w);
		POINT so = t ? surf_origin(t) : (POINT){ 0, 0 };
		g = CreateRectRgn(0, 0, 0, 0);
		CombineRgn(g, clip, NULL, RGN_COPY);
		OffsetRgn(g, -so.x, -so.y);
		if ((ULONG_PTR)clip > 1) DeleteObject(clip);
	}
	return dc_get(w, g, f);
}
EXPORT HDC WINAPI GetDC(HWND h) { return GetDCEx(h, NULL, DCX_USESTYLE); }
EXPORT HDC WINAPI GetWindowDC(HWND h) { return GetDCEx(h, NULL, DCX_WINDOW | DCX_USESTYLE); }
EXPORT int WINAPI ReleaseDC(HWND h, HDC dc) { UNUSED(h); return dc && dc_release(dc); }
EXPORT HWND WINAPI WindowFromDC(HDC dc) { return GdiRtxDCWindow(dc); }

/* ---- what has to be painted ----------------------------------------------------------------------------------------- */

/* lock held, after every change of update, ncpaint, internal */
static void count(struct wnd *w)
{
	BOOL has = w->update || w->ncpaint || w->internal;
	if (has && !w->counted) { w->counted = 1; w->q->npaint++; }
	else if (!has && w->counted) { w->counted = 0; w->q->npaint--; }
	if (has) queue_wake(w->q, QS_PAINT);
}
void paint_forget(struct wnd *w)
{
	if (w->update) DeleteObject(w->update);
	w->update = NULL;
	w->ncpaint = w->internal = w->erase = 0;
	count(w);
}

/* g in window coordinates of w; lock held */
static void change(struct wnd *w, HRGN g, UINT f)
{
	if (!(w->style & WS_VISIBLE)) return;
	RECT c = rc_move(w->c, -w->r.left, -w->r.top), all = { 0, 0, rc_w(&w->r), rc_h(&w->r) }, box;
	if (f & RDW_INVALIDATE) {
		HRGN k = CreateRectRgnIndirect(f & RDW_FRAME ? &all : &c);
		if (CombineRgn(k, k, g, RGN_AND) != NULLREGION) {
			if (f & RDW_FRAME) {
				/* does any of it lie on the frame? */
				HRGN i = CreateRectRgnIndirect(&c);
				if (CombineRgn(i, k, i, RGN_DIFF) != NULLREGION) w->ncpaint = 1;
				DeleteObject(i);
			}
			if (f & RDW_ERASE) w->erase = 1;
			if (w->update) { CombineRgn(w->update, w->update, k, RGN_OR); DeleteObject(k); } else w->update = k;
			k = NULL;
		}
		if (k) DeleteObject(k);
	} else if (f & RDW_VALIDATE) {
		if (w->update && CombineRgn(w->update, w->update, g, RGN_DIFF) == NULLREGION) { DeleteObject(w->update); w->update = NULL; w->erase = 0; }
		if (f & RDW_NOERASE) w->erase = 0;
		if (f & RDW_NOFRAME || !w->update) w->ncpaint = 0;
	}
	if (f & RDW_INTERNALPAINT) w->internal = 1;
	if (f & RDW_NOINTERNALPAINT) w->internal = 0;
	count(w);
	if (f & RDW_NOCHILDREN || w->style & WS_MINIMIZE || (!(f & RDW_ALLCHILDREN) && (w->style & WS_CLIPCHILDREN || f & RDW_VALIDATE))) return;
	if (GetRgnBox(g, &box) == NULLREGION) return;
	HRGN k = NULL;
	for (struct wnd *s = w->child; s; s = s->next) {
		RECT r = rc_move(s->r, c.left, c.top), q;
		if (!(s->style & WS_VISIBLE) || !rc_and(&q, &r, &box)) continue;
		if (!k) k = CreateRectRgn(0, 0, 0, 0);
		CombineRgn(k, g, NULL, RGN_COPY);
		OffsetRgn(k, -r.left, -r.top);
		change(s, k, f | (f & RDW_INVALIDATE ? RDW_FRAME | RDW_ERASE : 0));
	}
	if (k) DeleteObject(k);
}

void invalidate(struct wnd *w, HRGN g, UINT f)
{
	if (!wnd_visible(w)) return;
	user_lock();
	HRGN k = g ? CreateRectRgn(0, 0, 0, 0) : CreateRectRgn(0, 0, rc_w(&w->r), rc_h(&w->r));
	if (g) { CombineRgn(k, g, NULL, RGN_COPY); OffsetRgn(k, w->c.left - w->r.left, w->c.top - w->r.top); }
	change(w, k, f);
	user_unlock();
	DeleteObject(k);
}

static void send_frame(struct wnd *w)
{
	user_lock();
	w->ncpaint = 0;
	if (w->update) {
		RECT c = rc_move(w->c, -w->r.left, -w->r.top);
		HRGN i = CreateRectRgnIndirect(&c);
		if (CombineRgn(w->update, w->update, i, RGN_AND) == NULLREGION) { DeleteObject(w->update); w->update = NULL; w->erase = 0; }
		DeleteObject(i);
	}
	count(w);
	user_unlock();
	send(w, WM_NCPAINT, 1, 0);
}
void redraw_frame(struct wnd *w) { if (wnd_visible(w)) send(w, WM_NCPAINT, 1, 0); }

/* the update region in surface coordinates, a copy */
static HRGN update_copy(struct wnd *w)
{
	HRGN g = CreateRectRgn(0, 0, 0, 0);
	struct wnd *t = top_of(w);
	user_lock();
	if (w->update && t) {
		POINT so = surf_origin(t);
		RECT r = wnd_screen(w);
		CombineRgn(g, w->update, NULL, RGN_COPY);
		OffsetRgn(g, r.left - so.x, r.top - so.y);
	}
	user_unlock();
	return g;
}

static void send_erase(struct wnd *w)
{
	HWND h = w->h;
	HDC dc = dc_get(w, update_copy(w), DCX_USESTYLE | DCX_INTERSECTRGN | DCX_CACHE);
	w->erase = 0;
	BOOL done = send(w, WM_ERASEBKGND, (WPARAM)dc, 0) != 0;
	if (wnd_peek(h) && !done && w->update) w->erase = 1;
	dc_release(dc);
}

void update_now(struct wnd *w, UINT f)
{
	HWND h = w->h, list[256];
	int n = 0;
	if (!(w->style & WS_VISIBLE)) return;
	if (f & RDW_UPDATENOW) {
		if (w->update || w->internal) send(w, WM_PAINT, 0, 0); else if (w->ncpaint) send_frame(w);
	} else if (f & RDW_ERASENOW) {
		if (w->ncpaint) send_frame(w);
		if (wnd_peek(h) && w->update && w->erase) send_erase(w);
	}
	if (!wnd_peek(h) || f & RDW_NOCHILDREN || w->style & WS_MINIMIZE) return;
	if (!w->q->npaint && w->q->tid) return;
	user_lock();
	for (const struct wnd *s = w->child; s && n < COUNT(list); s = s->next) if (s->style & WS_VISIBLE) list[n++] = s->h;
	user_unlock();
	for (int i = 0; i < n; i++) { struct wnd *s = wnd_peek(list[i]); if (s) update_now(s, f); }
}

/* the tree from the front: first a window, then what is in it */
static struct wnd *search(struct wnd *w, struct queue *q, HWND filter, HWND after, BOOL *passed)
{
	for (; w; w = w->next) {
		if (!(w->style & WS_VISIBLE)) continue;
		if (w->q == q && *passed && w->counted && (!filter || for_window(filter, w->h))) return w;
		if (w->h == after) *passed = TRUE;
		if (w->child) { struct wnd *r = search(w->child, q, filter, after, passed); if (r) return r; }
	}
	return NULL;
}
struct wnd *paint_next(struct queue *q, HWND filter)
{
	for (int i = 0; i < 1000 && q->npaint; i++) {
		BOOL passed = !q->lastpaint;
		user_lock();
		struct wnd *w = q->lastpaint ? search(desktop->child, q, filter, q->lastpaint, &passed) : NULL;
		passed = TRUE;
		if (!w) w = search(desktop->child, q, filter, NULL, &passed);
		if (!w) { q->npaint = 0; for (struct wnd *s = desktop->child; s; s = s->next) if (s->q == q) q->npaint += s->counted; user_unlock(); return NULL; }
		q->lastpaint = w->h;
		user_unlock();
		/* a frame alone is no WM_PAINT */
		if (!w->update && !w->internal) { if (w->ncpaint) send_frame(w); else { user_lock(); count(w); user_unlock(); } continue; }
		if (w->ncpaint) {
			HWND h = w->h;
			send_frame(w);
			if (!wnd_peek(h) || (!w->update && !w->internal)) continue;
		}
		return w;
	}
	return NULL;
}

/* ---- painting ------------------------------------------------------------------------------------------------------------ */

EXPORT HDC WINAPI BeginPaint(HWND h, LPPAINTSTRUCT ps)
{
	struct wnd *w = wnd_get(h);
	if (!w || !ps) return NULL;
	memset(ps, 0, sizeof *ps);
	if (w->q->in->caret == w) caret_hide();
	if (w->ncpaint) { send_frame(w); if (!wnd_peek(h)) return NULL; }
	HRGN g = update_copy(w);
	user_lock();
	BOOL erase = w->erase && w->update;
	paint_forget(w);
	user_unlock();
	HDC dc = dc_get(w, g, DCX_USESTYLE | DCX_INTERSECTRGN);
	if (!dc) return NULL;
	ps->hdc = dc;
	/* the box of what may be drawn */
	HRGN v = GdiRtxDCVisible(dc);
	if (v) {
		struct wnd *t = top_of(w);
		if (GetRgnBox(v, &ps->rcPaint) == NULLREGION || !t) ps->rcPaint = (RECT){ 0, 0, 0, 0 };
		else { POINT so = surf_origin(t); RECT c = cli_screen(w); ps->rcPaint = rc_move(ps->rcPaint, so.x - c.left, so.y - c.top); }
		DeleteObject(v);
		if (w->owndc == dc) DPtoLP(dc, (POINT *)&ps->rcPaint, 2);
	}
	if (erase) { ps->fErase = !send(w, WM_ERASEBKGND, (WPARAM)dc, 0); }
	return dc;
}
EXPORT WINBOOL WINAPI EndPaint(HWND h, const PAINTSTRUCT *ps)
{
	struct wnd *w = wnd_peek(h);
	if (!ps) return FALSE;
	if (ps->hdc) dc_release(ps->hdc);
	if (w && w->q->in->caret == w) caret_show();
	return TRUE;
}

EXPORT WINBOOL WINAPI RedrawWindow(HWND h, const RECT *r, HRGN g, UINT f)
{
	struct wnd *w = h ? wnd_get(h) : desktop;
	if (!w) return FALSE;
	if (w == desktop) {
		HWND list[256];
		int n = 0;
		user_lock();
		for (const struct wnd *s = desktop->child; s && n < COUNT(list); s = s->next) if (s->style & WS_VISIBLE) list[n++] = s->h;
		user_unlock();
		for (int i = 0; i < n; i++) {
			struct wnd *s = wnd_peek(list[i]);
			if (!s) continue;
			RECT q = r ? rc_move(*r, -client_origin(s).x, -client_origin(s).y) : (RECT){ 0, 0, 0, 0 };
			RedrawWindow(list[i], r ? &q : NULL, NULL, f | (f & RDW_INVALIDATE ? RDW_FRAME | RDW_ERASE | RDW_ALLCHILDREN : 0));
		}
		return TRUE;
	}
	if (f & (RDW_INVALIDATE | RDW_VALIDATE | RDW_INTERNALPAINT | RDW_NOINTERNALPAINT)) {
		HRGN k = g ? g : r ? CreateRectRgnIndirect(r) : NULL;
		invalidate(w, k, f);
		if (k && !g) DeleteObject(k);
	}
	if (f & (RDW_UPDATENOW | RDW_ERASENOW)) update_now(w, f);
	return TRUE;
}
EXPORT WINBOOL WINAPI InvalidateRect(HWND h, const RECT *r, WINBOOL erase) { return RedrawWindow(h, h ? r : NULL, NULL, RDW_INVALIDATE | (erase || !h ? RDW_ERASE : 0)); }
EXPORT WINBOOL WINAPI InvalidateRgn(HWND h, HRGN g, WINBOOL erase) { return h && RedrawWindow(h, NULL, g, RDW_INVALIDATE | (erase ? RDW_ERASE : 0)); }
EXPORT WINBOOL WINAPI ValidateRect(HWND h, const RECT *r) { return h ? RedrawWindow(h, r, NULL, RDW_VALIDATE | RDW_NOCHILDREN) : InvalidateRect(NULL, NULL, TRUE); }
EXPORT WINBOOL WINAPI ValidateRgn(HWND h, HRGN g) { return h && RedrawWindow(h, NULL, g, RDW_VALIDATE | RDW_NOCHILDREN); }
EXPORT WINBOOL WINAPI UpdateWindow(HWND h) { return h && RedrawWindow(h, NULL, NULL, RDW_UPDATENOW | RDW_ALLCHILDREN); }
EXPORT WINBOOL WINAPI LockWindowUpdate(HWND h) { UNUSED(h); return TRUE; }

/* the update region of the client area, in client coordinates */
static HRGN update_client(struct wnd *w)
{
	HRGN g = update_copy(w);
	struct wnd *t = top_of(w);
	HRGN v = t ? visible_region(w, (w->style & WS_CLIPCHILDREN ? DCX_CLIPCHILDREN : 0) | (w->style & WS_CLIPSIBLINGS ? DCX_CLIPSIBLINGS : 0)) : NULL;
	if (!v) { SetRectRgn(g, 0, 0, 0, 0); return g; }
	CombineRgn(g, g, v, RGN_AND);
	DeleteObject(v);
	POINT so = surf_origin(t);
	RECT c = cli_screen(w);
	OffsetRgn(g, so.x - c.left, so.y - c.top);
	return g;
}
EXPORT WINBOOL WINAPI GetUpdateRect(HWND h, LPRECT r, WINBOOL erase)
{
	struct wnd *w = wnd_get(h);
	RECT box = { 0, 0, 0, 0 };
	if (!w) return FALSE;
	HRGN g = update_client(w);
	BOOL some = GetRgnBox(g, &box) != NULLREGION;
	DeleteObject(g);
	if (r) { *r = some ? box : (RECT){ 0, 0, 0, 0 }; if (some && w->owndc) DPtoLP(w->owndc, (POINT *)r, 2); }
	if (erase && some) update_now(w, RDW_ERASENOW | RDW_NOCHILDREN);
	return some;
}
EXPORT int WINAPI GetUpdateRgn(HWND h, HRGN o, WINBOOL erase)
{
	struct wnd *w = wnd_get(h);
	if (!w) return ERROR;
	HRGN g = update_client(w);
	int k = CombineRgn(o, g, NULL, RGN_COPY);
	DeleteObject(g);
	if (erase && k != NULLREGION) update_now(w, RDW_ERASENOW | RDW_NOCHILDREN);
	return k;
}
EXPORT int WINAPI ExcludeUpdateRgn(HDC dc, HWND h)
{
	struct wnd *w = wnd_get(h);
	if (!w) return ERROR;
	HRGN g = update_client(w);
	int k = ExtSelectClipRgn(dc, g, RGN_DIFF);
	DeleteObject(g);
	return k;
}

/* ---- the pixels ------------------------------------------------------------------------------------------------------------- */

static void spin(struct top *t) { while (InterlockedExchange(&t->dlock, 1)) YieldProcessor(); }
static void unspin(struct top *t) { InterlockedExchange(&t->dlock, 0); }

/* gdi32 has drawn: any thread, no locks held */
static void on_damage(struct rx_wsurf *s, const RECT *r)
{
	struct top *t = (struct top *)s;
	spin(t);
	if (rc_empty(&t->damage)) { t->damage = *r; t->since = now(); } else rc_or(&t->damage, r);
	unspin(t);
	news++;
	if (!armed && !InterlockedExchange(&armed, 1) && drv) drv->wake();
}

static uint32_t class_colour(const struct wnd *w)
{
	HBRUSH b = w->cls->brush;
	COLORREF c = 0;
	LOGBRUSH l;
	if ((ULONG_PTR)b - 1 < 32) c = GetSysColor((int)(ULONG_PTR)b - 1);
	else if (b && GetObjectW(b, sizeof l, &l) && l.lbStyle == BS_SOLID) c = l.lbColor;
	return (c & 0xff) << 16 | (c & 0xff00) | c >> 16;
}
static void fill(rx_buffer *b, int x0, int y0, int x1, int y1, uint32_t c)
{
	for (int y = y0; y < y1; y++) { uint32_t *p = (uint32_t *)((BYTE *)b->bits + (SIZE_T)y * b->stride); for (int x = x0; x < x1; x++) p[x] = c; }
}

/* other size, same pixels where there were some. Room to grow, so that dragging a corner does not cost a new buffer each time */
BOOL surf_resize(struct top *t, int w, int h)
{
	rx_buffer old = t->surf.buf, n = old;
	w = max(w, 1);
	h = max(h, 1);
	if (old.bits && w == old.width && h == old.height) return TRUE;
	BOOL fits = old.bits && w <= t->capw && h <= t->caph && (LONGLONG)t->capw * t->caph < 4LL * w * h + 1000000;
	if (!fits) {
		int cw = old.bits ? (w + 191) & ~63 : w, ch = old.bits ? (h + 191) & ~63 : h;
		memset(&n, 0, sizeof n);
		if (drv->buffer(&n, cw, ch)) return FALSE;
		t->capw = cw;
		t->caph = ch;
	}
	t->surf.damage = on_damage;
	t->surf.owner = t;
	GdiRtxLockSurface(&t->surf, TRUE);
	int ow = old.bits ? min(old.width, w) : 0, oh = old.bits ? min(old.height, h) : 0;
	if (!fits && old.bits) for (int y = 0; y < oh; y++) memcpy((BYTE *)n.bits + (SIZE_T)y * n.stride, (BYTE *)old.bits + (SIZE_T)y * old.stride, (SIZE_T)ow * 4);
	n.width = w;
	n.height = h;
	uint32_t c = t->layered && !t->keyed ? 0 : class_colour(t->w);
	if (ow < w) fill(&n, ow, 0, w, oh, c);
	if (oh < h) fill(&n, 0, oh, w, h, c);
	t->surf.buf = n;
	GdiRtxUnlockSurface(&t->surf, TRUE);
	if (!fits && old.bits) drv->buffer_free(&old);
	if (t->keyed_px.bits) drv->buffer_free(&t->keyed_px);
	RECT all = { 0, 0, w, h };
	on_damage(&t->surf, &all);
	return TRUE;
}
void surf_free(struct top *t)
{
	rx_buffer old = t->surf.buf;
	GdiRtxLockSurface(&t->surf, TRUE);
	memset(&t->surf.buf, 0, sizeof t->surf.buf);
	GdiRtxUnlockSurface(&t->surf, TRUE);
	if (old.bits) drv->buffer_free(&old);
	if (t->keyed_px.bits) drv->buffer_free(&t->keyed_px);
	t->capw = t->caph = 0;
}

/* one colour of the window is a hole */
static const rx_buffer *with_holes(struct top *t, const RECT *r)
{
	const rx_buffer *s = &t->surf.buf;
	uint32_t key = (t->key & 0xff) << 16 | (t->key & 0xff00) | (t->key >> 16 & 0xff);
	if (!t->keyed_px.bits) { if (drv->buffer(&t->keyed_px, s->width, s->height)) return s; }
	for (int y = r->top; y < r->bottom; y++) {
		const uint32_t *a = (uint32_t *)((BYTE *)s->bits + (SIZE_T)y * s->stride);
		uint32_t *b = (uint32_t *)((BYTE *)t->keyed_px.bits + (SIZE_T)y * t->keyed_px.stride);
		for (int x = r->left; x < r->right; x++) b[x] = (a[x] & 0xffffff) == key ? 0 : a[x] | 0xff000000;
	}
	return &t->keyed_px;
}

void present(struct top *t)
{
	spin(t);
	RECT r = t->damage, all = { 0, 0, t->surf.buf.width, t->surf.buf.height };
	t->damage = (RECT){ 0, 0, 0, 0 };
	unspin(t);
	if (!t->native || !t->surf.buf.bits || !rc_and(&r, &r, &all)) return;
	const rx_buffer *b = t->keyed ? with_holes(t, &r) : &t->surf.buf;
	rx_rect q = { r.left, r.top, r.right, r.bottom };
	if (drv->present(t->native, b, &q, 1)) {
		/* the picture before is still on its way; the driver tells when it has arrived */
		spin(t);
		if (rc_empty(&t->damage)) t->since = now() + 1000;      /* only that news counts, not the clock */
		rc_or(&t->damage, &r);
		unspin(t);
	}
}
void present_thread(struct queue *q)
{
	static LONG seen;
	if (seen == news) return;
	seen = news;
	user_lock();
	for (struct wnd *w = desktop->child; w; w = w->next) if (w->q == q && w->top && !rc_empty(&w->top->damage)) present(w->top);
	user_unlock();
}
static void on_flush(void) { struct queue *q = rx_teb()->RxTls[RXTLS_USER32]; if (q) present_thread(q); }

DWORD present_late(void)
{
	static int quiet;
	DWORD t = now(), next = LATE;
	BOOL any = FALSE;
	if (!armed) return INFINITE;
	for (int round = 0; round < 2; round++) {
		user_lock();
		for (struct wnd *w = desktop->child; w; w = w->next) {
			struct top *p = w->top;
			if (!p || rc_empty(&p->damage)) continue;
			int age = (int)(t - p->since);
			any = TRUE;
			if (age >= LATE) present(p); else if (age >= 0) next = min(next, (DWORD)(LATE - age));
		}
		user_unlock();
		if (any) { quiet = 0; armed = 1; return max(next, 1u); }
		if (round || ++quiet < 4) return LATE;
		/* nobody draws any more: sleep until somebody does. Look once more, a drawing may have come in between */
		InterlockedExchange(&armed, 0);
		quiet = 0;
	}
	return INFINITE;
}

/* ---- moving pixels ------------------------------------------------------------------------------------------------------------- */

void surf_scroll(struct wnd *t, int dx, int dy, HRGN dest)
{
	struct top *p = t->top;
	DWORD n = GetRegionData(dest, 0, NULL);
	AUTOFREE RGNDATA *d = n ? mem_raw(n) : NULL;
	if (!p || !d || !GetRegionData(dest, n, d) || !d->rdh.nCount) return;
	const RECT *r = (RECT *)d->Buffer;
	int k = (int)d->rdh.nCount;
	RECT done = { 0, 0, 0, 0 };
	GdiRtxLockSurface(&p->surf, TRUE);
	const rx_buffer *b = &p->surf.buf;
	/* bands from the side the pixels move to, inside of a band likewise: nothing is overwritten before it was read */
	for (int i = 0; b->bits && i < k;) {
		int first = dy > 0 ? k - 1 - i : i, m = 1;
		while (i + m < k && r[dy > 0 ? first - m : first + m].top == r[first].top) m++;
		int lo = dy > 0 ? first - m + 1 : first;
		for (int j = 0; j < m; j++) {
			RECT q = r[dx > 0 ? lo + m - 1 - j : lo + j], all = { max(0, dx), max(0, dy), b->width + min(0, dx), b->height + min(0, dy) };
			if (!rc_and(&q, &q, &all)) continue;
			SIZE_T bytes = (SIZE_T)rc_w(&q) * 4;
			for (int y = 0; y < rc_h(&q); y++) {
				int to = dy > 0 ? q.bottom - 1 - y : q.top + y;
				memmove((BYTE *)b->bits + (SIZE_T)to * b->stride + (SIZE_T)q.left * 4, (BYTE *)b->bits + (SIZE_T)(to - dy) * b->stride + (SIZE_T)(q.left - dx) * 4, bytes);
			}
			rc_or(&done, &q);
		}
		i += m;
	}
	GdiRtxUnlockSurface(&p->surf, TRUE);
	if (!rc_empty(&done)) on_damage(&p->surf, &done);
}

EXPORT int WINAPI ScrollWindowEx(HWND h, int dx, int dy, const RECT *sr, const RECT *cr, HRGN bare, LPRECT box, UINT f)
{
	struct wnd *w = wnd_get(h), *t;
	RECT b = { 0, 0, 0, 0 };
	if (box) *box = b;
	if (!w) return ERROR;
	t = top_of(w);
	RECT c = { 0, 0, rc_w(&w->c), rc_h(&w->c) }, s = c, k = c;
	if (sr) rc_and(&s, &c, sr);
	if (cr) rc_and(&k, &c, cr);
	if (!t || !wnd_visible(w) || (!dx && !dy) || rc_empty(&s)) { if (bare) SetRectRgn(bare, 0, 0, 0, 0); return NULLREGION; }
	if (w->q->in->caret == w) caret_hide();
	POINT so = surf_origin(t), o = client_origin(w);
	int ox = o.x - so.x, oy = o.y - so.y;
	HRGN vis = visible_region(w, DCX_CLIPSIBLINGS | (f & SW_SCROLLCHILDREN || !(w->style & WS_CLIPCHILDREN) ? 0 : DCX_CLIPCHILDREN)), e = CreateRectRgn(0, 0, 0, 0), good = CreateRectRgn(0, 0, 0, 0), tmp = CreateRectRgn(0, 0, 0, 0);
	int kind = NULLREGION;
	if (vis) {
		/* all in surface coordinates: what can move, where it may land, what stays bare */
		SetRectRgn(tmp, s.left + ox, s.top + oy, s.right + ox, s.bottom + oy);
		CombineRgn(good, vis, tmp, RGN_AND);
		CombineRgn(e, good, NULL, RGN_COPY);
		OffsetRgn(good, dx, dy);
		SetRectRgn(tmp, k.left + ox, k.top + oy, k.right + ox, k.bottom + oy);
		CombineRgn(good, good, tmp, RGN_AND);
		CombineRgn(good, good, vis, RGN_AND);
		CombineRgn(e, e, tmp, RGN_AND);
		CombineRgn(e, e, good, RGN_DIFF);
		surf_scroll(t, dx, dy, good);
		/* what was still to be painted moves, too */
		user_lock();
		if (w->update) {
			HRGN u = CreateRectRgn(0, 0, 0, 0);
			int cx = w->c.left - w->r.left, cy = w->c.top - w->r.top;
			SetRectRgn(tmp, s.left + cx, s.top + cy, s.right + cx, s.bottom + cy);
			CombineRgn(u, w->update, tmp, RGN_AND);
			OffsetRgn(u, dx, dy);
			SetRectRgn(tmp, k.left + cx, k.top + cy, k.right + cx, k.bottom + cy);
			CombineRgn(u, u, tmp, RGN_AND);
			CombineRgn(w->update, w->update, u, RGN_OR);
			DeleteObject(u);
		}
		user_unlock();
		OffsetRgn(e, -ox, -oy);
		kind = GetRgnBox(e, &b);
	}
	if (f & SW_SCROLLCHILDREN) {
		HWND list[512];
		int n = 0;
		user_lock();
		for (const struct wnd *i = w->child; i && n < COUNT(list); i = i->next) { RECT q; if (!sr || rc_and(&q, &i->r, sr)) list[n++] = i->h; }
		user_unlock();
		for (int i = 0; i < n; i++) {
			struct wnd *q = wnd_peek(list[i]);
			if (q) wnd_place(q, 0, q->r.left + dx, q->r.top + dy, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
		}
	}
	if (box) *box = kind == NULLREGION ? (RECT){ 0, 0, 0, 0 } : b;
	if (bare) CombineRgn(bare, e, NULL, RGN_COPY);
	if (f & (SW_INVALIDATE | SW_ERASE) && kind != NULLREGION) invalidate(w, e, RDW_INVALIDATE | (f & SW_ERASE ? RDW_ERASE : 0) | (f & SW_SCROLLCHILDREN ? RDW_ALLCHILDREN : 0));
	if (vis) DeleteObject(vis);
	DeleteObject(e);
	DeleteObject(good);
	DeleteObject(tmp);
	if (w->q->in->caret == w) {
		RECT q = caret_rect(w);
		POINT p = { q.left, q.top };
		if (rc_has(&s, p)) SetCaretPos(p.x + dx, p.y + dy); else caret_show();
	}
	return kind;
}
EXPORT WINBOOL WINAPI ScrollWindow(HWND h, int dx, int dy, const RECT *s, const RECT *c) { return ScrollWindowEx(h, dx, dy, s, c, NULL, NULL, (s ? 0 : SW_SCROLLCHILDREN) | SW_INVALIDATE | SW_ERASE) != ERROR; }
EXPORT WINBOOL WINAPI ScrollDC(HDC dc, int dx, int dy, const RECT *sr, const RECT *cr, HRGN bare, LPRECT box)
{
	RECT c, s, d;
	if (GetClipBox(dc, &c) == ERROR) return FALSE;
	if (cr) rc_and(&c, &c, cr);
	s = sr ? *sr : c;
	d = rc_move(s, dx, dy);
	RECT from = s;
	if (rc_and(&d, &d, &c)) { rc_and(&from, &from, &c); BitBlt(dc, d.left, d.top, rc_w(&d), rc_h(&d), dc, d.left - dx, d.top - dy, SRCCOPY); }
	rc_and(&s, &s, &c);
	HRGN a = CreateRectRgnIndirect(&s), b = CreateRectRgnIndirect(&d);
	CombineRgn(a, a, b, RGN_DIFF);
	if (bare) CombineRgn(bare, a, NULL, RGN_COPY);
	if (box) GetRgnBox(a, box);
	DeleteObject(a);
	DeleteObject(b);
	return TRUE;
}

/* ---- windows one can see through --------------------------------------------------------------------------------------------------- */

EXPORT WINBOOL WINAPI SetLayeredWindowAttributes(HWND h, COLORREF key, BYTE alpha, DWORD f)
{
	struct wnd *w = wnd_get(h);
	if (!w || !(w->ex & WS_EX_LAYERED)) return fail(w ? ERROR_INVALID_PARAMETER : ERROR_INVALID_WINDOW_HANDLE);
	if (!w->top) return TRUE;
	struct top *t = w->top;
	BYTE was = t->alpha;
	t->alpha = f & LWA_ALPHA ? alpha : 255;
	BOOL keyed = (f & LWA_COLORKEY) != 0;
	t->key = key;
	if (keyed != t->keyed) { t->keyed = keyed; t->layered = keyed; native_update(w); invalidate(w, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN); }
	if (t->native && was != t->alpha) { rx_wincfg c = { .opacity = t->alpha, .flags = t->flags, .state = t->state, .title = "" }; drv->change(t->native, RXC_OPACITY, &c); }
	return TRUE;
}
EXPORT WINBOOL WINAPI GetLayeredWindowAttributes(HWND h, COLORREF *key, BYTE *alpha, DWORD *f)
{
	struct wnd *w = wnd_get(h);
	if (!w || !w->top || !(w->ex & WS_EX_LAYERED)) return FALSE;
	if (key) *key = w->top->key;
	if (alpha) *alpha = w->top->alpha;
	if (f) *f = (w->top->keyed ? LWA_COLORKEY : 0) | LWA_ALPHA;
	return TRUE;
}
EXPORT WINBOOL WINAPI UpdateLayeredWindowIndirect(HWND h, const UPDATELAYEREDWINDOWINFO *i)
{
	struct wnd *w = wnd_get(h);
	if (!w || !w->top || !(w->ex & WS_EX_LAYERED) || !i) return fail(ERROR_INVALID_PARAMETER);
	struct top *t = w->top;
	if (!t->layered) { t->layered = TRUE; t->keyed = FALSE; }
	int cx = i->psize ? i->psize->cx : rc_w(&w->r), cy = i->psize ? i->psize->cy : rc_h(&w->r);
	if (i->pptDst || i->psize) wnd_place(w, 0, i->pptDst ? i->pptDst->x : w->r.left, i->pptDst ? i->pptDst->y : w->r.top, cx, cy, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
	native_update(w);
	if (!i->hdcSrc) return TRUE;
	/* the pixels of the source, with their alpha, times the alpha of the whole */
	BITMAPINFO bi = { { sizeof(BITMAPINFOHEADER), cx, -cy, 1, 32, BI_RGB, 0, 0, 0, 0, 0 }, { { 0, 0, 0, 0 } } };
	uint32_t *px = NULL;
	HDC m = CreateCompatibleDC(i->hdcSrc);
	HBITMAP b = CreateDIBSection(m, &bi, DIB_RGB_COLORS, (void **)&px, NULL, 0);
	if (!b) { DeleteDC(m); return FALSE; }
	HGDIOBJ o = SelectObject(m, b);
	BitBlt(m, 0, 0, cx, cy, i->hdcSrc, i->pptSrc ? i->pptSrc->x : 0, i->pptSrc ? i->pptSrc->y : 0, SRCCOPY);
	UINT all = i->dwFlags & ULW_ALPHA && i->pblend ? i->pblend->SourceConstantAlpha : 255;
	BOOL per = i->dwFlags & ULW_ALPHA && i->pblend && i->pblend->AlphaFormat & AC_SRC_ALPHA;
	uint32_t key = (i->crKey & 0xff) << 16 | (i->crKey & 0xff00) | (i->crKey >> 16 & 0xff);
	GdiRtxLockSurface(&t->surf, FALSE);
	rx_buffer *s = &t->surf.buf;
	for (int y = 0; s->bits && y < min(cy, s->height); y++) {
		uint32_t *d = (uint32_t *)((BYTE *)s->bits + (SIZE_T)y * s->stride), *q = px + (SIZE_T)y * cx;
		for (int x = 0; x < min(cx, s->width); x++) {
			uint32_t v = per ? q[x] : q[x] | 0xff000000;
			if (i->dwFlags & ULW_COLORKEY && (q[x] & 0xffffff) == key) v = 0;
			if (all < 255) v = (((v & 0xff00ff) * all + 0x7f007f) / 255 & 0xff00ff) | ((((v >> 8 & 0xff00ff) * all + 0x7f007f) / 255 & 0xff00ff) << 8);
			d[x] = v;
		}
	}
	GdiRtxUnlockSurface(&t->surf, FALSE);
	SelectObject(m, o);
	DeleteObject(b);
	DeleteDC(m);
	RECT r = { 0, 0, cx, cy };
	on_damage(&t->surf, &r);
	user_lock();
	present(t);
	user_unlock();
	return TRUE;
}
EXPORT WINBOOL WINAPI UpdateLayeredWindow(HWND h, HDC dst, POINT *pd, SIZE *sz, HDC src, POINT *ps, COLORREF key, BLENDFUNCTION *b, DWORD f)
{
	UPDATELAYEREDWINDOWINFO i = { sizeof i, dst, pd, sz, src, ps, key, b, f, NULL };
	return UpdateLayeredWindowIndirect(h, &i);
}
EXPORT WINBOOL WINAPI PrintWindow(HWND h, HDC to, UINT f)
{
	struct wnd *w = wnd_get(h);
	if (!w) return FALSE;
	update_now(w, RDW_UPDATENOW);
	if (!wnd_peek(h)) return FALSE;
	HDC dc = f & PW_CLIENTONLY ? GetDC(h) : GetWindowDC(h);
	const RECT *r = f & PW_CLIENTONLY ? &w->c : &w->r;
	BOOL ok = BitBlt(to, 0, 0, rc_w(r), rc_h(r), dc, 0, 0, SRCCOPY);
	ReleaseDC(h, dc);
	return ok;
}

/* ---- 3D: a native window over the client area ----------------------------------------------------------------------------------------- */

struct gfx { uint64_t child; rx_rect r; BOOL vis; uint32_t visual, serial; };
static uint32_t gfxserial;

static rx_rect gfx_rect(const struct wnd *w, const struct wnd *t)
{
	POINT so = surf_origin(t);
	RECT r = rc_move(cli_screen(w), -so.x, -so.y);
	if (t->style & WS_MINIMIZE) { r = rc_move(w->normal, 0, 0); r = (RECT){ 0, 0, rc_w(&r), rc_h(&r) }; }
	return (rx_rect){ r.left, r.top, max(r.right, r.left + 1), max(r.bottom, r.top + 1) };
}
static void gfx_walk(struct wnd *w, struct wnd *t, BOOL vis)
{
	for (; w; w = w->next) {
		BOOL v = vis && w->style & WS_VISIBLE;
		if (w->gfx && w->gfx->child) {
			rx_rect r = gfx_rect(w, t);
			if (memcmp(&r, &w->gfx->r, sizeof r) || v != w->gfx->vis) {
				if (!(t->style & WS_MINIMIZE)) { drv->child_place(w->gfx->child, t->top->native, &r, v); w->gfx->r = r; w->gfx->vis = v; }
			}
		}
		if (w->child) gfx_walk(w->child, t, v);
		if (w == t) break;
	}
}
void gfx_update(struct wnd *t)
{
	if (!gfxserial || !t->top || !t->top->native) return;
	user_lock();
	gfx_walk(t, t, TRUE);
	user_unlock();
}
void gfx_forget(struct wnd *w)
{
	if (!gfxserial) return;
	user_lock();
	if (w->gfx) { if (w->gfx->child) drv->child_free(w->gfx->child); mem_put(w->gfx); w->gfx = NULL; }
	for (struct wnd *c = w->child; c; c = c->next) gfx_forget(c);
	user_unlock();
}

static void gfx_tell(struct wnd *w, RXG_SURFACE *s)
{
	uint32_t size = s->size;
	void *display = NULL;
	memset(s, 0, sizeof *s);
	s->size = size;
	s->platform = !drv ? RXG_NONE : drv->kind == RX_GUI_X11 ? RXG_X11 : RXG_WAYLAND;
	if (!drv) return;
	drv->native(w && w->gfx ? w->gfx->child : 0, &s->window, &display, s->name, sizeof s->name, &s->visual, &s->depth);
	if (s->platform == RXG_WAYLAND) s->display = display;
	if (!w) return;
	s->width = rc_w(&w->c);
	s->height = rc_h(&w->c);
	if (top_of(w) && top_of(w)->style & WS_MINIMIZE && w == top_of(w)) { s->width = rc_w(&w->normal); s->height = rc_h(&w->normal); }
}
EXPORT BOOL WINAPI RtxGfxAcquire(HWND h, uint32_t visual, RXG_SURFACE *s)
{
	struct wnd *w = wnd_get(h), *t = w ? top_of(w) : NULL;
	if (!s || s->size < sizeof *s || !t || !t->top) return fail(w ? ERROR_INVALID_PARAMETER : ERROR_INVALID_WINDOW_HANDLE);
	if (!drv && !desk_open()) return fail(ERROR_NOT_SUPPORTED);
	user_lock();
	if (!t->top->native) { t->top->wanted = TRUE; native_update(t); }
	if (!t->top->native) { user_unlock(); return fail(ERROR_NOT_SUPPORTED); }
	if (w->gfx && visual && w->gfx->visual != visual) { drv->child_free(w->gfx->child); mem_put(w->gfx); w->gfx = NULL; }
	if (!w->gfx) {
		struct gfx *g = mem_get(sizeof *g);
		if (!g) { user_unlock(); return FALSE; }
		g->r = gfx_rect(w, t);
		g->visual = visual;
		g->child = drv->child(t->top->native, &g->r, visual);
		if (!g->child) { mem_put(g); user_unlock(); return fail(ERROR_NOT_SUPPORTED); }
		g->serial = ++gfxserial;
		w->gfx = g;
		gfx_walk(t, t, TRUE);
	}
	gfx_tell(w, s);
	s->serial = w->gfx->serial;
	user_unlock();
	return TRUE;
}
EXPORT BOOL WINAPI RtxGfxQuery(HWND h, RXG_SURFACE *s)
{
	struct wnd *w = h ? wnd_get(h) : NULL;
	if (!s || s->size < sizeof *s || (h && !w)) return FALSE;
	if (!drv) desk_open();
	user_lock();
	gfx_tell(w, s);
	s->serial = w && w->gfx ? w->gfx->serial : 0;
	user_unlock();
	return drv && (!w || w->gfx);
}
EXPORT void WINAPI RtxGfxRelease(HWND h)
{
	struct wnd *w = wnd_get(h);
	if (!w || !w->gfx) return;
	user_lock();
	drv->child_free(w->gfx->child);
	mem_put(w->gfx);
	w->gfx = NULL;
	user_unlock();
	invalidate(w, NULL, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN);
}

void paint_init(void)
{
	GdiRtxSetOriginProc(origin_of);
	GdiRtxSetFlushProc(on_flush);
}
