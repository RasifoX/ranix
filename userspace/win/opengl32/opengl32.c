/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * opengl32.c: opengl32.dll over the system's OpenGL. The drawing functions are
 * thunks (tools/genglthunks.py), contexts and pixel formats are win_gl.so's.
 * Nothing of OpenGL is loaded before a program asks for it: many programs
 * import this DLL and never draw with it.
 */
#define WIN32_LEAN_AND_MEAN
#define _GDI32_
#include <windows.h>
#include "rxgfx.h"
#include "opengl32.h"

static const RXG_WGL *gl;
static INIT_ONCE once = INIT_ONCE_STATIC_INIT;

RX_SYSV unsigned long long gl_nothing(void) { return 0; }

/* ---- the ELF side ----------------------------------------------------------------------- */

static BOOL WINAPI bitmap_of(HDC dc, void **bits, INT32 *width, INT32 *height, INT32 *stride, INT32 *bpp)
{
	DIBSECTION d;
	HGDIOBJ b = GetCurrentObject(dc, OBJ_BITMAP);
	if (!b || GetObjectW(b, sizeof d, &d) != sizeof d || !d.dsBm.bmBits) return FALSE;
	BOOL topdown = d.dsBmih.biHeight < 0;
	*width = d.dsBm.bmWidth;
	*height = d.dsBm.bmHeight;
	*bpp = d.dsBm.bmBitsPixel;
	*stride = topdown ? -d.dsBm.bmWidthBytes : d.dsBm.bmWidthBytes;
	*bits = (char *)d.dsBm.bmBits + (topdown ? (SIZE_T)d.dsBm.bmWidthBytes * (d.dsBm.bmHeight - 1) : 0);
	return TRUE;
}

static BOOL CALLBACK start(PINIT_ONCE o, void *arg, void **ctx)
{
	static RXG_HOST host;
	HMODULE nt = GetModuleHandleW(L"ntdll.dll"), user = GetModuleHandleW(L"user32.dll");
	void *(NTAPI *open)(const char *) = (void *)GetProcAddress(nt, "RtxUnixOpen");
	void *(NTAPI *sym)(void *, const char *) = (void *)GetProcAddress(nt, "RtxUnixSym");
	(void)o; (void)arg; (void)ctx;
	host = (RXG_HOST){ .size = sizeof host, .version = RXG_VERSION, .SetLastError = SetLastError, .WindowFromDC = WindowFromDC, .IsWindow = IsWindow,
		.CreateCompatibleDC = CreateCompatibleDC, .DeleteDC = DeleteDC, .BitmapOfDC = bitmap_of,
		.Acquire = (RXG_ACQUIRE)(void *)GetProcAddress(user, "RtxGfxAcquire"), .Query = (RXG_QUERY)(void *)GetProcAddress(user, "RtxGfxQuery"),
		.Release = (RXG_RELEASE)(void *)GetProcAddress(user, "RtxGfxRelease") };
	void *so = open && sym ? open("win_gl.so") : NULL;
	RXG_GL_INIT init = so ? (RXG_GL_INIT)sym(so, "win_gl_init") : NULL;
	if (!init || !host.Acquire || !host.Query) return TRUE;
	const RXG_WGL *t = init(&host);
	if (!t) return TRUE;
	for (unsigned i = 0; i < gl_nentries; i++) {
		const struct gl_entry *e = &gl_entries[i];
		void *fn = e->slot < gl_nexported ? t->Resolve(e->name) : NULL;
		if (fn) gl_slot[e->slot] = fn;
	}
	gl = t;
	return TRUE;
}

/* FALSE when the system has no OpenGL */
static BOOL ready(void)
{
	if (gl) return TRUE;
	InitOnceExecuteOnce(&once, start, NULL, NULL);
	if (gl) return TRUE;
	SetLastError(ERROR_INVALID_FUNCTION);
	return FALSE;
}

/* ---- OpenGL functions that need more than a thunk ------------------------------------------- */

static const struct gl_entry *entry(const char *name)
{
	unsigned lo = 0, hi = gl_nentries;
	while (lo < hi) {
		unsigned k = (lo + hi) / 2;
		int c = strcmp(name, gl_entries[k].name);
		if (!c) return &gl_entries[k];
		if (c < 0) hi = k; else lo = k + 1;
	}
	return NULL;
}

static void *function(const char *name) { const struct gl_entry *e = entry(name); return gl_slot[e->slot]; }

EXPORT void glFlush(void)
{
	static void *fn;
	if (!gl) return;
	if (!fn) fn = function("glFlush");
	((void (RX_SYSV *)(void))fn)();
	gl->Flushed();
}

