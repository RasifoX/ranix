/* SPDX-License-Identifier: EUPL-1.2 */
/* query.c: what programs ask about windows, and the small things they set */
#include "user.h"
#include "names.h"

EXPORT WINBOOL WINAPI IsWindow(HWND h) { return wnd_peek(h) != NULL; }
EXPORT WINBOOL WINAPI IsWindowVisible(HWND h) { struct wnd *w = wnd_get(h); return w && wnd_visible(w); }
EXPORT WINBOOL WINAPI IsWindowEnabled(HWND h) { struct wnd *w = wnd_get(h); return w && !(w->style & WS_DISABLED); }
EXPORT WINBOOL WINAPI IsWindowUnicode(HWND h) { struct wnd *w = wnd_get(h); return w && !w->ansi; }
EXPORT WINBOOL WINAPI IsIconic(HWND h) { struct wnd *w = wnd_get(h); return w && w->style & WS_MINIMIZE; }
EXPORT WINBOOL WINAPI IsZoomed(HWND h) { struct wnd *w = wnd_get(h); return w && w->style & WS_MAXIMIZE; }
EXPORT WINBOOL WINAPI IsChild(HWND p, HWND h) { struct wnd *a = wnd_get(p), *b = wnd_get(h); return a && b && is_child(a, b); }
EXPORT WINBOOL WINAPI IsHungAppWindow(HWND h) { UNUSED(h); return FALSE; }
EXPORT WINBOOL WINAPI IsTopLevelWindow(HWND h) { struct wnd *w = wnd_get(h); return w && is_top(w); }

EXPORT WINBOOL WINAPI GetWindowRect(HWND h, LPRECT r)
{
	struct wnd *w = wnd_get(h);
	if (!w || !r) return FALSE;
	user_lock();
	*r = wnd_screen(w);
	user_unlock();
	return TRUE;
}
EXPORT WINBOOL WINAPI GetClientRect(HWND h, LPRECT r)
{
	struct wnd *w = wnd_get(h);
	if (!w || !r) return FALSE;
	*r = (RECT){ 0, 0, rc_w(&w->c), rc_h(&w->c) };
	return TRUE;
}
EXPORT WINBOOL WINAPI ClientToScreen(HWND h, LPPOINT p)
{
	struct wnd *w = wnd_get(h);
	if (!w || !p) return FALSE;
	POINT o = client_origin(w);
	p->x += o.x; p->y += o.y;
	return TRUE;
}
EXPORT WINBOOL WINAPI ScreenToClient(HWND h, LPPOINT p)
{
	struct wnd *w = wnd_get(h);
	if (!w || !p) return FALSE;
	POINT o = client_origin(w);
	p->x -= o.x; p->y -= o.y;
	return TRUE;
}
EXPORT WINBOOL WINAPI LogicalToPhysicalPoint(HWND h, LPPOINT p) { UNUSED(h); UNUSED(p); return TRUE; }
EXPORT WINBOOL WINAPI PhysicalToLogicalPoint(HWND h, LPPOINT p) { UNUSED(h); UNUSED(p); return TRUE; }
EXPORT WINBOOL WINAPI LogicalToPhysicalPointForPerMonitorDPI(HWND h, LPPOINT p) { UNUSED(h); UNUSED(p); return TRUE; }
EXPORT WINBOOL WINAPI PhysicalToLogicalPointForPerMonitorDPI(HWND h, LPPOINT p) { UNUSED(h); UNUSED(p); return TRUE; }
EXPORT int WINAPI MapWindowPoints(HWND from, HWND to, LPPOINT p, UINT n)
{
	struct wnd *a = from ? wnd_get(from) : desktop, *b = to ? wnd_get(to) : desktop;
	if (!a || !b) return 0;
	POINT x = client_origin(a), y = client_origin(b);
	int dx = x.x - y.x, dy = x.y - y.y;
	for (UINT i = 0; i < n; i++) { p[i].x += dx; p[i].y += dy; }
	SetLastError(0);
	return MAKELONG(dx, dy);
}

/* ---- the tree -------------------------------------------------------------------------------------- */

