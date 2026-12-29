/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * win_x11.c: windows of user32.dll on an X11 desktop.
 *
 * One connection for the process. The input thread of user32 calls wait();
 * every other function may come from any thread. Pixels are shared with the
 * server (MIT-SHM, over a passed descriptor when it can), so showing a window
 * copies nothing on our side.
 */
#include "win_x11.h"
#include <X11/Xlib-xcb.h>
#include <X11/extensions/XInput2.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/Xfixes.h>
#include <X11/extensions/Xrandr.h>
#include <X11/extensions/shape.h>
#include <xcb/shm.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <sys/eventfd.h>
#include <sys/ipc.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <time.h>
#include <unistd.h>

Display *dpy;
Window root, helper;
int xi_opcode, xfixes_event, randr_event, xkb_event;
pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
Time last_time;
Atom atom[NATOMS];

static const char *const atom_name[NATOMS] = { "WM_PROTOCOLS", "WM_DELETE_WINDOW", "WM_TAKE_FOCUS", "WM_STATE", "WM_CHANGE_STATE", "_NET_WM_PING", "_NET_WM_PID", "_NET_WM_NAME", "_NET_WM_STATE",
	"_NET_WM_STATE_FULLSCREEN", "_NET_WM_STATE_MAXIMIZED_VERT", "_NET_WM_STATE_MAXIMIZED_HORZ", "_NET_WM_STATE_HIDDEN", "_NET_WM_STATE_ABOVE", "_NET_WM_STATE_SKIP_TASKBAR",
	"_NET_WM_STATE_SKIP_PAGER", "_NET_WM_STATE_DEMANDS_ATTENTION", "_NET_WM_WINDOW_TYPE", "_NET_WM_WINDOW_TYPE_NORMAL", "_NET_WM_WINDOW_TYPE_DIALOG", "_NET_WM_WINDOW_TYPE_UTILITY",
	"_NET_WM_WINDOW_TYPE_POPUP_MENU", "_NET_WM_WINDOW_OPACITY", "_NET_WM_BYPASS_COMPOSITOR", "_NET_WM_ICON", "_NET_WM_USER_TIME", "_NET_WM_MOVERESIZE", "_NET_ACTIVE_WINDOW", "_NET_WORKAREA",
	"_NET_CURRENT_DESKTOP", "_NET_SUPPORTING_WM_CHECK", "_NET_SUPPORTED", "_MOTIF_WM_HINTS", "UTF8_STRING", "CLIPBOARD", "TARGETS", "TIMESTAMP", "MULTIPLE", "INCR", "_RANIX_CLIP", "XdndAware",
	"XdndEnter", "XdndPosition", "XdndStatus", "XdndLeave", "XdndDrop", "XdndFinished", "XdndSelection", "XdndActionCopy", "XdndTypeList", "text/uri-list" };

static int wakefd = -1, screen, shm_event = -1, shm_fd, have_shm, broken, have_wm;
static char app[128];
static struct win *hash[256];

uint32_t now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint32_t)(t.tv_sec * 1000 + t.tv_nsec / 1000000); }
void x_wake(void) { uint64_t one = 1; if (wakefd >= 0 && write(wakefd, &one, 8) < 0) return; }

/* a window can be gone on the server before we know: errors about it are no reason to end the program */
static int on_error(Display *d, XErrorEvent *e) { (void)d; (void)e; return 0; }
static int on_io_error(Display *d) { (void)d; broken = 1; return 0; }
static void on_io_exit(Display *d, void *p) { (void)d; (void)p; broken = 1; }

struct win *win_find(Window id)
{
	for (struct win *w = hash[(id ^ id >> 8) & 255]; w; w = w->next) if (w->id == id) return w;
	return NULL;
}
static void win_put(struct win *w)
{
	pthread_mutex_lock(&lock);
	struct win **h = &hash[(w->id ^ w->id >> 8) & 255];
	w->next = *h;
	*h = w;
	pthread_mutex_unlock(&lock);
}

unsigned long prop_get(Window w, Atom prop, Atom type, int format, unsigned char **data)
{
	Atom t;
	int f;
	unsigned long n, left;
	*data = NULL;
	int r = XGetWindowProperty(dpy, w, prop, 0, 0x1fffffff, False, type, &t, &f, &n, &left, data);
	round_done();
	if (r != Success || !*data) return 0;
	if (f != format) { XFree(*data); *data = NULL; return 0; }
	return n;
}

/* ---- what the window manager is told -------------------------------------------------------------- */

static void to_root(Window w, Atom type, long a, long b, long c, long d, long e)
{
	XEvent ev = { .xclient = { .type = ClientMessage, .window = w, .message_type = type, .format = 32, .data.l = { a, b, c, d, e } } };
	XSendEvent(dpy, root, False, SubstructureRedirectMask | SubstructureNotifyMask, &ev);
}

static int wm_there(void)
{
	unsigned char *p;
	Window w = 0;
	if (prop_get(root, atom[A_NET_SUPPORTING_WM_CHECK], XA_WINDOW, 32, &p)) w = *(long *)p;
	if (p) XFree(p);
	/* a window manager that ended leaves the property: its window must be there */
	if (w && prop_get(w, atom[A_NET_SUPPORTING_WM_CHECK], XA_WINDOW, 32, &p)) { XFree(p); return 1; }
	return 0;
}

static void set_long(Window w, int a, Atom type, const long *v, int n) { XChangeProperty(dpy, w, atom[a], type, 32, PropModeReplace, (unsigned char *)v, n); }

static void set_title(struct win *w, const char *s)
{
	if (!s) s = "";
	XChangeProperty(dpy, w->id, atom[A_NET_WM_NAME], atom[A_UTF8_STRING], 8, PropModeReplace, (const unsigned char *)s, (int)strlen(s));
	Xutf8SetWMProperties(dpy, w->id, s, s, NULL, 0, NULL, NULL, NULL);
}

