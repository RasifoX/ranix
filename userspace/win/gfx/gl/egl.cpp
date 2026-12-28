/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * egl.cpp: EGL displays and surfaces, see egl.h.
 *
 * On X11 the module has a connection of its own: window ids are valid on every
 * connection, and a window that user32 destroys while a frame is on its way
 * then costs an ignored xcb error, not Xlib's exit(). On Wayland a surface
 * belongs to its connection, so there user32's is used.
 */
#include "egl.h"
#include <dlfcn.h>
#include <mutex>
#include <stdio.h>
#include <stdlib.h>
#include <xcb/xcb.h>

namespace rxegl {

static std::mutex lock;
static Display displays[3];             /* by platform */
static bool tried[3];

bool has_extension(const char *list, const char *name)
{
	size_t n = strlen(name);
	for (const char *p = list; p && (p = strstr(p, name)); p += n)
		if ((p == list || p[-1] == ' ') && (!p[n] || p[n] == ' ')) return true;
	return false;
}

/* the visual of the root window: 24-bit TrueColor everywhere that matters */
static UINT32 root_visual(xcb_connection_t *c, int screen)
{
	xcb_screen_iterator_t i = xcb_setup_roots_iterator(xcb_get_setup(c));
	while (screen-- > 0 && i.rem) xcb_screen_next(&i);
	return i.rem ? i.data->root_visual : 0;
}

static bool open_platform(Display *d, const RXG_SURFACE &where)
{
	const char *client = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
	if (where.platform == RXG_X11 && has_extension(client, "EGL_EXT_platform_xcb")) {
		int screen = 0;
		xcb_connection_t *c = xcb_connect(where.name[0] ? where.name : NULL, &screen);
		if (xcb_connection_has_error(c)) { xcb_disconnect(c); return false; }
		EGLAttrib attrs[] = { EGL_PLATFORM_XCB_SCREEN_EXT, screen, EGL_NONE };
		d->egl = eglGetPlatformDisplay(EGL_PLATFORM_XCB_EXT, c, attrs);
		d->visual = root_visual(c, screen);
	} else if (where.platform == RXG_WAYLAND) d->egl = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, where.display, NULL);
	else if (where.platform == RXG_NONE) d->egl = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
	return d->egl != EGL_NO_DISPLAY;
}

Display *display(const RXG_SURFACE &where)
{
	if (where.platform > RXG_WAYLAND) return NULL;
	std::lock_guard<std::mutex> hold(lock);
	Display *d = &displays[where.platform];
	if (tried[where.platform]) return d->egl ? d : NULL;
	tried[where.platform] = true;
	d->platform = where.platform;
	EGLint major, minor;
	if (!open_platform(d, where) || !eglInitialize(d->egl, &major, &minor)) {
		fprintf(stderr, "win_gl: no OpenGL here (EGL error %#x)\n", eglGetError());
		d->egl = NULL;
		return NULL;
	}
	const char *ext = eglQueryString(d->egl, EGL_EXTENSIONS);
	d->noconfig = has_extension(ext, "EGL_KHR_no_config_context") || has_extension(ext, "EGL_MESA_configless_context");
	d->srgb = has_extension(ext, "EGL_KHR_gl_colorspace");
	d->noerror = has_extension(ext, "EGL_KHR_create_context_no_error");
	d->robust = has_extension(ext, "EGL_EXT_create_context_robustness");
	d->flush = has_extension(ext, "EGL_KHR_context_flush_control");
	return d;
}

/* ---- Wayland: the size of a surface is ours to say ------------------------------ */

static struct {
	void *(*create)(void *surface, int w, int h);
	void (*destroy)(void *);
	void (*resize)(void *, int w, int h, int dx, int dy);
} wl;

static bool wayland_ready(void)
{
	std::lock_guard<std::mutex> hold(lock);
	if (wl.create) return true;
	void *so = dlopen("libwayland-egl.so.1", RTLD_NOW);
	if (!so) return false;
	*(void **)&wl.destroy = dlsym(so, "wl_egl_window_destroy");
	*(void **)&wl.resize = dlsym(so, "wl_egl_window_resize");
	*(void **)&wl.create = dlsym(so, "wl_egl_window_create");
	return wl.create && wl.destroy && wl.resize;
}

/* ---- surfaces ------------------------------------------------------------------------ */

static void colorspace(Display *d, unsigned flags, EGLAttrib *attrs, int *n)
{
	if (!(flags & SURFACE_SRGB) || !d->srgb) return;
	attrs[(*n)++] = EGL_GL_COLORSPACE_KHR;
	attrs[(*n)++] = EGL_GL_COLORSPACE_SRGB_KHR;
}

Surface *window(Display *d, EGLConfig config, const RXG_SURFACE &native, unsigned flags)
{
	EGLAttrib attrs[8];
	int n = 0;
	xcb_window_t xid = (xcb_window_t)native.window;
	void *handle = &xid, *way = NULL;
	if (d->platform == RXG_WAYLAND) {
		if (!wayland_ready()) return NULL;
		int w = native.width > 0 ? native.width : 1, h = native.height > 0 ? native.height : 1;
		way = wl.create((void *)native.window, w, h);
		if (!way) return NULL;
		handle = way;
	}
	colorspace(d, flags, attrs, &n);
	attrs[n] = EGL_NONE;
	EGLSurface egl = eglCreatePlatformWindowSurface(d->egl, config, handle, attrs);
	if (!egl && n) egl = eglCreatePlatformWindowSurface(d->egl, config, handle, NULL);
	if (!egl) {
		if (way) wl.destroy(way);
		return NULL;
	}
	if (flags & SURFACE_KEEP) eglSurfaceAttrib(d->egl, egl, EGL_SWAP_BEHAVIOR, EGL_BUFFER_PRESERVED);
	return new Surface{ d, egl, way, native.width, native.height };
}

Surface *pbuffer(Display *d, EGLConfig config, int width, int height, unsigned flags)
{
	EGLAttrib wide[8] = { EGL_WIDTH, width, EGL_HEIGHT, height };
	int n = 4;
	colorspace(d, flags, wide, &n);
	EGLint attrs[9];
	for (int i = 0; i < n; i++) attrs[i] = (EGLint)wide[i];
	attrs[n] = EGL_NONE;
	EGLSurface egl = eglCreatePbufferSurface(d->egl, config, attrs);
	if (!egl && n > 4) {            /* only 8-bit colour has an sRGB kind */
		attrs[4] = EGL_NONE;
		egl = eglCreatePbufferSurface(d->egl, config, attrs);
	}
	return egl ? new Surface{ d, egl, NULL, width, height } : NULL;
}

/* X11 tells Mesa itself */
void resize(Surface *s, int width, int height)
{
	if (s->width == width && s->height == height) return;
	s->width = width;
	s->height = height;
	if (s->wayland && width > 0 && height > 0) wl.resize(s->wayland, width, height, 0, 0);
}

void destroy(Surface *s)
{
	if (!s) return;
	eglDestroySurface(s->display->egl, s->egl);
	if (s->wayland) wl.destroy(s->wayland);
	delete s;
}

}