EXPORT HWND WINAPI GetParent(HWND h)
{
	struct wnd *w = wnd_get(h);
	if (!w) return NULL;
	SetLastError(0);
	if (w->style & WS_CHILD) return HND(w->parent);
	return w->style & WS_POPUP ? HND(w->owner) : NULL;
}
EXPORT HWND WINAPI GetAncestor(HWND h, UINT f)
{
	struct wnd *w = wnd_get(h);
	if (!w || w == desktop) return NULL;
	switch (f) {
	case GA_PARENT: return HND(w->parent);
	case GA_ROOT: { struct wnd *t = w; while (t->parent && t->parent != desktop && t->parent != msgroot) t = t->parent; return t->h; }
	case GA_ROOTOWNER: {
		struct wnd *t = w;
		for (;;) { struct wnd *u = t->style & WS_CHILD ? t->parent : t->owner; if (!u || u == desktop || u == msgroot) return t->h; t = u; }
	}
	}
	return NULL;
}
EXPORT HWND WINAPI GetWindow(HWND h, UINT cmd)
{
	struct wnd *w = wnd_get(h), *r = NULL;
	if (!w) return NULL;
	SetLastError(0);
	user_lock();
	switch (cmd) {
	case GW_HWNDFIRST: r = w->parent ? w->parent->child : NULL; break;
	case GW_HWNDLAST: for (r = w; r->next; r = r->next) ; break;
	case GW_HWNDNEXT: r = w->next; break;
	case GW_HWNDPREV: r = w->prev; break;
	case GW_OWNER: r = w->owner; break;
	case GW_CHILD: r = w->child; break;
	case GW_ENABLEDPOPUP:
		for (r = desktop->child; r; r = r->next) if (r->owner && (r->style & (WS_VISIBLE | WS_DISABLED)) == WS_VISIBLE) { struct wnd *o = r->owner; while (o && o != w) o = o->owner; if (o) break; }
		if (!r) r = w;
		break;
	default: SetLastError(ERROR_INVALID_GW_COMMAND);
	}
	HWND o = HND(r);
	user_unlock();
	return o;
}
EXPORT HWND WINAPI GetTopWindow(HWND h) { struct wnd *w = h ? wnd_get(h) : desktop; return w ? HND(w->child) : NULL; }
EXPORT HWND WINAPI GetLastActivePopup(HWND h) { struct wnd *w = wnd_get(h); return w ? w->lastactive && w->lastactive->h && !w->lastactive->dead ? w->lastactive->h : h : NULL; }

EXPORT HWND WINAPI SetParent(HWND h, HWND ph)
{
	struct wnd *w = wnd_get(h), *p = ph == HWND_MESSAGE ? msgroot : ph ? wnd_get(ph) : desktop;
	if (!w || !p || w == desktop) return NULL;
	for (const struct wnd *t = p; t; t = t->parent) if (t == w) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
	struct wnd *old = w->parent;
	if (old == p) return old->h;
	BOOL vis = (w->style & WS_VISIBLE) != 0;
	if (vis) ShowWindow(h, SW_HIDE);
	if (!wnd_peek(h)) return NULL;
	POINT s = client_origin(old);
	BOOL wastop = is_top(w);
	dcs_forget(w);
	user_lock();
	z_unlink(w);
	w->parent = p;
	w->msgonly = p == msgroot || p->msgonly;
	z_link(w, NULL);
	/* the numbers keep their meaning against the new parent only when both are the screen */
	UNUSED(s);
	user_unlock();
	if (wastop && p != desktop && w->top) {
		if (w->top->native) { drv->destroy(w->top->native); w->top->native = 0; }
		surf_free(w->top);
		mem_put(w->top);
		w->top = NULL;
	} else if (!wastop && p == desktop && !w->top) {
		w->top = mem_get(sizeof *w->top);
		if (w->top) { w->top->w = w; w->top->alpha = 255; }
	}
	if (vis) ShowWindow(h, SW_SHOWNA);
	return old == desktop || old == msgroot ? desktop->h : old->h;
}

/* handles of many windows at one moment: the callback may change the tree */
struct list { HWND *h; int n, cap; };
static void list_add(struct list *l, HWND h)
{
	if (l->n == l->cap) { void *p = mem_grow(l->h, (l->cap + 256) * sizeof *l->h); if (!p) return; l->h = p; l->cap += 256; }
	l->h[l->n++] = h;
}
static void list_tree(struct list *l, const struct wnd *w) { for (const struct wnd *c = w->child; c; c = c->next) { list_add(l, c->h); list_tree(l, c); } }