static void set_hints(struct win *w, const rx_wincfg *c)
{
	XSizeHints h = { .flags = (c->flags & RXW_ANYPLACE ? 0 : PPosition | USPosition) | PSize | USSize | PWinGravity, .x = c->r.left, .y = c->r.top, .width = c->r.right - c->r.left, .height = c->r.bottom - c->r.top,
		.win_gravity = StaticGravity };          /* our numbers are those of the inside, not of the frame */
	if (!(c->flags & RXW_RESIZE) && c->state != RXS_FULLSCREEN && c->state != RXS_MAXIMIZED) {
		h.flags |= PMinSize | PMaxSize;
		h.min_width = h.max_width = h.width > 0 ? h.width : 1;
		h.min_height = h.max_height = h.height > 0 ? h.height : 1;
	} else if (c->state != RXS_FULLSCREEN) {
		if (c->minw > 0 || c->minh > 0) { h.flags |= PMinSize; h.min_width = c->minw > 0 ? c->minw : 1; h.min_height = c->minh > 0 ? c->minh : 1; }
		if (c->maxw > 0 || c->maxh > 0) { h.flags |= PMaxSize; h.max_width = c->maxw > 0 ? c->maxw : 32767; h.max_height = c->maxh > 0 ? c->maxh : 32767; }
	}
	XSetWMNormalHints(dpy, w->id, &h);
}

static void set_kind(struct win *w, const rx_wincfg *c)
{
	uint32_t f = c->flags;
	/* Motif hints: functions and decorations */
	long m[5] = { 3, 0, 0, 0, 0 };
	if (f & RXW_FRAME) {
		m[1] = 4 | 32 | (f & RXW_RESIZE ? 2 : 0) | (f & RXW_MINBOX ? 8 : 0) | (f & RXW_MAXBOX ? 16 : 0);        /* move, close, resize, minimize, maximize */
		m[2] = 2 | 8 | 16 | (f & RXW_RESIZE ? 4 : 0) | (f & RXW_MINBOX ? 32 : 0) | (f & RXW_MAXBOX ? 64 : 0);   /* border, title, menu, handles, buttons */
	} else m[1] = 1;                                /* everything is allowed, nothing is drawn */
	set_long(w->id, A_MOTIF_WM_HINTS, atom[A_MOTIF_WM_HINTS], m, 5);
	long type = (long)atom[f & RXW_POPUP ? A_NET_WM_WINDOW_TYPE_POPUP_MENU : f & RXW_DIALOG ? A_NET_WM_WINDOW_TYPE_DIALOG : f & RXW_TOOL ? A_NET_WM_WINDOW_TYPE_UTILITY : A_NET_WM_WINDOW_TYPE_NORMAL];
	set_long(w->id, A_NET_WM_WINDOW_TYPE, XA_ATOM, &type, 1);
	XWMHints h = { .flags = InputHint | StateHint, .input = !(f & (RXW_NOFOCUS | RXW_DISABLED)), .initial_state = c->state == RXS_MINIMIZED ? IconicState : NormalState };
	XSetWMHints(dpy, w->id, &h);
}

/* before the window is shown the state is a property, after that a wish sent to the window manager */
static void set_state(struct win *w, uint32_t flags, uint32_t state)
{
	int max = state == RXS_MAXIMIZED, full = state == RXS_FULLSCREEN;
	if (!w->mapped) {
		long s[8];
		int n = 0;
		if (max) { s[n++] = atom[A_NET_WM_STATE_MAXIMIZED_VERT]; s[n++] = atom[A_NET_WM_STATE_MAXIMIZED_HORZ]; }
		if (full) s[n++] = atom[A_NET_WM_STATE_FULLSCREEN];
		if (flags & RXW_TOPMOST) s[n++] = atom[A_NET_WM_STATE_ABOVE];
		if (flags & RXW_TOOL) { s[n++] = atom[A_NET_WM_STATE_SKIP_TASKBAR]; s[n++] = atom[A_NET_WM_STATE_SKIP_PAGER]; }
		if (n) set_long(w->id, A_NET_WM_STATE, XA_ATOM, s, n); else XDeleteProperty(dpy, w->id, atom[A_NET_WM_STATE]);
	} else {
		if (max != (w->state == RXS_MAXIMIZED)) to_root(w->id, atom[A_NET_WM_STATE], max, atom[A_NET_WM_STATE_MAXIMIZED_VERT], atom[A_NET_WM_STATE_MAXIMIZED_HORZ], 1, 0);
		if (full != (w->state == RXS_FULLSCREEN)) to_root(w->id, atom[A_NET_WM_STATE], full, atom[A_NET_WM_STATE_FULLSCREEN], 0, 1, 0);
		if ((flags ^ w->flags) & RXW_TOPMOST) to_root(w->id, atom[A_NET_WM_STATE], !!(flags & RXW_TOPMOST), atom[A_NET_WM_STATE_ABOVE], 0, 1, 0);
		if ((flags ^ w->flags) & RXW_TOOL) to_root(w->id, atom[A_NET_WM_STATE], !!(flags & RXW_TOOL), atom[A_NET_WM_STATE_SKIP_TASKBAR], atom[A_NET_WM_STATE_SKIP_PAGER], 1, 0);
	}
	if (full || w->state == RXS_FULLSCREEN) { long on = full; set_long(w->id, A_NET_WM_BYPASS_COMPOSITOR, XA_CARDINAL, &on, 1); }
}

static void set_opacity(struct win *w, uint32_t o)
{
	if (o >= 255) { XDeleteProperty(dpy, w->id, atom[A_NET_WM_WINDOW_OPACITY]); return; }
	long v = (long)(o * 0x01010101u);
	set_long(w->id, A_NET_WM_WINDOW_OPACITY, XA_CARDINAL, &v, 1);
}

static void set_through(struct win *w, int on)
{
	if (on) { XserverRegion r = XFixesCreateRegion(dpy, NULL, 0); XFixesSetWindowShapeRegion(dpy, w->id, ShapeInput, 0, 0, r); XFixesDestroyRegion(dpy, r); }
	else XFixesSetWindowShapeRegion(dpy, w->id, ShapeInput, 0, 0, None);
}

/* ---- windows -------------------------------------------------------------------------------------------- */

static int clamp(int v) { return v < 1 ? 1 : v > 32767 ? 32767 : v; }