EXPORT void glFinish(void)
{
	static void *fn;
	if (!gl) return;
	if (!fn) fn = function("glFinish");
	((void (RX_SYSV *)(void))fn)();
	gl->Flushed();
}

EXPORT void glGetPointerv(unsigned what, unsigned long long value)
{
	static void *fn;
	if (!gl || gl->DebugPointer(what, (void **)value)) return;
	if (!fn) fn = function("glGetPointerv");
	((void (RX_SYSV *)(unsigned, unsigned long long))fn)(what, value);
}
void glGetPointervEXT(unsigned what, unsigned long long value) { glGetPointerv(what, value); }
void glGetPointervKHR(unsigned what, unsigned long long value) { glGetPointerv(what, value); }

void glDebugMessageCallback(unsigned long long fn, unsigned long long user) { gl->DebugMessageCallback(0, (void *)fn, (void *)user); }
void glDebugMessageCallbackARB(unsigned long long fn, unsigned long long user) { gl->DebugMessageCallback(0, (void *)fn, (void *)user); }
void glDebugMessageCallbackKHR(unsigned long long fn, unsigned long long user) { gl->DebugMessageCallback(0, (void *)fn, (void *)user); }
void glDebugMessageCallbackAMD(unsigned long long fn, unsigned long long user) { gl->DebugMessageCallback(1, (void *)fn, (void *)user); }

EXPORT int WINAPI glDebugEntry(int a, int b) { (void)a; (void)b; return 0; }

/* ---- wgl ---------------------------------------------------------------------------------------- */

EXPORT int WINAPI wglDescribePixelFormat(HDC dc, int n, UINT size, PIXELFORMATDESCRIPTOR *p) { return ready() ? gl->DescribePixelFormat(dc, n, size, p) : 0; }
EXPORT int WINAPI wglChoosePixelFormat(HDC dc, const PIXELFORMATDESCRIPTOR *p) { return ready() ? gl->ChoosePixelFormat(dc, p) : 0; }
EXPORT BOOL WINAPI wglSetPixelFormat(HDC dc, int n, const PIXELFORMATDESCRIPTOR *p) { return ready() && gl->SetPixelFormat(dc, n, p); }
EXPORT int WINAPI wglGetPixelFormat(HDC dc) { return ready() ? gl->GetPixelFormat(dc) : 0; }
EXPORT BOOL WINAPI wglSwapBuffers(HDC dc) { return ready() && gl->SwapBuffers(dc); }
EXPORT HGLRC WINAPI wglCreateContext(HDC dc) { return ready() ? gl->CreateContextAttribsARB(dc, NULL, NULL) : NULL; }
EXPORT BOOL WINAPI wglDeleteContext(HGLRC rc) { return ready() && gl->DeleteContext(rc); }
EXPORT BOOL WINAPI wglMakeCurrent(HDC dc, HGLRC rc) { return !gl && !rc ? TRUE : ready() && gl->MakeContextCurrentARB(rc ? dc : NULL, rc ? dc : NULL, rc); }
EXPORT HGLRC WINAPI wglGetCurrentContext(void) { return gl ? gl->GetCurrentContext() : NULL; }
EXPORT HDC WINAPI wglGetCurrentDC(void) { return gl ? gl->GetCurrentDC() : NULL; }
EXPORT BOOL WINAPI wglShareLists(HGLRC a, HGLRC b) { return ready() && gl->ShareLists(a, b); }