static BOOL call_all(struct list *l, WNDENUMPROC fn, LPARAM lp)
{
	BOOL r = TRUE;
	for (int i = 0; i < l->n && r; i++) if (wnd_peek(l->h[i])) r = fn(l->h[i], lp);
	mem_put(l->h);
	return r;
}
EXPORT WINBOOL WINAPI EnumWindows(WNDENUMPROC fn, LPARAM lp)
{
	struct list l = { 0 };
	user_lock();
	for (const struct wnd *w = desktop->child; w; w = w->next) list_add(&l, w->h);
	user_unlock();
	return call_all(&l, fn, lp);
}
EXPORT WINBOOL WINAPI EnumDesktopWindows(HDESK d, WNDENUMPROC fn, LPARAM lp) { UNUSED(d); return EnumWindows(fn, lp); }
EXPORT WINBOOL WINAPI EnumChildWindows(HWND h, WNDENUMPROC fn, LPARAM lp)
{
	struct wnd *w = h ? wnd_get(h) : desktop;
	struct list l = { 0 };
	if (!w) return FALSE;
	if (w == desktop) return EnumWindows(fn, lp);
	user_lock();
	list_tree(&l, w);
	user_unlock();
	call_all(&l, fn, lp);
	return TRUE;
}
EXPORT WINBOOL WINAPI EnumThreadWindows(DWORD tid, WNDENUMPROC fn, LPARAM lp)
{
	struct list l = { 0 };
	user_lock();
	for (const struct wnd *w = desktop->child; w; w = w->next) if (w->q->tid == tid) list_add(&l, w->h);
	user_unlock();
	return call_all(&l, fn, lp);
}

EXPORT HWND WINAPI FindWindowExW(HWND ph, HWND after, LPCWSTR cls, LPCWSTR name)
{
	struct wnd *p = ph == HWND_MESSAGE ? msgroot : ph ? wnd_get(ph) : desktop, *a = after ? wnd_get(after) : NULL;
	HWND r = NULL;
	if (!p || (after && (!a || a->parent != p))) return NULL;
	user_lock();
	for (struct wnd *w = a ? a->next : p->child; w && !r; w = w->next) {
		if (cls && (IS_INTRESOURCE(cls) ? w->cls->atom != LOWORD(cls) : !w->cls->name || _wcsicmp(w->cls->name, cls))) continue;
		if (name && wcscmp(w->text ? w->text : L"", name)) continue;
		r = w->h;
	}
	if (!r && !ph && !after) for (struct wnd *w = msgroot->child; w && !r; w = w->next)
		if ((!cls || (IS_INTRESOURCE(cls) ? w->cls->atom == LOWORD(cls) : w->cls->name && !_wcsicmp(w->cls->name, cls))) && (!name || !wcscmp(w->text ? w->text : L"", name))) r = w->h;
	user_unlock();
	if (!r) SetLastError(0);
	return r;
}
EXPORT HWND WINAPI FindWindowExA(HWND p, HWND after, LPCSTR cls, LPCSTR name)
{
	AUTOFREE WCHAR *c = IS_INTRESOURCE(cls) ? NULL : wide_of(CP_ACP, cls, -1), *n = name ? wide_of(CP_ACP, name, -1) : NULL;
	return FindWindowExW(p, after, c ? c : (LPCWSTR)cls, n);
}
EXPORT HWND WINAPI FindWindowW(LPCWSTR cls, LPCWSTR name) { return FindWindowExW(NULL, NULL, cls, name); }
EXPORT HWND WINAPI FindWindowA(LPCSTR cls, LPCSTR name) { return FindWindowExA(NULL, NULL, cls, name); }

/* ---- which window is under a point ----------------------------------------------------------------------- */

