/* SPDX-License-Identifier: EUPL-1.2 */
/* window.c: making, placing, showing and ending windows */
#include "user.h"
#include "names.h"

/* ---- handles: bit 0 is 0, 1-14 place in the table, 15-24 process, 25-30 reuse ------------------------------ */

static struct wnd *table[16384], *spare;
static uint8_t reuse[16384];
static uint32_t slot;
struct wnd *desktop, *msgroot;

struct wnd *wnd_peek(HWND h)
{
	uint32_t v = (uint32_t)(ULONG_PTR)h;
	struct wnd *w = table[v >> 1 & 0x3fff];
	return w && v && (uint32_t)(ULONG_PTR)w->h == v ? w : NULL;
}
struct wnd *wnd_get(HWND h)
{
	struct wnd *w = wnd_peek(h);
	if (!w) SetLastError(ERROR_INVALID_WINDOW_HANDLE);
	return w;
}
struct wnd *wnd_mine(HWND h)
{
	struct wnd *w = wnd_get(h);
	if (w && w->q && w->q->tid != GetCurrentThreadId()) { SetLastError(ERROR_ACCESS_DENIED); return NULL; }
	return w;
}

/* the memory of a window is only ever used for windows: a pointer that is out of date is harmless */
static struct wnd *wnd_new(void)
{
	static int next = 1;
	struct wnd *w;
	user_lock();
	int i = next, n = 0;
	while (table[i]) { if (++i == 16384) i = 1; if (++n == 16384) { user_unlock(); SetLastError(ERROR_NO_MORE_USER_HANDLES); return NULL; } }
	next = i + 1 == 16384 ? 1 : i + 1;
	w = spare;
	if (w) { spare = w->next; memset(w, 0, sizeof *w); } else w = mem_get(sizeof *w);
	if (w) {
		if (!slot) slot = GetCurrentProcessId() / 4 % 1023 + 1;
		reuse[i] = (reuse[i] + 1) & 63;
		w->h = (HWND)(ULONG_PTR)((uint32_t)i << 1 | slot << 15 | (uint32_t)reuse[i] << 25);
		table[i] = w;
	}
	user_unlock();
	return w;
}
static void wnd_free(struct wnd *w)
{
	user_lock();
	table[(uint32_t)(ULONG_PTR)w->h >> 1 & 0x3fff] = NULL;
	w->h = NULL;
	w->next = spare;
	spare = w;
	user_unlock();
}

/* ---- the tree ------------------------------------------------------------------------------------------------ */

void z_unlink(struct wnd *w)
{
	if (w->prev) w->prev->next = w->next; else if (w->parent && w->parent->child == w) w->parent->child = w->next;
	if (w->next) w->next->prev = w->prev;
	w->next = w->prev = NULL;
}
void z_link(struct wnd *w, struct wnd *after)
{
	struct wnd *p = w->parent, *t = NULL;
	BOOL top = is_top(w) && w->ex & WS_EX_TOPMOST;
	if (after == (struct wnd *)1) { for (t = p->child; t && t->next; t = t->next) ; }
	else if (after) t = after;
	/* the topmost ones stay above the others */
	if (is_top(w) && !top) { struct wnd *k = t; for (struct wnd *s = t ? t->next : p->child; s && s->ex & WS_EX_TOPMOST; s = s->next) k = s; t = k; }
	if (top && t && !(t->ex & WS_EX_TOPMOST)) { t = NULL; for (struct wnd *s = p->child; s && s->ex & WS_EX_TOPMOST; s = s->next) if (s != w) t = s; }
	w->prev = t;
	w->next = t ? t->next : p->child;
	if (w->next) w->next->prev = w;
	if (t) t->next = w; else p->child = w;
}

BOOL is_child(const struct wnd *parent, const struct wnd *w)
{
	for (; w && w->style & WS_CHILD; w = w->parent) if (w->parent == parent) return TRUE;
	return FALSE;
}
struct wnd *top_of(struct wnd *w)
{
	while (w && w->parent && w->parent != desktop) w = w->parent;
	return w && w->parent == desktop ? w : NULL;
}

POINT client_origin(const struct wnd *w)
{
	POINT p = { 0, 0 };
	for (; w && w != desktop && w != msgroot; w = w->parent) { p.x += w->c.left; p.y += w->c.top; }
	return p;
}
RECT wnd_screen(const struct wnd *w) { POINT p = client_origin(w->parent); return rc_move(w->r, p.x, p.y); }
RECT cli_screen(const struct wnd *w) { POINT p = client_origin(w->parent); return rc_move(w->c, p.x, p.y); }
BOOL wnd_visible(const struct wnd *w)
{
	for (; w; w = w->parent) if (w == desktop) return TRUE; else if (!(w->style & WS_VISIBLE)) return FALSE;
	return FALSE;
}

