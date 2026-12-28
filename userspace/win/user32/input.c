/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * input.c: the connection to the desktop. The input thread turns what the
 * desktop reports into raw events in the queue of the thread that owns the
 * window; hw_message makes messages of them when that thread asks for one.
 */
#include "user.h"
#include "names.h"

const rx_gui *drv;
BYTE keys_now[256];
POINT pointer_now;
HWND desk_focus, desk_asked;
DWORD desk_askedtime;
static DWORD lastinput;
static BOOL inside;                             /* the pointer is over a window of ours */
static int buttons;                             /* down now */
static int swapped;

/* ---- raw events into queues ----------------------------------------------------------------------------- */

void queue_input(struct queue *q, struct hw *e)
{
	DWORD bits = QS_MOUSEBUTTON | QS_SENDMESSAGE;
	switch (e->kind) {
	case HW_KEY: case HW_TEXT: case HW_KEYMAP: bits = QS_KEY; break;
	case HW_MOTION: bits = QS_MOUSEMOVE; break;
	case HW_BUTTON: case HW_WHEEL: bits = QS_MOUSEBUTTON; break;
	case HW_RAW: bits = QS_RAWINPUT; break;
	case HW_HOTKEY: bits = QS_HOTKEY; break;
	}
	user_lock();
	if (q->gone || !q->tid) { user_unlock(); hw_free(e); return; }
	/* only the last place of a row of movements counts */
	if ((e->kind == HW_MOTION || e->kind == HW_PLACED) && q->hw) {
		struct hw *l = q->hw;
		while (l->next) l = l->next;
		if (l->kind == e->kind && l->top == e->top && !l->llseen) {
			if (e->kind == HW_PLACED) e->b |= l->b;
			struct hw *next = l->next;
			*l = *e;
			l->next = next;
			mem_put(e);
			queue_wake(q, bits);
			user_unlock();
			return;
		}
	}
	e->next = NULL;
	*q->hwend = e;
	q->hwend = &e->next;
	queue_wake(q, bits);
	user_unlock();
}
static void hw_take(struct queue *q, struct hw *e)
{
	user_lock();
	for (struct hw **p = &q->hw; *p; p = &(*p)->next) if (*p == e) { *p = e->next; if (!e->next) q->hwend = p; break; }
	user_unlock();
}
static BOOL hw_there(const struct queue *q, const struct hw *e)
{
	const struct hw *i;
	user_lock();
	for (i = q->hw; i && i != e; i = i->next) ;
	user_unlock();
	return i != NULL;
}

static struct hw *hw_new(int kind, HWND top)
{
	struct hw *e = mem_get(sizeof *e);
	if (e) { e->kind = kind; e->top = top; e->time = now(); e->pt = pointer_now; }
	return e;
}

/* ---- keys and buttons as they are at this moment -------------------------------------------------------------- */

static void now_set(UINT vk, BOOL on)
{
	if (on) { if (!(keys_now[vk] & 0x80)) keys_now[vk] ^= 2; keys_now[vk] |= 0x81; } else keys_now[vk] &= 0x7f;
}
static UINT both_of(UINT vk) { return vk == VK_LSHIFT || vk == VK_RSHIFT ? VK_SHIFT : vk == VK_LCONTROL || vk == VK_RCONTROL ? VK_CONTROL : vk == VK_LMENU || vk == VK_RMENU ? VK_MENU : 0; }
static void now_key(UINT vk, BOOL on)
{
	now_set(vk, on);
	UINT b = both_of(vk);
	if (b) now_set(b, on || (keys_now[b == VK_SHIFT ? VK_LSHIFT : b == VK_CONTROL ? VK_LCONTROL : VK_LMENU] & 0x80) || (keys_now[b == VK_SHIFT ? VK_RSHIFT : b == VK_CONTROL ? VK_RCONTROL : VK_RMENU] & 0x80));
}
static const BYTE button_vk[6] = { 0, VK_LBUTTON, VK_RBUTTON, VK_MBUTTON, VK_XBUTTON1, VK_XBUTTON2 };

EXPORT SHORT WINAPI GetAsyncKeyState(int vk)
{
	if (vk < 0 || vk > 255) return 0;
	if (!drv) desk_open();
	BYTE v = keys_now[vk];
	keys_now[vk] &= 0xfe;
	return (SHORT)((v & 0x80 ? 0x8000 : 0) | (v & 1));
}

/* keys that were held when the keyboard went elsewhere come up there: nobody tells us */
static void release_all(struct queue *q)
{
	for (int vk = 1; vk < 256; vk++) {
		if (vk <= VK_XBUTTON2 && vk != VK_CANCEL) continue;
		keys_now[vk] &= 0x7f;
		if (q) q->in->keys[vk] &= 0x7f;
	}
}

/* ---- the input thread --------------------------------------------------------------------------------------------- */

static DWORD blurat;

static void key_event(const rx_event *v)
{
	UINT scan, vk;
	BOOL ext, alt = keys_now[VK_LMENU] & 0x80 || keys_now[VK_RMENU] & 0x80;
	key_info(v->a, &scan, &vk, &ext);
	if (!vk) return;
	struct wnd *w = foreground ? foreground : wnd_peek((HWND)(ULONG_PTR)v->cookie);
	/* right Alt of a layout that needs it for characters comes with a left Ctrl, as Windows does */
	BOOL gr = vk == VK_RMENU && layout_altgr();
	for (int i = gr && v->b ? 0 : 1; i < (gr && !v->b ? 3 : 2); i++) {
		UINT k = i == 1 ? vk : VK_LCONTROL, s = i == 1 ? scan : 0x21d;
		struct hw *e = hw_new(HW_KEY, HND(w));
		if (!e) return;
		e->a = (int)k;
		e->b = (int)(s & 0xff);
		e->flags = (ext && i == 1 ? LLKHF_EXTENDED : 0) | (v->b ? 0 : LLKHF_UP) | (alt ? LLKHF_ALTDOWN : 0);
		if (k == VK_NUMLOCK) e->flags |= LLKHF_EXTENDED;
		now_key(k, v->b != 0);
		raw_send(TRUE, e);
		if (w && !raw_nolegacy(TRUE)) queue_input(w->q, e); else hw_free(e);
	}
}