static struct wnd *hit(struct wnd *w, POINT p, BOOL disabled_too)
{
	/* p in the coordinates of w's parent */
	if (!(w->style & WS_VISIBLE) || (!disabled_too && w->style & WS_DISABLED) || !rc_has(&w->r, p)) return NULL;
	if ((w->ex & (WS_EX_LAYERED | WS_EX_TRANSPARENT)) == (WS_EX_LAYERED | WS_EX_TRANSPARENT)) return NULL;
	if (w->shape && !PtInRegion(w->shape, p.x - w->r.left, p.y - w->r.top)) return NULL;
	if (!(w->style & WS_MINIMIZE) && rc_has(&w->c, p)) {
		POINT q = { p.x - w->c.left, p.y - w->c.top };
		for (struct wnd *c = w->child; c; c = c->next) { struct wnd *r = hit(c, q, disabled_too); if (r) return r; }
	}
	return w;
}
struct wnd *wnd_from_point(struct wnd *from, POINT p, BOOL disabled_too)
{
	struct wnd *r = NULL;
	user_lock();
	if (from != desktop) { POINT o = client_origin(from->parent); r = hit(from, (POINT){ p.x - o.x, p.y - o.y }, disabled_too); }
	else for (struct wnd *c = desktop->child; c && !r; c = c->next) r = hit(c, p, disabled_too);
	user_unlock();
	return r;
}
struct wnd *wnd_below(struct wnd *w, POINT p)
{
	struct wnd *n = NULL;
	user_lock();
	POINT o = client_origin(w->parent);
	for (struct wnd *s = w->next; s && !n; s = s->next) n = hit(s, (POINT){ p.x - o.x, p.y - o.y }, FALSE);
	user_unlock();
	if (!n && w->style & WS_CHILD) n = w->parent;
	return n == desktop ? NULL : n;
}
EXPORT HWND WINAPI WindowFromPoint(POINT p)
{
	struct wnd *w = wnd_from_point(desktop, p, FALSE);
	/* a window that says it is not there lets the one below through */
	while (w && w->q->tid == GetCurrentThreadId() && send(w, WM_NCHITTEST, 0, MAKELPARAM(p.x, p.y)) == HTTRANSPARENT) w = wnd_below(w, p);
	return HND(w);
}
EXPORT HWND WINAPI WindowFromPhysicalPoint(POINT p) { return WindowFromPoint(p); }
EXPORT HWND WINAPI ChildWindowFromPointEx(HWND h, POINT p, UINT f)
{
	struct wnd *w = wnd_get(h);
	HWND r = NULL;
	if (!w || p.x < 0 || p.y < 0 || p.x >= rc_w(&w->c) || p.y >= rc_h(&w->c)) return NULL;
	user_lock();
	for (struct wnd *c = w->child; c && !r; c = c->next) {
		if (!rc_has(&c->r, p) || (f & CWP_SKIPINVISIBLE && !(c->style & WS_VISIBLE)) || (f & CWP_SKIPDISABLED && c->style & WS_DISABLED) || (f & CWP_SKIPTRANSPARENT && c->ex & WS_EX_TRANSPARENT)) continue;
		r = c->h;
	}
	user_unlock();
	return r ? r : h;
}
EXPORT HWND WINAPI ChildWindowFromPoint(HWND h, POINT p) { return ChildWindowFromPointEx(h, p, CWP_ALL); }
EXPORT HWND WINAPI RealChildWindowFromPoint(HWND h, POINT p) { return ChildWindowFromPointEx(h, p, CWP_SKIPTRANSPARENT | CWP_SKIPINVISIBLE); }

/* ---- text ---------------------------------------------------------------------------------------------------- */

/* DefWindowProc keeps the text; a control may do it its own way */
BOOL wnd_text_set(struct wnd *w, const WCHAR *s)
{
	WCHAR *n = s && *s ? wcs_dup(s) : NULL, *old;
	user_lock();
	old = w->text;
	w->text = n;
	user_unlock();
	mem_put(old);
	if (is_top(w)) native_title(w);
	event_notify(EVENT_OBJECT_NAMECHANGE, w->h, OBJID_WINDOW, 0);
	return TRUE;
}
EXPORT WINBOOL WINAPI SetWindowTextW(HWND h, LPCWSTR s) { struct wnd *w = wnd_get(h); return w && SendMessageW(h, WM_SETTEXT, 0, (LPARAM)s) > 0; }
EXPORT WINBOOL WINAPI SetWindowTextA(HWND h, LPCSTR s) { struct wnd *w = wnd_get(h); return w && SendMessageA(h, WM_SETTEXT, 0, (LPARAM)s) > 0; }
EXPORT int WINAPI GetWindowTextW(HWND h, LPWSTR b, int n)
{
	struct wnd *w = wnd_get(h);
	if (!b || n <= 0) return 0;
	b[0] = 0;
	if (!w) return 0;
	return (int)SendMessageW(h, WM_GETTEXT, n, (LPARAM)b);
}
EXPORT int WINAPI GetWindowTextA(HWND h, LPSTR b, int n)
{
	struct wnd *w = wnd_get(h);
	if (!b || n <= 0) return 0;
	b[0] = 0;
	if (!w) return 0;
	return (int)SendMessageA(h, WM_GETTEXT, n, (LPARAM)b);
}
EXPORT int WINAPI GetWindowTextLengthW(HWND h) { struct wnd *w = wnd_get(h); return w ? (int)SendMessageW(h, WM_GETTEXTLENGTH, 0, 0) : 0; }
EXPORT int WINAPI GetWindowTextLengthA(HWND h) { struct wnd *w = wnd_get(h); return w ? (int)SendMessageA(h, WM_GETTEXTLENGTH, 0, 0) : 0; }
EXPORT int WINAPI InternalGetWindowText(HWND h, LPWSTR b, int n)
{
	struct wnd *w = wnd_get(h);
	if (!w || !b || n <= 0) return 0;
	user_lock();
	wcs_copy(b, w->text ? w->text : L"", n);
	user_unlock();
	return (int)wcslen(b);
}