/* ---- frames ----------------------------------------------------------------------------------------------------- */

/* thickness of border, title bar and edges, as AdjustWindowRectEx adds them */
void frame_of(DWORD style, DWORD ex, BOOL menu, RECT *t)
{
	int b = 0, top = 0;
	if (style & WS_THICKFRAME) b = metric(SM_CXSIZEFRAME) + metric(SM_CXPADDEDBORDER);
	else if ((style & WS_CAPTION) == WS_CAPTION || style & WS_DLGFRAME || ex & WS_EX_DLGMODALFRAME) b = metric(SM_CXFIXEDFRAME);
	else if (style & WS_BORDER) b = metric(SM_CXBORDER);
	if ((style & WS_CAPTION) == WS_CAPTION) top = metric(ex & WS_EX_TOOLWINDOW ? SM_CYSMCAPTION : SM_CYCAPTION);
	if (menu) top += metric(SM_CYMENU);
	*t = (RECT){ b, b + top, b, b };
	int e = (ex & WS_EX_CLIENTEDGE ? metric(SM_CXEDGE) : 0) + (ex & WS_EX_STATICEDGE && !(style & (WS_CAPTION | WS_THICKFRAME)) ? metric(SM_CXBORDER) : 0);
	t->left += e; t->top += e; t->right += e; t->bottom += e;
}

static BOOL adjust(RECT *r, DWORD style, BOOL menu, DWORD ex)
{
	RECT t;
	if (!r) return FALSE;
	frame_of(style & ~(DWORD)(WS_VSCROLL | WS_HSCROLL), ex, menu, &t);
	r->left -= t.left; r->top -= t.top; r->right += t.right; r->bottom += t.bottom;
	return TRUE;
}
EXPORT WINBOOL WINAPI AdjustWindowRectEx(LPRECT r, DWORD style, WINBOOL menu, DWORD ex) { return adjust(r, style, menu, ex); }
EXPORT WINBOOL WINAPI AdjustWindowRect(LPRECT r, DWORD style, WINBOOL menu) { return adjust(r, style, menu, 0); }
EXPORT WINBOOL WINAPI AdjustWindowRectExForDpi(LPRECT r, DWORD style, WINBOOL menu, DWORD ex, UINT dpi) { UNUSED(dpi); return adjust(r, style, menu, ex); }

/* does the desktop draw the title bar of this window? Not when the program keeps that room for itself */
BOOL has_frame(const struct wnd *w)
{
	RECT t;
	if (!is_top(w) || !drv || !drv->managed() || (w->ex & WS_EX_LAYERED && w->top && w->top->layered)) return FALSE;
	if ((w->style & WS_CAPTION) != WS_CAPTION && !(w->style & WS_THICKFRAME)) return FALSE;
	frame_of(w->style, 0, FALSE, &t);
	return w->style & WS_MINIMIZE || w->c.top - w->r.top >= t.top - 2;
}

/* asks the window what its client area is */
void nc_size(struct wnd *w, RECT *r, BOOL ask)
{
	if (ask) { send(w, WM_NCCALCSIZE, FALSE, (LPARAM)r); return; }
	DefWindowProcW(w->h, WM_NCCALCSIZE, FALSE, (LPARAM)r);
}

void minmax_info(struct wnd *w, MINMAXINFO *m)
{
	RECT t, work, all;
	HMONITOR mon = MonitorFromRect(&w->r, MONITOR_DEFAULTTOPRIMARY);
	MONITORINFO mi = { .cbSize = sizeof mi };
	GetMonitorInfoW(mon, &mi);
	work = mi.rcWork; all = mi.rcMonitor;
	if (w->parent != desktop) { work = all = (RECT){ 0, 0, rc_w(&w->parent->c), rc_h(&w->parent->c) }; }
	frame_of(w->style, w->ex & ~(DWORD)WS_EX_CLIENTEDGE, FALSE, &t);
	int b = t.left;
	/* a window without title bar covers the whole monitor when it is maximized */
	BOOL title = (w->style & WS_CAPTION) == WS_CAPTION || w->parent != desktop;
	const RECT *f = title ? &work : &all;
	*m = (MINMAXINFO){ .ptMaxSize = { rc_w(f) + 2 * b, rc_h(f) + 2 * b }, .ptMaxPosition = { f->left - all.left - b, f->top - all.top - b },
		.ptMinTrackSize = { metric(SM_CXMINTRACK), metric(SM_CYMINTRACK) }, .ptMaxTrackSize = { metric(SM_CXMAXTRACK), metric(SM_CYMAXTRACK) } };
	if (!(w->style & (WS_THICKFRAME | WS_CAPTION))) m->ptMinTrackSize = (POINT){ 2 * b, 2 * b };
	if (w->maxpos.x != -1 || w->maxpos.y != -1) m->ptMaxPosition = w->maxpos;
	send(w, WM_GETMINMAXINFO, 0, (LPARAM)m);
	m->ptMaxPosition.x += all.left; m->ptMaxPosition.y += all.top;
	m->ptMaxTrackSize.x = max(m->ptMaxTrackSize.x, m->ptMinTrackSize.x);
	m->ptMaxTrackSize.y = max(m->ptMaxTrackSize.y, m->ptMinTrackSize.y);
}

