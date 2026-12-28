/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * apart.cpp: windows for a card that draws but shows nothing itself. The program
 * draws into a pbuffer; at a swap the card copies the picture into memory of ours,
 * and a thread waits for that and hands it to the X server. Three pictures can be
 * on their way: the program waits only when the server is slower than it is.
 *
 * The copies are made in a context of our own. The program's may be deleted right
 * after a swap, or another one may draw the next picture; its state is not touched.
 */
#include "egl.h"
#include <GL/gl.h>
#include <GL/glext.h>
#include <condition_variable>
#include <mutex>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <thread>
#include <xcb/shm.h>
#include <xcb/xcb.h>

namespace rxegl {

enum { PICTURES = 3 };

typedef void (*Get)(GLenum, GLint *);
typedef const GLubyte *(*Name)(GLenum, GLuint);
typedef void (*Read)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
typedef void (*Plain)(void);
#define FUNCTIONS(F) \
	F(PFNGLGENBUFFERSPROC, GenBuffers) F(PFNGLDELETEBUFFERSPROC, DeleteBuffers) F(PFNGLBINDBUFFERPROC, BindBuffer) \
	F(PFNGLBUFFERSTORAGEPROC, BufferStorage) F(PFNGLMAPBUFFERRANGEPROC, MapBufferRange) \
	F(Get, GetIntegerv) F(Name, GetStringi) F(Read, ReadPixels) F(Plain, Flush)
static struct {
#define F(type, name) type name;
	FUNCTIONS(F)
#undef F
	bool all;
} gl;
static std::once_flag looked;
static void look_up(void)
{
	gl.all = true;
#define F(type, name) gl.name = (type)resolve("gl" #name); gl.all = gl.all && gl.name;
	FUNCTIONS(F)
#undef F
}

/* what was current in this thread, put back at the end */
struct Current {
	EGLDisplay display = eglGetCurrentDisplay();
	EGLSurface draw = eglGetCurrentSurface(EGL_DRAW), read = eglGetCurrentSurface(EGL_READ);
	EGLContext context = eglGetCurrentContext();
	EGLDisplay mine;
	explicit Current(EGLDisplay d) : mine(d) {}
	~Current()
	{
		if (context) eglMakeCurrent(display, draw, read, context);
		else eglMakeCurrent(mine, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	}
};

static EGLContext context_for(EGLDisplay d)
{
	static const EGLint a[] = { EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 3, EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE };
	eglBindAPI(EGL_OPENGL_API);
	return eglCreateContext(d, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, a);
}

/* memory the X server reads too */
static uint8_t *share(xcb_connection_t *x, size_t size, xcb_shm_seg_t *seg)
{
	int id = shmget(IPC_PRIVATE, size, IPC_CREAT | 0600);
	if (id < 0) return NULL;
	void *to = shmat(id, NULL, 0);
	xcb_generic_error_t *e = NULL;
	*seg = xcb_generate_id(x);
	if (to != (void *)-1) e = xcb_request_check(x, xcb_shm_attach_checked(x, *seg, (uint32_t)id, 1));
	shmctl(id, IPC_RMID, NULL);
	if (to == (void *)-1) return NULL;
	if (e || xcb_connection_has_error(x)) { free(e); shmdt(to); return NULL; }
	return (uint8_t *)to;
}
static bool has_shm(xcb_connection_t *x)
{
	const xcb_query_extension_reply_t *shm = xcb_get_extension_data(x, &xcb_shm_id);
	return shm && shm->present;
}

/* Can this card do what a window and Direct3D need? Asked before the screen's own is given up. */
bool apart_good(EGLDisplay d, xcb_connection_t *x)
{
	static const EGLint want[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_NONE };
	static const EGLint small[] = { EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE };
	const char *ext = eglQueryString(d, EGL_EXTENSIONS);
	EGLConfig config;
	EGLint n = 0;
	if (!has_extension(ext, "EGL_KHR_no_config_context") && !has_extension(ext, "EGL_MESA_configless_context")) return false;
	if (!eglChooseConfig(d, want, &config, 1, &n) || n < 1) return false;
	if (x) {
		xcb_shm_seg_t seg;
		uint8_t *m = has_shm(x) ? share(x, 4096, &seg) : NULL;
		if (!m) return false;
		xcb_shm_detach(x, seg);
		shmdt(m);
	}
	Current before(d);
	EGLContext c = context_for(d);
	EGLSurface s = c ? eglCreatePbufferSurface(d, config, small) : EGL_NO_SURFACE;
	bool good = false;
	if (s && eglMakeCurrent(d, s, s, c)) {
		std::call_once(looked, look_up);
		if (gl.all) {
			GLint major = 0, minor = 0, k = 0;
			gl.GetIntegerv(GL_MAJOR_VERSION, &major);
			gl.GetIntegerv(GL_MINOR_VERSION, &minor);
			gl.GetIntegerv(GL_NUM_EXTENSIONS, &k);
			good = major > 4 || (major == 4 && minor >= 4);
			while (!good && k-- > 0) good = !strcmp((const char *)gl.GetStringi(GL_EXTENSIONS, (GLuint)k), "GL_ARB_buffer_storage");
		}
		eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	}
	if (s) eglDestroySurface(d, s);
	if (c) eglDestroyContext(d, c);
	return good;
}

struct Apart {
	EGLDisplay egl;
	EGLContext own;                         /* current only inside swap and close */
	xcb_connection_t *x;
	xcb_window_t window;
	xcb_gcontext_t gc;
	uint8_t depth;
	struct Picture {
		GLuint buffer;
		const uint8_t *from;            /* the buffer, mapped for good */
		xcb_shm_seg_t seg;
		uint8_t *to;                    /* what the server reads */
		size_t size;
		int width, height;
		EGLSync done;                   /* the card has filled the buffer */
		bool busy;
	} pictures[PICTURES];
	unsigned next, shown;
	bool end;
	std::mutex lock;
	std::condition_variable change;
	std::thread thread;

