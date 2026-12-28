/* SPDX-License-Identifier: EUPL-1.2 */
/* focus.c: the active window, the keyboard focus, who caught the mouse, the caret */
#include "user.h"
#include "names.h"

struct wnd *foreground;
static struct wnd *captor;                      /* the window in this process that caught the mouse */

/* ---- activation ---------------------------------------------------------------------------------------------- */

/* who acts for a window that a modal one has disabled */
struct wnd *popup_of(struct wnd *w)
{
	for (int i = 0; i < 32 && w->style & WS_DISABLED; i++) {
		struct wnd *p = w->lastactive && w->lastactive->h && !w->lastactive->dead && w->lastactive != w ? w->lastactive : NULL;
		if (!p) { user_lock(); for (struct wnd *s = desktop->child; s && !p; s = s->next) if (s->owner == w && s->style & WS_VISIBLE && !s->dead) p = s; user_unlock(); }
		if (!p || !(p->style & WS_VISIBLE)) break;
		w = p;
	}
	return w;
}

/* every top-level window of a thread hears when the thread's program comes to the front or leaves it */
static void tell_app(struct queue *q, BOOL on, DWORD other)
{
	HWND list[256];
	int n = 0;
	user_lock();
	for (struct wnd *s = desktop->child; s && n < COUNT(list); s = s->next) if (s->q == q) list[n++] = s->h;
	user_unlock();
	for (int i = 0; i < n; i++) if (wnd_peek(list[i])) SendMessageW(list[i], WM_ACTIVATEAPP, on, other);
}

/* the window that was active and is not any more. FALSE: the program did something else meanwhile */
static void deactivate(struct wnd *old, HWND to)
{
	HWND h = old->h;
	if (!h || old->dead) return;
	send(old, WM_NCACTIVATE, FALSE, (LPARAM)to);
	if (wnd_peek(h)) send(old, WM_ACTIVATE, MAKEWPARAM(WA_INACTIVE, (old->style & WS_MINIMIZE) != 0), (LPARAM)to);
}

void set_active(struct wnd *w, int how, BOOL ask)
{
	struct queue *q = queue_get();
	if (w && w->q != q && w->q->in != q->in) {
		if (!w->q->tid) return;
		DWORD_PTR r;
		SendMessageTimeoutW(w->h, WM_RX_ACTIVATE, how, ask, SMTO_NORMAL, 2000, &r);
		return;
	}
	struct input *in = q->in;
	struct wnd *old = in->active, *front = foreground;
	if (w && (w->style & WS_CHILD || w->dead || !w->h)) return;
	if (w == old && (!w || front == w)) return;
	HWND h = HND(w), ho = HND(old);
	if (w && hook_any(WH_CBT)) {
		CBTACTIVATESTRUCT s = { how == WA_CLICKACTIVE, ho };
		if (hook_call(WH_CBT, HCBT_ACTIVATE, (WPARAM)h, (LPARAM)&s, FALSE)) return;
		if (!wnd_peek(h)) return;
	}
	struct queue *fq = front && front->h ? front->q : NULL;
	user_lock();
	in->active = w;
	if (w || (front && front->q->in == in)) foreground = w;
	user_unlock();
	if (w && ask && w->top && w->top->native && desk_focus != h) { desk_asked = h; desk_askedtime = now(); drv->activate(w->top->native); }

	if (old && old != w) { deactivate(old, h); if (in->active != w || (h && !wnd_peek(h))) return; }
	if (w && (!fq || fq->in != in)) {
		/* another thread was in front, or another program */
		if (fq) {
			if (fq->in->active) { struct wnd *a = fq->in->active; fq->in->active = NULL; deactivate(a, h); }
			tell_app(fq, FALSE, q->tid);
			struct wnd *f = fq->in->focus;
			fq->in->focus = NULL;
			if (f && f->h) send(f, WM_KILLFOCUS, 0, 0);
		}
		tell_app(w->q, TRUE, fq ? fq->tid : 0);
		if (in->active != w || !wnd_peek(h)) return;
	}
	if (w) {
		for (struct wnd *o = w; o; o = o->owner) o->lastactive = w;
		if (w->prev) { wnd_place(w, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE); if (!wnd_peek(h)) return; }
		if (in->active != w) return;
		send(w, WM_NCACTIVATE, TRUE, (LPARAM)ho);
		if (!wnd_peek(h) || in->active != w) return;
		send(w, WM_ACTIVATE, MAKEWPARAM(how, (w->style & WS_MINIMIZE) != 0), (LPARAM)ho);
		if (!wnd_peek(h) || in->active != w) return;
		/* most leave it to DefWindowProc to set the focus; those that do not have it on the window itself */
		if (!(w->style & WS_MINIMIZE) && (!in->focus || top_of(in->focus) != w)) set_focus(w);
		event_notify(EVENT_SYSTEM_FOREGROUND, h, OBJID_WINDOW, 0);
	} else set_focus(NULL);
}