/* ---- the native window -------------------------------------------------------------------------------------------------- */

static RECT native_rect(const struct wnd *w, const RECT *r)
{
	const RECT *f = &w->top->frame;
	return (RECT){ r->left + f->left, r->top + f->top, max(r->right - f->right, r->left + f->left + 1), max(r->bottom - f->bottom, r->top + f->top + 1) };
}

static uint32_t native_flags(const struct wnd *w)
{
	uint32_t f = 0;
	if (has_frame(w)) f |= RXW_FRAME;
	if (w->style & WS_THICKFRAME) f |= RXW_RESIZE;
	if (w->style & WS_MINIMIZEBOX) f |= RXW_MINBOX;
	if (w->style & WS_MAXIMIZEBOX) f |= RXW_MAXBOX;
	if (w->ex & WS_EX_TOPMOST) f |= RXW_TOPMOST;
	if (w->ex & WS_EX_TOOLWINDOW || (w->owner && !(w->ex & WS_EX_APPWINDOW))) f |= RXW_TOOL;
	if (w->ex & WS_EX_NOACTIVATE) f |= RXW_NOFOCUS;
	if (w->ex & WS_EX_TRANSPARENT && w->ex & WS_EX_LAYERED) f |= RXW_THROUGH;
	if (w->style & WS_DISABLED) f |= RXW_DISABLED;
	if (w->top->layered) f |= RXW_ALPHA;
	if (w->isdialog || (w->owner && !(w->style & WS_THICKFRAME))) f |= RXW_DIALOG;
	/* menus, tooltips and lists that drop down: nothing of the desktop's may hold them up or move them */
	BOOL plain = w->style & WS_POPUP && (w->style & WS_CAPTION) != WS_CAPTION && !(w->style & WS_THICKFRAME);
	if (plain && (w->cls->style & CS_DROPSHADOW || w->ex & WS_EX_NOACTIVATE || (w->ex & WS_EX_TOOLWINDOW && w->ex & WS_EX_TOPMOST) || w->cls->atom == 32768)) f |= RXW_POPUP;
	if (w->defplace) f |= RXW_ANYPLACE;
	return f;
}

static uint32_t native_state(const struct wnd *w)
{
	if (!(w->style & WS_VISIBLE) && !w->noredraw) return RXS_HIDDEN;
	if (w->style & WS_MINIMIZE) return RXS_MINIMIZED;
	if (w->style & WS_CHILD) return RXS_NORMAL;
	/* a window that covers a monitor to the last pixel is a full screen one */
	RECT n = has_frame(w) ? w->c : w->r;
	if (!has_frame(w)) for (int i = 0; i < nmons; i++) if (!memcmp(&n, &mons[i].r, sizeof n)) return RXS_FULLSCREEN;
	return w->style & WS_MAXIMIZE && has_frame(w) ? RXS_MAXIMIZED : RXS_NORMAL;
}