/* who hears of the mouse: the window that caught it, else the one under it */
static void mouse_event_of(const rx_event *v, int kind)
{
	struct wnd *w = capture_of();
	if (!w) w = wnd_peek((HWND)(ULONG_PTR)v->cookie);
	pointer_now = (POINT){ v->x, v->y };
	inside = TRUE;
	struct hw *e = hw_new(kind, (HWND)(ULONG_PTR)v->cookie);
	if (!e) return;
	e->a = v->a;
	e->b = v->b;
	if (kind == HW_BUTTON) {
		if (swapped && v->a <= 2) e->a = 3 - v->a;
		now_set(button_vk[v->a], v->b);
		buttons = v->b ? buttons | 1 << v->a : buttons & ~(1 << v->a);
	}
	if (w && !raw_nolegacy(FALSE)) queue_input(w->q, e); else hw_free(e);
}

static void event(rx_event *v)
{
	HWND h = (HWND)(ULONG_PTR)v->cookie;
	struct wnd *w = v->cookie ? wnd_peek(h) : NULL;
	struct hw *e;
	if (v->type != RXE_EXPOSE && v->type != RXE_WOKEN && v->type != RXE_PLACED) lastinput = now();
	switch (v->type) {
	case RXE_KEY: key_event(v); break;
	case RXE_ENTER: case RXE_MOTION: mouse_event_of(v, HW_MOTION); break;
	case RXE_BUTTON: mouse_event_of(v, HW_BUTTON); break;
	case RXE_WHEEL: mouse_event_of(v, HW_WHEEL); break;
	case RXE_LEAVE:
		pointer_now = (POINT){ v->x, v->y };
		inside = FALSE;
		if (w && (e = hw_new(HW_LEAVE, h))) queue_input(w->q, e);
		break;
	case RXE_FOCUS:
		if (v->a) {
			desk_focus = h;
			blurat = 0;
			if (desk_asked == h) desk_asked = NULL;
			if (w && (e = hw_new(HW_FOCUS, h))) queue_input(w->q, e);
		} else if (desk_focus == h) {
			/* often another window of ours follows at once: then the program stays active */
			desk_focus = NULL;
			blurat = now() + 30;
			if (!blurat) blurat = 1;
		}
		break;
	case RXE_CLOSE:
		if (!w) break;
		if (w->style & WS_DISABLED) { struct wnd *p = popup_of(w); if (p != w && p->top && p->top->native) drv->activate(p->top->native); drv->beep(); }
		else queue_post(w->q, h, WM_SYSCOMMAND, SC_CLOSE, MAKELPARAM(pointer_now.x, pointer_now.y));
		break;
	case RXE_PLACED:
		if (!w || !(e = hw_new(HW_PLACED, h))) break;
		e->r = (RECT){ v->r.left, v->r.top, v->r.right, v->r.bottom };
		e->a = v->a;
		e->b = v->b;
		queue_input(w->q, e);
		break;
	case RXE_EXPOSE:
		if (w && w->top) {
			RECT r = { v->r.left, v->r.top, v->r.right, v->r.bottom };
			user_lock();
			rc_or(&w->top->damage, &r);
			present(w->top);
			user_unlock();
		}
		break;
	case RXE_RAWMOTION: case RXE_RAWBUTTON: case RXE_RAWWHEEL:
		if ((e = hw_new(v->type == RXE_RAWMOTION ? HW_MOTION : v->type == RXE_RAWBUTTON ? HW_BUTTON : HW_WHEEL, NULL))) { e->a = v->a; e->b = v->b; e->pt = (POINT){ v->x, v->y }; raw_send(FALSE, e); hw_free(e); }
		break;
	case RXE_MONITORS: screen_changed(TRUE); break;
	case RXE_KEYMAP:
		keymap_load();
		if (foreground && (e = hw_new(HW_KEYMAP, foreground->h))) queue_input(foreground->q, e);
		break;
	case RXE_TEXT:
		w = foreground ? foreground : w;
		if (w && v->text && (e = hw_new(HW_TEXT, h))) { e->text = wide_of(CP_UTF8, v->text, -1); queue_input(w->q, e); }
		break;
	case RXE_CLIPLOST: clip_lost(); break;
	case RXE_CLIPASK: clip_ask(v->a, v->text ? v->text : ""); break;
	case RXE_DROP:
		if (w && v->text && (e = hw_new(HW_DROP, h))) { e->pt = (POINT){ v->x, v->y }; e->text = wide_of(CP_UTF8, v->text, -1); queue_input(w->q, e); }
		break;
	case RXE_WOKEN: if (w && w->top) { user_lock(); present(w->top); user_unlock(); } break;
	case RXE_GONE: ExitProcess(1); break;                           /* the desktop has ended */
	}
	if (v->text) drv->release(v->text);
}

static DWORD WINAPI input_thread(LPVOID p)
{
	static rx_event ev[64];
	DWORD ms = INFINITE;
	UNUSED(p);
	for (;;) {
		int n = drv->wait(ev, COUNT(ev), ms == INFINITE ? -1 : (int)ms);
		for (int i = 0; i < n; i++) event(&ev[i]);
		ms = present_late();
		if (blurat) {
			int left = (int)(blurat - now());
			if (left <= 0) {
				struct wnd *f = foreground;
				struct hw *e = f ? hw_new(HW_BLUR, f->h) : NULL;
				blurat = 0;
				if (e) queue_input(f->q, e);
			} else ms = min(ms, (DWORD)left);
		}
	}
	return 0;
}

