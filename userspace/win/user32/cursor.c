/* SPDX-License-Identifier: EUPL-1.2 */
/* cursor.c: the picture of the pointer, and raw input */
#include "user.h"
#include "names.h"

/* ---- the pointer --------------------------------------------------------------------------------------------- */

static HWND shown_in;                           /* top-level window the pointer is over */
static HCURSOR current;

/* the desktop's own picture for one of ours, made when it is first needed */
static uint64_t native_of(HCURSOR h)
{
	struct icon *i = h ? icon_get(h) : NULL;
	if (!i || !drv) return 0;
	for (const char *n = i->name; n && *n && !i->native;) {
		char one[64];
		int k = 0;
		for (; n[k] && n[k] != '|' && k < 63; k++) one[k] = n[k];
		one[k] = 0;
		i->native = drv->cursor_named(one);
		n += k + (n[k] == '|');
	}
	if (!i->native && i->px) i->native = drv->cursor(i->px, i->w, i->h, i->hx, i->hy);
	return i->native;
}
void cursor_apply(struct wnd *top, HCURSOR h)
{
	struct top *t = top ? top->top : NULL;
	if (!t || !t->native) return;
	uint64_t c = native_of(h);
	if (c == t->cursor && t->cursor) return;
	if (!c && t->cursor == ~0ull) return;
	t->cursor = c ? c : ~0ull;
	drv->cursor_set(t->native, c);
}
void ptr_enter(struct wnd *top) { shown_in = HND(top); }

static void cursor_update(struct queue *q)
{
	HCURSOR c = q->in->showcount >= 0 ? q->in->cursor : NULL;
	struct wnd *w = wnd_peek(shown_in), *cap = q->in->capture;
	current = c;
	if (w && w->q->in == q->in) cursor_apply(w, c);
	if (cap && (cap = top_of(cap)) && cap != w) cursor_apply(cap, c);
}
EXPORT HCURSOR WINAPI SetCursor(HCURSOR h)
{
	struct queue *q = queue_get();
	HCURSOR old = q->in->cursor;
	if (h && !icon_get(h)) return NULL;
	q->in->cursor = h;
	cursor_update(q);
	return old;
}
EXPORT HCURSOR WINAPI GetCursor(void) { struct queue *q = queue_get(); return q->in->cursor; }
EXPORT int WINAPI ShowCursor(WINBOOL on)
{
	struct queue *q = queue_get();
	q->in->showcount += on ? 1 : -1;
	/* windows it has not been over yet show the change, too */
	user_lock();
	for (struct wnd *w = desktop->child; w; w = w->next) if (w->q == q && w->top && w->top->native && (q->in->showcount == -1 || q->in->showcount == 0)) cursor_apply(w, q->in->showcount >= 0 ? q->in->cursor : NULL);
	user_unlock();
	cursor_update(q);
	return q->in->showcount;
}
EXPORT WINBOOL WINAPI GetCursorInfo(PCURSORINFO o)
{
	struct queue *q = queue_get();
	if (!o || o->cbSize != sizeof *o) return fail(ERROR_INVALID_PARAMETER);
	o->flags = q->in->showcount >= 0 ? CURSOR_SHOWING : 0;
	o->hCursor = current ? current : q->in->cursor;
	return GetCursorPos(&o->ptScreenPos);
}

/* ---- raw input: what a device reports, before anybody makes messages of it ------------------------------------------- */

static struct { HWND h; DWORD flags; BOOL on; } reg[2];         /* mouse, keyboard */
static struct { RAWINPUTDEVICE d[16]; int n; } others;           /* game controllers and so on: told apart by hid */
static RAWINPUT ring[1024];                     /* what WM_INPUT speaks of lives until 1024 later ones came */
static LONG ringat;
#define DEV_MOUSE ((HANDLE)(ULONG_PTR)0x10003)
#define DEV_KEYS  ((HANDLE)(ULONG_PTR)0x10005)