/* ---- numbers a window keeps ----------------------------------------------------------------------------------------- */

static void style_changed(struct wnd *w, BOOL ex, DWORD v)
{
	HWND h = w->h;
	STYLESTRUCT s = { ex ? w->ex : w->style, v };
	int i = ex ? GWL_EXSTYLE : GWL_STYLE;
	send(w, WM_STYLECHANGING, i, (LPARAM)&s);
	if (!wnd_peek(h)) return;
	v = s.styleNew;
	DWORD old = s.styleOld;
	if (ex) {
		/* these two have calls of their own */
		v = (v & ~(DWORD)WS_EX_TOPMOST) | (old & WS_EX_TOPMOST);
		w->ex = v;
		if (w->top && (old ^ v) & WS_EX_LAYERED && !(v & WS_EX_LAYERED)) { w->top->layered = FALSE; w->top->alpha = 255; w->top->keyed = FALSE; }
	} else {
		if (!(w->parent == desktop) && !(v & WS_CHILD) && 0) v |= WS_CHILD;
		if (is_top(w)) v |= WS_CLIPSIBLINGS;
		w->style = v;
		if (v & (WS_HSCROLL | WS_VSCROLL) && !w->sb) { w->sb = mem_get(2 * sizeof *w->sb); if (w->sb) w->sb[0].max = w->sb[1].max = 100; }
	}
	struct wnd *t = top_of(w);
	if (t && (old ^ v) & (WS_VISIBLE | WS_CLIPCHILDREN | WS_CLIPSIBLINGS)) dcs_refresh(t);
	send(w, WM_STYLECHANGED, i, (LPARAM)&s);
	if (wnd_peek(h)) wnd_state_changed(w);
}

static LONG_PTR get_long(HWND h, int i, int size, BOOL ansi)
{
	struct wnd *w = wnd_get(h);
	LONG_PTR r = 0;
	if (!w) return 0;
	SetLastError(0);
	if (i >= 0) {
		if (i + size > w->cbextra) { SetLastError(ERROR_INVALID_INDEX); return 0; }
		memcpy(&r, w->extra + i, size);
		return size == 4 ? (LONG)r : r;
	}
	switch (i) {
	case GWL_STYLE: return (LONG)w->style;
	case GWL_EXSTYLE: return (LONG)w->ex;
	case GWLP_USERDATA: return size == 4 ? (LONG)w->user : w->user;
	case GWLP_ID: return w->style & WS_CHILD ? (LONG_PTR)w->id : (LONG_PTR)w->menu;
	case GWLP_HINSTANCE: return (LONG_PTR)w->inst;
	case GWLP_HWNDPARENT: return (LONG_PTR)(w->style & WS_CHILD ? HND(w->parent) : HND(w->owner));
	case GWLP_WNDPROC: return (LONG_PTR)(w->ansi == ansi ? w->proc : proc_handle(w->proc, w->ansi));
	}
	SetLastError(ERROR_INVALID_INDEX);
	return 0;
}
static LONG_PTR set_long(HWND h, int i, LONG_PTR v, int size, BOOL ansi)
{
	struct wnd *w = wnd_get(h);
	LONG_PTR r = 0;
	if (!w || w == desktop) return 0;
	SetLastError(0);
	if (i >= 0) {
		if (i + size > w->cbextra) { SetLastError(ERROR_INVALID_INDEX); return 0; }
		memcpy(&r, w->extra + i, size);
		memcpy(w->extra + i, &v, size);
		/* the dialog procedure of a window that is a dialog */
		return size == 4 ? (LONG)r : r;
	}
	r = get_long(h, i, size, ansi);
	switch (i) {
	case GWL_STYLE: style_changed(w, FALSE, (DWORD)v); break;
	case GWL_EXSTYLE: style_changed(w, TRUE, (DWORD)v); break;
	case GWLP_USERDATA: w->user = v; break;
	case GWLP_ID: if (w->style & WS_CHILD) w->id = v; else w->menu = (HMENU)v; break;
	case GWLP_HINSTANCE: w->inst = (HINSTANCE)v; break;
	case GWLP_HWNDPARENT:
		if (w->style & WS_CHILD) { SetParent(h, (HWND)v); break; }
		{ struct wnd *o = v ? wnd_get((HWND)v) : NULL; w->owner = o ? top_of(o) : NULL; if (w->owner == w) w->owner = NULL; if (is_top(w) && w->top->native) { w->top->flags ^= RXW_DIALOG; native_update(w); } }
		break;
	case GWLP_WNDPROC: { BOOL a = ansi; w->proc = proc_resolve((WNDPROC)v, &a); w->ansi = a; break; }
	default: SetLastError(ERROR_INVALID_INDEX); return 0;
	}
	return r;
}
EXPORT LONG_PTR WINAPI GetWindowLongPtrW(HWND h, int i) { return get_long(h, i, sizeof(LONG_PTR), FALSE); }
EXPORT LONG_PTR WINAPI GetWindowLongPtrA(HWND h, int i) { return get_long(h, i, sizeof(LONG_PTR), TRUE); }
EXPORT LONG_PTR WINAPI SetWindowLongPtrW(HWND h, int i, LONG_PTR v) { return set_long(h, i, v, sizeof v, FALSE); }
EXPORT LONG_PTR WINAPI SetWindowLongPtrA(HWND h, int i, LONG_PTR v) { return set_long(h, i, v, sizeof v, TRUE); }
#ifdef _WIN64
EXPORT LONG WINAPI GetWindowLongW(HWND h, int i) { return (LONG)get_long(h, i, 4, FALSE); }
EXPORT LONG WINAPI GetWindowLongA(HWND h, int i) { return (LONG)get_long(h, i, 4, TRUE); }
EXPORT LONG WINAPI SetWindowLongW(HWND h, int i, LONG v) { return (LONG)set_long(h, i, v, 4, FALSE); }
EXPORT LONG WINAPI SetWindowLongA(HWND h, int i, LONG v) { return (LONG)set_long(h, i, v, 4, TRUE); }
#endif
EXPORT WORD WINAPI GetWindowWord(HWND h, int i) { return (WORD)get_long(h, i, i >= 0 ? 2 : 8, FALSE); }
EXPORT WORD WINAPI SetWindowWord(HWND h, int i, WORD v) { return (WORD)set_long(h, i, v, i >= 0 ? 2 : 8, FALSE); }