/* makes the desktop's window agree with ours; makes it when it is first seen */
void native_update(struct wnd *w)
{
	struct top *t = w->top;
	if (!t || !drv) return;
	uint32_t state = native_state(w), what = 0;
	if (!t->native && state == RXS_HIDDEN && !t->wanted) return;
	RECT none = { 0, 0, 0, 0 };
	if (has_frame(w)) frame_of(w->style, w->ex & ~(DWORD)(WS_EX_CLIENTEDGE | WS_EX_STATICEDGE), FALSE, &t->frame); else t->frame = none;
	RECT r = native_rect(w, &w->r), at = r;
	/* minimized or maximized it is where the desktop puts it; the place we name is the one for later */
	if (w->style & WS_MINIMIZE) r = at = t->native ? t->placed : native_rect(w, &w->normal);
	else if (state == RXS_MAXIMIZED) at = t->native ? t->placed : native_rect(w, &w->normal);
	uint32_t flags = native_flags(w);
	if (t->native && (flags ^ t->flags) & RXW_ALPHA) {
		/* the kind of pixels cannot be changed later */
		gfx_forget(w);
		drv->destroy(t->native);
		t->native = 0;
		surf_free(t);
	}
	if (rc_w(&r) != t->surf.buf.width || rc_h(&r) != t->surf.buf.height) surf_resize(t, rc_w(&r), rc_h(&r));
	if (t->native) {
		if (memcmp(&at, &t->placed, sizeof at)) what |= RXC_RECT;
		if (flags != t->flags) what |= RXC_FLAGS;
		if (state != t->state) what |= RXC_STATE;
		if (what & RXC_RECT && state == RXS_FULLSCREEN) what |= RXC_STATE;
		if (!what) return;
	}
	struct wnd *o = w->owner;
	while (o && (!o->top || !o->top->native)) o = o->owner;
	rx_wincfg c = { .cookie = (uint64_t)(ULONG_PTR)w->h, .owner = o ? o->top->native : 0, .flags = flags, .state = state, .r = { at.left, at.top, at.right, at.bottom }, .title = "", .opacity = t->alpha,
		.noactivate = w->q && w->q->in->active != w };
	if (w->style & WS_THICKFRAME && state != RXS_FULLSCREEN) {
		MINMAXINFO m;
		HWND h = w->h;
		minmax_info(w, &m);
		if (!wnd_peek(h) || w->top != t) return;
		c.minw = max(0, m.ptMinTrackSize.x - t->frame.left - t->frame.right); c.minh = max(0, m.ptMinTrackSize.y - t->frame.top - t->frame.bottom);
		c.maxw = m.ptMaxTrackSize.x >= metric(SM_CXMAXTRACK) ? 0 : m.ptMaxTrackSize.x - t->frame.left - t->frame.right;
		c.maxh = m.ptMaxTrackSize.y >= metric(SM_CYMAXTRACK) ? 0 : m.ptMaxTrackSize.y - t->frame.top - t->frame.bottom;
	}
	t->placed = at;
	t->flags = flags;
	t->state = state;
	if (t->native) { drv->change(t->native, what | RXC_OWNER, &c); return; }
	AUTOFREE char *title = w->text ? ansi_of(CP_UTF8, w->text, -1) : NULL;
	if (title) c.title = title;
	t->heard = RXS_HIDDEN;
	t->native = drv->window(&c);
	t->cursor = 0;
	if (!t->native) return;
	native_icon(w);
	if (w->shape) SetWindowRgn(w->h, (HRGN)-2, FALSE);
	t->shown = TRUE;
}
void native_title(struct wnd *w)
{
	if (!w->top || !w->top->native) return;
	AUTOFREE char *s = ansi_of(CP_UTF8, w->text ? w->text : L"", -1);
	rx_wincfg c = { .title = s, .flags = w->top->flags, .state = w->top->state };
	drv->change(w->top->native, RXC_TITLE, &c);
}
void native_icon(struct wnd *w)
{
	if (!w->top || !w->top->native) return;
	HICON h = w->icon ? w->icon : w->cls->icon ? w->cls->icon : w->iconsm;
	struct wnd *o = w;
	while (!h && (o = o->owner)) h = o->icon ? o->icon : o->cls->icon;
	const struct icon *i = h ? icon_get(h) : NULL;
	drv->icon(w->top->native, i ? i->px : NULL, i ? i->w : 0, i ? i->h : 0);
}
void wnd_state_changed(struct wnd *w) { if (is_top(w)) native_update(w); }

/* ---- making one ----------------------------------------------------------------------------------------------------------- */

struct create { CREATESTRUCTW cs; const char *namea, *classa; BOOL ansi; };

static LRESULT send_create(struct wnd *w, UINT msg, struct create *k)
{
	/* the program gets the strings as it gave them */
	if (!k->ansi || !w->ansi) return send(w, msg, 0, (LPARAM)&k->cs);
	CREATESTRUCTA a;
	memcpy(&a, &k->cs, sizeof a);
	a.lpszName = k->namea;
	a.lpszClass = k->classa;
	return call_proc(w->proc, TRUE, w->h, msg, 0, (LPARAM)&a);
}

static void parent_notify(struct wnd *w, UINT msg)
{
	if (w->ex & WS_EX_NOPARENTNOTIFY) return;
	for (struct wnd *p = w; p->style & WS_CHILD && p->parent && p->parent != desktop && p->parent != msgroot; p = p->parent) send(p->parent, WM_PARENTNOTIFY, MAKEWPARAM(msg, w->id), (LPARAM)w->h);
}

/* where a window goes when the program leaves that to us: one step further each time */
static void default_place(RECT *r, BOOL pos, BOOL size)
{
	static LONG n;
	RECT w = first_monitor(TRUE);
	int step = metric(SM_CYCAPTION) + metric(SM_CYSIZEFRAME), cx = rc_w(r), cy = rc_h(r);
	if (size) { cx = rc_w(&w) * 3 / 4; cy = rc_h(&w) * 3 / 4; }
	if (pos) {
		int k = InterlockedIncrement(&n) % 10;
		r->left = w.left + k * step;
		r->top = w.top + k * step;
	}
	r->right = r->left + cx;
	r->bottom = r->top + cy;
}