/* the desktop gave the keyboard to another program */
void app_blur(struct queue *q)
{
	struct input *in = q->in;
	struct wnd *old = in->active, *f;
	if (!foreground || foreground->q->in != in) return;
	user_lock();
	foreground = NULL;
	in->active = NULL;
	user_unlock();
	if (in->capture) set_capture(NULL, 0);
	ptr_clip_reset();
	if (old) deactivate(old, NULL);
	if (in->active) return;
	tell_app(q, FALSE, 0);
	if (in->active) return;
	f = in->focus;
	in->focus = NULL;
	if (f && f->h) send(f, WM_KILLFOCUS, 0, 0);
}

void set_focus(struct wnd *w)
{
	struct queue *q = queue_get();
	struct input *in = q->in;
	struct wnd *old = in->focus;
	HWND h = HND(w), ho = HND(old);
	if (w == old) return;
	if (hook_any(WH_CBT)) { if (hook_call(WH_CBT, HCBT_SETFOCUS, (WPARAM)h, (LPARAM)ho, FALSE)) return; if (h && !wnd_peek(h)) return; }
	if (w) {
		struct wnd *t = top_of(w);
		if (t && t != in->active) {
			set_active(t, WA_ACTIVE, TRUE);
			if (!wnd_peek(h) || in->active != t) return;
			old = in->focus;
			ho = HND(old);
			if (old == w) return;
		}
	}
	in->focus = w;
	if (old && old->h) send(old, WM_KILLFOCUS, (WPARAM)h, 0);
	if (in->focus != w || !w || !wnd_peek(h)) return;
	send(w, WM_SETFOCUS, (WPARAM)(wnd_peek(ho) ? ho : NULL), 0);
	event_notify(EVENT_OBJECT_FOCUS, h, OBJID_CLIENT, 0);
}

EXPORT HWND WINAPI GetActiveWindow(void) { struct queue *q = queue_get(); return q ? HND(q->in->active) : NULL; }
EXPORT HWND WINAPI GetFocus(void) { struct queue *q = queue_get(); return q ? HND(q->in->focus) : NULL; }
EXPORT HWND WINAPI GetForegroundWindow(void) { struct wnd *f = foreground; return HND(f); }
EXPORT HWND WINAPI SetActiveWindow(HWND h)
{
	HWND old = GetActiveWindow();
	struct wnd *w = h ? wnd_mine(h) : NULL;
	if (h && (!w || w->style & WS_CHILD)) return NULL;
	set_active(w, WA_ACTIVE, TRUE);
	return old;
}
EXPORT HWND WINAPI SetFocus(HWND h)
{
	struct queue *q = queue_get();
	HWND old = GetFocus();
	struct wnd *w = h ? wnd_get(h) : NULL;
	if (!h) { set_focus(NULL); return old; }
	if (!w) return NULL;
	if (w->q->in != q->in) { SetLastError(ERROR_ACCESS_DENIED); return NULL; }
	/* nothing below a disabled or minimized window gets it */
	for (struct wnd *p = w; p && p != desktop; p = p->parent) { if (p->style & (WS_DISABLED | WS_MINIMIZE)) return NULL; if (!(p->style & WS_CHILD)) break; }
	set_focus(w);
	return old ? old : NULL;
}
EXPORT WINBOOL WINAPI SetForegroundWindow(HWND h)
{
	struct wnd *w = wnd_get(h);
	if (!w || w->style & WS_CHILD || w == desktop) return FALSE;
	set_active(w, WA_ACTIVE, TRUE);
	return TRUE;
}
EXPORT WINBOOL WINAPI AllowSetForegroundWindow(DWORD pid) { UNUSED(pid); return TRUE; }
EXPORT WINBOOL WINAPI LockSetForegroundWindow(UINT c) { UNUSED(c); return TRUE; }
EXPORT VOID WINAPI SwitchToThisWindow(HWND h, WINBOOL alt) { struct wnd *w = wnd_get(h); UNUSED(alt); if (!w) return; if (w->style & WS_MINIMIZE) ShowWindow(h, SW_RESTORE); SetForegroundWindow(h); }

/* ---- the mouse belongs to one window ------------------------------------------------------------------------------- */

static BOOL grabbed, dirty;
static BOOL clipped;
static RECT clip;

static BOOL button_down(void) { return (keys_now[VK_LBUTTON] | keys_now[VK_RBUTTON] | keys_now[VK_MBUTTON] | keys_now[VK_XBUTTON1] | keys_now[VK_XBUTTON2]) & 0x80; }

