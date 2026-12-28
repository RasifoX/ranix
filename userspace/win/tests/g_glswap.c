/* SPDX-License-Identifier: EUPL-1.2 */
/* g_glswap.c: pictures that outlive what drew them. A context deleted right after a swap, two contexts that take turns on
 * one window, a window that changes its size or goes while a picture is on its way. The program's buffers stay as they are. */
#include "gtest.h"
#include <GL/gl.h>
#include <stddef.h>

typedef void (APIENTRY *GenBuffers)(GLsizei, GLuint *);
typedef void (APIENTRY *BindBuffer)(GLenum, GLuint);
typedef void (APIENTRY *BufferData)(GLenum, ptrdiff_t, const void *, GLenum);
typedef void (APIENTRY *GetBufferSubData)(GLenum, ptrdiff_t, ptrdiff_t, void *);
#define PACK 0x88EB             /* GL_PIXEL_PACK_BUFFER */
static GenBuffers gen;
static BindBuffer attach;
static BufferData fill;
static GetBufferSubData get;

static HWND window(HDC *dc)
{
	HWND w = CreateWindowW(L"glswap", L"glswap", WS_POPUP | WS_VISIBLE, 40, 40, 320, 240, NULL, NULL, GetModuleHandleW(NULL), NULL);
	PIXELFORMATDESCRIPTOR f = { .nSize = sizeof f, .nVersion = 1, .dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER, .iPixelType = PFD_TYPE_RGBA, .cColorBits = 24, .cDepthBits = 24 };
	*dc = GetDC(w);
	int n = ChoosePixelFormat(*dc, &f);
	CHECK(n && SetPixelFormat(*dc, n, &f), "pixel format %d", n);
	return w;
}
static void paint(HDC dc, float r) { glClearColor(r, .5f, .25f, 1); glClear(GL_COLOR_BUFFER_BIT); if (!SwapBuffers(dc)) CHECK(0, "swap: %u", (unsigned)GetLastError()); }

static void gone(HDC dc)
{
	int bad = 0;
	for (int i = 0; i < 150; i++) {
		HGLRC c = wglCreateContext(dc);
		if (!c || !wglMakeCurrent(dc, c)) { bad++; continue; }
		for (int k = 0; k <= i % 4; k++) paint(dc, (float)(i % 8) / 8);
		if (!wglDeleteContext(c)) bad++;
	}
	CHECK(!bad, "150 contexts deleted right after a swap, %d failed", bad);
}
static void turns(HDC dc)
{
	HGLRC c[2] = { wglCreateContext(dc), wglCreateContext(dc) };
	GLuint name[2][4];
	unsigned mine[2] = { 0x11111111, 0x22222222 }, back;
	int bad = 0;
	for (int k = 0; k < 2; k++) {
		wglMakeCurrent(dc, c[k]);
		gen = (GenBuffers)(void *)wglGetProcAddress("glGenBuffers");
		attach = (BindBuffer)(void *)wglGetProcAddress("glBindBuffer");
		fill = (BufferData)(void *)wglGetProcAddress("glBufferData");
		get = (GetBufferSubData)(void *)wglGetProcAddress("glGetBufferSubData");
		if (!gen || !attach || !fill || !get) { CHECK(0, "buffer functions"); return; }
		gen(4, name[k]);
		for (int i = 0; i < 4; i++) { attach(PACK, name[k][i]); fill(PACK, 4, &mine[k], 0x88E1 /* GL_STREAM_READ */); }
	}
	for (int i = 0; i < 300; i++) { wglMakeCurrent(dc, c[i & 1]); paint(dc, (float)(i & 1)); }
	/* the window shows the last picture, not the one before it */
	int old = 0;
	for (int i = 0; i < 40; i++) {
		COLORREF p = 0;
		wglMakeCurrent(dc, c[i & 1]);
		paint(dc, (float)(i & 1));
		for (int t = 0; t < 40 && (GetRValue(p) > 128) != (i & 1); t++) { Sleep(5); HDC s = GetDC(NULL); p = GetPixel(s, 60, 60); ReleaseDC(NULL, s); }
		if ((GetRValue(p) > 128) != (i & 1)) old++;
	}
	CHECK(!old, "window shows the last picture: %d of 40 wrong", old);
	for (int k = 0; k < 2; k++) {
		GLint bound;
		wglMakeCurrent(dc, c[k]);
		glGetIntegerv(0x88ED /* GL_PIXEL_PACK_BUFFER_BINDING */, &bound);
		if ((GLuint)bound != name[k][3]) bad++;
		for (int i = 0; i < 4; i++) { attach(PACK, name[k][i]); get(PACK, 0, 4, &back); if (back != mine[k]) bad++; }
	}
	CHECK(!bad && glGetError() == GL_NO_ERROR, "two contexts took turns: %d of their buffers changed", bad);
	wglMakeCurrent(NULL, NULL);
	CHECK(wglDeleteContext(c[0]) && wglDeleteContext(c[1]), "both deleted");
}
static void sizes(void)
{
	HDC dc;
	int bad = 0;
	for (int i = 0; i < 20; i++) {
		HWND w = window(&dc);
		HGLRC c = wglCreateContext(dc);
		if (!c || !wglMakeCurrent(dc, c)) { bad++; continue; }
		for (int k = 1; k < 8; k++) { SetWindowPos(w, NULL, 0, 0, 100 * k, 70 * k, SWP_NOMOVE | SWP_NOZORDER); paint(dc, .5f); }
		if (i & 1) wglDeleteContext(c);
		ReleaseDC(w, dc);
		DestroyWindow(w);
		if (!(i & 1)) { wglMakeCurrent(NULL, NULL); wglDeleteContext(c); }
	}
	CHECK(!bad, "20 windows changed and went, %d failed", bad);
}
void start(void)
{
	WNDCLASSW k = { .lpfnWndProc = DefWindowProcW, .hInstance = GetModuleHandleW(NULL), .lpszClassName = L"glswap" };
	HDC dc;
	RegisterClassW(&k);
	HWND w = window(&dc);
	HGLRC c = wglCreateContext(dc);
	wglMakeCurrent(dc, c);
	say("OpenGL by %s\n", (const char *)glGetString(GL_RENDERER));
	wglMakeCurrent(NULL, NULL);
	wglDeleteContext(c);
	gone(dc);
	turns(dc);
	ReleaseDC(w, dc);
	DestroyWindow(w);
	sizes();
	done("g_glswap");
}