static void show(struct win *w, const rx_wincfg *c)
{
	if (c->noactivate || c->flags & RXW_NOFOCUS) { long zero = 0; set_long(w->id, A_NET_WM_USER_TIME, XA_CARDINAL, &zero, 1); }
	else if (last_time) { long t = (long)last_time; set_long(w->id, A_NET_WM_USER_TIME, XA_CARDINAL, &t, 1); }
	w->mapped = 1;
	if (c->flags & RXW_POPUP) XMapRaised(dpy, w->id); else XMapWindow(dpy, w->id);
}

static uint64_t x_window(const rx_wincfg *c)
{
	struct win *w = calloc(1, sizeof *w);
	XVisualInfo vi;
	if (!w || broken) { free(w); return 0; }
	int cw = clamp(c->r.right - c->r.left), ch = clamp(c->r.bottom - c->r.top);
	w->visual = DefaultVisual(dpy, screen);
	w->depth = DefaultDepth(dpy, screen);
	if (c->flags & RXW_ALPHA && XMatchVisualInfo(dpy, screen, 32, TrueColor, &vi)) { w->visual = vi.visual; w->depth = 32; w->cmap = XCreateColormap(dpy, root, vi.visual, AllocNone); }
	XSetWindowAttributes a = { .background_pixmap = None, .border_pixel = 0, .bit_gravity = NorthWestGravity, .override_redirect = !!(c->flags & RXW_POPUP), .colormap = w->cmap ? w->cmap : DefaultColormap(dpy, screen),
		.event_mask = KeyPressMask | KeyReleaseMask | ButtonPressMask | ButtonReleaseMask | PointerMotionMask | EnterWindowMask | LeaveWindowMask | FocusChangeMask | StructureNotifyMask | ExposureMask | PropertyChangeMask };
	w->id = XCreateWindow(dpy, root, c->r.left, c->r.top, cw, ch, 0, w->depth, InputOutput, w->visual, CWBackPixmap | CWBorderPixel | CWBitGravity | CWOverrideRedirect | CWColormap | CWEventMask, &a);
	w->cookie = c->cookie;
	w->x = c->r.left; w->y = c->r.top; w->w = cw; w->h = ch;
	w->gc = XCreateGC(dpy, w->id, 0, NULL);
	w->seen = RXS_NORMAL;
	win_put(w);
	XClassHint cls = { app, app };
	XSetClassHint(dpy, w->id, &cls);
	long pid = getpid();
	set_long(w->id, A_NET_WM_PID, XA_CARDINAL, &pid, 1);
	Atom pr[3] = { atom[A_WM_DELETE_WINDOW], atom[A_NET_WM_PING], atom[A_WM_TAKE_FOCUS] };
	XSetWMProtocols(dpy, w->id, pr, 2);
	long dnd = 5;
	set_long(w->id, A_XdndAware, XA_ATOM, &dnd, 1);
	set_title(w, c->title);
	set_kind(w, c);
	set_hints(w, c);
	if (c->owner) { w->owner = ((struct win *)c->owner)->id; XSetTransientForHint(dpy, w->id, w->owner); }
	if (c->opacity < 255) set_opacity(w, c->opacity);
	if (c->flags & RXW_THROUGH) set_through(w, 1);
	set_state(w, c->flags, c->state);
	w->flags = c->flags;
	w->state = c->state;
	if (c->state != RXS_HIDDEN) show(w, c);
	XFlush(dpy);
	return (uint64_t)w;
}

static void x_change(uint64_t win, uint32_t what, const rx_wincfg *c)
{
	struct win *w = (struct win *)win;
	int cw = clamp(c->r.right - c->r.left), ch = clamp(c->r.bottom - c->r.top);
	if (what & RXC_TITLE) set_title(w, c->title);
	if (what & RXC_OWNER) { w->owner = c->owner ? ((struct win *)c->owner)->id : 0; if (w->owner) XSetTransientForHint(dpy, w->id, w->owner); else XDeleteProperty(dpy, w->id, XA_WM_TRANSIENT_FOR); }
	if (what & RXC_OPACITY) set_opacity(w, c->opacity);
	if (what & RXC_FLAGS) {
		set_kind(w, c);
		if ((c->flags ^ w->flags) & RXW_THROUGH) set_through(w, !!(c->flags & RXW_THROUGH));
		if ((c->flags ^ w->flags) & RXW_POPUP) { XSetWindowAttributes a = { .override_redirect = !!(c->flags & RXW_POPUP) }; XChangeWindowAttributes(dpy, w->id, CWOverrideRedirect, &a); }
	}
	if (what & (RXC_RECT | RXC_LIMITS | RXC_FLAGS | RXC_STATE)) set_hints(w, c);
	if (what & (RXC_STATE | RXC_FLAGS)) {
		if (c->state == RXS_HIDDEN) {
			if (w->mapped) { XWithdrawWindow(dpy, w->id, screen); w->mapped = 0; }
			set_state(w, c->flags, c->state);
		} else {
			set_state(w, c->flags, c->state == RXS_MINIMIZED && w->mapped ? w->state : c->state);
			if (!w->mapped) show(w, c);
			else if (c->state == RXS_MINIMIZED && w->state != RXS_MINIMIZED) XIconifyWindow(dpy, w->id, screen);
			else if (w->state == RXS_MINIMIZED && c->state != RXS_MINIMIZED) XMapWindow(dpy, w->id);
		}
		w->state = c->state;
		w->flags = c->flags;
	}
	/* a maximized window is where the window manager put it */
	if (what & RXC_RECT && c->state != RXS_MAXIMIZED && c->state != RXS_MINIMIZED) {
		pthread_mutex_lock(&lock);
		w->placed = NextRequest(dpy);
		if (c->state != RXS_FULLSCREEN) { w->x = c->r.left; w->y = c->r.top; w->w = cw; w->h = ch; }
		pthread_mutex_unlock(&lock);
		XMoveResizeWindow(dpy, w->id, c->r.left, c->r.top, cw, ch);
	}
	XFlush(dpy);
}