EXPORT DWORD WINAPI GetWindowThreadProcessId(HWND h, LPDWORD pid)
{
	struct wnd *w = wnd_get(h);
	if (!w) return 0;
	if (pid) *pid = GetCurrentProcessId();
	return w->q->tid ? w->q->tid : GetCurrentThreadId();
}

EXPORT WINBOOL WINAPI EnableWindow(HWND h, WINBOOL on)
{
	struct wnd *w = wnd_get(h);
	if (!w) return FALSE;
	BOOL was = (w->style & WS_DISABLED) != 0;
	if (on && was) { w->style &= ~(DWORD)WS_DISABLED; wnd_state_changed(w); send(w, WM_ENABLE, TRUE, 0); }
	else if (!on && !was) {
		send(w, WM_CANCELMODE, 0, 0);
		if (!wnd_peek(h)) return FALSE;
		w->style |= WS_DISABLED;
		wnd_state_changed(w);
		struct input *in = w->q->in;
		if (in->focus == w || (w->style & WS_CHILD && in->focus && is_child(w, in->focus))) set_focus(NULL);
		if (in->capture == w) set_capture(NULL, 0);
		send(w, WM_ENABLE, FALSE, 0);
	}
	event_notify(EVENT_OBJECT_STATECHANGE, h, OBJID_WINDOW, 0);
	return was;
}

/* ---- properties ----------------------------------------------------------------------------------------------------------- */

static ATOM prop_atom(LPCWSTR s, BOOL add) { return IS_INTRESOURCE(s) ? LOWORD(s) : user_atom(s, add); }
EXPORT WINBOOL WINAPI SetPropW(HWND h, LPCWSTR s, HANDLE v)
{
	struct wnd *w = wnd_get(h);
	ATOM a = w ? prop_atom(s, TRUE) : 0;
	if (!a) return FALSE;
	user_lock();
	struct prop *p = w->props;
	while (p && p->atom != a) p = p->next;
	if (!p && (p = mem_get(sizeof *p))) { p->atom = a; p->text = !IS_INTRESOURCE(s); p->next = w->props; w->props = p; }
	if (p) p->data = v;
	user_unlock();
	return p != NULL;
}
EXPORT HANDLE WINAPI GetPropW(HWND h, LPCWSTR s)
{
	struct wnd *w = wnd_get(h);
	ATOM a = w ? prop_atom(s, FALSE) : 0;
	HANDLE r = NULL;
	if (!a) return NULL;
	user_lock();
	for (const struct prop *p = w->props; p; p = p->next) if (p->atom == a) { r = p->data; break; }
	user_unlock();
	return r;
}
EXPORT HANDLE WINAPI RemovePropW(HWND h, LPCWSTR s)
{
	struct wnd *w = wnd_get(h);
	ATOM a = w ? prop_atom(s, FALSE) : 0;
	HANDLE r = NULL;
	if (!a) return NULL;
	user_lock();
	for (struct prop **p = &w->props; *p; p = &(*p)->next) if ((*p)->atom == a) { struct prop *o = *p; r = o->data; *p = o->next; mem_put(o); break; }
	user_unlock();
	return r;
}
EXPORT WINBOOL WINAPI SetPropA(HWND h, LPCSTR s, HANDLE v) { AUTOFREE WCHAR *w = IS_INTRESOURCE(s) ? NULL : wide_of(CP_ACP, s, -1); return SetPropW(h, w ? w : (LPCWSTR)s, v); }
EXPORT HANDLE WINAPI GetPropA(HWND h, LPCSTR s) { AUTOFREE WCHAR *w = IS_INTRESOURCE(s) ? NULL : wide_of(CP_ACP, s, -1); return GetPropW(h, w ? w : (LPCWSTR)s); }
EXPORT HANDLE WINAPI RemovePropA(HWND h, LPCSTR s) { AUTOFREE WCHAR *w = IS_INTRESOURCE(s) ? NULL : wide_of(CP_ACP, s, -1); return RemovePropW(h, w ? w : (LPCWSTR)s); }