/*
 * While a button is down the desktop sends us everything anyway. Only a window
 * that keeps the mouse without one (a menu, an open list) or a limit of the
 * pointer needs more than that. Done when the thread has nothing else to do,
 * so a click that catches and lets go at once costs nothing.
 */
void ptr_capture_sync(void)
{
	if (!dirty || !drv) return;
	struct wnd *c = captor, *t = c ? top_of(c) : foreground;
	BOOL need = clipped || (c && !button_down());
	if (c && button_down() && !clipped) return;             /* look again when it is up */
	dirty = FALSE;
	if (need && t && t->top && t->top->native) {
		RECT r = clip;
		grabbed = drv->grab(t->top->native, clipped ? (rx_rect *)&r : NULL) != 0;
		if (!grabbed && clipped) dirty = TRUE;
	} else if (grabbed) { drv->ungrab(); grabbed = FALSE; }
}
struct wnd *capture_of(void) { return captor && captor->h ? captor : NULL; }

void set_capture(struct wnd *w, int kind)
{
	struct queue *q = queue_get();
	struct input *in = q->in;
	struct wnd *old = in->capture;
	in->capkind = w ? kind : 0;
	if (w == old) return;
	user_lock();
	in->capture = w;
	if (w) captor = w; else if (captor == old) captor = NULL;
	user_unlock();
	dirty = TRUE;
	if (!w && grabbed && !clipped && drv) { drv->ungrab(); grabbed = FALSE; }
	if (old && old->h) send(old, WM_CAPTURECHANGED, 0, (LPARAM)HND(w));
}
EXPORT HWND WINAPI SetCapture(HWND h)
{
	struct queue *q = queue_get();
	HWND old = HND(q->in->capture);
	struct wnd *w = h ? wnd_mine(h) : NULL;
	if (h && !w) return NULL;
	set_capture(w, 0);
	return old;
}
EXPORT HWND WINAPI GetCapture(void) { struct queue *q = queue_get(); return HND(q->in->capture); }
EXPORT WINBOOL WINAPI ReleaseCapture(void) { set_capture(NULL, 0); return TRUE; }

EXPORT WINBOOL WINAPI ClipCursor(const RECT *r)
{
	RECT s = screen_rect(), c;
	BOOL on = r && rc_and(&c, r, &s) && memcmp(&c, &s, sizeof s);
	if (r && !on && !rc_and(&c, r, &s)) { c = (RECT){ r->left, r->top, r->left + 1, r->top + 1 }; on = TRUE; }
	if (on == clipped && (!on || !memcmp(&c, &clip, sizeof c))) return TRUE;
	clipped = on;
	if (on) clip = c;
	dirty = TRUE;
	if (!on && grabbed && drv) { drv->ungrab(); grabbed = FALSE; }
	ptr_capture_sync();
	/* it is inside from now on */
	POINT p = pointer_now;
	if (on && !rc_has(&c, p)) SetCursorPos(max(c.left, min(p.x, c.right - 1)), max(c.top, min(p.y, c.bottom - 1)));
	return TRUE;
}
EXPORT WINBOOL WINAPI GetClipCursor(LPRECT r) { if (!r) return fail(ERROR_NOACCESS); *r = clipped ? clip : screen_rect(); return TRUE; }
/* another program is active: the limits of this one end */
void ptr_clip_reset(void)
{
	if (clipped) { clipped = FALSE; dirty = TRUE; }
	if (grabbed && drv) { drv->ungrab(); grabbed = FALSE; }
}

/* ---- a window goes away ------------------------------------------------------------------------------------------------ */

void wnd_forget(struct wnd *w)
{
	struct queue *q = w->q;
	struct input *in = q->in;
	if (in->caret == w) DestroyCaret();
	user_lock();
	if (in->focus == w) in->focus = NULL;
	if (in->active == w) in->active = NULL;
	if (in->capture == w) in->capture = NULL;
	if (in->menu == w) in->menu = NULL;
	if (in->move == w) in->move = NULL;
	if (captor == w) { captor = NULL; dirty = TRUE; }
	if (foreground == w) foreground = NULL;
	if (desk_focus == w->h) desk_focus = NULL;
	if (desk_asked == w->h) desk_asked = NULL;
	if (q->leave == w->h) q->leave = NULL;
	if (q->hover == w->h) q->hover = NULL;
	if (q->under == w->h) q->under = NULL;
	if (q->dlgtop == w) q->dlgtop = NULL;
	for (struct wnd *s = desktop->child; s; s = s->next) { if (s->lastactive == w) s->lastactive = NULL; if (s->owner == w) s->owner = NULL; }
	user_unlock();
	ptr_enter(NULL);
}

/* ---- the caret --------------------------------------------------------------------------------------------------------------- */