static HWND create(struct create *k, const WCHAR *name, HINSTANCE inst)
{
	CREATESTRUCTW *c = &k->cs;
	struct queue *q = queue_get();
	struct wnd *parent = NULL, *owner = NULL;
	if (!q) return NULL;
	BOOL msgonly = c->hwndParent == HWND_MESSAGE;
	if (c->hwndParent && !msgonly) {
		parent = wnd_get(c->hwndParent);
		if (!parent) return NULL;
		if (parent == desktop) parent = NULL;
	}
	if (c->style & WS_CHILD && !parent && !msgonly) { SetLastError(ERROR_TLW_WITH_WSCHILD); return NULL; }
	if (parent && !(c->style & WS_CHILD)) { owner = top_of(parent); if (!owner && parent->parent == msgroot) { msgonly = TRUE; } parent = NULL; }
	if (parent && (parent == msgroot || parent->msgonly)) msgonly = TRUE;

	user_lock();
	struct cls *cls = class_find(name, inst);
	if (!cls) { user_unlock(); BOOL more = class_more(name); user_lock(); if (more) cls = class_find(name, inst); }
	if (cls) cls->users++;
	user_unlock();
	if (!cls) { SetLastError(ERROR_CANNOT_FIND_WND_CLASS); return NULL; }
	struct wnd *w = wnd_new();
	if (!w) { cls->users--; return NULL; }

	/* what the style lacks or implies */
	DWORD style = c->style, ex = c->dwExStyle & ~(DWORD)0;
	if (!(style & (WS_CHILD | WS_POPUP))) style |= WS_CAPTION | WS_CLIPSIBLINGS;                     /* WS_OVERLAPPED always has a title bar */
	if (style & WS_POPUP) style |= WS_CLIPSIBLINGS;
	if (style & (WS_DLGFRAME | WS_THICKFRAME) && !(style & WS_CHILD)) ex |= WS_EX_WINDOWEDGE;
	if (ex & WS_EX_DLGMODALFRAME) ex |= WS_EX_WINDOWEDGE;
	if (style & WS_CHILD && !(style & (WS_CAPTION & ~WS_BORDER)) && !(style & WS_THICKFRAME)) ex &= ~(DWORD)WS_EX_WINDOWEDGE;
	BOOL overlapped = !(style & (WS_CHILD | WS_POPUP)), ddpos = overlapped && c->x == CW_USEDEFAULT, ddsize = overlapped && c->cx == CW_USEDEFAULT;
	int showcmd = c->x == CW_USEDEFAULT && c->y != CW_USEDEFAULT && overlapped ? c->y : -1;
	RECT r = { ddpos ? 0 : c->x == CW_USEDEFAULT ? 0 : c->x, ddpos ? 0 : c->x == CW_USEDEFAULT ? 0 : c->y, 0, 0 };
	r.right = r.left + (c->cx == CW_USEDEFAULT ? 0 : max(c->cx, 0));
	r.bottom = r.top + (c->cx == CW_USEDEFAULT ? 0 : max(c->cy, 0));
	if (ddpos || ddsize) default_place(&r, ddpos, ddsize);

	w->cls = cls;
	w->proc = cls->proc;
	w->ansi = cls->ansi;
	w->inst = c->hInstance;
	w->style = style & ~(DWORD)WS_VISIBLE;
	w->ex = ex;
	w->q = q;
	w->msgonly = msgonly;
	w->nosize = 1;
	w->minpos = w->maxpos = (POINT){ -1, -1 };
	w->dpictx = q->dpictx;
	w->defplace = ddpos;
	w->firstshow = 1;
	w->cbextra = cls->cbwnd;
	if (w->cbextra) w->extra = mem_get(w->cbextra);
	if (style & WS_CHILD) w->id = (ULONG_PTR)c->hMenu;
	if (style & WS_SYSMENU) w->sysmenu = NULL;
	if (cls->style & CS_NOCLOSE) w->style |= 0;
	w->r = w->c = r;
	w->normal = r;
	w->parent = msgonly && !parent ? msgroot : parent ? parent : desktop;
	w->owner = owner;
	if (style & (WS_HSCROLL | WS_VSCROLL)) { w->sb = mem_get(2 * sizeof *w->sb); if (w->sb) w->sb[0].max = w->sb[1].max = 100; }
	if (is_top(w)) {
		w->top = mem_get(sizeof *w->top);
		if (w->top) { w->top->w = w; w->top->alpha = 255; }
		if (!drv) desk_open();
	}
	q->nwnd++;
	c->style = style;
	c->dwExStyle = ex;
	c->x = r.left; c->y = r.top; c->cx = rc_w(&r); c->cy = rc_h(&r);

	/* a hook may forbid it, or put it elsewhere */
	if (hook_any(WH_CBT)) {
		CBT_CREATEWNDW h = { c, HWND_TOP };
		if (hook_call(WH_CBT, HCBT_CREATEWND, (WPARAM)w->h, (LPARAM)&h, FALSE)) { wnd_destroy(w); return NULL; }
		if (c->x != r.left || c->y != r.top || c->cx != rc_w(&r) || c->cy != rc_h(&r)) { r = (RECT){ c->x, c->y, c->x + max(c->cx, 0), c->y + max(c->cy, 0) }; w->r = w->c = w->normal = r; }
	}
	if (style & WS_THICKFRAME || !(style & (WS_POPUP | WS_CHILD))) {
		MINMAXINFO m;
		minmax_info(w, &m);
		int cx = min(max(rc_w(&r), (int)m.ptMinTrackSize.x), (int)m.ptMaxTrackSize.x), cy = min(max(rc_h(&r), (int)m.ptMinTrackSize.y), (int)m.ptMaxTrackSize.y);
		if (!w->h) return NULL;
		if (style & (WS_THICKFRAME | WS_CAPTION)) { r.right = r.left + cx; r.bottom = r.top + cy; w->r = w->c = w->normal = r; }
	}
	user_lock();
	z_link(w, NULL);
	if (style & WS_CHILD) { z_unlink(w); z_link(w, (struct wnd *)1); }                          /* a new child is below its sisters */
	user_unlock();

	HWND h = w->h;
	/* the menu is there before the client area is measured */
	if (!(style & WS_CHILD)) {
		if (c->hMenu) w->menu = c->hMenu;
		else if (cls->menu) w->menu = c->hMenu = LoadMenuW(cls->inst, cls->menu);
	}
	/* WM_NCCREATE keeps the title: DefWindowProc does it */
	if (!send_create(w, WM_NCCREATE, k)) { if (wnd_peek(h)) wnd_destroy(w); return NULL; }
	if (!wnd_peek(h)) return NULL;
	RECT cr = w->r;
	nc_size(w, &cr, TRUE);
	if (!wnd_peek(h)) return NULL;
	w->c = cr;
	if (send_create(w, WM_CREATE, k) == -1) { if (wnd_peek(h)) wnd_destroy(w); return NULL; }
	if (!wnd_peek(h)) return NULL;
	if (w->nosize && !(style & (WS_MINIMIZE | WS_MAXIMIZE)) && !is_top(w)) {
		w->nosize = 0;
		send(w, WM_SIZE, SIZE_RESTORED, MAKELPARAM(rc_w(&w->c), rc_h(&w->c)));
		if (!wnd_peek(h)) return NULL;
		send(w, WM_MOVE, 0, MAKELPARAM(w->c.left, w->c.top));
		if (!wnd_peek(h)) return NULL;
	}
	if (style & (WS_MINIMIZE | WS_MAXIMIZE)) {
		w->style &= ~(DWORD)(WS_MINIMIZE | WS_MAXIMIZE);
		if (!(style & WS_VISIBLE)) { w->style |= style & (WS_MINIMIZE | WS_MAXIMIZE); }
	}
	parent_notify(w, WM_CREATE);
	if (!wnd_peek(h)) return NULL;
	event_notify(EVENT_OBJECT_CREATE, h, OBJID_WINDOW, 0);
	if (style & WS_VISIBLE) {
		int cmd = style & WS_MAXIMIZE ? SW_SHOWMAXIMIZED : style & WS_MINIMIZE ? SW_SHOWMINIMIZED : showcmd >= 0 ? showcmd : style & WS_CHILD ? SW_SHOWNA : SW_SHOW;
		if (style & WS_CHILD && cmd == SW_SHOWNA) wnd_place(w, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW | SWP_NOSENDCHANGING);
		else show_window(w, cmd);
		if (!wnd_peek(h)) return NULL;
	}
	if (hook_any(WH_SHELL) && is_top(w) && !owner) hook_call(WH_SHELL, HSHELL_WINDOWCREATED, (WPARAM)h, 0, FALSE);
	return h;
}