BOOL raw_nolegacy(BOOL key) { return reg[key].on && (reg[key].flags & RIDEV_NOLEGACY) == RIDEV_NOLEGACY && foreground; }
LRESULT raw_handle(RAWINPUT *r)
{
	LONG i = InterlockedIncrement(&ringat);
	ring[i & 1023] = *r;
	mem_put(r);
	return (LRESULT)(((ULONG_PTR)i & 0x3fffffff) << 1 | 0x40000001);
}
static RAWINPUT *raw_of(HRAWINPUT h)
{
	ULONG_PTR v = (ULONG_PTR)h;
	if (!(v & 1)) return NULL;
	LONG i = (LONG)(v >> 1 & 0x1fffffff);
	return ((ringat - i) & 0x1fffffff) < 1024 ? &ring[i & 1023] : NULL;
}

/* input thread: a copy for whoever asked for raw data. Keys come as the ordinary event, the mouse as relative movement */
void raw_send(BOOL key, const struct hw *e)
{
	if (!reg[key].on || (!foreground && !(reg[key].flags & (RIDEV_INPUTSINK | RIDEV_EXINPUTSINK)))) return;
	struct wnd *w = reg[key].h ? wnd_peek(reg[key].h) : foreground;
	RAWINPUT *r = w ? mem_get(sizeof *r) : NULL;
	struct hw *n = r ? mem_get(sizeof *n) : NULL;
	if (!n) { mem_put(r); return; }
	if (key) {
		BOOL up = e->flags & LLKHF_UP, alt = keys_now[VK_MENU] & 0x80;
		UINT vk = (UINT)e->a;
		r->header = (RAWINPUTHEADER){ RIM_TYPEKEYBOARD, sizeof(RAWINPUTHEADER) + sizeof(RAWKEYBOARD), DEV_KEYS, foreground ? RIM_INPUT : RIM_INPUTSINK };
		vk = vk == VK_LSHIFT || vk == VK_RSHIFT ? VK_SHIFT : vk == VK_LCONTROL || vk == VK_RCONTROL ? VK_CONTROL : vk == VK_LMENU || vk == VK_RMENU ? VK_MENU : vk;
		r->data.keyboard = (RAWKEYBOARD){ (USHORT)e->b, (USHORT)((up ? RI_KEY_BREAK : 0) | (e->flags & LLKHF_EXTENDED && vk != VK_NUMLOCK ? RI_KEY_E0 : 0)), 0, (USHORT)vk, up ? (alt ? WM_SYSKEYUP : WM_KEYUP) : alt ? WM_SYSKEYDOWN : WM_KEYDOWN, 0 };
	} else {
		RAWMOUSE *m = &r->data.mouse;
		r->header = (RAWINPUTHEADER){ RIM_TYPEMOUSE, sizeof(RAWINPUTHEADER) + sizeof(RAWMOUSE), DEV_MOUSE, foreground ? RIM_INPUT : RIM_INPUTSINK };
		if (e->kind == HW_MOTION) { m->lLastX = e->pt.x; m->lLastY = e->pt.y; }
		else if (e->kind == HW_BUTTON) {
			static const USHORT down[6] = { 0, RI_MOUSE_LEFT_BUTTON_DOWN, RI_MOUSE_RIGHT_BUTTON_DOWN, RI_MOUSE_MIDDLE_BUTTON_DOWN, RI_MOUSE_BUTTON_4_DOWN, RI_MOUSE_BUTTON_5_DOWN };
			m->usButtonFlags = (USHORT)(down[e->a] << !e->b);
		} else { m->usButtonFlags = e->b ? RI_MOUSE_HWHEEL : RI_MOUSE_WHEEL; m->usButtonData = (USHORT)e->a; }
	}
	*n = (struct hw){ .kind = HW_RAW, .top = reg[key].h, .time = e->time, .pt = pointer_now, .raw = r };
	queue_input(w->q, n);
}

