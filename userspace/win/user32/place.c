/* SPDX-License-Identifier: EUPL-1.2 */
/* place.c: moving, sizing, stacking, showing and hiding windows */
#include "user.h"
#include "names.h"

#define SWP_NOTHING (SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER)

static POINT surf_client(const struct wnd *w)
{
	/* where the client area begins in the pixels of its top-level window */
	struct wnd *t = top_of((struct wnd *)w);
	POINT a = client_origin(w), b = t ? surf_origin(t) : (POINT){ 0, 0 };
	return (POINT){ a.x - b.x, a.y - b.y };
}

/* owned windows stay above their owner. Lock held */
static void z_owned(struct wnd *w)
{
	for (struct wnd *s = w->next, *n; s; s = n) {
		n = s->next;
		if (s->owner != w) continue;
		z_unlink(s);
		z_link(s, w->prev);
		z_owned(s);
	}
}

/* -> TRUE when the order changed */
static BOOL z_move(struct wnd *w, HWND after)
{
	BOOL top = is_top(w), was = (w->ex & WS_EX_TOPMOST) != 0;
	struct wnd *to, *prev = w->prev;
	if (after == HWND_TOPMOST && top) { w->ex |= WS_EX_TOPMOST; to = NULL; }
	else if (after == HWND_NOTOPMOST && top) { w->ex &= ~(DWORD)WS_EX_TOPMOST; if (!was) return FALSE; to = NULL; }
	else if (after == HWND_TOP || after == HWND_TOPMOST || after == HWND_NOTOPMOST) to = NULL;
	else if (after == HWND_BOTTOM) { w->ex &= ~(DWORD)WS_EX_TOPMOST; to = (struct wnd *)1; }
	else {
		to = wnd_peek(after);
		if (!to || to->parent != w->parent) return FALSE;
		if (to == w) return FALSE;
		if (top && !(to->ex & WS_EX_TOPMOST)) w->ex &= ~(DWORD)WS_EX_TOPMOST;
		if (to == w->prev) return FALSE;
	}
	user_lock();
	z_unlink(w);
	z_link(w, to);
	if (top) z_owned(w);
	user_unlock();
	return w->prev != prev || was != ((w->ex & WS_EX_TOPMOST) != 0);
}