/* connects to the desktop. Without one the program runs, only nobody sees it */
BOOL desk_open(void)
{
	static LONG state;                      /* 1 at work, 2 done */
	static DWORD worker;
	static SRWLOCK once = SRWLOCK_INIT;
	if (drv || state == 2 || worker == GetCurrentThreadId()) return drv != NULL;
	AcquireSRWLockExclusive(&once);
	if (state) { ReleaseSRWLockExclusive(&once); return drv != NULL; }
	worker = GetCurrentThreadId();
	state = 1;
	const char *want = RtxUnixEnv("RXWIN_GUI"), *x = RtxUnixEnv("DISPLAY"), *wl = RtxUnixEnv("WAYLAND_DISPLAY");
	const char *try[2] = { NULL, NULL };
	if (want && *want) { if (!strcmp(want, "x11")) try[0] = "win_x11.so"; else if (!strcmp(want, "wayland")) try[0] = "win_wl.so"; }
	else { if (x && *x) try[0] = "win_x11.so"; if (wl && *wl) try[1] = "win_wl.so"; }
	WCHAR name[MAX_PATH];
	GetModuleFileNameW(NULL, name, COUNT(name));
	WCHAR *b = wcsrchr(name, '\\'), *dot = wcsrchr(name, '.');
	b = b ? b + 1 : name;
	if (dot && dot > b) *dot = 0;
	AUTOFREE char *id = ansi_of(CP_UTF8, b, -1);
	const rx_gui *d = NULL;
	for (int i = 0; i < 2 && !d; i++) {
		if (!try[i]) continue;
		void *lib = RtxUnixOpen(try[i]);
		rx_gui_driver_fn f = NULL;
		if (lib) UNIXSYM(lib, f, RX_GUI_SYMBOL);
		d = f ? f() : NULL;
		if (d && (d->size != sizeof *d || d->open(id))) d = NULL;
	}
	if (d) {
		int px, py;
		uint32_t leds = 0;
		drv = d;
		d->leds(&leds);
		if (leds & 1) keys_now[VK_CAPITAL] |= 2;
		if (leds & 2) keys_now[VK_NUMLOCK] |= 2;
		if (leds & 4) keys_now[VK_SCROLL] |= 2;
		d->pointer(&px, &py, NULL);
		pointer_now = (POINT){ px, py };
		keymap_load();
		screen_changed(FALSE);
		HANDLE t = CreateThread(NULL, 0x40000, input_thread, NULL, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
		if (t) CloseHandle(t);
	} else {
		if (RtxTrace()) RtxLog("user32: no desktop to show windows on\n");
		screen_changed(FALSE);
	}
	state = 2;
	worker = 0;
	ReleaseSRWLockExclusive(&once);
	return drv != NULL;
}

/* ---- keys as messages ----------------------------------------------------------------------------------------------- */

static void keys_set(struct input *in, UINT vk, BOOL on)
{
	if (on) { if (!(in->keys[vk] & 0x80)) in->keys[vk] ^= 1; in->keys[vk] |= 0x80; } else in->keys[vk] &= 0x7f;
}
static void keys_put(struct input *in, UINT vk, BOOL on)
{
	keys_set(in, vk, on);
	UINT b = both_of(vk);
	if (b) keys_set(in, b, on || in->keys[b == VK_SHIFT ? VK_LSHIFT : b == VK_CONTROL ? VK_LCONTROL : VK_LMENU] & 0x80 || in->keys[b == VK_SHIFT ? VK_RSHIFT : b == VK_CONTROL ? VK_RCONTROL : VK_RMENU] & 0x80);
}

static int key_message(struct queue *q, struct hw *e, MSG *m, HWND filter, UINT first, UINT last, BOOL remove)
{
	struct input *in = q->in;
	UINT vk = (UINT)e->a, both = both_of(vk);
	BOOL up = e->flags & LLKHF_UP, menu = both == VK_MENU, ctrl = in->keys[VK_CONTROL] & 0x80, alt = in->keys[VK_MENU] & 0x80;
	struct wnd *to = in->focus ? in->focus : in->active;
	/* with Alt held, F10, or without a window that has the focus it is a "system" key */
	BOOL sys = !in->focus || ((alt || (menu && !up)) && !ctrl) || (vk == VK_F10 && !ctrl);
	if (menu && up) sys = in->altalone && !ctrl;
	UINT msg = up ? (sys ? WM_SYSKEYUP : WM_KEYUP) : sys ? WM_SYSKEYDOWN : WM_KEYDOWN;
	if (to && (!in_range(msg, first, last) || !for_window(filter, to->h))) return 2;
	if (!e->llseen) {
		e->llseen = TRUE;
		if (hook_any(WH_KEYBOARD_LL)) {
			KBDLLHOOKSTRUCT k = { vk, (DWORD)e->b, e->flags, e->time, e->extra };
			LRESULT r = hook_call(WH_KEYBOARD_LL, HC_ACTION, up ? (alt ? WM_SYSKEYUP : WM_KEYUP) : alt || menu ? WM_SYSKEYDOWN : WM_KEYDOWN, (LPARAM)&k, FALSE);
			if (!hw_there(q, e)) return 0;
			if (r) { hw_take(q, e); hw_free(e); return 0; }
		}
	}
	BOOL was = in->keys[vk] & 0x80;
	LPARAM lp = 1 | (LPARAM)(e->b & 0xff) << 16 | (e->flags & LLKHF_EXTENDED ? 1 << 24 : 0) | (alt || (menu && !up) ? 1 << 29 : 0) | (was || up ? 1 << 30 : 0) | (up ? (LPARAM)(LONG)0x80000000 : 0);
	lp = (LPARAM)(ULONG_PTR)(DWORD)lp;
	if (menu && up && !(sys && in->altalone)) lp &= ~(LPARAM)(1 << 29);
	*m = (MSG){ HND(to), msg, both ? both : vk, lp, e->time, e->pt };
	if (hook_any(WH_KEYBOARD)) {
		BOOL eat = hook_call(WH_KEYBOARD, remove ? HC_ACTION : HC_NOREMOVE, m->wParam, lp, FALSE) != 0;
		if (!hw_there(q, e)) return 0;
		if (eat) { hw_take(q, e); if (remove) keys_put(in, vk, !up); hw_free(e); return 0; }
	}
	if (!remove && to) return 1;
	hw_take(q, e);
	q->extra = (LPARAM)e->extra;
	keys_put(in, vk, !up);
	if (menu && !up) { if (!was) in->altalone = TRUE; } else if (!up) in->altalone = FALSE;
	hw_free(e);
	/* print screen only reports that it came up */
	if (!to || (vk == VK_SNAPSHOT && !up)) return 0;
	if (!up && !was && hotkey_check(q, vk)) return 0;
	return 1;
}

/* ---- the mouse as messages --------------------------------------------------------------------------------------------- */

static WPARAM mk_of(const struct input *in)
{
	return (in->keys[VK_LBUTTON] & 0x80 ? MK_LBUTTON : 0) | (in->keys[VK_RBUTTON] & 0x80 ? MK_RBUTTON : 0) | (in->keys[VK_MBUTTON] & 0x80 ? MK_MBUTTON : 0) | (in->keys[VK_XBUTTON1] & 0x80 ? MK_XBUTTON1 : 0)
		| (in->keys[VK_XBUTTON2] & 0x80 ? MK_XBUTTON2 : 0) | (in->keys[VK_SHIFT] & 0x80 ? MK_SHIFT : 0) | (in->keys[VK_CONTROL] & 0x80 ? MK_CONTROL : 0);
}

/* the window of this thread under the pointer, asking those on the way whether they are there at all */
static struct wnd *under(struct queue *q, struct wnd *top, POINT p, int *ht)
{
	struct wnd *w = wnd_from_point(top, p, FALSE);
	*ht = HTCLIENT;
	while (w && w->q == q) {
		HWND h = w->h;
		*ht = (int)send(w, WM_NCHITTEST, 0, MAKELPARAM(p.x, p.y));
		if (!wnd_peek(h)) return NULL;
		if (*ht != HTTRANSPARENT) return w;
		w = wnd_below(w, p);
	}
	return w;
}

static int mouse_message(struct queue *q, struct hw *e, MSG *m, HWND filter, UINT first, UINT last, BOOL remove)
{
	struct input *in = q->in;
	int ht = HTCLIENT;
	/* nothing of the mouse wanted: do not even look what is under it */
	if ((first || last) && !(first <= WM_MOUSELAST && last >= WM_MOUSEFIRST) && !(first <= WM_NCXBUTTONDBLCLK && last >= WM_NCMOUSEMOVE)) return 2;
	if (!e->llseen) {
		e->llseen = TRUE;
		if (hook_any(WH_MOUSE_LL)) {
			static const WORD down[6] = { 0, WM_LBUTTONDOWN, WM_RBUTTONDOWN, WM_MBUTTONDOWN, WM_XBUTTONDOWN, WM_XBUTTONDOWN };
			UINT msg = e->kind == HW_MOTION ? WM_MOUSEMOVE : e->kind == HW_WHEEL ? (e->b ? WM_MOUSEHWHEEL : WM_MOUSEWHEEL) : (UINT)down[e->a] + !e->b;
			MSLLHOOKSTRUCT k = { e->pt, e->kind == HW_WHEEL ? (DWORD)e->a << 16 : e->kind == HW_BUTTON && e->a > 3 ? (DWORD)(e->a - 3) << 16 : 0, e->flags, e->time, e->extra };
			LRESULT r = hook_call(WH_MOUSE_LL, HC_ACTION, msg, (LPARAM)&k, FALSE);
			if (!hw_there(q, e)) return 0;
			if (r) { hw_take(q, e); hw_free(e); return 0; }
		}
	}
	struct wnd *w = in->capture, *top = wnd_peek(e->top);
	BOOL caught = w != NULL;
	if (!w) {
		if (!top) { hw_take(q, e); hw_free(e); return 0; }
		if (top->style & WS_DISABLED) {
			/* a modal window is in front of it */
			hw_take(q, e);
			if (e->kind == HW_BUTTON) {
				keys_put(in, button_vk[e->a], e->b);
				if (e->b) { struct wnd *p = popup_of(top); send(top, WM_SETCURSOR, (WPARAM)top->h, MAKELPARAM(HTERROR, WM_LBUTTONDOWN)); if (p != top) set_active(p, WA_CLICKACTIVE, TRUE); }
			} else send(top, WM_SETCURSOR, (WPARAM)top->h, MAKELPARAM(HTERROR, WM_MOUSEMOVE));
			hw_free(e);
			return 0;
		}
		w = under(q, top, e->pt, &ht);
		if (!hw_there(q, e)) return 0;
		if (w && w->q != q) {
			/* a child that another thread made */
			hw_take(q, e);
			queue_input(w->q, e);
			return 0;
		}
		/* the wheel goes to the window with the focus when the pointer is not over one of the active window */
		if (e->kind == HW_WHEEL && !w) w = in->focus;
	}
	if (!w) {
		hw_take(q, e);
		if (e->kind == HW_BUTTON) keys_put(in, button_vk[e->a], e->b);
		hw_free(e);
		return 0;
	}
	HWND h = w->h;
	BOOL nc = ht != HTCLIENT && !caught, dbl = FALSE;
	UINT msg;
	WPARAM wp = 0;
	POINT c = client_origin(w);
	LPARAM lp = nc || e->kind == HW_WHEEL ? MAKELPARAM(e->pt.x, e->pt.y) : MAKELPARAM(e->pt.x - c.x, e->pt.y - c.y);
	lp = (LPARAM)(ULONG_PTR)(DWORD)lp;
	switch (e->kind) {
	case HW_MOTION: msg = nc ? WM_NCMOUSEMOVE : WM_MOUSEMOVE; break;
	case HW_WHEEL: msg = e->b ? WM_MOUSEHWHEEL : WM_MOUSEWHEEL; nc = FALSE; break;
	default: {
		static const WORD down[6] = { 0, WM_LBUTTONDOWN, WM_RBUTTONDOWN, WM_MBUTTONDOWN, WM_XBUTTONDOWN, WM_XBUTTONDOWN };
		static const WORD ncdown[6] = { 0, WM_NCLBUTTONDOWN, WM_NCRBUTTONDOWN, WM_NCMBUTTONDOWN, WM_NCXBUTTONDOWN, WM_NCXBUTTONDOWN };
		msg = nc ? ncdown[e->a] : down[e->a];
		if (!e->b) msg++;
		else if ((nc || w->cls->style & CS_DBLCLKS) && in->clickmsg == msg && in->clickwnd == h && e->time - in->clicktime <= GetDoubleClickTime()
			&& abs(e->pt.x - in->clickpt.x) <= metric(SM_CXDOUBLECLK) / 2 && abs(e->pt.y - in->clickpt.y) <= metric(SM_CYDOUBLECLK) / 2) dbl = TRUE;
		if (dbl) msg += 2;
	}
	}
	if (!in_range(msg, first, last) || !for_window(filter, h)) return 2;
	/* the state of the buttons in the message includes this one */
	if (e->kind == HW_BUTTON && remove) keys_put(in, button_vk[e->a], e->b);
	if (nc) wp = (WPARAM)ht; else wp = mk_of(in);
	if (e->kind == HW_WHEEL) wp = MAKEWPARAM(wp, e->a);
	if (e->kind == HW_BUTTON && e->a > 3) wp = MAKEWPARAM(wp, e->a - 3);
	*m = (MSG){ h, msg, wp, lp, e->time, e->pt };
	if (hook_any(WH_MOUSE)) {
		MOUSEHOOKSTRUCTEX s = { { e->pt, h, (UINT)ht, e->extra }, HIWORD(wp) << 16 };
		BOOL eat = hook_call(WH_MOUSE, remove ? HC_ACTION : HC_NOREMOVE, msg, (LPARAM)&s, FALSE) != 0;
		if (!hw_there(q, e)) return 0;
		if (eat) { hw_take(q, e); hw_free(e); return 0; }
	}
	if (!remove) return 1;
	hw_take(q, e);
	struct hw v = *e;
	hw_free(e);
	q->extra = (LPARAM)v.extra;
	if (!caught) track_at(q, w, nc);
	if (v.kind == HW_BUTTON && v.b) {
		in->altalone = FALSE;
		if (dbl) in->clickmsg = 0; else { in->clickmsg = msg; in->clickwnd = h; in->clicktime = v.time; in->clickpt = v.pt; }
		if (!caught) {
			/* the window it is pressed in becomes active, unless it does not want to */
			struct wnd *t = top_of(w);
			for (struct wnd *p = w; p->style & WS_CHILD && p->parent && p->parent != desktop && !(p->ex & WS_EX_NOPARENTNOTIFY); p = p->parent) {
				POINT o = client_origin(p->parent);
				send(p->parent, WM_PARENTNOTIFY, MAKEWPARAM(msg, v.a > 3 ? v.a - 3 : 0), MAKELPARAM(v.pt.x - o.x, v.pt.y - o.y));
				if (!wnd_peek(h)) return 0;
			}
			if (t && t != in->active) {
				int a = (int)send(w, WM_MOUSEACTIVATE, (WPARAM)t->h, MAKELPARAM(ht, msg));
				if (!wnd_peek(h)) return 0;
				if ((a == MA_ACTIVATE || a == MA_ACTIVATEANDEAT || !a) && !(t->ex & WS_EX_NOACTIVATE)) { set_active(t, WA_CLICKACTIVE, TRUE); if (!wnd_peek(h)) return 0; }
				if (a == MA_ACTIVATEANDEAT || a == MA_NOACTIVATEANDEAT) return 0;
			}
		}
	}
	if (!caught && v.kind != HW_WHEEL) {
		if (top) ptr_enter(top);
		send(w, WM_SETCURSOR, (WPARAM)h, MAKELPARAM(ht, msg));
		if (!wnd_peek(h)) return 0;
	}
	return 1;
}

/* ---- what the desktop did ---------------------------------------------------------------------------------------------------- */

static void drop_files(struct queue *q, struct hw *e)
{
	struct wnd *t = wnd_peek(e->top), *w = t ? wnd_from_point(t, e->pt, FALSE) : NULL;
	UNUSED(q);
	while (w && !(w->ex & WS_EX_ACCEPTFILES)) w = w->style & WS_CHILD ? w->parent : NULL;
	if (!w || w == desktop) return;
	POINT o = client_origin(w);
	AUTOFREE char *uris = ansi_of(CP_UTF8, e->text, -1);
	HGLOBAL g = uris ? files_from_uris(uris, (POINT){ e->pt.x - o.x, e->pt.y - o.y }) : NULL;
	if (!g) return;
	queue_post(w->q, w->h, WM_DROPFILES, (WPARAM)g, 0);
}

int hw_message(struct queue *q, struct hw *e, MSG *m, HWND filter, UINT first, UINT last, BOOL remove)
{
	switch (e->kind) {
	case HW_KEY: return key_message(q, e, m, filter, first, last, remove);
	case HW_MOTION: case HW_BUTTON: case HW_WHEEL: return mouse_message(q, e, m, filter, first, last, remove);
	case HW_RAW: {
		struct wnd *w = wnd_peek(e->top);
		if (!w) w = q->in->focus;
		if (w && (!in_range(WM_INPUT, first, last) || !for_window(filter, w->h))) return 2;
		hw_take(q, e);
		if (w) { *m = (MSG){ w->h, WM_INPUT, foreground ? RIM_INPUT : RIM_INPUTSINK, raw_handle(e->raw), e->time, e->pt }; e->raw = NULL; }
		hw_free(e);
		return w ? 1 : 0;
	}
	case HW_HOTKEY:
		if (!in_range(WM_HOTKEY, first, last) || !for_window(filter, e->top)) return 2;
		*m = (MSG){ e->top, WM_HOTKEY, (WPARAM)e->a, (LPARAM)e->extra, e->time, e->pt };
		if (remove) { hw_take(q, e); hw_free(e); }
		return 1;
	}
	hw_take(q, e);
	struct wnd *w = wnd_peek(e->top);
	switch (e->kind) {
	case HW_FOCUS:
		/* old news, or on the way to another window we asked for */
		if (!w || desk_focus != e->top || (desk_asked && desk_asked != e->top && now() - desk_askedtime < 1000)) break;
		if (w->style & WS_DISABLED) { struct wnd *p = popup_of(w); if (p != w) set_active(p, WA_ACTIVE, TRUE); break; }
		set_active(w, buttons ? WA_CLICKACTIVE : WA_ACTIVE, FALSE);
		break;
	case HW_BLUR: if (!desk_focus && !(desk_asked && now() - desk_askedtime < 1000)) { release_all(q); app_blur(q); } break;
	case HW_PLACED: if (w && w->top) pos_changed_by_desktop(w, &e->r, e->a, e->b); break;
	case HW_LEAVE: if (!inside) track_leave(q); break;
	case HW_TEXT:
		w = q->in->focus;
		for (const WCHAR *s = e->text; w && s && *s; s++) queue_post(q, w->h, WM_CHAR, *s, 1);
		break;
	case HW_DROP: drop_files(q, e); break;
	case HW_KEYMAP: keymap_told(q); break;
	}
	hw_free(e);
	return 0;
}

void input_idle(struct queue *q) { UNUSED(q); ptr_capture_sync(); }

/* ---- where the pointer is, leaving and hovering -------------------------------------------------------------------------------------- */

EXPORT WINBOOL WINAPI GetCursorPos(LPPOINT p)
{
	if (!p) return fail(ERROR_NOACCESS);
	if (!drv) desk_open();
	/* over our own windows every movement is reported; elsewhere somebody has to be asked */
	static DWORD asked;
	if (drv && !inside && now() != asked) { int x, y; drv->pointer(&x, &y, NULL); asked = now(); if (!inside) pointer_now = (POINT){ x, y }; }
	*p = pointer_now;
	return TRUE;
}
EXPORT WINBOOL WINAPI GetPhysicalCursorPos(LPPOINT p) { return GetCursorPos(p); }
EXPORT WINBOOL WINAPI SetCursorPos(int x, int y)
{
	if (!drv && !desk_open()) { pointer_now = (POINT){ x, y }; return TRUE; }
	RECT s = screen_rect(), c;
	if (GetClipCursor(&c)) rc_and(&s, &s, &c);
	x = max((int)s.left, min(x, (int)s.right - 1));
	y = max((int)s.top, min(y, (int)s.bottom - 1));
	drv->warp(x, y);
	pointer_now = (POINT){ x, y };
	return TRUE;
}
EXPORT WINBOOL WINAPI SetPhysicalCursorPos(int x, int y) { return SetCursorPos(x, y); }

void track_leave(struct queue *q)
{
	if (q->leave) queue_post(q, q->leave, q->leavenc ? WM_NCMOUSELEAVE : WM_MOUSELEAVE, 0, 0);
	q->leave = NULL;
	if (q->hover) { timer_kill(q->hover, 0xfff6, TRUE); q->hover = NULL; }
	q->under = NULL;
}
void track_at(struct queue *q, struct wnd *w, BOOL nc)
{
	if (q->leave && (q->leave != w->h || q->leavenc != nc)) { queue_post(q, q->leave, q->leavenc ? WM_NCMOUSELEAVE : WM_MOUSELEAVE, 0, 0); q->leave = NULL; }
	if (q->hover && q->hover != w->h) { timer_kill(q->hover, 0xfff6, TRUE); q->hover = NULL; }
	q->under = w->h;
}
static void CALLBACK hover_tick(HWND h, UINT m, UINT_PTR id, DWORD t)
{
	struct queue *q = queue_get();
	struct wnd *w = wnd_peek(h);
	UNUSED(m); UNUSED(t);
	if (!w || q->hover != h) { timer_kill(h, id, TRUE); return; }
	POINT p = pointer_now;
	if (abs(p.x - q->hoverpt.x) > metric(SM_CXDOUBLECLK) / 2 || abs(p.y - q->hoverpt.y) > metric(SM_CYDOUBLECLK) / 2) { q->hoverpt = p; return; }
	timer_kill(h, id, TRUE);
	q->hover = NULL;
	POINT o = client_origin(w);
	queue_post(q, h, WM_MOUSEHOVER, mk_of(q->in), MAKELPARAM(p.x - o.x, p.y - o.y));
}
EXPORT WINBOOL WINAPI TrackMouseEvent(LPTRACKMOUSEEVENT t)
{
	struct queue *q = queue_get();
	if (!t || t->cbSize != sizeof *t) return fail(ERROR_INVALID_PARAMETER);
	if (t->dwFlags & TME_QUERY) {
		*t = (TRACKMOUSEEVENT){ sizeof *t, (q->leave ? TME_LEAVE | (q->leavenc ? TME_NONCLIENT : 0) : 0) | (q->hover ? TME_HOVER : 0), q->leave ? q->leave : q->hover, q->hovertime };
		return TRUE;
	}
	struct wnd *w = wnd_get(t->hwndTrack);
	if (!w) return FALSE;
	if (t->dwFlags & TME_CANCEL) {
		if (t->dwFlags & TME_LEAVE && q->leave == w->h) q->leave = NULL;
		if (t->dwFlags & TME_HOVER && q->hover == w->h) { timer_kill(w->h, 0xfff6, TRUE); q->hover = NULL; }
		return TRUE;
	}
	BOOL over = inside && wnd_from_point(desktop, pointer_now, FALSE) == w;
	if (t->dwFlags & TME_LEAVE) {
		BOOL nc = (t->dwFlags & TME_NONCLIENT) != 0;
		if (!over) queue_post(q, w->h, nc ? WM_NCMOUSELEAVE : WM_MOUSELEAVE, 0, 0); else { q->leave = w->h; q->leavenc = nc; }
	}
	if (t->dwFlags & TME_HOVER && over) {
		q->hover = w->h;
		q->hovertime = t->dwHoverTime && t->dwHoverTime != HOVER_DEFAULT ? t->dwHoverTime : 400;
		q->hoverpt = pointer_now;
		timer_set(w->h, 0xfff6, q->hovertime, hover_tick, TRUE);
	}
	return TRUE;
}

EXPORT WINBOOL WINAPI DragDetect(HWND h, POINT p)
{
	MSG m;
	RECT r = { p.x - metric(SM_CXDRAG), p.y - metric(SM_CYDRAG), p.x + metric(SM_CXDRAG), p.y + metric(SM_CYDRAG) };
	SetCapture(h);
	for (;;) {
		while (peek(&m, NULL, 0, 0, PM_REMOVE)) {
			if (m.message == WM_LBUTTONUP) { ReleaseCapture(); return FALSE; }
			if (m.message == WM_MOUSEMOVE && !rc_has(&r, m.pt)) { ReleaseCapture(); return TRUE; }
			if (m.message == WM_KEYDOWN && m.wParam == VK_ESCAPE) { ReleaseCapture(); return FALSE; }
			if (m.message == WM_QUIT) { PostQuitMessage((int)m.wParam); ReleaseCapture(); return FALSE; }
			if (m.message < WM_MOUSEFIRST || m.message > WM_MOUSELAST) DispatchMessageW(&m);
		}
		msg_loop_wait();
	}
}
EXPORT int WINAPI GetMouseMovePointsEx(UINT n, LPMOUSEMOVEPOINT in, LPMOUSEMOVEPOINT out, int k, DWORD res)
{
	UNUSED(in); UNUSED(res);
	if (n != sizeof *out || k < 1 || !out) { SetLastError(ERROR_INVALID_PARAMETER); return -1; }
	*out = (MOUSEMOVEPOINT){ pointer_now.x & 0xffff, pointer_now.y & 0xffff, lastinput, 0 };
	return 1;
}
EXPORT WINBOOL WINAPI GetLastInputInfo(PLASTINPUTINFO o) { if (!o || o->cbSize != sizeof *o) return fail(ERROR_INVALID_PARAMETER); o->dwTime = lastinput; return TRUE; }
EXPORT WINBOOL WINAPI SwapMouseButton(WINBOOL s) { BOOL was = swapped; swapped = s != 0; return was; }
EXPORT WINBOOL WINAPI BlockInput(WINBOOL b) { UNUSED(b); return TRUE; }

/* ---- input made by programs --------------------------------------------------------------------------------------------------------------- */

static void send_key(const KEYBDINPUT *k)
{
	struct wnd *w = foreground ? foreground : wnd_peek(desk_focus);
	struct hw *e = hw_new(HW_KEY, HND(w));
	if (!e) return;
	UINT vk = k->wVk, scan = k->wScan;
	BOOL ext = k->dwFlags & KEYEVENTF_EXTENDEDKEY, up = k->dwFlags & KEYEVENTF_KEYUP;
	if (k->dwFlags & KEYEVENTF_UNICODE) {
		/* a character without a key: TranslateMessage makes WM_CHAR of VK_PACKET */
		vk = VK_PACKET;
		e->extra = k->dwExtraInfo;
		if (!up && w) { e->kind = HW_TEXT; e->text = mem_get(4); if (e->text) e->text[0] = (WCHAR)scan; queue_input(w->q, e); } else hw_free(e);
		return;
	}
	if (k->dwFlags & KEYEVENTF_SCANCODE) { vk = vk_of_scan(scan & 0xff, ext); ext |= (scan & 0xff00) == 0xe000; }
	else if (!scan) scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
	if (vk == VK_SHIFT) vk = (scan & 0xff) == 0x36 ? VK_RSHIFT : VK_LSHIFT;
	else if (vk == VK_CONTROL) vk = ext ? VK_RCONTROL : VK_LCONTROL;
	else if (vk == VK_MENU) vk = ext ? VK_RMENU : VK_LMENU;
	e->a = (int)vk;
	e->b = (int)(scan & 0xff);
	e->flags = LLKHF_INJECTED | (ext ? LLKHF_EXTENDED : 0) | (up ? LLKHF_UP : 0);
	e->time = k->time ? k->time : now();
	e->extra = k->dwExtraInfo;
	now_key(vk, !up);
	if (w) queue_input(w->q, e); else hw_free(e);
}
static void send_mouse(const MOUSEINPUT *i)
{
	static const struct { DWORD flag; int b, down; } bt[] = { { MOUSEEVENTF_LEFTDOWN, 1, 1 }, { MOUSEEVENTF_LEFTUP, 1, 0 }, { MOUSEEVENTF_RIGHTDOWN, 2, 1 }, { MOUSEEVENTF_RIGHTUP, 2, 0 }, { MOUSEEVENTF_MIDDLEDOWN, 3, 1 }, { MOUSEEVENTF_MIDDLEUP, 3, 0 } };
	POINT p = pointer_now;
	if (i->dwFlags & MOUSEEVENTF_MOVE) {
		if (i->dwFlags & MOUSEEVENTF_ABSOLUTE) {
			RECT s = i->dwFlags & MOUSEEVENTF_VIRTUALDESK ? screen_rect() : first_monitor(FALSE);
			p.x = s.left + (int)((LONGLONG)i->dx * rc_w(&s) / 65536);
			p.y = s.top + (int)((LONGLONG)i->dy * rc_h(&s) / 65536);
		} else { p.x += i->dx; p.y += i->dy; }
		SetCursorPos(p.x, p.y);
	}
	struct wnd *c = capture_of(), *w = wnd_from_point(desktop, p, TRUE), *t = w ? top_of(w) : NULL;
	struct queue *q = c ? c->q : t ? t->q : NULL;
	if (!q) return;
	if (i->dwFlags & MOUSEEVENTF_MOVE) { struct hw *e = hw_new(HW_MOTION, HND(t)); if (e) { e->flags = LLMHF_INJECTED; e->extra = i->dwExtraInfo; queue_input(q, e); } }
	for (int k = 0; k < COUNT(bt) + 4; k++) {
		int b, down;
		if (k < COUNT(bt)) { if (!(i->dwFlags & bt[k].flag)) continue; b = bt[k].b; down = bt[k].down; }
		else {
			down = k < COUNT(bt) + 2;
			b = 4 + (k & 1);
			if (!(i->dwFlags & (down ? MOUSEEVENTF_XDOWN : MOUSEEVENTF_XUP)) || !(i->mouseData & (b == 4 ? XBUTTON1 : XBUTTON2))) continue;
		}
		struct hw *e = hw_new(HW_BUTTON, HND(t));
		if (!e) return;
		e->a = b;
		e->b = down;
		e->flags = LLMHF_INJECTED;
		e->extra = i->dwExtraInfo;
		now_set(button_vk[b], down);
		queue_input(q, e);
	}
	if (i->dwFlags & (MOUSEEVENTF_WHEEL | MOUSEEVENTF_HWHEEL)) {
		struct hw *e = hw_new(HW_WHEEL, HND(t));
		if (e) { e->a = (int)i->mouseData; e->b = !!(i->dwFlags & MOUSEEVENTF_HWHEEL); e->flags = LLMHF_INJECTED; e->extra = i->dwExtraInfo; queue_input(q, e); }
	}
}
EXPORT UINT WINAPI SendInput(UINT n, LPINPUT in, int size)
{
	if (size != sizeof *in || !in || !n) return fail(ERROR_INVALID_PARAMETER);
	if (!drv) desk_open();
	for (UINT i = 0; i < n; i++) if (in[i].type == INPUT_KEYBOARD) send_key(&in[i].ki); else if (in[i].type == INPUT_MOUSE) send_mouse(&in[i].mi);
	return n;
}
EXPORT VOID WINAPI keybd_event(BYTE vk, BYTE scan, DWORD f, ULONG_PTR x) { KEYBDINPUT k = { vk, scan, f, 0, x }; send_key(&k); }
EXPORT VOID WINAPI mouse_event(DWORD f, DWORD dx, DWORD dy, DWORD data, ULONG_PTR x) { MOUSEINPUT i = { (LONG)dx, (LONG)dy, data, f, 0, x }; send_mouse(&i); }

/* ---- keys that act anywhere in the program ---------------------------------------------------------------------------------------------------- */

static struct hotkey { struct hotkey *next; struct queue *q; HWND h; int id; UINT mods, vk; } *hotkeys;

EXPORT WINBOOL WINAPI RegisterHotKey(HWND h, int id, UINT mods, UINT vk)
{
	struct queue *q = queue_get();
	struct hotkey *k;
	if (h && !wnd_mine(h)) return FALSE;
	user_lock();
	for (k = hotkeys; k && !(k->mods == (mods & 15) && k->vk == vk); k = k->next) ;
	if (k) { user_unlock(); return fail(ERROR_HOTKEY_ALREADY_REGISTERED); }
	k = mem_get(sizeof *k);
	if (k) { *k = (struct hotkey){ hotkeys, q, h, id, mods & 15, vk }; hotkeys = k; }
	user_unlock();
	return k != NULL;
}
EXPORT WINBOOL WINAPI UnregisterHotKey(HWND h, int id)
{
	BOOL found = FALSE;
	user_lock();
	for (struct hotkey **p = &hotkeys; *p && !found;) if ((*p)->h == h && (*p)->id == id) { struct hotkey *k = *p; *p = k->next; mem_put(k); found = TRUE; } else p = &(*p)->next;
	user_unlock();
	return found ? TRUE : fail(ERROR_HOTKEY_NOT_REGISTERED);
}
BOOL hotkey_check(struct queue *q, UINT vk)
{
	if (!hotkeys) return FALSE;
	const BYTE *k = q->in->keys;
	UINT mods = (k[VK_MENU] & 0x80 ? MOD_ALT : 0) | (k[VK_CONTROL] & 0x80 ? MOD_CONTROL : 0) | (k[VK_SHIFT] & 0x80 ? MOD_SHIFT : 0) | (k[VK_LWIN] & 0x80 || k[VK_RWIN] & 0x80 ? MOD_WIN : 0);
	struct queue *to = NULL;
	struct hw *e = NULL;
	user_lock();
	for (const struct hotkey *h = hotkeys; h; h = h->next) if (h->vk == vk && h->mods == mods) { e = hw_new(HW_HOTKEY, h->h); if (e) { e->a = h->id; e->extra = (ULONG_PTR)MAKELPARAM(mods, vk); to = h->q; } break; }
	user_unlock();
	if (to) queue_input(to, e);
	return to != NULL;
}