EXPORT HWND WINAPI CreateWindowExW(DWORD ex, LPCWSTR cls, LPCWSTR name, DWORD style, int x, int y, int cx, int cy, HWND parent, HMENU menu, HINSTANCE inst, LPVOID param)
{
	struct create k = { { param, inst, menu, parent, cy, cx, y, x, (LONG)style, name, cls, ex }, NULL, NULL, FALSE };
	MDICREATESTRUCTW m;
	if (ex & WS_EX_MDICHILD) {
		struct wnd *p = wnd_get(parent);
		if (!p) return NULL;
		m = (MDICREATESTRUCTW){ cls, name, inst, x, y, cx, cy, style, (LPARAM)param };
		k.cs.lpCreateParams = &m;
		if (!(GetWindowLongW(parent, GWL_STYLE) & MDIS_ALLCHILDSTYLES)) k.cs.style = (LONG)((style & (WS_MINIMIZE | WS_MAXIMIZE | WS_VISIBLE | WS_HSCROLL | WS_VSCROLL | WS_DISABLED)) | WS_CHILD | WS_CLIPSIBLINGS | WS_OVERLAPPEDWINDOW);
		k.cs.style |= WS_CHILD;
		if (x == CW_USEDEFAULT || cx == CW_USEDEFAULT) {
			int n = 0;
			RECT c = p->c;
			for (struct wnd *i = p->child; i; i = i->next) n++;
			int s = metric(SM_CYCAPTION) + metric(SM_CYSIZEFRAME);
			if (x == CW_USEDEFAULT) { k.cs.x = n % 10 * s; k.cs.y = n % 10 * s; }
			if (cx == CW_USEDEFAULT) { k.cs.cx = rc_w(&c) * 3 / 4; k.cs.cy = rc_h(&c) * 3 / 4; }
		}
	}
	return create(&k, cls, inst);
}
EXPORT HWND WINAPI CreateWindowExA(DWORD ex, LPCSTR cls, LPCSTR name, DWORD style, int x, int y, int cx, int cy, HWND parent, HMENU menu, HINSTANCE inst, LPVOID param)
{
	AUTOFREE WCHAR *wc = IS_INTRESOURCE(cls) ? NULL : wide_of(CP_ACP, cls, -1), *wn = NULL;
	if (name && *(const BYTE *)name == 0xff) { wn = mem_get(8); if (wn) { wn[0] = 0xffff; memcpy(wn + 1, name + 1, 2); } }        /* a resource number */
	else if (name) wn = wide_of(CP_ACP, name, -1);
	struct create k = { { param, inst, menu, parent, cy, cx, y, x, (LONG)style, wn, wc ? wc : (LPCWSTR)cls, ex }, name, cls, TRUE };
	if (ex & WS_EX_MDICHILD) return CreateWindowExW(ex, k.cs.lpszClass, wn, style, x, y, cx, cy, parent, menu, inst, param);
	return create(&k, k.cs.lpszClass, inst);
}

