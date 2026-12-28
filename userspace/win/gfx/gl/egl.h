/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * egl.h: the window system side of OpenGL for our graphics DLLs: one EGL
 * display for each display server, and drawable surfaces for the native windows
 * that user32 hands out. wgl.cpp and the Direct3D module both draw through it.
 */
#ifndef RANIX_WIN_GFX_EGL_H
#define RANIX_WIN_GFX_EGL_H

#include "wincompat.h"
#include "rxgfx.h"
#include <EGL/egl.h>
#include <EGL/eglext.h>

namespace rxegl {

struct Display {
	EGLDisplay egl;
	UINT32 platform;
	UINT32 visual;                  /* X11: the visual of ordinary windows, 0 elsewhere */
	bool noconfig;                  /* contexts work with surfaces of every config */
	bool srgb;                      /* surfaces can be asked for in sRGB */
	bool noerror, robust, flush;    /* context options */
};

/* a window, a pbuffer: something eglMakeCurrent takes */
struct Surface {
	Display *display;
	EGLSurface egl;
	void *wayland;                  /* struct wl_egl_window * */
	int width, height;
};

enum : unsigned { SURFACE_SRGB = 1, SURFACE_KEEP = 2 /* swapping leaves the back buffer as it is */ };

/* NULL when there is no OpenGL at all. `where` says which display server (RXG_NONE: no windows, only pbuffers). */
Display *display(const RXG_SURFACE &where);
Surface *window(Display *, EGLConfig, const RXG_SURFACE &, unsigned flags);
Surface *pbuffer(Display *, EGLConfig, int width, int height, unsigned flags);
void resize(Surface *, int width, int height);
void destroy(Surface *);
bool has_extension(const char *list, const char *name);

typedef void (*GlFunction)(void);
inline GlFunction resolve(const char *name) { return (GlFunction)eglGetProcAddress(name); }

}

#endif