static struct { HWND h; int x, y, w, ht; HBITMAP bmp; int hidden; BOOL drawn, on; UINT blink; } car = { .blink = 530 };
#define CARET_TIMER 0xffff

/* turns the pixels under it over: doing it twice brings them back */
static void caret_flip(void)
{
	struct wnd *w = wnd_peek(car.h);
	if (!w) return;
	HDC dc = GetDCEx(car.h, NULL, DCX_CACHE | (w->style & WS_CLIPSIBLINGS ? DCX_CLIPSIBLINGS : 0));
	if (!dc) return;
	if (car.bmp) {
		HDC m = CreateCompatibleDC(dc);
		HGDIOBJ o = SelectObject(m, car.bmp);
		BitBlt(dc, car.x, car.y, car.w, car.ht, m, 0, 0, SRCINVERT);
		SelectObject(m, o);
		DeleteDC(m);
	} else PatBlt(dc, car.x, car.y, car.w, car.ht, DSTINVERT);
	ReleaseDC(car.h, dc);
	car.drawn = !car.drawn;
}
static void caret_draw(BOOL on) { if (car.h && on != car.drawn) caret_flip(); }
static void CALLBACK caret_tick(HWND h, UINT m, UINT_PTR id, DWORD t)
{
	UNUSED(m); UNUSED(id); UNUSED(t);
	if (h != car.h || car.hidden) return;
	car.on = !car.on;
	caret_draw(car.on);
}
static void caret_start(void)
{
	car.on = TRUE;
	caret_draw(TRUE);
	if (car.blink && car.blink != INFINITE) timer_set(car.h, CARET_TIMER, car.blink, caret_tick, TRUE);
}
EXPORT WINBOOL WINAPI CreateCaret(HWND h, HBITMAP b, int cx, int cy)
{
	struct wnd *w = wnd_mine(h);
	if (!w) return FALSE;
	DestroyCaret();
	car.h = h;
	car.hidden = 1;
	car.x = car.y = 0;
	car.bmp = (ULONG_PTR)b > 1 ? b : NULL;
	if (car.bmp) { BITMAP i; GetObjectW(b, sizeof i, &i); cx = i.bmWidth; cy = i.bmHeight; }
	car.w = cx ? cx : metric(SM_CXBORDER);
	car.ht = cy ? cy : metric(SM_CYBORDER);
	w->q->in->caret = w;
	return TRUE;
}
EXPORT WINBOOL WINAPI DestroyCaret(void)
{
	struct queue *q = queue_get();
	if (!car.h || !q->in->caret) return fail(ERROR_ACCESS_DENIED);
	caret_draw(FALSE);
	timer_kill(car.h, CARET_TIMER, TRUE);
	car.h = NULL;
	car.drawn = FALSE;
	q->in->caret = NULL;
	return TRUE;
}
EXPORT WINBOOL WINAPI ShowCaret(HWND h)
{
	if (!car.h || (h && h != car.h)) return fail(ERROR_ACCESS_DENIED);
	if (car.hidden > 0 && !--car.hidden) caret_start();
	return TRUE;
}
EXPORT WINBOOL WINAPI HideCaret(HWND h)
{
	if (!car.h || (h && h != car.h)) return fail(ERROR_ACCESS_DENIED);
	if (!car.hidden++) { caret_draw(FALSE); timer_kill(car.h, CARET_TIMER, TRUE); }
	return TRUE;
}
EXPORT WINBOOL WINAPI SetCaretPos(int x, int y)
{
	if (!car.h) return fail(ERROR_ACCESS_DENIED);
	if (x == car.x && y == car.y) return TRUE;
	caret_draw(FALSE);
	car.x = x;
	car.y = y;
	if (!car.hidden) caret_start();
	return TRUE;
}
EXPORT WINBOOL WINAPI GetCaretPos(LPPOINT p) { if (!p) return FALSE; *p = (POINT){ car.x, car.y }; return car.h != NULL; }
EXPORT UINT WINAPI GetCaretBlinkTime(void) { return car.blink; }
EXPORT WINBOOL WINAPI SetCaretBlinkTime(UINT ms) { car.blink = ms; if (car.h && !car.hidden) caret_start(); return TRUE; }

/* painting would mix with the turned pixels: off before, on after */
void caret_hide(void) { if (car.h && !car.hidden) caret_draw(FALSE); }
void caret_show(void) { if (car.h && !car.hidden && car.on) caret_draw(TRUE); }
/* before a window is painted anew, its caret is part of what is thrown away */
void caret_forget(struct wnd *w) { if (car.h == w->h) car.drawn = FALSE; }
RECT caret_rect(const struct wnd *w) { return car.h == w->h ? (RECT){ car.x, car.y, car.x + car.w, car.y + car.ht } : (RECT){ 0, 0, 0, 0 }; }