/* layers other than the main plane do not exist on any current card */
EXPORT HGLRC WINAPI wglCreateLayerContext(HDC dc, int layer)
{
	if (!layer) return wglCreateContext(dc);
	SetLastError(ERROR_INVALID_PARAMETER);
	return NULL;
}
EXPORT BOOL WINAPI wglDescribeLayerPlane(HDC dc, int n, int layer, UINT size, LPLAYERPLANEDESCRIPTOR p) { (void)dc; (void)n; (void)layer; (void)size; (void)p; SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
EXPORT int WINAPI wglSetLayerPaletteEntries(HDC dc, int layer, int first, int count, const COLORREF *c) { (void)dc; (void)layer; (void)first; (void)count; (void)c; return 0; }
EXPORT int WINAPI wglGetLayerPaletteEntries(HDC dc, int layer, int first, int count, COLORREF *c) { (void)dc; (void)layer; (void)first; (void)count; (void)c; return 0; }
EXPORT BOOL WINAPI wglRealizeLayerPalette(HDC dc, int layer, BOOL realize) { (void)dc; (void)layer; (void)realize; return FALSE; }
EXPORT BOOL WINAPI wglSwapLayerBuffers(HDC dc, UINT planes) { return planes & WGL_SWAP_MAIN_PLANE ? wglSwapBuffers(dc) : TRUE; }
EXPORT DWORD WINAPI wglSwapMultipleBuffers(UINT n, const WGLSWAP *s)
{
	DWORD done = 0;
	for (UINT i = 0; i < n && i < 16; i++) if (wglSwapLayerBuffers(s[i].hdc, s[i].uiFlags)) done |= 1u << i;
	return done;
}
EXPORT BOOL WINAPI wglCopyContext(HGLRC a, HGLRC b, UINT mask) { (void)a; (void)b; (void)mask; SetLastError(ERROR_NOT_SUPPORTED); return FALSE; }
EXPORT PROC WINAPI wglGetDefaultProcAddress(LPCSTR name) { (void)name; return NULL; }

/* OpenGL inside enhanced metafiles: gdi32 of Windows calls these; we record none */
EXPORT void *WINAPI GlmfInitPlayback(HDC dc, void *header, void *rect) { (void)dc; (void)header; (void)rect; return NULL; }
EXPORT BOOL WINAPI GlmfEndPlayback(void *p) { (void)p; return FALSE; }
EXPORT BOOL WINAPI GlmfBeginGlsBlock(void *p) { (void)p; return FALSE; }
EXPORT BOOL WINAPI GlmfPlayGlsRecord(void *p, DWORD n, const BYTE *d, void *rect) { (void)p; (void)n; (void)d; (void)rect; return FALSE; }
EXPORT BOOL WINAPI GlmfEndGlsBlock(void *p) { (void)p; return FALSE; }
EXPORT void WINAPI GlmfCloseMetaFile(void *p) { (void)p; }

/* ---- wglGetProcAddress ----------------------------------------------------------------------------- */

static int WINAPI release_pbuffer(HANDLE h, HDC dc) { return gl->ReleasePbufferDCARB(h, dc); }

static PROC wgl_function(const char *name)
{
	const struct { const char *name; void *fn; } t[] = {
		{ "wglGetExtensionsStringARB", gl->GetExtensionsStringARB }, { "wglChoosePixelFormatARB", gl->ChoosePixelFormatARB },
		{ "wglGetPixelFormatAttribivARB", gl->GetPixelFormatAttribivARB }, { "wglGetPixelFormatAttribfvARB", gl->GetPixelFormatAttribfvARB },
		{ "wglCreateContextAttribsARB", gl->CreateContextAttribsARB }, { "wglMakeContextCurrentARB", gl->MakeContextCurrentARB },
		{ "wglGetCurrentReadDCARB", gl->GetCurrentReadDCARB }, { "wglSwapIntervalEXT", gl->SwapIntervalEXT }, { "wglGetSwapIntervalEXT", gl->GetSwapIntervalEXT },
		{ "wglCreatePbufferARB", gl->CreatePbufferARB }, { "wglGetPbufferDCARB", gl->GetPbufferDCARB }, { "wglReleasePbufferDCARB", release_pbuffer },
		{ "wglDestroyPbufferARB", gl->DestroyPbufferARB }, { "wglQueryPbufferARB", gl->QueryPbufferARB },
	};
	for (unsigned i = 0; i < sizeof t / sizeof *t; i++) if (!strcmp(t[i].name, name)) return (PROC)t[i].fn;
	return NULL;
}

static const char *WINAPI extensions_ext(void) { return gl->GetExtensionsStringARB(NULL); }

/* As on Windows: only with a current context, and not for OpenGL 1.1, which programs take from the export table. */
EXPORT PROC WINAPI wglGetProcAddress(LPCSTR name)
{
	if (!name || !gl || !gl->GetCurrentContext()) { SetLastError(ERROR_INVALID_HANDLE); return NULL; }
	if (!strncmp(name, "wgl", 3)) {
		PROC p = !strcmp(name, "wglGetExtensionsStringEXT") ? (PROC)(void *)extensions_ext : wgl_function(name);
		if (!p) SetLastError(ERROR_PROC_NOT_FOUND);
		return p;
	}
	const struct gl_entry *e = entry(name);
	if (e && e->slot >= gl_nexported && gl->Provides(e->providers)) {
		void *fn = gl->Resolve(name);
		if (fn) { gl_slot[e->slot] = fn; return (PROC)e->thunk; }
	}
	SetLastError(ERROR_PROC_NOT_FOUND);
	return NULL;
}

BOOL WINAPI DllMain(HINSTANCE h, DWORD reason, void *reserved)
{
	(void)reserved;
	if (reason == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(h);
	return TRUE;
}
