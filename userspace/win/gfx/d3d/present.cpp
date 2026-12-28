/* SPDX-License-Identifier: EUPL-1.2 */
/* present.cpp: a back buffer goes to a window */
#include "gpu.h"

#include <stdlib.h>
#include <time.h>

namespace rxd3d {

static double Now()
{
	timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static EGLConfig Config(rxegl::Display *d)
{
	const EGLint want[] = { EGL_SURFACE_TYPE, d->drawable, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_DEPTH_SIZE, 0, EGL_NONE };
	EGLConfig all[256];
	EGLint n = 0;
	eglBindAPI(EGL_OPENGL_API);
	if (!eglChooseConfig(d->egl, want, all, 256, &n))
		return nullptr;
	EGLConfig best = nullptr;
	int bestcost = 1 << 30;
	for (int i = 0; i < n; i++) {	// no more bits than the screen has: 8 each, and the visual of ordinary windows
		EGLint red = 0, alpha = 0, depth = 0, samples = 0, visual = 0;
		eglGetConfigAttrib(d->egl, all[i], EGL_RED_SIZE, &red);
		eglGetConfigAttrib(d->egl, all[i], EGL_ALPHA_SIZE, &alpha);
		eglGetConfigAttrib(d->egl, all[i], EGL_DEPTH_SIZE, &depth);
		eglGetConfigAttrib(d->egl, all[i], EGL_SAMPLES, &samples);
		eglGetConfigAttrib(d->egl, all[i], EGL_NATIVE_VISUAL_ID, &visual);
		const int cost = (red != 8) * 1000 + (d->visual && (uint32_t)visual != d->visual) * 500 + samples * 100 + (alpha != 0) * 50 + depth;
		if (cost < bestcost) {
			bestcost = cost;
			best = all[i];
		}
	}
	return best;
}

void Gpu::Unwindow(Window *w)
{
	if (w->single)
		gl.DeleteTextures(1, &w->single);
	w->single = 0;
	if (!w->surface)
		return;
	if (surface == w->surface->egl) {
		surface = EGL_NO_SURFACE;
		eglMakeCurrent(device.display->egl, EGL_NO_SURFACE, EGL_NO_SURFACE, device.context);
	}
	rxegl::destroy(w->surface);
	w->surface = nullptr;
}

void Window::Free(Gpu &g)
{
	g.Unland(this);
	g.Unwindow(this);
}

void Gpu::Speed(double time)
{
	if (time - speed.since < 1)
		return;
	if (!speed.since)
		Log("drawing on %s", caps.renderer);
	if (speed.since && speed.frames)
		Log("%.1f frames a second, %u draws each", speed.frames / (time - speed.since), speed.draws / speed.frames);
	speed.since = time;
	speed.frames = speed.draws = 0;
}

void Gpu::Present(Window *w, const RXG_SURFACE &at, Texture *t, uint32_t interval, float refresh)
{
	const double came = Now();
	StopOutput();
	Land(&w->shown, ++w->presented, nullptr, w);
	if (barrier)
		Barrier();
	if (w->surface && w->serial != at.serial)
		Unwindow(w);
	if (!w->surface) {
		EGLConfig config = at.platform == RXG_NONE ? nullptr : Config(device.display);
		w->surface = config ? rxegl::window(device.display, config, at, 0) : nullptr;
		w->serial = at.serial;
		w->interval = -1;
	}
	if (w->surface) {
		rxegl::resize(w->surface, at.width, at.height);
		gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);	// before the window becomes current: Mesa leaves its draw buffer unset when another framebuffer is bound then
		if (surface != w->surface->egl) {
			surface = w->surface->egl;
			eglMakeCurrent(device.display->egl, surface, surface, device.context);
			gl.NamedFramebufferDrawBuffer(0, GL_BACK);
		}
		const int swap = interval > 4 ? 4 : (int)interval;
		if (w->interval != swap) {
			w->interval = swap;
			eglSwapInterval(device.display->egl, swap);
		}
		EGLint width = at.width, height = at.height;
		eglQuerySurface(device.display->egl, surface, EGL_WIDTH, &width);
		eglQuerySurface(device.display->egl, surface, EGL_HEIGHT, &height);
		Scissoring(false);
		Masks();
		gl.Disable(GL_FRAMEBUFFER_SRGB);	// the bits as they are
		GLuint name = t->name;
		if (t->samples > 1) {
			if (w->width != t->width || w->height != t->height || !w->single) {
				if (w->single)
					gl.DeleteTextures(1, &w->single);
				gl.CreateTextures(GL_TEXTURE_2D, 1, &w->single);
				gl.TextureStorage2D(w->single, 1, t->format->internal, (GLsizei)t->width, (GLsizei)t->height);
				w->width = t->width;
				w->height = t->height;
			}
			gl.NamedFramebufferTexture(blitter[0], GL_COLOR_ATTACHMENT0, name, 0);
			gl.NamedFramebufferTexture(blitter[1], GL_COLOR_ATTACHMENT0, w->single, 0);
			gl.BlitNamedFramebuffer(blitter[0], blitter[1], 0, 0, (GLint)t->width, (GLint)t->height, 0, 0, (GLint)t->width, (GLint)t->height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
			gl.NamedFramebufferTexture(blitter[1], GL_COLOR_ATTACHMENT0, 0, 0);
			name = w->single;
		}
		// the window counts rows from below
		gl.NamedFramebufferTexture(blitter[0], GL_COLOR_ATTACHMENT0, name, 0);
		const bool same = (uint32_t)width == t->width && (uint32_t)height == t->height;
		gl.BlitNamedFramebuffer(blitter[0], 0, 0, 0, (GLint)t->width, (GLint)t->height, 0, height, width, 0, GL_COLOR_BUFFER_BIT, same ? GL_NEAREST : GL_LINEAR);
		gl.NamedFramebufferTexture(blitter[0], GL_COLOR_ATTACHMENT0, 0, 0);
		gl.Enable(GL_FRAMEBUFFER_SRGB);
		static bool told;
		if (!rxegl::swap(w->surface) && !told) {
			told = true;
			fprintf(stderr, "d3d: a picture did not get to its window\n");
		}
		gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, has.framebuffer);
	} else {
		gl.Flush();
	}
	speed.frames++;
	static const bool tell = getenv("RXD3D_FPS") != nullptr;
	if (tell) {
		const double done = Now();
		const uint32_t b = built.load(std::memory_order_relaxed);
		if (speed.last && done - speed.last > 0.040)	// one that is seen
			Log("a frame took %.0f ms: %.0f to show it, %u shaders made", (done - speed.last) * 1e3, (done - came) * 1e3, b - speed.built);
		speed.last = done;
		speed.built = b;
		Speed(done);
	}
	if (interval) {		// where nothing waits for the screen, time does
		const double step = (double)interval / (refresh > 1 ? (double)refresh : 60.0) * 0.98, time = Now();
		if (time < w->next) {
			const double wait = w->next - time;
			const timespec s = { 0, (long)((wait > 0.5 ? 0.5 : wait) * 1e9) };
			nanosleep(&s, nullptr);
			w->next += step;
		} else {
			w->next = time + step;
		}
	}
}

}