	void show(Picture &p)
	{
		eglClientWaitSync(egl, p.done, 0, 2000000000ull);
		eglDestroySync(egl, p.done);
		const size_t row = (size_t)p.width * 4;
		for (int y = 0; y < p.height; y++)      /* OpenGL counts rows from below */
			memcpy(p.to + (size_t)y * row, p.from + (size_t)(p.height - 1 - y) * row, row);
		xcb_shm_put_image(x, window, gc, (uint16_t)p.width, (uint16_t)p.height, 0, 0, (uint16_t)p.width, (uint16_t)p.height,
			0, 0, depth, XCB_IMAGE_FORMAT_Z_PIXMAP, 0, p.seg, 0);
		/* its answer comes when the picture has been read; a window that is gone is an error nobody reads */
		free(xcb_get_input_focus_reply(x, xcb_get_input_focus(x), NULL));
		for (xcb_generic_event_t *e; (e = xcb_poll_for_event(x)); ) free(e);
	}
	void run(void)
	{
		std::unique_lock<std::mutex> hold(lock);
		for (;;) {
			Picture &p = pictures[shown % PICTURES];
			change.wait(hold, [&] { return p.busy || end; });
			if (!p.busy) return;
			hold.unlock();
			show(p);
			hold.lock();
			p.busy = false;
			shown++;
			change.notify_all();
		}
	}
	/* own is current */
	void drop(Picture &p)
	{
		if (p.buffer) gl.DeleteBuffers(1, &p.buffer);
		if (p.to) { xcb_shm_detach(x, p.seg); shmdt(p.to); }
		p = Picture();
	}
	/* room for one of this size; the old one is as large or goes */
	bool room(Picture &p, int width, int height)
	{
		const size_t size = (size_t)width * (size_t)height * 4;
		if (p.size < size || p.size / 2 > size) {
			drop(p);
			if (!(p.to = share(x, size, &p.seg))) return false;
			const GLbitfield how = GL_MAP_READ_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT;
			gl.GenBuffers(1, &p.buffer);
			gl.BindBuffer(GL_PIXEL_PACK_BUFFER, p.buffer);
			gl.BufferStorage(GL_PIXEL_PACK_BUFFER, (GLsizeiptr)size, NULL, how | GL_CLIENT_STORAGE_BIT);
			p.from = (const uint8_t *)gl.MapBufferRange(GL_PIXEL_PACK_BUFFER, 0, (GLsizeiptr)size, how);
			if (!p.from) { drop(p); return false; }
			p.size = size;
		}
		p.width = width;
		p.height = height;
		return true;
	}
};

Apart *apart_open(Display *d, const RXG_SURFACE &native)
{
	xcb_connection_t *x = d->x;
	xcb_window_t window = (xcb_window_t)native.window;
	xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(x, xcb_get_geometry(x, window), NULL);
	const bool fits = g && (g->depth == 24 || g->depth == 32);
	EGLContext own = fits ? context_for(d->egl) : EGL_NO_CONTEXT;
	if (!own) { free(g); return NULL; }
	Apart *a = new Apart();
	a->egl = d->egl;
	a->own = own;
	a->x = x;
	a->window = window;
	a->depth = g->depth;
	free(g);
	a->gc = xcb_generate_id(x);
	xcb_create_gc(x, a->gc, window, 0, NULL);
	a->thread = std::thread([a] { a->run(); });
	return a;
}

/* s: any surface of the display that is current nowhere else */
void apart_close(Apart *a, EGLSurface s)
{
	if (!a) return;
	{
		std::lock_guard<std::mutex> hold(a->lock);
		a->end = true;
		a->change.notify_all();
	}
	a->thread.join();
	{
		Current before(a->egl);
		const bool ours = eglMakeCurrent(a->egl, s, s, a->own);
		for (Apart::Picture &p : a->pictures) {
			if (!ours) p.buffer = 0;        /* it goes with the context */
			a->drop(p);
		}
	}
	eglDestroyContext(a->egl, a->own);
	xcb_free_gc(a->x, a->gc);
	xcb_flush(a->x);
	delete a;
}

/* The pbuffer s holds the picture. */
bool apart_swap(Apart *a, EGLSurface s, int width, int height)
{
	if (width <= 0 || height <= 0) return true;             /* nothing of it can be seen */
	Apart::Picture &p = a->pictures[a->next % PICTURES];
	{
		std::unique_lock<std::mutex> hold(a->lock);
		a->change.wait(hold, [&] { return !p.busy; });
	}
	{
		EGLSync drawn = eglCreateSync(a->egl, EGL_SYNC_FENCE, NULL);    /* by the program's context */
		Current before(a->egl);
		const bool ours = eglMakeCurrent(a->egl, s, s, a->own);
		if (drawn) {
			if (ours) eglWaitSync(a->egl, drawn, 0);
			eglDestroySync(a->egl, drawn);
		}
		if (!ours || !a->room(p, width, height)) return false;
		gl.BindBuffer(GL_PIXEL_PACK_BUFFER, p.buffer);
		gl.ReadPixels(0, 0, width, height, GL_BGRA, GL_UNSIGNED_BYTE, NULL);
		p.done = eglCreateSync(a->egl, EGL_SYNC_FENCE, NULL);
		gl.Flush();
	}
	std::lock_guard<std::mutex> hold(a->lock);
	p.busy = true;
	a->next++;
	a->change.notify_all();
	return true;
}

}
