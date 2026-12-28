/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * wgl.cpp: OpenGL contexts for Windows programs, on EGL. opengl32.dll exports
 * these functions; the drawing functions themselves go straight from its thunks
 * to the system's OpenGL.
 *
 * Where wgl and EGL differ:
 *  - the pixel format belongs to the window and is set once;
 *  - two threads may draw to one window: loader threads make a second context
 *    current with the DC of the main window. EGL binds a surface to one thread,
 *    so the second one gets a small surface of its own;
 *  - lists are shared after both contexts exist: an unused context is made again;
 *  - SwapBuffers takes any window, not only the current one.
 */
#include "pixfmt.h"
#include <GL/gl.h>
#include <GL/glext.h>
#include <algorithm>
#include <mutex>
#include <stdio.h>
#include <stdlib.h>
#include <string>
#include <unordered_set>

using rxegl::Display;
using rxegl::Surface;

namespace {

const RXG_HOST *host;

struct Drawable {
	enum Kind { WINDOW, PBUFFER, BITMAP } kind;
	HWND hwnd;
	HDC dc;                         /* pbuffer and bitmap */
	int format;                     /* pixel format, from 1 */
	Display *display;
	Surface *surface;
	UINT32 serial;                  /* of the native window `surface` belongs to */
	int interval;
	const void *holder;             /* the thread whose context is bound to `surface` */
	int width, height;              /* pbuffer */
	bool doomed;                    /* destroyed while current */
};

struct Context {
	EGLContext egl;
	Display *display;
	int format;
	bool es, used;
	const void *owner;              /* the thread it is current in */
	std::vector<int> attrs;
	Surface *spare;                 /* stands in for a window that another thread draws to */
	bool known;                     /* version and extensions were asked */
	int version;                    /* 45 = 4.5 */
	std::unordered_set<std::string> extensions;
	struct { void *fn; const void *user; } debug[2];
};

struct Current {
	Context *ctx;
	Drawable *draw, *read;
	HDC drawdc, readdc;
	~Current();
};
thread_local Current me;

std::mutex lock;                        /* the lists and who holds what; never held while user32 is called */
std::vector<Drawable *> drawables;
std::vector<Context *> contexts;

bool fail(DWORD code) { host->SetLastError(code); return false; }

/* ---- drawables --------------------------------------------------------------------------- */

const PixelFormat *format_of(Display *d, int n)
{
	const std::vector<PixelFormat> &l = pixel_formats(d);
	return n > 0 && n <= (int)l.size() ? &l[n - 1] : NULL;
}

/* the display server of a DC's window; for a memory DC that of the desktop */
Display *display_of(HDC dc)
{
	RXG_SURFACE s = {};
	s.size = sizeof s;
	if (!host->Query(dc ? host->WindowFromDC(dc) : NULL, &s)) {
		s = {};
		s.size = sizeof s;
		host->Query(NULL, &s);
	}
	return rxegl::display(s);
}

Drawable *find(HDC dc)
{
	HWND w = host->WindowFromDC(dc);
	std::lock_guard<std::mutex> hold(lock);
	for (Drawable *d : drawables) if (!d->doomed && (w ? d->hwnd == w && d->kind == Drawable::WINDOW : d->dc == dc)) return d;
	return NULL;
}

void drop(Drawable *d)
{
	rxegl::destroy(d->surface);
	delete d;
}

/* windows go away without telling us: forget theirs when a new one comes */
void sweep()
{
	std::vector<Drawable *> look, dead;
	{
		std::lock_guard<std::mutex> hold(lock);
		for (Drawable *d : drawables) if (d->kind == Drawable::WINDOW && !d->holder) look.push_back(d);
	}
	for (Drawable *d : look) if (!host->IsWindow(d->hwnd)) dead.push_back(d);
	std::lock_guard<std::mutex> hold(lock);
	for (Drawable *d : dead) {
		auto i = std::find(drawables.begin(), drawables.end(), d);
		if (i == drawables.end() || d->holder) continue;
		drawables.erase(i);
		drop(d);
	}
}

/* the native window may be new since the last frame, or have another size */
bool refresh(Drawable *d)
{
	const PixelFormat *f = format_of(d->display, d->format);
	unsigned flags = f->back ? rxegl::SURFACE_SRGB : rxegl::SURFACE_SRGB | rxegl::SURFACE_KEEP;
	if (d->kind == Drawable::PBUFFER) return d->surface || (d->surface = rxegl::pbuffer(d->display, f->config, d->width, d->height, flags));
	if (d->kind == Drawable::BITMAP) {
		void *bits;
		INT32 w, h, stride, bpp;
		if (!host->BitmapOfDC(d->dc, &bits, &w, &h, &stride, &bpp)) return false;
		if (d->surface && d->surface->width == w && d->surface->height == h) return true;
		rxegl::destroy(d->surface);
		return (d->surface = rxegl::pbuffer(d->display, f->config, w, h, flags));
	}
	RXG_SURFACE s = {};
	s.size = sizeof s;
	if (!host->Query(d->hwnd, &s) && !host->Acquire(d->hwnd, f->visual, &s)) return false;
	if (d->surface && s.serial == d->serial) { rxegl::resize(d->surface, s.width, s.height); return true; }
	rxegl::destroy(d->surface);
	d->serial = s.serial;
	if (d->display->platform == RXG_NONE) d->surface = rxegl::pbuffer(d->display, f->config, std::max(s.width, 1), std::max(s.height, 1), flags);
	else d->surface = rxegl::window(d->display, f->config, s, flags);
	return d->surface;
}

/* ---- pixel formats ------------------------------------------------------------------------- */

int WINAPI Describe(HDC dc, int n, UINT size, PIXELFORMATDESCRIPTOR *p)
{
	Display *d = display_of(dc);
	int count = (int)pixel_formats(d).size();
	if (!p) return count;
	const PixelFormat *f = format_of(d, n);
	if (!f) return fail(ERROR_INVALID_PIXEL_FORMAT);
	if (size < sizeof *p) return fail(ERROR_INVALID_PARAMETER);
	describe_format(*f, p);
	return count;
}

int WINAPI Choose(HDC dc, const PIXELFORMATDESCRIPTOR *p)
{
	if (!p || p->nSize < sizeof *p || p->nVersion != 1) return fail(ERROR_INVALID_DATA);
	int n = choose_format(pixel_formats(display_of(dc)), p);
	return n ? n : fail(ERROR_INVALID_PIXEL_FORMAT);
}

BOOL WINAPI SetFormat(HDC dc, int n, const PIXELFORMATDESCRIPTOR *)
{
	Display *dpy = display_of(dc);
	const PixelFormat *f = format_of(dpy, n);
	if (!f) return fail(ERROR_INVALID_PIXEL_FORMAT);
	if (Drawable *d = find(dc)) return d->format == n || fail(ERROR_INVALID_PIXEL_FORMAT);
	Drawable *d = new Drawable{};
	d->hwnd = host->WindowFromDC(dc);
	d->kind = d->hwnd ? Drawable::WINDOW : Drawable::BITMAP;
	if (f->bitmap != (d->kind == Drawable::BITMAP)) { delete d; return fail(ERROR_INVALID_PIXEL_FORMAT); }
	if (!d->hwnd) d->dc = dc;
	d->format = n;
	d->display = dpy;
	d->interval = 1;
	sweep();
	std::lock_guard<std::mutex> hold(lock);
	drawables.push_back(d);
	return TRUE;
}

int WINAPI GetFormat(HDC dc)
{
	Drawable *d = find(dc);
	return d ? d->format : fail(ERROR_INVALID_PIXEL_FORMAT);
}

BOOL WINAPI ChooseARB(HDC dc, const int *ints, const FLOAT *floats, UINT max, int *formats, UINT *count)
{
	std::vector<int> found;
	if (!count || (max && !formats)) return fail(ERROR_INVALID_PARAMETER);
	*count = 0;
	if (!choose_formats(pixel_formats(display_of(dc)), ints, floats, &found)) return fail(ERROR_INVALID_DATA);
	*count = std::min<size_t>(found.size(), max);
	std::copy_n(found.begin(), *count, formats);
	return TRUE;
}

BOOL WINAPI AttribivARB(HDC dc, int n, int layer, UINT count, const int *what, int *values)
{
	Display *d = display_of(dc);
	if (layer) return fail(ERROR_INVALID_PARAMETER);
	for (UINT i = 0; i < count; i++)
		if (!format_attribute(format_of(d, n), (int)pixel_formats(d).size(), what[i], &values[i])) return fail(format_of(d, n) ? ERROR_INVALID_DATA : ERROR_INVALID_PIXEL_FORMAT);
	return TRUE;
}

BOOL WINAPI AttribfvARB(HDC dc, int n, int layer, UINT count, const int *what, FLOAT *values)
{
	std::vector<int> v(count);
	if (!AttribivARB(dc, n, layer, count, what, v.data())) return FALSE;
	std::copy(v.begin(), v.end(), values);
	return TRUE;
}

/* ---- contexts --------------------------------------------------------------------------------- */

enum {
	WGL_MAJOR = 0x2091, WGL_MINOR, WGL_LAYER_PLANE, WGL_FLAGS, WGL_RELEASE_BEHAVIOR = 0x2097, WGL_RELEASE_FLUSH = 0x2098, WGL_NO_ERROR = 0x31B3,
	WGL_RESET_STRATEGY = 0x8256, WGL_LOSE_CONTEXT = 0x8252, WGL_PROFILE_MASK = 0x9126,
	WGL_FLAG_DEBUG = 1, WGL_FLAG_FORWARD = 2, WGL_FLAG_ROBUST = 4,
	WGL_PROFILE_CORE = 1, WGL_PROFILE_COMPAT = 2, WGL_PROFILE_ES = 4,
};
/* as Windows drivers return the errors of WGL_ARB_create_context */
const DWORD ERROR_INVALID_VERSION_ARB = 0xC0072095, ERROR_INVALID_PROFILE_ARB = 0xC0072096;

struct Wanted { int major = 1, minor = 0, flags = 0, profile = WGL_PROFILE_CORE, reset = 0, release = WGL_RELEASE_FLUSH, noerror = 0; };

bool parse(const std::vector<int> &attrs, Wanted *w)
{
	for (size_t i = 0; i + 1 < attrs.size(); i += 2) {
		int v = attrs[i + 1];
		switch (attrs[i]) {
		case WGL_MAJOR: w->major = v; break;
		case WGL_MINOR: w->minor = v; break;
		case WGL_FLAGS: w->flags = v; break;
		case WGL_PROFILE_MASK: w->profile = v; break;
		case WGL_RESET_STRATEGY: w->reset = v; break;
		case WGL_RELEASE_BEHAVIOR: w->release = v; break;
		case WGL_NO_ERROR: w->noerror = v; break;
		case WGL_LAYER_PLANE: if (v) return fail(ERROR_INVALID_PARAMETER); break;
		default: return fail(ERROR_INVALID_PARAMETER);
		}
	}
	if (w->major < 1 || w->minor < 0 || w->major > 4 || (w->flags & ~7)) return fail(w->flags & ~7 ? ERROR_INVALID_PARAMETER : ERROR_INVALID_VERSION_ARB);
	if (w->profile != WGL_PROFILE_CORE && w->profile != WGL_PROFILE_COMPAT && w->profile != WGL_PROFILE_ES) return fail(ERROR_INVALID_PROFILE_ARB);
	return true;
}

EGLContext make_egl(Context *c, EGLContext share)
{
	Wanted w;
	if (!parse(c->attrs, &w)) return NULL;
	Display *d = c->display;
	bool newer = w.major > 3 || (w.major == 3 && w.minor >= 2);
	c->es = w.profile == WGL_PROFILE_ES;
	std::vector<EGLint> a = { EGL_CONTEXT_MAJOR_VERSION, w.major, EGL_CONTEXT_MINOR_VERSION, w.minor };
	if (!c->es && newer) a.insert(a.end(), { EGL_CONTEXT_OPENGL_PROFILE_MASK, w.profile });
	if (w.flags & WGL_FLAG_DEBUG) a.insert(a.end(), { EGL_CONTEXT_OPENGL_DEBUG, EGL_TRUE });
	if (w.flags & WGL_FLAG_FORWARD && !c->es && w.major >= 3) a.insert(a.end(), { EGL_CONTEXT_OPENGL_FORWARD_COMPATIBLE, EGL_TRUE });
	if (w.flags & WGL_FLAG_ROBUST && (!c->es || d->robust)) a.insert(a.end(), { c->es ? EGL_CONTEXT_OPENGL_ROBUST_ACCESS_EXT : EGL_CONTEXT_OPENGL_ROBUST_ACCESS, EGL_TRUE });
	if (w.reset == WGL_LOSE_CONTEXT && !c->es) a.insert(a.end(), { EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY, EGL_LOSE_CONTEXT_ON_RESET });
	if (w.noerror && d->noerror && !(w.flags & (WGL_FLAG_DEBUG | WGL_FLAG_ROBUST))) a.insert(a.end(), { EGL_CONTEXT_OPENGL_NO_ERROR_KHR, EGL_TRUE });
	if (!w.release && d->flush) a.insert(a.end(), { EGL_CONTEXT_RELEASE_BEHAVIOR_KHR, EGL_CONTEXT_RELEASE_BEHAVIOR_NONE_KHR });
	a.push_back(EGL_NONE);
	eglBindAPI(c->es ? EGL_OPENGL_ES_API : EGL_OPENGL_API);
	EGLContext egl = eglCreateContext(d->egl, d->noconfig ? EGL_NO_CONFIG_KHR : format_of(d, c->format)->config, share, a.data());
	if (egl) return egl;
	EGLint e = eglGetError();
	fail(e == EGL_BAD_ALLOC ? ERROR_NO_SYSTEM_RESOURCES : e == EGL_BAD_CONTEXT ? ERROR_INVALID_OPERATION : ERROR_INVALID_VERSION_ARB);
	return NULL;
}

/* with the lock held */
Context *known(HGLRC rc)
{
	for (Context *c : contexts) if (c == (Context *)rc) return c;
	return NULL;
}

HGLRC WINAPI Create(HDC dc, HGLRC share, const int *attrs)
{
	Drawable *d = find(dc);
	if (!d) { fail(ERROR_INVALID_PIXEL_FORMAT); return NULL; }
	Context *c = new Context{}, *s = NULL;
	c->display = d->display;
	c->format = d->format;
	for (; attrs && *attrs; attrs += 2) c->attrs.insert(c->attrs.end(), { attrs[0], attrs[1] });
	std::lock_guard<std::mutex> hold(lock);
	if (share && !(s = known(share))) { delete c; fail(ERROR_INVALID_OPERATION); return NULL; }
	c->egl = make_egl(c, s ? s->egl : EGL_NO_CONTEXT);
	if (!c->egl) { delete c; return NULL; }
	contexts.push_back(c);
	return (HGLRC)c;
}

/* with the lock held: the calling thread lets its context go */
void release()
{
	if (!me.ctx) return;
	eglBindAPI(me.ctx->es ? EGL_OPENGL_ES_API : EGL_OPENGL_API);
	eglMakeCurrent(me.ctx->display->egl, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	me.ctx->owner = NULL;
	Drawable *old[2] = { me.draw, me.read == me.draw ? NULL : me.read };
	for (Drawable *d : old) {
		if (!d || d->holder != &me) continue;
		d->holder = NULL;
		if (d->doomed) drop(d);
	}
	me.ctx = NULL;
	me.draw = me.read = NULL;
	me.drawdc = me.readdc = NULL;
}

Current::~Current()
{
	if (!ctx) return;
	std::lock_guard<std::mutex> hold(lock);
	release();
}

void WINAPI Flushed(void);

/* with the lock held: what to bind for a drawable; the stand-in when another thread has it */
EGLSurface surface_for(Context *c, Drawable *d)
{
	if (!d) return EGL_NO_SURFACE;
	if (!d->holder || d->holder == &me) return d->surface->egl;
	if (!c->spare) c->spare = rxegl::pbuffer(c->display, format_of(c->display, d->format)->config, 16, 16, rxegl::SURFACE_SRGB);
	return c->spare ? c->spare->egl : EGL_NO_SURFACE;
}

BOOL WINAPI MakeCurrent(HDC drawdc, HDC readdc, HGLRC rc)
{
	if (me.ctx && me.draw) Flushed();
	if (!rc) {
		std::lock_guard<std::mutex> hold(lock);
		release();
		return TRUE;
	}
	Drawable *draw = drawdc ? find(drawdc) : NULL, *read = readdc == drawdc ? draw : readdc ? find(readdc) : NULL;
	if ((drawdc && !draw) || (readdc && !read)) return fail(ERROR_INVALID_PIXEL_FORMAT);
	/* a surface that is bound somewhere stays as it is */
	for (Drawable *d : { draw, read }) if (d && (!d->holder || !d->surface) && !refresh(d)) return fail(ERROR_INVALID_OPERATION);
	std::lock_guard<std::mutex> hold(lock);
	Context *c = known(rc);
	if (!c) return fail(ERROR_INVALID_HANDLE);
	if (c->owner && c->owner != &me) return fail(ERROR_BUSY);
	if (draw && draw->format != c->format && !c->display->noconfig) return fail(ERROR_INVALID_PIXEL_FORMAT);
	EGLSurface ds = surface_for(c, draw), rs = read == draw ? ds : surface_for(c, read);
	if (me.ctx && (me.ctx != c || me.draw != draw || me.read != read)) release();
	eglBindAPI(c->es ? EGL_OPENGL_ES_API : EGL_OPENGL_API);
	if (!eglMakeCurrent(c->display->egl, ds, rs, c->egl)) return fail(ERROR_INVALID_OPERATION);
	c->owner = &me;
	c->used = true;
	for (Drawable *d : { draw, read }) if (d && !d->holder) d->holder = &me;
	if (draw && draw->holder == &me && draw->kind == Drawable::WINDOW) eglSwapInterval(c->display->egl, draw->interval < 0 ? -draw->interval : draw->interval);
	me.ctx = c;
	me.draw = draw;
	me.read = read;
	me.drawdc = drawdc;
	me.readdc = readdc;
	return TRUE;
}

BOOL WINAPI Delete(HGLRC rc)
{
	std::lock_guard<std::mutex> hold(lock);
	Context *c = known(rc);
	if (!c) return fail(ERROR_INVALID_HANDLE);
	if (c->owner && c->owner != &me) return fail(ERROR_BUSY);
	if (c == me.ctx) release();
	contexts.erase(std::find(contexts.begin(), contexts.end(), c));
	eglDestroyContext(c->display->egl, c->egl);
	rxegl::destroy(c->spare);
	delete c;
	return TRUE;
}

BOOL WINAPI ShareLists(HGLRC a, HGLRC b)
{
	std::lock_guard<std::mutex> hold(lock);
	Context *from = known(a), *to = known(b);
	if (!from || !to) return fail(ERROR_INVALID_HANDLE);
	if (from == to || to->used) return fail(ERROR_INVALID_OPERATION);       /* it may have objects of its own */
	EGLContext egl = make_egl(to, from->egl);
	if (!egl) return FALSE;
	eglDestroyContext(to->display->egl, to->egl);
	to->egl = egl;
	return TRUE;
}

HGLRC WINAPI GetContext(void) { return (HGLRC)me.ctx; }
HDC WINAPI GetDC(void) { return me.drawdc; }
HDC WINAPI GetReadDC(void) { return me.readdc; }

/* ---- showing what was drawn ----------------------------------------------------------------------- */

#define GL_CALL(type, name) ((type)rxegl::resolve(#name))

/* the picture of a pbuffer goes into the bitmap; no state of the program may change */
void to_bitmap(Drawable *d)
{
	void *bits;
	INT32 w, h, stride, bpp;
	if (!host->BitmapOfDC(d->dc, &bits, &w, &h, &stride, &bpp) || (bpp != 32 && bpp != 24)) return;
	static const auto get = GL_CALL(void (*)(GLenum, GLint *), glGetIntegerv);
	static const auto store = GL_CALL(void (*)(GLenum, GLint), glPixelStorei);
	static const auto readpixels = GL_CALL(void (*)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *), glReadPixels);
	static const auto bindbuffer = GL_CALL(PFNGLBINDBUFFERPROC, glBindBuffer);
	static const auto bindframe = GL_CALL(PFNGLBINDFRAMEBUFFERPROC, glBindFramebuffer);
	static const GLenum names[] = { GL_PACK_ALIGNMENT, GL_PACK_ROW_LENGTH, GL_PACK_SKIP_ROWS, GL_PACK_SKIP_PIXELS, GL_PACK_SWAP_BYTES, GL_PACK_LSB_FIRST };
	GLint old[6], buffer = 0, frame = 0;
	for (int i = 0; i < 6; i++) { get(names[i], &old[i]); store(names[i], i ? 0 : 4); }
	get(GL_PIXEL_PACK_BUFFER_BINDING, &buffer);
	get(GL_READ_FRAMEBUFFER_BINDING, &frame);
	if (buffer) bindbuffer(GL_PIXEL_PACK_BUFFER, 0);
	if (frame) bindframe(GL_READ_FRAMEBUFFER, 0);
	GLenum type = GL_UNSIGNED_BYTE, layout = bpp == 32 ? GL_BGRA : GL_BGR;
	w = std::min(w, d->surface->width);
	h = std::min(h, d->surface->height);
	for (int y = 0; y < h; y++) readpixels(0, y, w, 1, layout, type, (char *)bits + (ptrdiff_t)y * stride);
	if (buffer) bindbuffer(GL_PIXEL_PACK_BUFFER, buffer);
	if (frame) bindframe(GL_READ_FRAMEBUFFER, frame);
	for (int i = 0; i < 6; i++) store(names[i], old[i]);
}

void WINAPI Flushed(void)
{
	Drawable *d = me.draw;
	if (!d || d->holder != &me || d->kind == Drawable::PBUFFER) return;
	if (d->kind == Drawable::BITMAP) to_bitmap(d);
	else if (!format_of(d->display, d->format)->back) eglSwapBuffers(d->display->egl, d->surface->egl);
}

BOOL WINAPI Swap(HDC dc)
{
	Drawable *d = find(dc);         /* always asked: a released DC comes back for another window */
	if (!d) return fail(ERROR_INVALID_PIXEL_FORMAT);
	if (d->kind == Drawable::BITMAP || !format_of(d->display, d->format)->back) { if (d == me.draw) Flushed(); return TRUE; }
	if (d->kind == Drawable::PBUFFER) return TRUE;
	if (d == me.draw && d->holder == &me) {
		bool ok = eglSwapBuffers(d->display->egl, d->surface->egl);
		UINT32 serial = d->serial;
		/* a new native window: the old surface stays bound until the program makes its context current again, so do it here */
		RXG_SURFACE s = {};
		s.size = sizeof s;
		if (!host->Query(d->hwnd, &s)) return ok || fail(ERROR_INVALID_HANDLE);
		if (s.serial == serial) { rxegl::resize(d->surface, s.width, s.height); return ok || fail(ERROR_INVALID_OPERATION); }
		HGLRC rc = (HGLRC)me.ctx;
		HDC draw = me.drawdc, read = me.readdc;
		MakeCurrent(NULL, NULL, NULL);
		return MakeCurrent(draw, read, rc);
	}
	/* another window than the current one: bind it for a moment */
	if (!me.ctx || d->holder || !d->surface) return !d->holder || fail(ERROR_BUSY);
	std::lock_guard<std::mutex> hold(lock);
	EGLDisplay egl = me.ctx->display->egl;
	EGLSurface draw = eglGetCurrentSurface(EGL_DRAW), read = eglGetCurrentSurface(EGL_READ);
	bool ok = eglMakeCurrent(egl, d->surface->egl, d->surface->egl, me.ctx->egl) && eglSwapBuffers(egl, d->surface->egl);
	eglMakeCurrent(egl, draw, read, me.ctx->egl);
	return ok || fail(ERROR_INVALID_OPERATION);
}

BOOL WINAPI SwapInterval(int n)
{
	if (!me.ctx || !me.draw) return fail(ERROR_INVALID_OPERATION);
	me.draw->interval = n;
	/* negative = late frames are shown at once; EGL has no word for it, so the vertical blank is kept */
	if (me.draw->kind == Drawable::WINDOW && me.draw->holder == &me) eglSwapInterval(me.ctx->display->egl, n < 0 ? -n : n);
	return TRUE;
}

int WINAPI GetSwapInterval(void) { return me.draw ? me.draw->interval : 0; }

/* ---- WGL_ARB_pbuffer --------------------------------------------------------------------------------- */

HANDLE WINAPI CreatePbuffer(HDC dc, int format, int width, int height, const int *)
{
	Display *dpy = display_of(dc);
	const PixelFormat *f = format_of(dpy, format);
	if (!f || f->bitmap || width < 1 || height < 1) { fail(f ? ERROR_INVALID_DATA : ERROR_INVALID_PIXEL_FORMAT); return NULL; }
	Drawable *d = new Drawable{};
	d->kind = Drawable::PBUFFER;
	d->format = format;
	d->display = dpy;
	d->width = width;
	d->height = height;
	if (!refresh(d)) { delete d; fail(ERROR_NO_SYSTEM_RESOURCES); return NULL; }
	std::lock_guard<std::mutex> hold(lock);
	drawables.push_back(d);
	return d;
}

Drawable *pbuffer(HANDLE h)
{
	std::lock_guard<std::mutex> hold(lock);
	for (Drawable *d : drawables) if (d == h && d->kind == Drawable::PBUFFER && !d->doomed) return d;
	fail(ERROR_INVALID_HANDLE);
	return NULL;
}

HDC WINAPI GetPbufferDC(HANDLE h)
{
	Drawable *d = pbuffer(h);
	if (!d) return NULL;
	if (!d->dc) d->dc = host->CreateCompatibleDC(NULL);
	return d->dc;
}

int WINAPI ReleasePbufferDC(HANDLE h, HDC dc)
{
	Drawable *d = pbuffer(h);
	return d && d->dc == dc ? 1 : fail(ERROR_INVALID_HANDLE);
}

BOOL WINAPI DestroyPbuffer(HANDLE h)
{
	Drawable *d = pbuffer(h);
	if (!d) return FALSE;
	if (d->dc) host->DeleteDC(d->dc);
	std::lock_guard<std::mutex> hold(lock);
	drawables.erase(std::find(drawables.begin(), drawables.end(), d));
	if (d->holder) d->doomed = true; else drop(d);
	return TRUE;
}

BOOL WINAPI QueryPbuffer(HANDLE h, int what, int *value)
{
	Drawable *d = pbuffer(h);
	if (!d) return FALSE;
	switch (what) {
	case 0x2034: *value = d->width; return TRUE;
	case 0x2035: *value = d->height; return TRUE;
	case 0x2036: *value = 0; return TRUE;            /* never lost */
	}
	return fail(ERROR_INVALID_DATA);
}

/* ---- functions and extensions --------------------------------------------------------------------------- */

const char *WINAPI Extensions(HDC)
{
	return "WGL_ARB_context_flush_control WGL_ARB_create_context WGL_ARB_create_context_no_error WGL_ARB_create_context_profile "
		"WGL_ARB_create_context_robustness WGL_ARB_extensions_string WGL_ARB_framebuffer_sRGB WGL_ARB_make_current_read WGL_ARB_multisample "
		"WGL_ARB_pbuffer WGL_ARB_pixel_format WGL_ARB_pixel_format_float WGL_EXT_create_context_es2_profile WGL_EXT_create_context_es_profile "
		"WGL_EXT_extensions_string WGL_EXT_framebuffer_sRGB WGL_EXT_swap_control WGL_EXT_swap_control_tear";
}

void *WINAPI Resolve(const char *name) { return (void *)rxegl::resolve(name); }

void learn(Context *c)
{
	static const auto get = GL_CALL(void (*)(GLenum, GLint *), glGetIntegerv);
	static const auto string = GL_CALL(const GLubyte *(*)(GLenum), glGetString);
	static const auto stringi = GL_CALL(PFNGLGETSTRINGIPROC, glGetStringi);
	c->known = true;
	const char *v = (const char *)string(GL_VERSION), *digit = v ? strpbrk(v, "0123456789") : NULL;
	c->version = digit && digit[1] == '.' ? (digit[0] - '0') * 10 + digit[2] - '0' : 0;
	if (c->version >= 30) {
		GLint n = 0;
		get(GL_NUM_EXTENSIONS, &n);
		for (GLint i = 0; i < n; i++) if (const GLubyte *s = stringi(GL_EXTENSIONS, i)) c->extensions.insert((const char *)s);
		return;
	}
	std::string all = (const char *)(string(GL_EXTENSIONS) ?: (const GLubyte *)"");
	for (size_t i = 0, e; i < all.size(); i = e + 1) {
		e = std::min(all.find(' ', i), all.size());
		if (e > i) c->extensions.insert(all.substr(i, e - i));
	}
}

BOOL WINAPI Provides(const char *providers)
{
	Context *c = me.ctx;
	if (!c) return FALSE;
	if (!c->known) learn(c);
	for (const char *p = providers, *e; *p; p = *e ? e + 1 : e) {
		e = strchrnul(p, ',');
		bool es = !strncmp(p, "es", 2);
		const char *digits = es ? p + 2 : p;
		if (digits[0] >= '1' && digits[0] <= '9') {
			if (es == c->es && (digits[0] - '0') * 10 + digits[2] - '0' <= c->version) return TRUE;
		} else if (c->extensions.count(std::string(p, e))) return TRUE;
	}
	return FALSE;
}

/* ---- debug messages: the program's function has the Windows calling convention ------------------------------- */

typedef void (WINAPI *DebugProc)(GLenum, GLenum, GLuint, GLenum, GLsizei, const char *, const void *);
typedef void (WINAPI *DebugProcAMD)(GLuint, GLenum, GLenum, GLsizei, const char *, void *);

/* only threads of the program may run its code: Mesa's own have no Windows side */
void on_debug(GLenum source, GLenum type, GLuint id, GLenum severity, GLsizei length, const GLchar *text, const void *p)
{
	const Context *c = (const Context *)p;
	if (me.ctx && c->debug[0].fn) ((DebugProc)c->debug[0].fn)(source, type, id, severity, length, text, c->debug[0].user);
}

void on_debug_amd(GLuint id, GLenum category, GLenum severity, GLsizei length, const GLchar *text, void *p)
{
	const Context *c = (const Context *)p;
	if (me.ctx && c->debug[1].fn) ((DebugProcAMD)c->debug[1].fn)(id, category, severity, length, text, (void *)c->debug[1].user);
}

void WINAPI DebugCallback(int which, void *fn, const void *user)
{
	Context *c = me.ctx;
	if (!c) return;
	c->debug[which] = { fn, user };
	if (which) {
		if (auto set = GL_CALL(PFNGLDEBUGMESSAGECALLBACKAMDPROC, glDebugMessageCallbackAMD)) set(fn ? on_debug_amd : NULL, c);
	} else if (auto set = GL_CALL(PFNGLDEBUGMESSAGECALLBACKPROC, glDebugMessageCallback)) set(fn ? on_debug : NULL, c);
}

/* glGetPointerv must give back what the program set, not our function */
BOOL WINAPI DebugPointer(UINT what, void **value)
{
	if (!me.ctx || !value || (what != GL_DEBUG_CALLBACK_FUNCTION && what != GL_DEBUG_CALLBACK_USER_PARAM)) return FALSE;
	*value = what == GL_DEBUG_CALLBACK_FUNCTION ? me.ctx->debug[0].fn : (void *)me.ctx->debug[0].user;
	return TRUE;
}

const RXG_WGL table = {
	sizeof(RXG_WGL), RXG_VERSION, Describe, Choose, SetFormat, GetFormat, ChooseARB, AttribivARB, AttribfvARB, Create, Delete, MakeCurrent,
	GetContext, GetDC, GetReadDC, ShareLists, Swap, SwapInterval, GetSwapInterval, CreatePbuffer, GetPbufferDC, ReleasePbufferDC, DestroyPbuffer,
	QueryPbuffer, Extensions, Resolve, Provides, Flushed, DebugCallback, DebugPointer,
};

}

extern "C" __attribute__((visibility("default"))) const RXG_WGL *WINAPI win_gl_init(const RXG_HOST *h)
{
	if (h->version != RXG_VERSION) return NULL;
	host = h;
	return &table;
}
