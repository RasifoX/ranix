/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * test_wgl.cpp: win_gl.so on its own. The same picture is drawn through wgl and
 * directly through the system's EGL and must be equal in every pixel; the rest
 * checks what programs rely on: errors, sharing, threads, resizing, bitmaps.
 */
#include "fakehost.h"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#define GL_GLEXT_PROTOTYPES
#include <GL/gl.h>
#include <GL/glext.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <vector>

extern "C" const RXG_WGL *WINAPI win_gl_init(const RXG_HOST *);
static const RXG_WGL *gl;

#define GL(name) ((decltype(&name))eglGetProcAddress(#name))
static const int W = 320, H = 240;

static void scene()
{
	GL(glViewport)(0, 0, W, H);
	GL(glClearColor)(0.1f, 0.2f, 0.4f, 1);
	GL(glClear)(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
	GL(glEnable)(GL_DEPTH_TEST);
	GL(glBegin)(GL_TRIANGLES);
	const float v[][6] = { { -.8f, -.7f, 0, 1, 0, 0 }, { .9f, -.5f, .5f, 0, 1, 0 }, { 0, .8f, -.5f, 0, 0, 1 }, { -.9f, .6f, .1f, 1, 1, 0 }, { .3f, .9f, .1f, 0, 1, 1 }, { .5f, -.9f, .1f, 1, 0, 1 } };
	for (auto &p : v) { GL(glColor3f)(p[3], p[4], p[5]); GL(glVertex3f)(p[0], p[1], p[2]); }
	GL(glEnd)();
}

static std::vector<unsigned> pixels(int w, int h)
{
	std::vector<unsigned> p(w * h);
	GL(glReadPixels)(0, 0, w, h, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, p.data());
	for (unsigned &v : p) v &= 0xffffff;
	return p;
}

/* the same scene without any of our code */
static std::vector<unsigned> reference()
{
	EGLDisplay d = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
	EGLint n, bits = 0, want[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_RED_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_DEPTH_SIZE, 24, EGL_STENCIL_SIZE, 8, EGL_NONE };
	EGLConfig all[64], c = NULL;
	eglInitialize(d, NULL, NULL);
	eglBindAPI(EGL_OPENGL_API);
	eglChooseConfig(d, want, all, 64, &n);
	/* deeper colours are sorted first */
	for (int i = 0; i < n && bits != 8; i++) eglGetConfigAttrib(d, c = all[i], EGL_RED_SIZE, &bits);
	EGLint size[] = { EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE };
	EGLSurface s = eglCreatePbufferSurface(d, c, size);
	EGLContext x = eglCreateContext(d, c, NULL, NULL);
	eglMakeCurrent(d, s, s, x);
	scene();
	std::vector<unsigned> p = pixels(W, H);
	eglMakeCurrent(d, NULL, NULL, NULL);
	return p;
}

static int pick(HDC dc, DWORD flags, int depth, int stencil)
{
	PIXELFORMATDESCRIPTOR p = {};
	p.nSize = sizeof p;
	p.nVersion = 1;
	p.dwFlags = flags;
	p.cColorBits = 32;
	p.cDepthBits = depth;
	p.cStencilBits = stencil;
	int n = gl->ChoosePixelFormat(dc, &p);
	if (n) gl->DescribePixelFormat(dc, n, sizeof p, &p);
	CHECK(n && p.cDepthBits >= depth && p.cStencilBits >= stencil && p.cColorBits == 32 && (p.dwFlags & flags) == flags);
	return n;
}
enum { WINDOWED = 0x4 | 0x20 | 0x1, ONE_BUFFER = 0x4 | 0x20, TO_BITMAP = 0x8 | 0x20 };

static bool same(const std::vector<unsigned> &have, const std::vector<unsigned> &want)
{
	int bad = 0, first = -1;
	for (size_t i = 0; i < want.size(); i++) if (have[i] != want[i]) { if (first < 0) first = i; bad++; }
	if (bad) printf("  %d of %zu pixels differ, the first at %d,%d: %06x, wanted %06x\n", bad, want.size(), first % W, first / W, have[first], want[first]);
	return !bad;
}

/* the picture on the screen against one read from OpenGL (bottom row first); a frame travels on another connection than the question, so give it time */
static bool on_screen(HWND h, const std::vector<unsigned> &want, int w, int height)
{
	std::vector<unsigned> have(w * height);
	int bad = 0;
	for (int tries = 0; tries < 80; tries++) {
		if (!fake_screen(h, have.data())) return true;
		bad = 0;
		for (int y = 0; y < height; y++) for (int x = 0; x < w; x++) bad += have[y * w + x] != want[(height - 1 - y) * w + x];
		if (!bad) return true;
		usleep(25000);
	}
	printf("  %d of %d pixels differ on the screen\n", bad, w * height);
	return false;
}

static void test_picture(HGLRC *context, HDC *dc, const std::vector<unsigned> &want)
{
	HWND h = fake_window(W, H);
	*dc = fake_dc(h);
	CHECK(!gl->GetPixelFormat(*dc) && fake_error() == ERROR_INVALID_PIXEL_FORMAT);
	CHECK(!gl->CreateContextAttribsARB(*dc, NULL, NULL) && fake_error() == ERROR_INVALID_PIXEL_FORMAT);
	int n = pick(*dc, WINDOWED, 24, 8);
	CHECK(gl->SetPixelFormat(*dc, n, NULL) && gl->GetPixelFormat(*dc) == n);
	CHECK(gl->SetPixelFormat(*dc, n, NULL) && !gl->SetPixelFormat(*dc, n + 1, NULL) && fake_error() == ERROR_INVALID_PIXEL_FORMAT);
	HGLRC rc = *context = gl->CreateContextAttribsARB(*dc, NULL, NULL);
	CHECK(rc && gl->MakeContextCurrentARB(*dc, *dc, rc) && gl->GetCurrentContext() == rc && gl->GetCurrentDC() == *dc);
	scene();
	CHECK(same(pixels(W, H), want));
	CHECK(gl->SwapBuffers(*dc) && on_screen(h, want, W, H));
	/* another size, then another native window: drawing goes on */
	for (int round = 0; round < 2; round++) {
		if (round) fake_renew(h); else fake_resize(h, W, H + 30);
		CHECK(gl->SwapBuffers(*dc));
		GLint v[4];
		GL(glDisable)(GL_SCISSOR_TEST);
		GL(glClearColor)(0, 1, round, 1);
		GL(glClear)(GL_COLOR_BUFFER_BIT);
		GL(glGetIntegerv)(GL_VIEWPORT, v);
		CHECK(gl->SwapBuffers(*dc));
		CHECK(on_screen(h, std::vector<unsigned>(W * (H + 30), round ? 0x00ffff : 0x00ff00), W, H + 30));
	}
	CHECK(GL(glGetError)() == GL_NO_ERROR);
}

static void test_functions()
{
	CHECK(gl->Provides("1.5") && gl->Provides("9.9,GL_ARB_vertex_buffer_object") && !gl->Provides("9.9") && !gl->Provides("GL_NV_command_list") && !gl->Provides("es2.0"));
	CHECK(gl->SwapIntervalEXT(0) && gl->GetSwapIntervalEXT() == 0 && gl->SwapIntervalEXT(1) && gl->GetSwapIntervalEXT() == 1);
}

static int messages;
static void WINAPI on_message(GLenum, GLenum, GLuint id, GLenum, GLsizei, const char *text, const void *user) { messages += id == 77 && !strcmp(text, "hello") && user == &messages; }

static void test_versions(HDC dc, HGLRC old)
{
	static const struct { int attrs[9]; DWORD error; int version; bool core; } t[] = {
		{ { 0x2091, 3, 0x2092, 3, 0x9126, 1, 0 }, 0, 33, true }, { { 0x2091, 4, 0x2092, 5, 0x9126, 1, 0x2094, 1, 0 }, 0, 45, true },
		{ { 0x2091, 2, 0x2092, 1, 0 }, 0, 21, false }, { { 0x2091, 3, 0x2092, 2, 0x9126, 2, 0 }, 0, 32, false },
		{ { 0x2091, 3, 0x2092, 0, 0x9126, 4, 0 }, 0, 30, false }, { { 0x2091, 7, 0x2092, 0, 0 }, 0xC0072095, 0, false }, { { 0x2091, 3, 0x9126, 32, 0 }, 0xC0072096, 0, false },
		{ { 0x1234, 1, 0 }, ERROR_INVALID_PARAMETER, 0, false },
	};
	for (auto &i : t) {
		fake_error();
		HGLRC rc = gl->CreateContextAttribsARB(dc, NULL, i.attrs);
		CHECK(!rc == !i.version && fake_error() == i.error);
		if (!rc) continue;
		CHECK(gl->MakeContextCurrentARB(dc, dc, rc));
		GLint major = 0, minor = 0, mask = 0;
		if (i.version >= 30) { GL(glGetIntegerv)(GL_MAJOR_VERSION, &major); GL(glGetIntegerv)(GL_MINOR_VERSION, &minor); CHECK(major * 10 + minor >= i.version); }
		if (i.version >= 32 && i.attrs[5] != 4) { GL(glGetIntegerv)(GL_CONTEXT_PROFILE_MASK, &mask); CHECK(!!(mask & GL_CONTEXT_CORE_PROFILE_BIT) == i.core); }
		if (i.version == 45) {
			gl->DebugMessageCallback(0, (void *)on_message, &messages);
			GL(glEnable)(GL_DEBUG_OUTPUT_SYNCHRONOUS);
			GL(glDebugMessageInsert)(GL_DEBUG_SOURCE_APPLICATION, GL_DEBUG_TYPE_MARKER, 77, GL_DEBUG_SEVERITY_NOTIFICATION, 5, "hello");
			void *back = NULL;
			CHECK(messages == 1 && gl->DebugPointer(GL_DEBUG_CALLBACK_FUNCTION, &back) && back == (void *)on_message);
		}
		CHECK(gl->DeleteContext(rc) && !gl->GetCurrentContext());
		CHECK(!gl->DeleteContext(rc) && fake_error() == ERROR_INVALID_HANDLE);
	}
	CHECK(gl->MakeContextCurrentARB(dc, dc, old));
}

struct Loader { HDC dc; HGLRC rc; GLuint texture; bool ok; };

/* what engines do: a second context on the window the main thread draws to, for loading textures */
static void *loader(void *p)
{
	Loader *l = (Loader *)p;
	unsigned texel = 0xff336699;
	l->ok = gl->MakeContextCurrentARB(l->dc, l->dc, l->rc);
	GL(glGenTextures)(1, &l->texture);
	GL(glBindTexture)(GL_TEXTURE_2D, l->texture);
	GL(glTexImage2D)(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, &texel);
	GL(glTexParameteri)(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	l->ok = l->ok && GL(glGetError)() == GL_NO_ERROR;
	GL(glFinish)();
	return NULL;            /* the context is let go when the thread ends */
}

static void test_threads(HDC dc, HGLRC rc)
{
	HGLRC second = gl->CreateContextAttribsARB(dc, NULL, NULL);
	CHECK(gl->ShareLists(rc, second));
	Loader l = { dc, second, 0, false };
	pthread_t t;
	pthread_create(&t, NULL, loader, &l);
	pthread_join(t, NULL);
	CHECK(l.ok && l.texture);
	GL(glViewport)(0, 0, W, H);
	GL(glDisable)(GL_DEPTH_TEST);
	GL(glEnable)(GL_TEXTURE_2D);
	GL(glBindTexture)(GL_TEXTURE_2D, l.texture);
	GL(glColor3f)(1, 1, 1);
	GL(glRectf)(-1, -1, 1, 1);
	GL(glDisable)(GL_TEXTURE_2D);
	CHECK(pixels(W, H)[W * H / 2] == 0x336699);
	CHECK(!gl->ShareLists(rc, second));             /* used by now */
	CHECK(gl->DeleteContext(second));
}

static void test_two_windows(HDC first, HGLRC rc)
{
	HWND h = fake_window(64, 48);
	HDC dc = fake_dc(h);
	CHECK(gl->SetPixelFormat(dc, gl->GetPixelFormat(first), NULL));
	CHECK(gl->MakeContextCurrentARB(dc, dc, rc));
	GL(glClearColor)(1, 0, 0, 1);
	GL(glClear)(GL_COLOR_BUFFER_BIT);
	CHECK(gl->MakeContextCurrentARB(first, first, rc));
	GL(glClearColor)(0, 0, 1, 1);
	GL(glClear)(GL_COLOR_BUFFER_BIT);
	CHECK(gl->SwapBuffers(dc) && gl->SwapBuffers(first) && gl->GetCurrentDC() == first);
	CHECK(on_screen(h, std::vector<unsigned>(64 * 48, 0xff0000), 64, 48));
	fake_destroy(h);
	CHECK(!gl->SwapBuffers(dc));
}

static void test_other_targets(HDC first, HGLRC rc, const std::vector<unsigned> &want)
{
	/* one buffer: glFlush shows it, and what was drawn stays */
	HWND h = fake_window(40, 30);
	HDC dc = fake_dc(h);
	CHECK(gl->SetPixelFormat(dc, pick(dc, ONE_BUFFER, 0, 0), NULL) && gl->MakeContextCurrentARB(dc, dc, rc));
	GL(glClearColor)(1, 1, 0, 1);
	GL(glClear)(GL_COLOR_BUFFER_BIT);
	GL(glFlush)();
	gl->Flushed();
	CHECK(on_screen(h, std::vector<unsigned>(40 * 30, 0xffff00), 40, 30));
	GL(glEnable)(GL_SCISSOR_TEST);
	GL(glScissor)(0, 0, 40, 10);
	GL(glClearColor)(0, 0, 1, 1);
	GL(glClear)(GL_COLOR_BUFFER_BIT);
	GL(glDisable)(GL_SCISSOR_TEST);
	GL(glFlush)();
	gl->Flushed();
	std::vector<unsigned> both(40 * 30, 0xffff00);
	std::fill(both.begin(), both.begin() + 40 * 10, 0x0000ff);
	CHECK(on_screen(h, both, 40, 30));
	/* a bitmap, both ways up */
	for (int topdown = 0; topdown < 2; topdown++) {
		std::vector<unsigned> bits(W * H);
		HDC mem = fake_bitmap_dc(bits.data(), W, H, 32, topdown);
		HGLRC own;
		CHECK(gl->SetPixelFormat(mem, pick(mem, TO_BITMAP, 24, 0), NULL) && (own = gl->CreateContextAttribsARB(mem, NULL, NULL)) && gl->MakeContextCurrentARB(mem, mem, own));
		scene();
		GL(glFlush)();
		gl->Flushed();
		std::vector<unsigned> have = pixels(W, H);
		int bad = 0;
		for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) bad += (bits[(topdown ? H - 1 - y : y) * W + x] & 0xffffff) != have[y * W + x];
		CHECK(!bad && same(have, want));
		CHECK(gl->DeleteContext(own));
	}
	/* a pbuffer */
	int n, attrs[] = { 0x202D, 1, 0x2010, 1, 0x2014, 24, 0x2022, 24, 0 }, none[] = { 0 };
	UINT count = 0;
	CHECK(gl->ChoosePixelFormatARB(first, attrs, NULL, 1, &n, &count) && count == 1);
	HANDLE p = gl->CreatePbufferARB(first, n, W, H, none);
	HDC pdc = gl->GetPbufferDCARB(p);
	int width = 0;
	CHECK(p && pdc && gl->QueryPbufferARB(p, 0x2034, &width) && width == W && gl->MakeContextCurrentARB(pdc, pdc, rc));
	scene();
	CHECK(same(pixels(W, H), want));
	CHECK(gl->MakeContextCurrentARB(first, first, rc) && gl->ReleasePbufferDCARB(p, pdc) && gl->DestroyPbufferARB(p) && !gl->QueryPbufferARB(p, 0x2034, &width));
}

static void test_formats(HDC dc)
{
	int samples[] = { 0x2001, 1, 0x2010, 1, 0x2011, 1, 0x2013, 0x202B, 0x2014, 32, 0x2022, 24, 0x2041, 1, 0x2042, 4, 0 }, list[64], what = 0x2042, v = 0;
	UINT n = 0;
	CHECK(gl->ChoosePixelFormatARB(dc, samples, NULL, 64, list, &n) && n);
	CHECK(gl->GetPixelFormatAttribivARB(dc, list[0], 0, 1, &what, &v) && v == 4);
	int plain[] = { 0x2010, 1, 0x2014, 24, 0x2022, 16, 0 }, red = 0x2015, deep[] = { 0x2010, 1, 0x2015, 10, 0 };
	CHECK(gl->ChoosePixelFormatARB(dc, plain, NULL, 64, list, &n) && n && gl->GetPixelFormatAttribivARB(dc, list[0], 0, 1, &red, &v) && v == 8);
	CHECK(gl->ChoosePixelFormatARB(dc, deep, NULL, 64, list, &n) && (!n || (gl->GetPixelFormatAttribivARB(dc, list[0], 0, 1, &red, &v) && v == 10)));
	int impossible[] = { 0x2014, 200, 0 }, unknown[] = { 0x7777, 1, 0 };
	CHECK(gl->ChoosePixelFormatARB(dc, impossible, NULL, 64, list, &n) && !n);
	CHECK(!gl->ChoosePixelFormatARB(dc, unknown, NULL, 64, list, &n));
	PIXELFORMATDESCRIPTOR p;
	int count = gl->DescribePixelFormat(dc, 1, 0, NULL);
	CHECK(count > 4 && gl->DescribePixelFormat(dc, 1, sizeof p, &p) == count && p.cDepthBits == 24 && p.cStencilBits == 8 && p.cAlphaBits == 8 && (p.dwFlags & 1));
	CHECK(!gl->DescribePixelFormat(dc, count + 1, sizeof p, &p) && fake_error() == ERROR_INVALID_PIXEL_FORMAT);
}

int main()
{
	HGLRC rc;
	HDC dc;
	gl = win_gl_init(fake_host());
	CHECK(gl);
	if (!gl) return 1;
	const std::vector<unsigned> want = reference();
	test_picture(&rc, &dc, want);
	test_functions();
	test_formats(dc);
	test_versions(dc, rc);
	test_threads(dc, rc);
	test_two_windows(dc, rc);
	test_other_targets(dc, rc, want);
	CHECK(gl->DeleteContext(rc));
	printf("%s: %s\n", "test_wgl", fake_failed ? "FAILED" : "OK");
	return !!fake_failed;
}