EXPORT WINBOOL WINAPI RegisterRawInputDevices(PCRAWINPUTDEVICE d, UINT n, UINT size)
{
	if (!d || !n || size != sizeof *d) return fail(ERROR_INVALID_PARAMETER);
	if (!drv) desk_open();
	for (UINT i = 0; i < n; i++) {
		if (d[i].dwFlags & RIDEV_REMOVE && d[i].hwndTarget) return fail(ERROR_INVALID_PARAMETER);
		if (d[i].hwndTarget && !wnd_get(d[i].hwndTarget)) return FALSE;
	}
	for (UINT i = 0; i < n; i++) {
		int k = d[i].usUsagePage == 1 && d[i].usUsage == 2 ? 0 : d[i].usUsagePage == 1 && d[i].usUsage == 6 ? 1 : -1;
		BOOL on = !(d[i].dwFlags & RIDEV_REMOVE);
		if (k >= 0) {
			BOOL was = reg[k].on;
			reg[k].h = on ? d[i].hwndTarget : NULL;
			reg[k].flags = d[i].dwFlags;
			reg[k].on = on;
			if (!k && was != on && drv) drv->raw_input(on);
			continue;
		}
		int at = 0;
		while (at < others.n && (others.d[at].usUsagePage != d[i].usUsagePage || others.d[at].usUsage != d[i].usUsage)) at++;
		if (on && at < COUNT(others.d)) { others.d[at] = d[i]; if (at == others.n) others.n++; }
		else if (!on && at < others.n) others.d[at] = others.d[--others.n];
	}
	return TRUE;
}
EXPORT UINT WINAPI GetRegisteredRawInputDevices(PRAWINPUTDEVICE o, PUINT n, UINT size)
{
	if (size != sizeof *o || !n) { SetLastError(ERROR_INVALID_PARAMETER); return (UINT)-1; }
	UINT have = (UINT)(reg[0].on + reg[1].on + others.n), k = 0;
	if (!o || *n < have) { *n = have; if (!o) return 0; SetLastError(ERROR_INSUFFICIENT_BUFFER); return (UINT)-1; }
	for (int i = 0; i < 2; i++) if (reg[i].on) o[k++] = (RAWINPUTDEVICE){ 1, i ? 6 : 2, reg[i].flags, reg[i].h };
	for (int i = 0; i < others.n; i++) o[k++] = others.d[i];
	return k;
}
EXPORT UINT WINAPI GetRawInputData(HRAWINPUT h, UINT cmd, LPVOID o, PUINT size, UINT hs)
{
	const RAWINPUT *r = raw_of(h);
	if (!r || !size || hs != sizeof(RAWINPUTHEADER)) { SetLastError(r ? ERROR_INVALID_PARAMETER : ERROR_INVALID_HANDLE); return (UINT)-1; }
	UINT need = cmd == RID_HEADER ? sizeof(RAWINPUTHEADER) : r->header.dwSize;
	if (!o) { *size = need; return 0; }
	if (*size < need) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return (UINT)-1; }
	memcpy(o, r, need);
	return need;
}
EXPORT UINT WINAPI GetRawInputBuffer(PRAWINPUT o, PUINT size, UINT hs)
{
	struct queue *q = queue_get();
	UINT n = 0, used = 0;
	if (!size || hs != sizeof(RAWINPUTHEADER)) { SetLastError(ERROR_INVALID_PARAMETER); return (UINT)-1; }
	user_lock();
	if (!o) { *size = 0; for (const struct hw *e = q->hw; e; e = e->next) if (e->kind == HW_RAW) { *size = e->raw->header.dwSize; break; } user_unlock(); return 0; }
	for (struct hw **p = &q->hw; *p;) {
		struct hw *e = *p;
		if (e->kind != HW_RAW) { p = &e->next; continue; }
		UINT need = (e->raw->header.dwSize + 7) & ~7u;
		if (used + need > *size) break;
		memcpy((BYTE *)o + used, e->raw, e->raw->header.dwSize);
		used += need;
		n++;
		*p = e->next;
		if (!e->next) q->hwend = p;
		hw_free(e);
	}
	if (!q->hw) q->hwend = &q->hw;
	user_unlock();
	return n;
}
EXPORT UINT WINAPI GetRawInputDeviceList(PRAWINPUTDEVICELIST o, PUINT n, UINT size)
{
	if (!n || size != sizeof *o) { SetLastError(ERROR_INVALID_PARAMETER); return (UINT)-1; }
	if (!o) { *n = 2; return 0; }
	if (*n < 2) { *n = 2; SetLastError(ERROR_INSUFFICIENT_BUFFER); return (UINT)-1; }
	o[0] = (RAWINPUTDEVICELIST){ DEV_MOUSE, RIM_TYPEMOUSE };
	o[1] = (RAWINPUTDEVICELIST){ DEV_KEYS, RIM_TYPEKEYBOARD };
	return 2;
}
EXPORT UINT WINAPI GetRawInputDeviceInfoW(HANDLE d, UINT cmd, LPVOID o, PUINT size)
{
	static const WCHAR *const name[2] = { L"\\\\?\\HID#VID_0000&PID_0000&MI_00#0&0000&0&0000#{378de44c-56ef-11d1-bc8c-00a0c91405dd}", L"\\\\?\\HID#VID_0000&PID_0001&MI_00#0&0000&0&0000#{884b96c3-56ef-11d1-bc8c-00a0c91405dd}" };
	int k = d == DEV_MOUSE ? 0 : d == DEV_KEYS ? 1 : -1;
	if (k < 0 || !size) { SetLastError(k < 0 ? ERROR_INVALID_HANDLE : ERROR_INVALID_PARAMETER); return (UINT)-1; }
	switch (cmd) {
	case RIDI_DEVICENAME: {
		UINT n = (UINT)wcslen(name[k]) + 1;
		if (!o) { *size = n; return 0; }
		if (*size < n) { *size = n; SetLastError(ERROR_INSUFFICIENT_BUFFER); return (UINT)-1; }
		memcpy(o, name[k], n * 2);
		return n;
	}
	case RIDI_DEVICEINFO: {
		RID_DEVICE_INFO i = { .cbSize = sizeof i, .dwType = k ? RIM_TYPEKEYBOARD : RIM_TYPEMOUSE };
		if (!o) { *size = sizeof i; return 0; }
		if (*size < sizeof i) { *size = sizeof i; SetLastError(ERROR_INSUFFICIENT_BUFFER); return (UINT)-1; }
		if (k) i.keyboard = (RID_DEVICE_INFO_KEYBOARD){ 4, 0, 1, 12, 3, 105 }; else i.mouse = (RID_DEVICE_INFO_MOUSE){ 2, 5, 0, FALSE };
		memcpy(o, &i, sizeof i);
		return sizeof i;
	}
	case RIDI_PREPARSEDDATA: *size = 0; return 0;
	}
	SetLastError(ERROR_INVALID_PARAMETER);
	return (UINT)-1;
}
EXPORT UINT WINAPI GetRawInputDeviceInfoA(HANDLE d, UINT cmd, LPVOID o, PUINT size)
{
	WCHAR w[128];
	UINT n = COUNT(w);
	if (cmd != RIDI_DEVICENAME) return GetRawInputDeviceInfoW(d, cmd, o, size);
	UINT r = GetRawInputDeviceInfoW(d, cmd, w, &n);
	if (r == (UINT)-1 || !size) return (UINT)-1;
	if (!o) { *size = r; return 0; }
	if (*size < r) { *size = r; SetLastError(ERROR_INSUFFICIENT_BUFFER); return (UINT)-1; }
	for (UINT i = 0; i < r; i++) ((char *)o)[i] = (char)w[i];
	return r;
}
EXPORT LRESULT WINAPI DefRawInputProc(PRAWINPUT *p, INT n, UINT size) { UNUSED(p); UNUSED(n); return size == sizeof(RAWINPUTHEADER) ? 0 : -1; }