static int props(HWND h, struct prop **out)
{
	struct wnd *w = wnd_get(h);
	int n = 0;
	*out = NULL;
	if (!w) return -1;
	user_lock();
	for (const struct prop *p = w->props; p; p = p->next) n++;
	*out = mem_raw((n + 1) * sizeof **out);
	n = 0;
	if (*out) for (const struct prop *p = w->props; p; p = p->next) (*out)[n++] = *p;
	user_unlock();
	return n;
}
EXPORT int WINAPI EnumPropsExW(HWND h, PROPENUMPROCEXW fn, LPARAM lp)
{
	struct prop *p;
	int n = props(h, &p), r = -1;
	for (int i = 0; i < n; i++) { const WCHAR *s = p[i].text ? user_atom_name(p[i].atom) : MAKEINTRESOURCEW(p[i].atom); r = fn(h, (LPWSTR)s, p[i].data, lp); if (!r) break; }
	mem_put(p);
	return r;
}
EXPORT int WINAPI EnumPropsW(HWND h, PROPENUMPROCW fn)
{
	struct prop *p;
	int n = props(h, &p), r = -1;
	for (int i = 0; i < n; i++) { const WCHAR *s = p[i].text ? user_atom_name(p[i].atom) : MAKEINTRESOURCEW(p[i].atom); r = fn(h, (LPWSTR)s, p[i].data); if (!r) break; }
	mem_put(p);
	return r;
}
EXPORT int WINAPI EnumPropsExA(HWND h, PROPENUMPROCEXA fn, LPARAM lp)
{
	struct prop *p;
	int n = props(h, &p), r = -1;
	for (int i = 0; i < n; i++) { AUTOFREE char *a = p[i].text ? ansi_of(CP_ACP, user_atom_name(p[i].atom), -1) : NULL; r = fn(h, a ? a : MAKEINTRESOURCEA(p[i].atom), p[i].data, lp); if (!r) break; }
	mem_put(p);
	return r;
}
EXPORT int WINAPI EnumPropsA(HWND h, PROPENUMPROCA fn)
{
	struct prop *p;
	int n = props(h, &p), r = -1;
	for (int i = 0; i < n; i++) { AUTOFREE char *a = p[i].text ? ansi_of(CP_ACP, user_atom_name(p[i].atom), -1) : NULL; r = fn(h, a ? a : MAKEINTRESOURCEA(p[i].atom), p[i].data); if (!r) break; }
	mem_put(p);
	return r;
}

/* ---- summaries ---------------------------------------------------------------------------------------------------------------- */