static void x_destroy(uint64_t win)
{
	struct win *w = (struct win *)win;
	pthread_mutex_lock(&lock);
	for (struct win **p = &hash[(w->id ^ w->id >> 8) & 255]; *p; p = &(*p)->next) if (*p == w) { *p = w->next; break; }
	pthread_mutex_unlock(&lock);
	if (w->ic) XDestroyIC(w->ic);
	if (w->gc) XFreeGC(dpy, w->gc);
	XDestroyWindow(dpy, w->id);
	if (w->cmap) XFreeColormap(dpy, w->cmap);
	XFlush(dpy);
	free(w);
}

static void x_restack(uint64_t win, uint64_t above, int bottom)
{
	struct win *w = (struct win *)win;
	XWindowChanges c = { .stack_mode = bottom || above ? Below : Above, .sibling = above ? ((struct win *)above)->id : None };
	unsigned m = CWStackMode | (above ? CWSibling : 0);
	if (w->flags & RXW_POPUP || !have_wm) XConfigureWindow(dpy, w->id, m, &c); else XReconfigureWMWindow(dpy, w->id, screen, m, &c);
	XFlush(dpy);
}

static void x_activate(uint64_t win)
{
	struct win *w = (struct win *)win;
	if (!w->mapped) return;
	/* it may have been shown with the time 0, which means: never give it the keyboard */
	long t = (long)last_time;
	set_long(w->id, A_NET_WM_USER_TIME, XA_CARDINAL, &t, 1);
	if (have_wm) to_root(w->id, atom[A_NET_ACTIVE_WINDOW], 1, (long)last_time, 0, 0, 0);
	else { XRaiseWindow(dpy, w->id); XSetInputFocus(dpy, w->id, RevertToParent, CurrentTime); }
	XFlush(dpy);
}

static void x_attention(uint64_t win, int on) { to_root(((struct win *)win)->id, atom[A_NET_WM_STATE], on, atom[A_NET_WM_STATE_DEMANDS_ATTENTION], 0, 1, 0); XFlush(dpy); }

static void x_icon(uint64_t win, const uint32_t *argb, int cx, int cy)
{
	struct win *w = (struct win *)win;
	size_t n = (size_t)cx * cy;
	if (!argb || !n || n > 256 * 256) { XDeleteProperty(dpy, w->id, atom[A_NET_WM_ICON]); XFlush(dpy); return; }
	long *p = malloc((n + 2) * sizeof *p);
	if (!p) return;
	p[0] = cx; p[1] = cy;
	for (size_t i = 0; i < n; i++) p[i + 2] = argb[i];
	set_long(w->id, A_NET_WM_ICON, XA_CARDINAL, p, (int)n + 2);
	free(p);
	XFlush(dpy);
}

static void x_shape(uint64_t win, const rx_rect *r, int n)
{
	struct win *w = (struct win *)win;
	if (n < 0) XShapeCombineMask(dpy, w->id, ShapeBounding, 0, 0, None, ShapeSet);
	else {
		XRectangle *q = malloc((n + 1) * sizeof *q);
		if (!q) return;
		for (int i = 0; i < n; i++) q[i] = (XRectangle){ (short)r[i].left, (short)r[i].top, (unsigned short)(r[i].right - r[i].left), (unsigned short)(r[i].bottom - r[i].top) };
		XShapeCombineRectangles(dpy, w->id, ShapeBounding, 0, 0, q, n, ShapeSet, YXBanded);
		free(q);
	}
	XFlush(dpy);
}

/* edges as WMSZ_*: 1 left 2 right 3 top 4 topleft 5 topright 6 bottom 7 bottomleft 8 bottomright */
static void x_drag(uint64_t win, int edge, int x, int y)
{
	static const uint8_t dir[9] = { 8, 7, 3, 1, 0, 2, 5, 6, 4 };
	XUngrabPointer(dpy, CurrentTime);
	to_root(((struct win *)win)->id, atom[A_NET_WM_MOVERESIZE], x, y, dir[edge < 0 || edge > 8 ? 0 : edge], 1, 1);
	XFlush(dpy);
}

/* ---- pixels ------------------------------------------------------------------------------------------------- */

/* A 32-bit program reaches the first 2 GB only: its pixels are put there. */
static int low_memory;
__attribute__((visibility("default"))) void rx_low_memory(int on);
void rx_low_memory(int on) { low_memory = on; }
static void *place(size_t size)
{
	void *p = low_memory ? mmap(NULL, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0) : NULL;
	return p == MAP_FAILED ? NULL : p;
}