BOOL wnd_place(struct wnd *w, HWND after, int x, int y, int cx, int cy, UINT f)
{
	HWND h = w->h;
	RECT old = w->r, oldc = w->c;
	WINDOWPOS p = { h, after, x, y, cx, cy, f };
	if (f & SWP_NOMOVE) { p.x = old.left; p.y = old.top; }
	if (f & SWP_NOSIZE) { p.cx = rc_w(&old); p.cy = rc_h(&old); }
	if (!(f & SWP_NOSENDCHANGING)) {
		send(w, WM_WINDOWPOSCHANGING, 0, (LPARAM)&p);
		if (!wnd_peek(h)) return FALSE;
	}
	f = p.flags;
	if (p.cx < 0) p.cx = 0;
	if (p.cy < 0) p.cy = 0;
	if (p.cx > 32767) p.cx = 32767;
	if (p.cy > 32767) p.cy = 32767;
	if (f & SWP_NOMOVE || (p.x == old.left && p.y == old.top)) { f |= SWP_NOMOVE; p.x = old.left; p.y = old.top; }
	if (f & SWP_NOSIZE || (p.cx == rc_w(&old) && p.cy == rc_h(&old))) { f |= SWP_NOSIZE; p.cx = rc_w(&old); p.cy = rc_h(&old); }
	if (w->style & WS_VISIBLE) f &= ~(UINT)SWP_SHOWWINDOW; else f &= ~(UINT)SWP_HIDEWINDOW;
	RECT r = { p.x, p.y, p.x + p.cx, p.y + p.cy }, c = rc_move(oldc, p.x - old.left, p.y - old.top);
	UINT keep = WVR_VALIDRECTS;
	/* the frame and the client area inside the new rectangle */
	if (!(f & SWP_NOSIZE) || f & (SWP_FRAMECHANGED | SWP_SHOWWINDOW)) {
		NCCALCSIZE_PARAMS n = { { r, old, oldc }, &p };
		if (w->style & WS_MINIMIZE) c = (RECT){ r.left, r.top, r.left, r.top };
		else {
			p.flags = f;
			UINT v = (UINT)send(w, WM_NCCALCSIZE, TRUE, (LPARAM)&n);
			if (!wnd_peek(h)) return FALSE;
			c = n.rgrc[0];
			if (c.right < c.left) c.right = c.left;
			if (c.bottom < c.top) c.bottom = c.top;
			if (v & WVR_HREDRAW && rc_w(&c) != rc_w(&oldc)) keep = 0;
			if (v & WVR_VREDRAW && rc_h(&c) != rc_h(&oldc)) keep = 0;
		}
		if (w->cls->style & CS_HREDRAW && rc_w(&c) != rc_w(&oldc)) keep = 0;
		if (w->cls->style & CS_VREDRAW && rc_h(&c) != rc_h(&oldc)) keep = 0;
	}
	if (f & SWP_NOCOPYBITS) keep = 0;
	f &= ~(UINT)(SWP_NOCLIENTSIZE | SWP_NOCLIENTMOVE);
	if (rc_w(&c) == rc_w(&oldc) && rc_h(&c) == rc_h(&oldc)) f |= SWP_NOCLIENTSIZE;
	if (c.left == oldc.left && c.top == oldc.top) f |= SWP_NOCLIENTMOVE;

	struct wnd *t = top_of(w);
	BOOL was = wnd_visible(w), draw = !(f & SWP_NOREDRAW) && t;
	BOOL frame = f & SWP_FRAMECHANGED || !(f & SWP_NOSIZE);
	POINT from = surf_client(w);
	HRGN before = was && draw ? visible_region(w, DCX_WINDOW) : NULL;

	user_lock();
	w->r = r;
	w->c = c;
	if (f & SWP_SHOWWINDOW) w->style |= WS_VISIBLE;
	if (f & SWP_HIDEWINDOW) w->style &= ~(DWORD)WS_VISIBLE;
	if (!(w->style & (WS_MINIMIZE | WS_MAXIMIZE))) w->normal = r;
	user_unlock();
	if (!(f & SWP_NOMOVE) && t == w) w->defplace = 0;
	if (!(f & SWP_NOZORDER)) { if (z_move(w, p.hwndInsertAfter)) f &= ~(UINT)SWP_NOZORDER; else f |= SWP_NOZORDER; }
	BOOL vis = wnd_visible(w);

	/* the native window comes first: it brings the room for the pixels */
	if (t == w) {
		native_update(w);
		if (!(f & SWP_NOZORDER) && w->top->native && vis && !(f & SWP_SHOWWINDOW)) {
			if (p.hwndInsertAfter == HWND_BOTTOM) drv->restack(w->top->native, 0, 1);
			else if (p.hwndInsertAfter == HWND_TOP || p.hwndInsertAfter == HWND_TOPMOST || p.hwndInsertAfter == HWND_NOTOPMOST) { if (f & SWP_NOACTIVATE) drv->restack(w->top->native, 0, 0); }
			else { const struct wnd *a = wnd_peek(p.hwndInsertAfter); if (a && a->top && a->top->native) drv->restack(w->top->native, a->top->native, 0); }
		}
	}
	if (t && (was || vis)) { dcs_refresh(t); gfx_update(t); }
	if (draw && (was || vis)) {
		POINT to = surf_client(w);
		HRGN now_ = vis ? visible_region(w, DCX_WINDOW) : NULL, k = before && now_ && keep ? CreateRectRgn(0, 0, 0, 0) : NULL;
		int dx = to.x - from.x, dy = to.y - from.y;
		if (k) {
			CombineRgn(k, before, NULL, RGN_COPY);
			if (frame) {
				/* only what is in both client areas stays; the frame is drawn again */
				RECT q = { from.x, from.y, from.x + min(rc_w(&c), rc_w(&oldc)), from.y + min(rc_h(&c), rc_h(&oldc)) };
				HRGN i = CreateRectRgnIndirect(&q);
				CombineRgn(k, k, i, RGN_AND);
				DeleteObject(i);
			}
			OffsetRgn(k, dx, dy);
			CombineRgn(k, k, now_, RGN_AND);
			if (dx || dy) surf_scroll(t, dx, dy, k);
		}
		if (now_) {
			HRGN bad = CreateRectRgn(0, 0, 0, 0);
			CombineRgn(bad, now_, k, k ? RGN_DIFF : RGN_COPY);
			OffsetRgn(bad, -to.x, -to.y);
			invalidate(w, bad, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
			DeleteObject(bad);
		}
		if (before && w != t) {
			/* what it covered before */
			HRGN bare = CreateRectRgn(0, 0, 0, 0);
			CombineRgn(bare, before, now_, now_ ? RGN_DIFF : RGN_COPY);
			POINT po = surf_client(w->parent);
			OffsetRgn(bare, -po.x, -po.y);
			RECT b;
			if (GetRgnBox(bare, &b) != NULLREGION) invalidate(w->parent, bare, RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN);
			DeleteObject(bare);
		}
		if (k) DeleteObject(k);
		if (now_) DeleteObject(now_);
	}
	if (before) DeleteObject(before);

	if (f & SWP_HIDEWINDOW) {
		if (w->q->in->caret && (w->q->in->caret == w || is_child(w, w->q->in->caret))) caret_hide();
		event_notify(EVENT_OBJECT_HIDE, h, OBJID_WINDOW, 0);
	}
	if (f & SWP_SHOWWINDOW) event_notify(EVENT_OBJECT_SHOW, h, OBJID_WINDOW, 0);
	if (!(f & SWP_NOACTIVATE) && !(f & SWP_HIDEWINDOW) && t == w && w->style & WS_VISIBLE) {
		set_active(w, WA_ACTIVE, TRUE);
		if (!wnd_peek(h)) return FALSE;
	}
	if (f & SWP_SHOWWINDOW && draw) { update_now(w, RDW_ERASENOW | RDW_ALLCHILDREN); if (!wnd_peek(h)) return FALSE; }
	if (!(f & SWP_NOSENDCHANGING) && ((f & (SWP_NOTHING | SWP_NOCLIENTMOVE | SWP_NOCLIENTSIZE)) != (SWP_NOTHING | SWP_NOCLIENTMOVE | SWP_NOCLIENTSIZE) || f & (SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_HIDEWINDOW))) {
		p.flags = f;
		p.hwndInsertAfter = w->prev ? w->prev->h : HWND_TOP;
		p.x = w->r.left; p.y = w->r.top; p.cx = rc_w(&w->r); p.cy = rc_h(&w->r);
		send(w, WM_WINDOWPOSCHANGED, 0, (LPARAM)&p);
		if (!wnd_peek(h)) return TRUE;
		if (!(f & SWP_NOMOVE) || !(f & SWP_NOSIZE)) event_notify(EVENT_OBJECT_LOCATIONCHANGE, h, OBJID_WINDOW, 0);
	}
	return TRUE;
}

/* work on a window of another thread is done by that thread */
struct remote { int what; HWND after; int x, y, cx, cy; UINT f; LONG_PTR v; };
static LRESULT remote_call(struct wnd *w, struct remote *a) { return SendMessageW(w->h, WM_RX_REMOTE, 0, (LPARAM)a); }
LRESULT remote_run(struct wnd *w, LPARAM lp)
{
	const struct remote *a = (struct remote *)lp;
	switch (a->what) {
	case 1: return wnd_place(w, a->after, a->x, a->y, a->cx, a->cy, a->f);
	case 2: return show_window(w, a->x);
	}
	return 0;
}
static BOOL foreign(const struct wnd *w) { return w->q->tid && w->q->tid != GetCurrentThreadId(); }

EXPORT WINBOOL WINAPI SetWindowPos(HWND h, HWND after, int x, int y, int cx, int cy, UINT f)
{
	struct wnd *w = wnd_get(h);
	if (!w || w == desktop || w == msgroot) return FALSE;
	if ((LONG_PTR)after == 0xffff) after = HWND_TOPMOST;
	if ((LONG_PTR)after == 0xfffe) after = HWND_NOTOPMOST;
	if (!(f & SWP_NOZORDER) && after != HWND_TOP && after != HWND_BOTTOM && after != HWND_TOPMOST && after != HWND_NOTOPMOST && !wnd_get(after)) return FALSE;
	if (foreign(w)) {
		struct remote a = { 1, after, x, y, cx, cy, f, 0 };
		if (f & SWP_ASYNCWINDOWPOS) f &= ~(UINT)SWP_ASYNCWINDOWPOS;
		return remote_call(w, &a) != 0;
	}
	return wnd_place(w, after, x, y, cx, cy, f);
}
EXPORT WINBOOL WINAPI MoveWindow(HWND h, int x, int y, int cx, int cy, WINBOOL paint)
{
	return SetWindowPos(h, 0, x, y, cx, cy, SWP_NOZORDER | SWP_NOACTIVATE | (paint ? 0 : SWP_NOREDRAW));
}

struct defer { int n, max; struct { HWND h, after; int x, y, cx, cy; UINT f; } *p; };
EXPORT HDWP WINAPI BeginDeferWindowPos(int n)
{
	if (n < 0) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
	struct defer *d = mem_get(sizeof *d);
	if (d) { d->max = max(n, 8); d->p = mem_get(d->max * sizeof *d->p); }
	return (HDWP)d;
}
EXPORT HDWP WINAPI DeferWindowPos(HDWP dw, HWND h, HWND after, int x, int y, int cx, int cy, UINT f)
{
	struct defer *d = (struct defer *)dw;
	if (!d || !d->p || !wnd_get(h)) return NULL;
	/* the same window twice: the wishes add up */
	for (int i = 0; i < d->n; i++) if (d->p[i].h == h) {
		if (!(f & SWP_NOZORDER)) { d->p[i].after = after; d->p[i].f &= ~(UINT)SWP_NOZORDER; }
		if (!(f & SWP_NOMOVE)) { d->p[i].x = x; d->p[i].y = y; d->p[i].f &= ~(UINT)SWP_NOMOVE; }
		if (!(f & SWP_NOSIZE)) { d->p[i].cx = cx; d->p[i].cy = cy; d->p[i].f &= ~(UINT)SWP_NOSIZE; }
		d->p[i].f &= f | ~(UINT)(SWP_NOREDRAW | SWP_NOACTIVATE | SWP_NOCOPYBITS | SWP_NOOWNERZORDER);
		d->p[i].f |= f & (SWP_FRAMECHANGED | SWP_SHOWWINDOW | SWP_HIDEWINDOW);
		return dw;
	}
	if (d->n == d->max) { void *n = mem_grow(d->p, d->max * 2 * sizeof *d->p); if (!n) return NULL; d->p = n; d->max *= 2; }
	d->p[d->n].h = h; d->p[d->n].after = after; d->p[d->n].x = x; d->p[d->n].y = y; d->p[d->n].cx = cx; d->p[d->n].cy = cy; d->p[d->n++].f = f;
	return dw;
}
EXPORT WINBOOL WINAPI EndDeferWindowPos(HDWP dw)
{
	struct defer *d = (struct defer *)dw;
	BOOL ok = TRUE;
	if (!d) return FALSE;
	for (int i = 0; i < d->n; i++) ok &= SetWindowPos(d->p[i].h, d->p[i].after, d->p[i].x, d->p[i].y, d->p[i].cx, d->p[i].cy, d->p[i].f);
	mem_put(d->p);
	mem_put(d);
	return ok;
}

/* ---- showing ---------------------------------------------------------------------------------------------------------- */

static RECT minimized_place(const struct wnd *w)
{
	int cx = metric(SM_CXMINIMIZED), cy = metric(SM_CYMINIMIZED);
	if (is_top(w)) return (RECT){ -32000, -32000, -32000 + cx, -32000 + cy };
	/* children stand in rows along the lower edge of the parent */
	int n = 0, pw = rc_w(&w->parent->c), ph = rc_h(&w->parent->c), per = max(pw / cx, 1);
	for (const struct wnd *s = w->parent->child; s; s = s->next) n += s != w && s->style & WS_MINIMIZE;
	return (RECT){ n % per * cx, ph - (n / per + 1) * cy, n % per * cx + cx, ph - n / per * cy };
}

/* the desktop has put the window there itself: that is where it is, whatever we would have chosen */
static BOOL told(const struct wnd *w, uint32_t state) { return w->top && w->top->native && has_frame(w) && w->top->state == state && w->top->fresh; }
static RECT outer_of(const struct wnd *w)
{
	const RECT *f = &w->top->frame, *p = &w->top->placed;
	return (RECT){ p->left - f->left, p->top - f->top, p->right + f->right, p->bottom + f->bottom };
}

BOOL show_window(struct wnd *w, int cmd)
{
	static LONG first;
	HWND h = w->h;
	BOOL was = (w->style & WS_VISIBLE) != 0, act = TRUE, next = FALSE;
	int state = 0;                          /* 0 as it is, 1 normal, 2 minimized, 3 maximized */
	UINT f = 0;
	if (w->firstshow && is_top(w) && !w->owner && cmd != SW_HIDE && !InterlockedExchange(&first, 1)) {
		/* the first window of the program: the one who started it may have a wish */
		STARTUPINFOW si;
		GetStartupInfoW(&si);
		if (si.dwFlags & STARTF_USESHOWWINDOW && (cmd == SW_SHOWNORMAL || cmd == SW_SHOW || cmd == SW_SHOWDEFAULT)) cmd = si.wShowWindow;
	}
	switch (cmd) {
	case SW_HIDE: if (!was) return FALSE; break;
	case SW_SHOWNORMAL: case SW_RESTORE: case SW_SHOWDEFAULT: state = 1; break;
	case SW_SHOWMINIMIZED: state = 2; break;
	case SW_SHOWMAXIMIZED: state = 3; break;
	case SW_SHOWNOACTIVATE: state = 1; act = FALSE; break;
	case SW_SHOW: break;
	case SW_MINIMIZE: state = 2; act = FALSE; next = TRUE; break;
	case SW_SHOWMINNOACTIVE: case SW_FORCEMINIMIZE: state = 2; act = FALSE; break;
	case SW_SHOWNA: act = FALSE; break;
	default: return was;
	}
	w->firstshow = 0;
	if (w->style & WS_CHILD && cmd != SW_HIDE && !w->parent) return was;
	BOOL show = cmd != SW_HIDE;
	if (show != was) { send(w, WM_SHOWWINDOW, show, 0); if (!wnd_peek(h)) return was; }
	if (!show) {
		f = SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE;
		wnd_place(w, NULL, 0, 0, 0, 0, f);
		if (!wnd_peek(h)) return was;
		if (w->q->in->active == w) set_active(active_next(w), WA_ACTIVE, TRUE);
		else if (w->q->in->focus && (w->q->in->focus == w || is_child(w, w->q->in->focus)) && w->style & WS_CHILD) set_focus(w->parent);
		return was;
	}
	RECT r = w->r;
	DWORD st = w->style & (WS_MINIMIZE | WS_MAXIMIZE), to = st;
	if (state == 2) to = (st & WS_MAXIMIZE) | WS_MINIMIZE;
	else if (state == 3) to = WS_MAXIMIZE;
	else if (state == 1) to = st & WS_MINIMIZE ? st & WS_MAXIMIZE : 0;
	if (state == 1 && !was && st == WS_MAXIMIZE && cmd == SW_SHOWNORMAL) to = 0;
	if (to != st) {
		if (!st) w->normal = w->r;
		if (to & WS_MINIMIZE) r = minimized_place(w);
		else if (to & WS_MAXIMIZE) {
			MINMAXINFO m;
			minmax_info(w, &m);
			if (!wnd_peek(h)) return was;
			r = (RECT){ m.ptMaxPosition.x, m.ptMaxPosition.y, m.ptMaxPosition.x + m.ptMaxSize.x, m.ptMaxPosition.y + m.ptMaxSize.y };
			if (told(w, RXS_MAXIMIZED)) r = outer_of(w);
		} else { r = w->normal; if (told(w, RXS_NORMAL) && st & WS_MINIMIZE) r = outer_of(w); }
		if (hook_any(WH_CBT) && hook_call(WH_CBT, HCBT_MINMAX, (WPARAM)h, MAKELPARAM(cmd, 0), FALSE)) return was;
		if (st & WS_MINIMIZE && !(to & WS_MINIMIZE) && !send(w, WM_QUERYOPEN, 0, 0)) return was;
		w->style = (w->style & ~(DWORD)(WS_MINIMIZE | WS_MAXIMIZE)) | to;
		f |= SWP_FRAMECHANGED | SWP_STATECHANGED;
	} else f |= SWP_NOMOVE | SWP_NOSIZE;
	if (!was) f |= SWP_SHOWWINDOW;
	if (!act || w->style & WS_CHILD) f |= SWP_NOACTIVATE;
	if (!act) f |= SWP_NOZORDER;
	if (w->style & WS_CHILD && cmd != SW_SHOWNORMAL && cmd != SW_RESTORE && cmd != SW_SHOWMAXIMIZED) f |= SWP_NOZORDER;
	wnd_place(w, HWND_TOP, r.left, r.top, rc_w(&r), rc_h(&r), f);
	if (!wnd_peek(h)) return was;
	if (w->nosize) {
		/* everybody gets one WM_SIZE and one WM_MOVE before the first picture */
		w->nosize = 0;
		send(w, WM_SIZE, w->style & WS_MINIMIZE ? SIZE_MINIMIZED : w->style & WS_MAXIMIZE ? SIZE_MAXIMIZED : SIZE_RESTORED, MAKELPARAM(rc_w(&w->c), rc_h(&w->c)));
		if (!wnd_peek(h)) return was;
		send(w, WM_MOVE, 0, MAKELPARAM(w->c.left, w->c.top));
		if (!wnd_peek(h)) return was;
	}
	if (next && w->q->in->active == w) set_active(active_next(w), WA_ACTIVE, TRUE);
	return was;
}
/*
 * The desktop tells where the window is now. When the user minimized or
 * maximized it there, the program hears of it as a system command, as on
 * Windows, and may have other plans; what the desktop has done is noted first,
 * so nothing of it is asked for again.
 */
void pos_changed_by_desktop(struct wnd *w, const RECT *inner, int state, BOOL user)
{
	struct top *t = w->top;
	HWND h = w->h;
	if (!t->native || state == RXS_HIDDEN || !(w->style & WS_VISIBLE)) return;
	DWORD is = w->style & (WS_MINIMIZE | WS_MAXIMIZE);
	uint32_t before = t->heard;
	t->heard = (uint32_t)state;
	if (state == RXS_MINIMIZED) {
		if (is & WS_MINIMIZE || before == RXS_MINIMIZED) return;
		t->state = RXS_MINIMIZED;
		if (user && w->style & WS_MINIMIZEBOX) send(w, WM_SYSCOMMAND, SC_MINIMIZE, MAKELPARAM(pointer_now.x, pointer_now.y)); else show_window(w, SW_FORCEMINIMIZE);
		if (wnd_peek(h)) native_update(w);
		return;
	}
	/* not there yet: it stands as it did before our last wish */
	if (is & WS_MINIMIZE && before != RXS_MINIMIZED) return;
	if (is == WS_MAXIMIZE && state == RXS_NORMAL && before != RXS_MAXIMIZED && t->state == RXS_MAXIMIZED) return;
	t->placed = *inner;
	t->state = (uint32_t)state;
	t->fresh = 1;
	if (is & WS_MINIMIZE) {
		if (user) send(w, WM_SYSCOMMAND, SC_RESTORE, 0); else show_window(w, SW_RESTORE);
		if (!wnd_peek(h)) return;
		is = w->style & (WS_MINIMIZE | WS_MAXIMIZE);
	}
	if (state == RXS_MAXIMIZED && !is) {
		if (user && w->style & WS_MAXIMIZEBOX) send(w, WM_SYSCOMMAND, SC_MAXIMIZE, 0); else show_window(w, SW_SHOWMAXIMIZED);
	} else if (state == RXS_NORMAL && is == WS_MAXIMIZE && before == RXS_MAXIMIZED) {
		w->normal = outer_of(w);
		if (user) send(w, WM_SYSCOMMAND, SC_RESTORE, 0); else show_window(w, SW_RESTORE);
	}
	if (!wnd_peek(h)) return;
	/* a plain move, or another size than expected */
	RECT r = outer_of(w);
	if (memcmp(&r, &w->r, sizeof r) && !(w->style & WS_MINIMIZE) && !memcmp(&t->placed, inner, sizeof r)) {
		BOOL loop = user && before != RXS_HIDDEN;
		if (loop) { send(w, WM_ENTERSIZEMOVE, 0, 0); if (!wnd_peek(h)) return; }
		wnd_place(w, NULL, r.left, r.top, rc_w(&r), rc_h(&r), SWP_NOZORDER | SWP_NOACTIVATE);
		if (!wnd_peek(h)) return;
		if (loop) { send(w, WM_EXITSIZEMOVE, 0, 0); if (!wnd_peek(h)) return; }
	}
	t->fresh = 0;
	native_update(w);
}
EXPORT WINBOOL WINAPI ShowWindow(HWND h, int cmd)
{
	struct wnd *w = wnd_get(h);
	if (!w || w == desktop) return FALSE;
	if (foreign(w)) { struct remote a = { .what = 2, .x = cmd }; return remote_call(w, &a) != 0; }
	return show_window(w, cmd);
}
EXPORT WINBOOL WINAPI ShowWindowAsync(HWND h, int cmd)
{
	struct wnd *w = wnd_get(h);
	if (!w) return FALSE;
	return foreign(w) ? PostMessageW(h, WM_RX_SHOW, cmd, 0) : show_window(w, cmd);
}
EXPORT WINBOOL WINAPI CloseWindow(HWND h) { struct wnd *w = wnd_get(h); if (!w) return FALSE; ShowWindow(h, SW_MINIMIZE); return TRUE; }
EXPORT WINBOOL WINAPI OpenIcon(HWND h) { struct wnd *w = wnd_get(h); if (!w) return FALSE; ShowWindow(h, SW_SHOWNORMAL); return TRUE; }
EXPORT WINBOOL WINAPI ShowOwnedPopups(HWND h, WINBOOL show)
{
	struct wnd *w = wnd_get(h);
	if (!w) return FALSE;
	HWND list[64];
	int n = 0;
	user_lock();
	for (struct wnd *s = desktop->child; s && n < COUNT(list); s = s->next) if (s->owner == w) list[n++] = s->h;
	user_unlock();
	while (n--) {
		struct wnd *s = wnd_peek(list[n]);
		if (!s) continue;
		if (show && s->hot) { s->hot = 0; ShowWindow(s->h, SW_SHOWNA); }
		else if (!show && s->style & WS_VISIBLE) { s->hot = 1; ShowWindow(s->h, SW_HIDE); }
	}
	return TRUE;
}
EXPORT WINBOOL WINAPI AnimateWindow(HWND h, DWORD ms, DWORD f)
{
	struct wnd *w = wnd_get(h);
	UNUSED(ms);
	if (!w) return FALSE;
	ShowWindow(h, f & AW_HIDE ? SW_HIDE : f & AW_ACTIVATE ? SW_SHOW : SW_SHOWNA);
	return TRUE;
}
EXPORT WINBOOL WINAPI BringWindowToTop(HWND h) { return SetWindowPos(h, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE); }

/* a place on the work area, as WINDOWPLACEMENT counts */
static POINT work_shift(const struct wnd *w)
{
	POINT p = { 0, 0 };
	if (is_top(w) && !(w->ex & WS_EX_TOOLWINDOW)) { RECT a = first_monitor(TRUE), b = first_monitor(FALSE); p.x = a.left - b.left; p.y = a.top - b.top; }
	return p;
}
EXPORT WINBOOL WINAPI GetWindowPlacement(HWND h, WINDOWPLACEMENT *o)
{
	struct wnd *w = wnd_get(h);
	if (!w || !o) return FALSE;
	POINT s = work_shift(w);
	*o = (WINDOWPLACEMENT){ .length = sizeof *o, .showCmd = w->style & WS_MINIMIZE ? SW_SHOWMINIMIZED : w->style & WS_MAXIMIZE ? SW_SHOWMAXIMIZED : SW_SHOWNORMAL, .ptMinPosition = w->minpos,
		.ptMaxPosition = w->maxpos, .rcNormalPosition = rc_move(w->style & (WS_MINIMIZE | WS_MAXIMIZE) ? w->normal : w->r, -s.x, -s.y) };
	if (w->style & WS_MINIMIZE && w->style & WS_MAXIMIZE) o->flags = WPF_RESTORETOMAXIMIZED;
	return TRUE;
}
EXPORT WINBOOL WINAPI SetWindowPlacement(HWND h, const WINDOWPLACEMENT *p)
{
	struct wnd *w = wnd_get(h);
	if (!w || !p || p->length != sizeof *p) { SetLastError(w ? ERROR_INVALID_PARAMETER : ERROR_INVALID_WINDOW_HANDLE); return FALSE; }
	POINT s = work_shift(w);
	RECT r = rc_move(p->rcNormalPosition, s.x, s.y);
	if (p->flags & WPF_SETMINPOSITION) w->minpos = p->ptMinPosition;
	w->maxpos = p->ptMaxPosition;
	if (w->style & (WS_MINIMIZE | WS_MAXIMIZE)) w->normal = r;
	else SetWindowPos(h, 0, r.left, r.top, rc_w(&r), rc_h(&r), SWP_NOZORDER | SWP_NOACTIVATE);
	if (!wnd_peek(h)) return TRUE;
	ShowWindow(h, p->showCmd);
	return TRUE;
}

/* ---- shapes -------------------------------------------------------------------------------------------------------------- */

EXPORT int WINAPI SetWindowRgn(HWND h, HRGN r, WINBOOL draw)
{
	struct wnd *w = wnd_get(h);
	if (!w) return 0;
	if (r != (HRGN)-2) { if (w->shape && w->shape != r) DeleteObject(w->shape); w->shape = r; }     /* -2: only tell the desktop again */
	if (is_top(w) && w->top->native) {
		if (!w->shape) drv->shape(w->top->native, NULL, -1);
		else {
			DWORD n = GetRegionData(w->shape, 0, NULL);
			AUTOFREE RGNDATA *d = mem_raw(n);
			if (d && GetRegionData(w->shape, n, d)) {
				RECT *q = (RECT *)d->Buffer;
				for (DWORD i = 0; i < d->rdh.nCount; i++) OffsetRect(&q[i], -w->top->frame.left, -w->top->frame.top);
				drv->shape(w->top->native, (rx_rect *)q, (int)d->rdh.nCount);
			}
		}
	}
	struct wnd *t = top_of(w);
	if (t) dcs_refresh(t);
	if (draw && r != (HRGN)-2) SetWindowPos(h, 0, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
	return 1;
}
EXPORT int WINAPI GetWindowRgn(HWND h, HRGN r) { struct wnd *w = wnd_get(h); return w && w->shape ? CombineRgn(r, w->shape, NULL, RGN_COPY) : ERROR; }
EXPORT int WINAPI GetWindowRgnBox(HWND h, LPRECT r) { struct wnd *w = wnd_get(h); return w && w->shape && r ? GetRgnBox(w->shape, r) : ERROR; }

/* ---- arranging ------------------------------------------------------------------------------------------------------------ */

static int arrange_list(HWND parent, UINT f, UINT n, const HWND *kids, struct wnd **out, int max)
{
	int k = 0;
	struct wnd *p = parent ? wnd_peek(parent) : desktop;
	user_lock();
	if (kids) for (UINT i = 0; i < n && k < max; i++) { struct wnd *w = wnd_peek(kids[i]); if (w) out[k++] = w; }
	else for (struct wnd *w = p ? p->child : NULL; w && k < max; w = w->next)
		if ((w->style & (WS_VISIBLE | WS_MINIMIZE)) == WS_VISIBLE && !(f & MDITILE_SKIPDISABLED && w->style & WS_DISABLED) && (w->style & WS_CAPTION) == WS_CAPTION && !w->owner) out[k++] = w;
	user_unlock();
	return k;
}
static RECT arrange_room(HWND parent, const RECT *r) { RECT c; if (r) return *r; if (parent && GetClientRect(parent, &c)) return c; return first_monitor(TRUE); }
EXPORT WORD WINAPI TileWindows(HWND parent, UINT how, const RECT *rc, UINT n, const HWND *kids)
{
	struct wnd *w[256];
	int k = arrange_list(parent, how, n, kids, w, 256);
	RECT r = arrange_room(parent, rc);
	if (!k) return 0;
	int cols = 1;
	while (cols * cols <= k) cols++;
	cols--;
	if (how & MDITILE_HORIZONTAL && k < 4) cols = 1; else if (!(how & MDITILE_HORIZONTAL) && k < 4) cols = k;
	for (int c = 0, i = 0; c < cols; c++) {
		int rows = k / cols + (c >= cols - k % cols), cw = rc_w(&r) / cols, ch = rc_h(&r) / rows;
		for (int j = 0; j < rows; j++, i++) SetWindowPos(w[i]->h, 0, r.left + c * cw, r.top + j * ch, cw, ch, SWP_NOZORDER | SWP_NOACTIVATE);
	}
	return (WORD)k;
}
EXPORT WORD WINAPI CascadeWindows(HWND parent, UINT how, const RECT *rc, UINT n, const HWND *kids)
{
	struct wnd *w[256];
	int k = arrange_list(parent, how, n, kids, w, 256), s = metric(SM_CYCAPTION) + metric(SM_CYSIZEFRAME);
	RECT r = arrange_room(parent, rc);
	int steps = max(1, min(rc_h(&r) / 4 / s, 10));
	for (int i = k - 1, j = 0; i >= 0; i--, j++) SetWindowPos(w[i]->h, HWND_TOP, r.left + j % steps * s, r.top + j % steps * s, rc_w(&r) * 3 / 4, rc_h(&r) * 3 / 4, SWP_NOACTIVATE);
	return (WORD)k;
}
EXPORT UINT WINAPI ArrangeIconicWindows(HWND h)
{
	struct wnd *p = wnd_get(h);
	UINT n = 0;
	if (!p) return 0;
	int cx = metric(SM_CXMINIMIZED), cy = metric(SM_CYMINIMIZED), per = max(rc_w(&p->c) / cx, 1);
	for (struct wnd *w = p->child; w; w = w->next) if (w->style & WS_MINIMIZE) { SetWindowPos(w->h, 0, (int)(n % per) * cx, rc_h(&p->c) - (int)(n / per + 1) * cy, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE); n++; }
	return n * cy;
}