EXPORT WINBOOL WINAPI GetWindowInfo(HWND h, PWINDOWINFO o)
{
	struct wnd *w = wnd_get(h);
	if (!w || !o) return FALSE;
	RECT t;
	frame_of(w->style, w->ex & ~(DWORD)WS_EX_CLIENTEDGE, FALSE, &t);
	*o = (WINDOWINFO){ sizeof *o, wnd_screen(w), cli_screen(w), w->style, w->ex, w->q->in->active == w ? WS_ACTIVECAPTION : 0, t.left, t.bottom, w->cls->atom, 0x0a00 };
	return TRUE;
}
EXPORT WINBOOL WINAPI GetTitleBarInfo(HWND h, PTITLEBARINFO o)
{
	struct wnd *w = wnd_get(h);
	if (!w || !o || o->cbSize != sizeof *o) return FALSE;
	RECT r = wnd_screen(w), t;
	frame_of(w->style, w->ex & ~(DWORD)WS_EX_CLIENTEDGE, FALSE, &t);
	BOOL has = (w->style & WS_CAPTION) == WS_CAPTION;
	o->rcTitleBar = has ? (RECT){ r.left + t.left, r.top + t.bottom, r.right - t.right, r.top + t.top } : (RECT){ 0, 0, 0, 0 };
	for (int i = 0; i <= CCHILDREN_TITLEBAR; i++) o->rgstate[i] = 0;
	o->rgstate[0] = STATE_SYSTEM_FOCUSABLE | (has ? 0 : STATE_SYSTEM_INVISIBLE);
	o->rgstate[2] = w->style & WS_MINIMIZEBOX ? 0 : STATE_SYSTEM_INVISIBLE;
	o->rgstate[3] = w->style & WS_MAXIMIZEBOX ? 0 : STATE_SYSTEM_INVISIBLE;
	o->rgstate[4] = STATE_SYSTEM_INVISIBLE;
	o->rgstate[5] = w->style & WS_SYSMENU ? 0 : STATE_SYSTEM_INVISIBLE;
	return TRUE;
}
EXPORT WINBOOL WINAPI GetGUIThreadInfo(DWORD tid, PGUITHREADINFO o)
{
	if (!o || o->cbSize != sizeof *o) return fail(ERROR_INVALID_PARAMETER);
	user_lock();
	struct queue *q = tid ? queue_of(tid) : NULL;
	if (!tid && foreground) q = foreground->q;
	struct input *in = q ? q->in : NULL;
	*o = (GUITHREADINFO){ .cbSize = sizeof *o };
	if (in) {
		o->flags = (in->caret ? GUI_CARETBLINKING : 0) | (in->move ? GUI_INMOVESIZE : 0) | (in->menu ? GUI_INMENUMODE : 0);
		o->hwndActive = HND(in->active); o->hwndFocus = HND(in->focus); o->hwndCapture = HND(in->capture); o->hwndMenuOwner = HND(in->menu); o->hwndMoveSize = HND(in->move); o->hwndCaret = HND(in->caret);
	}
	user_unlock();
	return in || !tid ? TRUE : fail(ERROR_INVALID_PARAMETER);
}
EXPORT WINBOOL WINAPI SetWindowContextHelpId(HWND h, DWORD v) { struct wnd *w = wnd_get(h); if (w) w->help = v; return w != NULL; }
EXPORT DWORD WINAPI GetWindowContextHelpId(HWND h) { struct wnd *w = wnd_get(h); return w ? w->help : 0; }
EXPORT WINBOOL WINAPI SetWindowDisplayAffinity(HWND h, DWORD v) { struct wnd *w = wnd_get(h); if (w) w->affinity = v; return w != NULL; }
EXPORT WINBOOL WINAPI GetWindowDisplayAffinity(HWND h, DWORD *v) { struct wnd *w = wnd_get(h); if (w && v) *v = w->affinity; return w != NULL; }
EXPORT WINBOOL WINAPI SetProcessDefaultLayout(DWORD v) { struct queue *q = queue_get(); if (q) q->layoutflags = v; return TRUE; }
EXPORT WINBOOL WINAPI GetProcessDefaultLayout(DWORD *v) { struct queue *q = queue_get(); if (v) *v = q ? q->layoutflags : 0; return TRUE; }

EXPORT WINBOOL WINAPI FlashWindowEx(PFLASHWINFO f)
{
	struct wnd *w = f ? wnd_get(f->hwnd) : NULL;
	if (!w) return FALSE;
	BOOL was = w->q->in->active == w;
	if (w->top && w->top->native) drv->attention(w->top->native, f->dwFlags != FLASHW_STOP && !was);
	return was;
}
EXPORT WINBOOL WINAPI FlashWindow(HWND h, WINBOOL invert) { FLASHWINFO f = { sizeof f, h, invert ? FLASHW_ALL : FLASHW_STOP, 1, 0 }; return FlashWindowEx(&f); }

EXPORT UINT WINAPI GetWindowModuleFileNameW(HWND h, LPWSTR b, UINT n) { struct wnd *w = wnd_get(h); return w ? GetModuleFileNameW(w->inst, b, n) : 0; }
EXPORT UINT WINAPI GetWindowModuleFileNameA(HWND h, LPSTR b, UINT n) { struct wnd *w = wnd_get(h); return w ? GetModuleFileNameA(w->inst, b, n) : 0; }