/* ---- ending one --------------------------------------------------------------------------------------------------------------- */

static void send_destroy(struct wnd *w)
{
	HWND h = w->h;
	event_notify(EVENT_OBJECT_DESTROY, h, OBJID_WINDOW, 0);
	clip_window_gone(w);
	send(w, WM_DESTROY, 0, 0);
	if (!wnd_peek(h)) return;
	for (struct wnd *c = w->child, *n; c; c = n) { n = c->next; if (c->q == w->q || c->q->gone) send_destroy(c); else SendMessageW(c->h, WM_DESTROY, 0, 0); }
}

static void end(struct wnd *w)
{
	HWND h = w->h;
	while (w->child) {
		struct wnd *c = w->child;
		if (c->q != w->q && !c->q->gone) { user_lock(); z_unlink(c); c->parent = msgroot; z_link(c, NULL); user_unlock(); PostMessageW(c->h, WM_CLOSE, 0, 0); continue; }
		end(c);
	}
	send(w, WM_NCDESTROY, 0, 0);
	if (!wnd_peek(h)) return;
	wnd_forget(w);
	timer_kill_window(h);
	menu_window_gone(w);
	dcs_forget(w);
	gfx_forget(w);
	user_lock();
	z_unlink(w);
	paint_forget(w);
	for (struct post **p = &w->q->post; *p;) { struct post *m = *p; if (m->m.hwnd == h) { *p = m->next; if (!m->next) w->q->postend = p; mem_put(m); } else p = &m->next; }
	w->q->nwnd--;
	user_unlock();
	if (w->shape) DeleteObject(w->shape);
	if (w->menu && !(w->style & WS_CHILD)) DestroyMenu(w->menu);
	if (w->sysmenu) DestroyMenu(w->sysmenu);
	if (w->top) {
		if (w->top->native) drv->destroy(w->top->native);
		surf_free(w->top);
		mem_put(w->top->title);
		mem_put(w->top);
	}
	while (w->props) { struct prop *p = w->props; w->props = p->next; mem_put(p); }
	mem_put(w->text);
	mem_put(w->sb);
	mem_put(w->extra);
	user_lock();
	w->cls->users--;
	user_unlock();
	wnd_free(w);
}