/* What was mapped at p is not used after all: gone, but the low place stays ours */
static void unplace(void *p, void *at, size_t size, int sysv)
{
	if (at) mmap(at, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	else if (sysv) shmdt(p);
	else munmap(p, size);
}

/* id of a buffer: this */
struct shared { xcb_shm_seg_t seg; int sysv; size_t size; void *bits; };

static int x_buffer(rx_buffer *b, int w, int h)
{
	size_t size = (size_t)w * 4 * h;
	struct shared *s = calloc(1, sizeof *s);
	xcb_connection_t *c = XGetXCBConnection(dpy);
	if (!s) return ENOMEM;
	s->sysv = -1;
	s->size = (size + 4095) & ~(size_t)4095;
	void *at = place(s->size);
	if (low_memory && !at) { free(s); return ENOMEM; }
	const int fixed = at ? MAP_FIXED : 0;
	if (have_shm && shm_fd) {
		int fd = memfd_create("window", MFD_CLOEXEC);
		if (fd >= 0 && !ftruncate(fd, (off_t)s->size) && (s->bits = mmap(at, s->size, PROT_READ | PROT_WRITE, MAP_SHARED | fixed, fd, 0)) != MAP_FAILED) {
			s->seg = xcb_generate_id(c);
			xcb_generic_error_t *e = xcb_request_check(c, xcb_shm_attach_fd_checked(c, s->seg, fd, 1));     /* takes the descriptor */
			round_done();
			if (e) { free(e); unplace(s->bits, at, s->size, 0); s->seg = 0; s->bits = NULL; shm_fd = 0; }
		} else { if (fd >= 0) close(fd); s->bits = NULL; }
	}
	if (!s->bits && have_shm) {
		int id = shmget(IPC_PRIVATE, s->size, IPC_CREAT | 0600);
		if (id >= 0) {
			s->bits = shmat(id, at, at ? SHM_REMAP : 0);
			if (s->bits != (void *)-1) {
				s->seg = xcb_generate_id(c);
				xcb_generic_error_t *e = xcb_request_check(c, xcb_shm_attach_checked(c, s->seg, id, 1));
				round_done();
				if (e) { free(e); unplace(s->bits, at, s->size, 1); s->seg = 0; s->bits = NULL; have_shm = 0; } else s->sysv = id;
			} else s->bits = NULL;
			shmctl(id, IPC_RMID, NULL);             /* goes with the last who uses it */
		} else have_shm = 0;
	}
	/* a server on another machine: the pixels go through the connection */
	if (!s->bits) { s->bits = mmap(at, s->size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | fixed, -1, 0); if (s->bits == MAP_FAILED) { if (at) munmap(at, s->size); free(s); return ENOMEM; } }
	*b = (rx_buffer){ s->bits, w, h, w * 4, (uint64_t)s };
	return 0;
}

static void x_buffer_free(rx_buffer *b)
{
	struct shared *s = (struct shared *)b->id;
	if (!s) return;
	if (s->seg) { xcb_shm_detach(XGetXCBConnection(dpy), s->seg); XFlush(dpy); }
	if (s->sysv >= 0) shmdt(s->bits); else munmap(s->bits, s->size);
	free(s);
	memset(b, 0, sizeof *b);
}

/* pixels for a screen that does not store them our way */
static void put_converted(struct win *w, const rx_buffer *b, const rx_rect *r)
{
	int cw = r->right - r->left, ch = r->bottom - r->top;
	XImage *i = XCreateImage(dpy, w->visual, w->depth, ZPixmap, 0, NULL, cw, ch, 32, 0);
	if (!i) return;
	i->data = malloc((size_t)i->bytes_per_line * ch);
	if (i->data) {
		int same = i->bits_per_pixel == 32 && w->visual->red_mask == 0xff0000 && w->visual->blue_mask == 0xff && i->byte_order == LSBFirst;
		int sh[3], bits[3];
		unsigned long mask[3] = { w->visual->red_mask, w->visual->green_mask, w->visual->blue_mask };
		for (int k = 0; k < 3; k++) { sh[k] = __builtin_ctzl(mask[k]); bits[k] = __builtin_popcountl(mask[k]); }
		for (int y = 0; y < ch; y++) {
			const uint32_t *s = (const uint32_t *)((const uint8_t *)b->bits + (size_t)(r->top + y) * b->stride) + r->left;
			if (same) memcpy(i->data + (size_t)y * i->bytes_per_line, s, (size_t)cw * 4);
			else for (int x = 0; x < cw; x++) {
				unsigned long v = 0;
				for (int k = 0; k < 3; k++) { unsigned c = s[x] >> (16 - 8 * k) & 255; v |= (unsigned long)(bits[k] >= 8 ? c << (bits[k] - 8) : c >> (8 - bits[k])) << sh[k]; }
				XPutPixel(i, x, y, v);
			}
		}
		XPutImage(dpy, w->id, w->gc, i, 0, 0, r->left, r->top, cw, ch);
	}
	XDestroyImage(i);
}

static int direct(const struct win *w) { return w->visual->red_mask == 0xff0000 && w->visual->blue_mask == 0xff && w->depth >= 24 && ImageByteOrder(dpy) == LSBFirst; }

static int x_present(uint64_t win, const rx_buffer *b, const rx_rect *r, int n)
{
	struct win *w = (struct win *)win;
	const struct shared *s = (struct shared *)b->id;
	if (!w->mapped || n <= 0 || broken) return 0;
	if (!s->seg || !direct(w)) { for (int i = 0; i < n; i++) put_converted(w, b, &r[i]); XFlush(dpy); return 0; }
	pthread_mutex_lock(&lock);
	int busy = w->busy;
	if (busy) w->waited = 1; else w->busy = 1;
	pthread_mutex_unlock(&lock);
	if (busy) return 1;
	XLockDisplay(dpy);
	XFlushGC(dpy, w->gc);
	xcb_connection_t *c = XGetXCBConnection(dpy);
	for (int i = 0; i < n; i++)
		xcb_shm_put_image(c, (xcb_drawable_t)w->id, XGContextFromGC(w->gc), (uint16_t)(b->stride / 4), (uint16_t)b->height, (uint16_t)r[i].left, (uint16_t)r[i].top, (uint16_t)(r[i].right - r[i].left),
			(uint16_t)(r[i].bottom - r[i].top), (int16_t)r[i].left, (int16_t)r[i].top, (uint8_t)w->depth, XCB_IMAGE_FORMAT_Z_PIXMAP, i == n - 1, s->seg, 0);
	xcb_flush(c);
	XUnlockDisplay(dpy);
	return 0;
}

static int x_capture(const rx_rect *r, uint32_t *out, int stride)
{
	/* only what is on the screen can be read */
	XWindowAttributes a;
	if (!XGetWindowAttributes(dpy, root, &a)) return EIO;
	int l = r->left < 0 ? 0 : r->left, t = r->top < 0 ? 0 : r->top, rr = r->right > a.width ? a.width : r->right, bb = r->bottom > a.height ? a.height : r->bottom;
	if (l >= rr || t >= bb) return 0;
	XImage *i = XGetImage(dpy, root, l, t, rr - l, bb - t, AllPlanes, ZPixmap);
	round_done();
	if (!i) return EIO;
	for (int y = 0; y < bb - t; y++) {
		uint32_t *d = (uint32_t *)((uint8_t *)out + (ptrdiff_t)(t + y - r->top) * stride) + (l - r->left);
		if (i->bits_per_pixel == 32 && i->byte_order == LSBFirst && a.visual->red_mask == 0xff0000) {
			memcpy(d, i->data + (size_t)y * i->bytes_per_line, (size_t)(rr - l) * 4);
			for (int x = 0; x < rr - l; x++) d[x] &= 0xffffff;
		} else for (int x = 0; x < rr - l; x++) {
			unsigned long v = XGetPixel(i, x, y);
			uint32_t o = 0;
			unsigned long m[3] = { a.visual->red_mask, a.visual->green_mask, a.visual->blue_mask };
			for (int k = 0; k < 3; k++) { int w = __builtin_popcountl(m[k]); unsigned c = (unsigned)((v & m[k]) >> __builtin_ctzl(m[k])); o = o << 8 | (w >= 8 ? c >> (w - 8) : c * 255 / ((1u << w) - 1)); }
			d[x] = o;
		}
	}
	XDestroyImage(i);
	return 0;
}

/* ---- native windows for 3D --------------------------------------------------------------------------------------------- */

static uint64_t x_child(uint64_t win, const rx_rect *r, uint32_t visual)
{
	struct win *p = (struct win *)win, *w = calloc(1, sizeof *w);
	if (!w) return 0;
	XVisualInfo t = { .visualid = visual }, *vi = NULL;
	int n = 0;
	w->visual = p->visual;
	w->depth = p->depth;
	if (visual && visual != XVisualIDFromVisual(p->visual) && (vi = XGetVisualInfo(dpy, VisualIDMask, &t, &n)) && n) { w->visual = vi->visual; w->depth = vi->depth; }
	round_done();
	if (vi) XFree(vi);
	w->child = 1;
	w->cmap = XCreateColormap(dpy, root, w->visual, AllocNone);
	XSetWindowAttributes a = { .background_pixmap = None, .border_pixel = 0, .bit_gravity = NorthWestGravity, .colormap = w->cmap };
	w->id = XCreateWindow(dpy, p->id, r->left, r->top, clamp(r->right - r->left), clamp(r->bottom - r->top), 0, w->depth, InputOutput, w->visual, CWBackPixmap | CWBorderPixel | CWBitGravity | CWColormap, &a);
	XSync(dpy, False);                              /* others may use the number now */
	round_done();
	return (uint64_t)w;
}
static void x_child_place(uint64_t child, uint64_t win, const rx_rect *r, int visible)
{
	struct win *w = (struct win *)child;
	(void)win;
	XMoveResizeWindow(dpy, w->id, r->left, r->top, clamp(r->right - r->left), clamp(r->bottom - r->top));
	if (visible && !w->visible) XMapRaised(dpy, w->id);
	if (!visible && w->visible) XUnmapWindow(dpy, w->id);
	w->visible = visible;
	XSync(dpy, False);
	round_done();
}
static void x_child_free(uint64_t child)
{
	struct win *w = (struct win *)child;
	XDestroyWindow(dpy, w->id);
	XFreeColormap(dpy, w->cmap);
	XFlush(dpy);
	free(w);
}
static void x_native(uint64_t child, uint64_t *handle, void **display, char *name, int size, uint32_t *visual, uint32_t *depth)
{
	const struct win *w = (struct win *)child;
	if (handle) *handle = w ? w->id : 0;
	if (display) *display = dpy;
	if (name && size > 0) snprintf(name, (size_t)size, "%s", DisplayString(dpy));
	if (visual) *visual = (uint32_t)XVisualIDFromVisual(w ? w->visual : DefaultVisual(dpy, screen));
	if (depth) *depth = (uint32_t)(w ? w->depth : DefaultDepth(dpy, screen));
}

/* ---- events ------------------------------------------------------------------------------------------------------------------ */

static struct { rx_event e[64]; int n; } extra;         /* made by other functions than wait() */
void queue_event(const rx_event *e)
{
	pthread_mutex_lock(&lock);
	if (extra.n < 64) extra.e[extra.n++] = *e;
	pthread_mutex_unlock(&lock);
	x_wake();
}

/* what the window manager made of the window */
static uint32_t state_of(struct win *w)
{
	unsigned char *p;
	int vert = 0, horz = 0, full = 0, hidden = 0;
	unsigned long n = prop_get(w->id, atom[A_NET_WM_STATE], XA_ATOM, 32, &p);
	for (unsigned long i = 0; i < n; i++) {
		Atom a = ((Atom *)p)[i];
		vert |= a == atom[A_NET_WM_STATE_MAXIMIZED_VERT]; horz |= a == atom[A_NET_WM_STATE_MAXIMIZED_HORZ];
		full |= a == atom[A_NET_WM_STATE_FULLSCREEN]; hidden |= a == atom[A_NET_WM_STATE_HIDDEN];
	}
	if (p) XFree(p);
	n = prop_get(w->id, atom[A_WM_STATE], atom[A_WM_STATE], 32, &p);
	if (n && *(long *)p == IconicState) hidden = 1;
	else if (n && *(long *)p == NormalState && !hidden) hidden = 0;
	if (p) XFree(p);
	return hidden ? RXS_MINIMIZED : full ? RXS_FULLSCREEN : vert && horz ? RXS_MAXIMIZED : RXS_NORMAL;
}

static uint8_t down[256];                               /* keys, for telling a repeat from a press */

/* a server event as one of ours; 0 = nothing for user32 */
static int translate(XEvent *x, rx_event *e)
{
	memset(e, 0, sizeof *e);
	e->time = now_ms();
	if (x->type == GenericEvent && x->xcookie.extension == xi_opcode) {
		if (XGetEventData(dpy, &x->xcookie)) { raw_event(&x->xcookie, e); XFreeEventData(dpy, &x->xcookie); }
		return e->type != RXE_NONE;
	}
	if (x->type == xkb_event) {
		XkbEvent *k = (XkbEvent *)x;
		if (k->any.xkb_type == XkbNewKeyboardNotify || k->any.xkb_type == XkbMapNotify) { XkbRefreshKeyboardMapping(&k->map); keys_init(); e->type = RXE_KEYMAP; return 1; }
		if (k->any.xkb_type == XkbStateNotify && k->state.changed & XkbGroupStateMask) { e->type = RXE_KEYMAP; return 1; }
		return 0;
	}
	if (x->type == randr_event) { XRRUpdateConfiguration(x); e->type = RXE_MONITORS; return 1; }
	if (clip_event(x, e)) return e->type != RXE_NONE;
	if (x->type == MappingNotify) { XRefreshKeyboardMapping(&x->xmapping); return 0; }

	pthread_mutex_lock(&lock);
	struct win *w = win_find(x->xany.window), copy;
	if (w) copy = *w;
	if (w && x->type == shm_event + ShmCompletion) {
		int again = w->waited;
		w->busy = w->waited = 0;
		pthread_mutex_unlock(&lock);
		if (again) { e->type = RXE_WOKEN; e->cookie = copy.cookie; return 1; }
		return 0;
	}
	pthread_mutex_unlock(&lock);
	if (!w) return 0;
	e->cookie = copy.cookie;
	switch (x->type) {
	case KeyPress: case KeyRelease: {
		int k = key_of(x->xkey.keycode);
		last_time = x->xkey.time;
		if (x->type == KeyPress && copy.ic) {
			/* an input method hands over text as a key without number */
			char b[512];
			KeySym sym;
			Status st;
			int n = 0;
			if (!x->xkey.keycode) n = Xutf8LookupString(copy.ic, &x->xkey, b, sizeof b - 1, &sym, &st);
			if (n > 0 && (st == XLookupChars || st == XLookupBoth)) { e->type = RXE_TEXT; e->text = malloc((size_t)n + 1); if (e->text) { memcpy(e->text, b, (size_t)n); e->text[n] = 0; } return 1; }
		}
		if (!k) return 0;
		e->type = RXE_KEY;
		e->a = k;
		e->b = x->type == KeyRelease ? 0 : down[k & 255] ? 2 : 1;
		down[k & 255] = x->type == KeyPress;
		return 1;
	}
	case ButtonPress: case ButtonRelease: {
		unsigned b = x->xbutton.button;
		last_time = x->xbutton.time;
		e->x = x->xbutton.x_root; e->y = x->xbutton.y_root;
		if (b >= 4 && b <= 7) {
			if (x->type == ButtonRelease) return 0;
			e->type = RXE_WHEEL;
			e->a = b == 4 || b == 7 ? 120 : -120;
			e->b = b >= 6;
			return 1;
		}
		static const uint8_t which[10] = { 0, 1, 3, 2, 0, 0, 0, 0, 4, 5 };
		if (b > 9 || !which[b]) return 0;
		e->type = RXE_BUTTON;
		e->a = which[b];
		e->b = x->type == ButtonPress;
		return 1;
	}
	case MotionNotify:
		last_time = x->xmotion.time;
		e->type = RXE_MOTION;
		e->x = x->xmotion.x_root; e->y = x->xmotion.y_root;
		return 1;
	case EnterNotify: case LeaveNotify:
		if (x->xcrossing.detail == NotifyInferior) return 0;
		e->type = x->type == EnterNotify ? RXE_ENTER : RXE_LEAVE;
		e->x = x->xcrossing.x_root; e->y = x->xcrossing.y_root;
		e->a = x->xcrossing.mode != NotifyNormal;
		return 1;
	case FocusIn: case FocusOut:
		if (x->xfocus.mode == NotifyGrab || x->xfocus.mode == NotifyUngrab || x->xfocus.detail == NotifyInferior || x->xfocus.detail == NotifyPointer) return 0;
		e->type = RXE_FOCUS;
		e->a = x->type == FocusIn;
		memset(down, 0, sizeof down);
		if (copy.ic) { if (e->a) XSetICFocus(copy.ic); else XUnsetICFocus(copy.ic); }
		return 1;
	case Expose:
		e->type = RXE_EXPOSE;
		e->r = (rx_rect){ x->xexpose.x, x->xexpose.y, x->xexpose.x + x->xexpose.width, x->xexpose.y + x->xexpose.height };
		return 1;
	case ConfigureNotify: {
		XEvent later;
		int cx = 0, cy = 0;
		Window c;
		/* only where it stands now matters */
		while (XCheckTypedWindowEvent(dpy, x->xany.window, ConfigureNotify, &later)) *x = later;
		if (x->xconfigure.serial < copy.placed) return 0;       /* from before our last request: another one will come */
		XTranslateCoordinates(dpy, copy.id, root, 0, 0, &cx, &cy, &c);
		pthread_mutex_lock(&lock);
		if ((w = win_find(copy.id))) {
			e->b = w->x != cx || w->y != cy || w->w != x->xconfigure.width || w->h != x->xconfigure.height;
			w->x = cx; w->y = cy; w->w = x->xconfigure.width; w->h = x->xconfigure.height;
			copy.seen = w->seen;
		}
		pthread_mutex_unlock(&lock);
		e->type = RXE_PLACED;
		e->r = (rx_rect){ cx, cy, cx + x->xconfigure.width, cy + x->xconfigure.height };
		e->a = (int)copy.seen;
		return 1;
	}
	case PropertyNotify: {
		if (x->xproperty.atom != atom[A_NET_WM_STATE] && x->xproperty.atom != atom[A_WM_STATE]) return 0;
		if (!copy.mapped) return 0;
		uint32_t s = state_of(&copy);
		if (s == copy.seen) return 0;
		pthread_mutex_lock(&lock);
		if ((w = win_find(copy.id))) { e->b = w->state != s; w->seen = s; if (w->mapped) w->state = s; copy = *w; }
		pthread_mutex_unlock(&lock);
		e->type = RXE_PLACED;
		e->r = (rx_rect){ copy.x, copy.y, copy.x + copy.w, copy.y + copy.h };
		e->a = (int)s;
		return 1;
	}
	case MapNotify:
		/* nobody else would give it the keyboard */
		if (!have_wm && !(copy.flags & (RXW_POPUP | RXW_NOFOCUS | RXW_DISABLED))) XSetInputFocus(dpy, copy.id, RevertToParent, CurrentTime);
		return 0;
	case ClientMessage: {
		XClientMessageEvent *m = &x->xclient;
		if (m->message_type == atom[A_WM_PROTOCOLS]) {
			if ((Atom)m->data.l[0] == atom[A_WM_DELETE_WINDOW]) { last_time = (Time)m->data.l[1]; e->type = RXE_CLOSE; return 1; }
			if ((Atom)m->data.l[0] == atom[A_NET_WM_PING]) { XEvent r = *x; r.xclient.window = root; XSendEvent(dpy, root, False, SubstructureRedirectMask | SubstructureNotifyMask, &r); }
			return 0;
		}
		return drop_event(m, e);
	}
	}
	return 0;
}

static int x_wait(rx_event *ev, int max, int ms)
{
	int n = 0;
	for (;;) {
		pthread_mutex_lock(&lock);
		while (extra.n && n < max) { ev[n++] = extra.e[0]; memmove(extra.e, extra.e + 1, (size_t)--extra.n * sizeof *extra.e); }
		pthread_mutex_unlock(&lock);
		while (n < max && !broken && XPending(dpy)) {
			XEvent x;
			XNextEvent(dpy, &x);
			if (XFilterEvent(&x, None)) continue;
			if (!translate(&x, &ev[n])) continue;
			/* of a row of movements only the last counts */
			if (ev[n].type == RXE_MOTION && n && ev[n - 1].type == RXE_MOTION && ev[n - 1].cookie == ev[n].cookie) ev[n - 1] = ev[n]; else n++;
		}
		if (broken) { memset(&ev[0], 0, sizeof *ev); ev[0].type = RXE_GONE; return 1; }
		if (n || !ms) return n;
		struct pollfd p[2] = { { ConnectionNumber(dpy), POLLIN, 0 }, { wakefd, POLLIN, 0 } };
		int r = poll(p, 2, ms);
		if (r <= 0 && !(r < 0 && errno == EINTR)) return 0;
		if (p[1].revents & POLLIN) {
			uint64_t v;
			if (read(wakefd, &v, 8) == 8 && !XPending(dpy) && !extra.n) { memset(&ev[0], 0, sizeof *ev); ev[0].type = RXE_WOKEN; return 1; }
		}
		if (p[0].revents & (POLLHUP | POLLERR) && !(p[0].revents & POLLIN)) broken = 1;
	}
}

/* ---- the start --------------------------------------------------------------------------------------------------------------------- */

static int x_open(const char *appid)
{
	int ev, er, major = 2, minor = 2;
	XInitThreads();
	XSetErrorHandler(on_error);
	XSetIOErrorHandler(on_io_error);
	dpy = XOpenDisplay(NULL);
	if (!dpy) return ENOENT;
	XSetIOErrorExitHandler(dpy, on_io_exit, NULL);
	snprintf(app, sizeof app, "%s", appid && *appid ? appid : "program");
	wakefd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	screen = DefaultScreen(dpy);
	root = RootWindow(dpy, screen);
	XInternAtoms(dpy, (char **)atom_name, NATOMS, False, atom);
	XSetWindowAttributes a = { .override_redirect = True, .event_mask = PropertyChangeMask };
	helper = XCreateWindow(dpy, root, -10, -10, 1, 1, 0, 0, InputOnly, CopyFromParent, CWOverrideRedirect | CWEventMask, &a);
	/* until there is a key or a click, the program's start is what its windows' wish for the keyboard is measured by */
	XEvent first;
	XChangeProperty(dpy, helper, atom[A_WM_STATE], XA_CARDINAL, 32, PropModeAppend, NULL, 0);
	XWindowEvent(dpy, helper, PropertyChangeMask, &first);
	last_time = first.xproperty.time;
	have_shm = XShmQueryExtension(dpy);
	if (have_shm) {
		int mj, mn;
		Bool px;
		shm_event = XShmGetEventBase(dpy);
		shm_fd = XShmQueryVersion(dpy, &mj, &mn, &px) && (mj > 1 || (mj == 1 && mn >= 2));
	}
	if (!XQueryExtension(dpy, "XInputExtension", &xi_opcode, &ev, &er) || XIQueryVersion(dpy, &major, &minor) != Success) xi_opcode = -1;
	if (XFixesQueryExtension(dpy, &xfixes_event, &er)) XFixesQueryVersion(dpy, &major, &minor); else xfixes_event = -1000;
	if (XRRQueryExtension(dpy, &randr_event, &er)) { XRRSelectInput(dpy, root, RRScreenChangeNotifyMask); randr_event += RRScreenChangeNotify; } else randr_event = -1;
	have_wm = wm_there();
	keys_init();
	desk_init();
	im_open();
	XFlush(dpy);
	return 0;
}

static void x_close(void) { if (dpy && !broken) { desk_close(); XSync(dpy, False); } }
static void x_beep(void) { XkbBell(dpy, None, 0, None); XFlush(dpy); }
static int x_managed(void) { return have_wm; }

__attribute__((visibility("default"))) const rx_gui *rx_gui_driver(void)
{
	static const rx_gui t = {
		.size = sizeof t, .kind = RX_GUI_X11, .open = x_open, .close = x_close, .wait = x_wait, .wake = x_wake, .release = free, .window = x_window, .change = x_change, .destroy = x_destroy,
		.restack = x_restack, .activate = x_activate, .attention = x_attention, .icon = x_icon, .shape = x_shape, .drag = x_drag, .buffer = x_buffer, .buffer_free = x_buffer_free,
		.present = x_present, .capture = x_capture, .cursor = x_cursor, .cursor_named = x_cursor_named, .cursor_free = x_cursor_free, .cursor_set = x_cursor_set, .pointer = x_pointer,
		.warp = x_warp, .grab = x_grab, .ungrab = x_ungrab, .raw_input = x_raw_input, .keymap = x_keymap, .leds = x_leds, .text_input = x_text_input, .monitors = x_monitors, .modes = x_modes,
		.set_mode = x_set_mode, .gamma = x_gamma, .dpi = x_dpi, .managed = x_managed, .clip_own = x_clip_own, .clip_reply = x_clip_reply, .clip_targets = x_clip_targets, .clip_get = x_clip_get,
		.beep = x_beep, .child = x_child, .child_place = x_child_place, .child_free = x_child_free, .native = x_native,
	};
	return &t;
}
