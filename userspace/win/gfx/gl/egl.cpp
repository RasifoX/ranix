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

static bool software(EGLDeviceEXT device)
{
	static auto string = (PFNEGLQUERYDEVICESTRINGEXTPROC)resolve("eglQueryDeviceStringEXT");
	return has_extension(string ? string(device, EGL_EXTENSIONS) : NULL, "EGL_MESA_device_software");
}

/* The screen's own OpenGL is done by the processor, or there is none: a card that
 * is not the screen's draws then, if there is one that can. RXWIN_CARD=other asks
 * for it on any screen, RXWIN_CARD=screen forbids it. DRI_PRIME is Mesa's: it has
 * chosen by it already, among the cards it can show itself. */
static EGLDisplay other_card(EGLDisplay screens, xcb_connection_t *x)
{
	const char *card = getenv("RXWIN_CARD"), *soft = getenv("LIBGL_ALWAYS_SOFTWARE");
	const bool forced = card && !strcmp(card, "other");
	if ((card && !strcmp(card, "screen")) || (!forced && soft && *soft && strcmp(soft, "0") && strcmp(soft, "false"))) return EGL_NO_DISPLAY;
	auto devices = (PFNEGLQUERYDEVICESEXTPROC)resolve("eglQueryDevicesEXT");
	auto attribute = (PFNEGLQUERYDISPLAYATTRIBEXTPROC)resolve("eglQueryDisplayAttribEXT");
	EGLAttrib own = 0;
	if (screens && attribute) attribute(screens, EGL_DEVICE_EXT, &own);
	if (!forced && screens && (!own || !software((EGLDeviceEXT)own))) return EGL_NO_DISPLAY;
	EGLDeviceEXT all[16];
	EGLint n = 0;
	if (!devices || !devices(16, all, &n)) return EGL_NO_DISPLAY;
	for (int i = 0; i < n; i++) {
		if (all[i] == (EGLDeviceEXT)own || software(all[i])) continue;
		EGLDisplay d = eglGetPlatformDisplay(EGL_PLATFORM_DEVICE_EXT, all[i], NULL);
		if (d && d != screens && eglInitialize(d, NULL, NULL) && apart_good(d, x)) return d;
	}
	return EGL_NO_DISPLAY;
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
		d->x = c;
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
	d->drawable = EGL_WINDOW_BIT;
	if (!open_platform(d, where) || !eglInitialize(d->egl, NULL, NULL)) d->egl = EGL_NO_DISPLAY;
	if (d->x || where.platform == RXG_NONE)
		if (EGLDisplay other = other_card(d->egl, d->x)) {
			if (d->egl) eglTerminate(d->egl);
			d->egl = other;
			d->apart = true;
			d->drawable = EGL_PBUFFER_BIT;
			d->visual = 0;
		}
	if (!d->egl) {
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
	if (d->apart) {
		Surface *s = pbuffer(d, config, native.width > 0 ? native.width : 1, native.height > 0 ? native.height : 1, flags);
		if (s && !(s->apart = apart_open(d, native))) { destroy(s); return NULL; }
		return s;
	}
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
	return new Surface{ d, egl, way, native.width, native.height, NULL, config, flags };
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
	return egl ? new Surface{ d, egl, NULL, width, height, NULL, config, flags } : NULL;
}

/* X11 tells Mesa itself */
void resize(Surface *s, int width, int height)
{
	if (s->width == width && s->height == height) return;
	if (s->apart && width > 0 && height > 0) {      /* another pbuffer in its place, current where the old one was */
		Surface *n = pbuffer(s->display, s->config, width, height, s->flags);
		if (!n) return;
		EGLSurface draw = eglGetCurrentSurface(EGL_DRAW), read = eglGetCurrentSurface(EGL_READ);
		if (draw == s->egl || read == s->egl) eglMakeCurrent(s->display->egl, draw == s->egl ? n->egl : draw, read == s->egl ? n->egl : read, eglGetCurrentContext());
		eglDestroySurface(s->display->egl, s->egl);
		s->egl = n->egl;
		delete n;
	}
	s->width = width;
	s->height = height;
	if (s->wayland && width > 0 && height > 0) wl.resize(s->wayland, width, height, 0, 0);
}

void destroy(Surface *s)
{
	if (!s) return;
	apart_close(s->apart, s->egl);
	eglDestroySurface(s->display->egl, s->egl);
	if (s->wayland) wl.destroy(s->wayland);
	delete s;
}

bool swap(Surface *s)
{
	return s->apart ? apart_swap(s->apart, s->egl, s->width, s->height) : eglSwapBuffers(s->display->egl, s->egl);
}

}