/* who becomes active when w goes: its owner, or the topmost other window of the thread */
struct wnd *active_next(struct wnd *w)
{
	if (w->owner && w->owner->style & WS_VISIBLE && !(w->owner->style & WS_DISABLED)) return w->owner;
	struct wnd *r = NULL;
	user_lock();
	for (struct wnd *s = desktop->child; s && !r; s = s->next)
		if (s != w && s->q == w->q && (s->style & (WS_VISIBLE | WS_DISABLED | WS_MINIMIZE)) == WS_VISIBLE && !(s->ex & (WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW)) && s->owner != w && !s->dead) r = s;
	user_unlock();
	return r;
}

BOOL wnd_destroy(struct wnd *w)
{
	HWND h = w->h;
	if (w->dead) return TRUE;
	if (hook_any(WH_CBT) && hook_call(WH_CBT, HCBT_DESTROYWND, (WPARAM)h, 0, FALSE)) return FALSE;
	if (!wnd_peek(h)) return TRUE;
	if (hook_any(WH_SHELL) && is_top(w) && !w->owner) hook_call(WH_SHELL, HSHELL_WINDOWDESTROYED, (WPARAM)h, 0, FALSE);
	w->dead = 1;
	parent_notify(w, WM_DESTROY);
	if (!wnd_peek(h)) return TRUE;
	/* the windows it owns go first */
	for (;;) {
		struct wnd *o = NULL;
		user_lock();
		for (struct wnd *s = w->parent == desktop ? desktop->child : NULL; s && !o; s = s->next) if (s->owner == w && !s->dead) o = s;
		user_unlock();
		if (!o) break;
		if (o->q == w->q) wnd_destroy(o); else { o->owner = NULL; PostMessageW(o->h, WM_CLOSE, 0, 0); }
		if (!wnd_peek(h)) return TRUE;
	}
	if (w->style & WS_VISIBLE) {
		if (is_top(w)) show_window(w, SW_HIDE);
		else wnd_place(w, NULL, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_HIDEWINDOW | SWP_NOSENDCHANGING);
		if (!wnd_peek(h)) return TRUE;
	} else if (w->q->in->active == w) set_active(active_next(w), WA_ACTIVE, TRUE);
	if (!wnd_peek(h)) return TRUE;
	send_destroy(w);
	if (wnd_peek(h)) end(w);
	return TRUE;
}
EXPORT WINBOOL WINAPI DestroyWindow(HWND h)
{
	struct wnd *w = wnd_mine(h);
	if (!w || w == desktop || w == msgroot) { if (w) SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
	return wnd_destroy(w);
}

/* a thread that ends takes its windows along, without asking them */
void wnd_thread_gone(struct queue *q)
{
	for (int i = 1; i < 16384; i++) {
		struct wnd *w = table[i];
		if (!w || w->q != q) continue;
		w->proc = DefWindowProcW;
		w->ansi = FALSE;
		if (!w->dead && (is_top(w) || w->parent->q != q)) { wnd_destroy(w); i = 0; }
	}
	for (int i = 1; i < 16384; i++) if (table[i] && table[i]->q == q) { struct wnd *w = table[i]; w->proc = DefWindowProcW; end(w); }
}

/* ---- the two windows that are always there ----------------------------------------------------------------------------------------- */

static LRESULT CALLBACK desktop_proc(HWND h, UINT m, WPARAM w, LPARAM l)
{
	if (m == WM_ERASEBKGND) return 1;
	return DefWindowProcW(h, m, w, l);
}

void windows_init(void)
{
	class_system(L"#32769", 0, desktop_proc, 0, NULL, (HBRUSH)(COLOR_BACKGROUND + 1));
	class_system(L"Message", 0, DefWindowProcW, 0, NULL, NULL);
	static struct queue none;
	static struct input nothing;
	none.in = &nothing;
	none.postend = &none.post;
	none.sentend = &none.sent;
	none.hwend = &none.hw;
	desktop = wnd_new();
	msgroot = wnd_new();
	struct wnd *w[2] = { desktop, msgroot };
	for (int i = 0; i < 2; i++) {
		w[i]->cls = class_find(i ? L"Message" : L"#32769", NULL);
		w[i]->proc = w[i]->cls->proc;
		w[i]->style = WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS | (i ? 0 : WS_VISIBLE);
		w[i]->q = &none;
		w[i]->r = w[i]->c = (RECT){ 0, 0, 1024, 768 };
	}
	msgroot->msgonly = 1;
}
EXPORT HWND WINAPI GetDesktopWindow(void) { if (!drv) desk_open(); return desktop->h; }
EXPORT HWND WINAPI GetShellWindow(void) { return NULL; }
EXPORT HWND WINAPI GetProgmanWindow(void) { return NULL; }
EXPORT HWND WINAPI GetTaskmanWindow(void) { return NULL; }
