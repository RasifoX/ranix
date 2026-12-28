/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * rxgfx.h: how our graphics DLLs hang together. Read by the mingw compiler
 * (the DLLs: opengl32, dxgi, d3d*) and by the native one (their ELF modules
 * win_gl.so and win_d3d.so, which do the work and call the system's OpenGL).
 *
 * user32 gives a window a native surface to draw into (RtxGfx*). The DLL hands
 * its ELF module a table of the Windows functions the module needs (RXG_HOST),
 * and gets a table of functions back. Every pointer here is called with the
 * Windows calling convention.
 */
#ifndef RANIX_WIN_RXGFX_H
#define RANIX_WIN_RXGFX_H

#include "rxnative.h"

#define RXG_VERSION 1u

/* ---- user32: the native surface of a window: RXG_SURFACE ------------------------ */

typedef BOOL (WINAPI *RXG_ACQUIRE)(HWND, UINT32 visual, RXG_SURFACE *);         /* makes the surface on the first call */
typedef BOOL (WINAPI *RXG_QUERY)(HWND, RXG_SURFACE *);                          /* HWND 0: platform and display only */
typedef void (WINAPI *RXG_RELEASE)(HWND);

/* ---- what a module calls back ------------------------------------------------- */

typedef struct {
	UINT32 size, version;
	void (WINAPI *SetLastError)(DWORD);
	RXG_ACQUIRE Acquire;
	RXG_QUERY Query;
	RXG_RELEASE Release;
	HWND (WINAPI *WindowFromDC)(HDC);
	BOOL (WINAPI *IsWindow)(HWND);
	HDC (WINAPI *CreateCompatibleDC)(HDC);
	BOOL (WINAPI *DeleteDC)(HDC);
	/* the pixels behind a memory DC: TRUE and the DIB section's data, or FALSE */
	BOOL (WINAPI *BitmapOfDC)(HDC, void **bits, INT32 *width, INT32 *height, INT32 *stride, INT32 *bpp);
} RXG_HOST;

/* ---- win_gl.so: wgl ---------------------------------------------------------------- */

typedef struct {
	UINT32 size, version;
	int (WINAPI *DescribePixelFormat)(HDC, int, UINT, PIXELFORMATDESCRIPTOR *);
	int (WINAPI *ChoosePixelFormat)(HDC, const PIXELFORMATDESCRIPTOR *);
	BOOL (WINAPI *SetPixelFormat)(HDC, int, const PIXELFORMATDESCRIPTOR *);
	int (WINAPI *GetPixelFormat)(HDC);
	BOOL (WINAPI *ChoosePixelFormatARB)(HDC, const int *, const FLOAT *, UINT, int *, UINT *);
	BOOL (WINAPI *GetPixelFormatAttribivARB)(HDC, int, int, UINT, const int *, int *);
	BOOL (WINAPI *GetPixelFormatAttribfvARB)(HDC, int, int, UINT, const int *, FLOAT *);
	HGLRC (WINAPI *CreateContextAttribsARB)(HDC, HGLRC, const int *);
	BOOL (WINAPI *DeleteContext)(HGLRC);
	BOOL (WINAPI *MakeContextCurrentARB)(HDC, HDC, HGLRC);
	HGLRC (WINAPI *GetCurrentContext)(void);
	HDC (WINAPI *GetCurrentDC)(void);
	HDC (WINAPI *GetCurrentReadDCARB)(void);
	BOOL (WINAPI *ShareLists)(HGLRC, HGLRC);
	BOOL (WINAPI *SwapBuffers)(HDC);
	BOOL (WINAPI *SwapIntervalEXT)(int);
	int (WINAPI *GetSwapIntervalEXT)(void);
	HANDLE (WINAPI *CreatePbufferARB)(HDC, int, int, int, const int *);
	HDC (WINAPI *GetPbufferDCARB)(HANDLE);
	int (WINAPI *ReleasePbufferDCARB)(HANDLE, HDC);
	BOOL (WINAPI *DestroyPbufferARB)(HANDLE);
	BOOL (WINAPI *QueryPbufferARB)(HANDLE, int, int *);
	const char *(WINAPI *GetExtensionsStringARB)(HDC);
	/* the entry point of an OpenGL function, called with the System V convention */
	void *(WINAPI *Resolve)(const char *name);
	/* providers as in glapi.txt: may the current context use such a function? */
	BOOL (WINAPI *Provides)(const char *providers);
	/* after glFlush and glFinish: a single-buffered window shows what was drawn */
	void (WINAPI *Flushed)(void);
	/* which: 0 = core and ARB, 1 = AMD. Callbacks have the Windows calling convention. */
	void (WINAPI *DebugMessageCallback)(int which, void *callback, const void *user);
	/* glGetPointerv for what DebugMessageCallback keeps; FALSE = ask OpenGL */
	BOOL (WINAPI *DebugPointer)(UINT what, void **value);
} RXG_WGL;

/* win_gl.so exports: const RXG_WGL *WINAPI win_gl_init(const RXG_HOST *) */
typedef const RXG_WGL *(WINAPI *RXG_GL_INIT)(const RXG_HOST *);

/* ---- win_d3d.so: dxgi and Direct3D ------------------------------------------------------ */

/* functions of user32 and kernel32; a member may be NULL as long as the DLL that has it is not ready */
typedef struct {
	UINT32 size, version;
	RXG_ACQUIRE Acquire;
	RXG_QUERY Query;
	RXG_RELEASE Release;
	BOOL (WINAPI *IsWindow)(HWND);
	BOOL (WINAPI *IsIconic)(HWND);
	BOOL (WINAPI *GetClientRect)(HWND, RECT *);
	BOOL (WINAPI *GetWindowRect)(HWND, RECT *);
	BOOL (WINAPI *SetWindowPos)(HWND, HWND after, int, int, int, int, UINT);
	LONG_PTR (WINAPI *GetWindowLongPtrW)(HWND, int);
	LONG_PTR (WINAPI *SetWindowLongPtrW)(HWND, int, LONG_PTR);
	HMONITOR (WINAPI *MonitorFromWindow)(HWND, DWORD);
	BOOL (WINAPI *GetMonitorInfoW)(HMONITOR, void *);                       /* MONITORINFOEXW */
	BOOL (WINAPI *EnumDisplayMonitors)(HDC, const RECT *, void *, LPARAM);  /* MONITORENUMPROC */
	BOOL (WINAPI *EnumDisplaySettingsW)(const WCHAR *, DWORD, void *);      /* DEVMODEW */
	LONG (WINAPI *ChangeDisplaySettingsExW)(const WCHAR *, void *, HWND, DWORD, void *);
	HANDLE (WINAPI *CreateSemaphoreW)(void *, LONG, LONG, const WCHAR *);
	BOOL (WINAPI *ReleaseSemaphore)(HANDLE, LONG, LONG *);
	BOOL (WINAPI *SetEvent)(HANDLE);
	BOOL (WINAPI *CloseHandle)(HANDLE);
} RXG_D3D_HOST;

/* COM pointers are void * here, ids are GUIDs */
typedef struct {
	UINT32 size, version;
	HRESULT (WINAPI *CreateDXGIFactory2)(UINT flags, const void *iid, void **factory);
	HRESULT (WINAPI *D3D11CreateDeviceAndSwapChain)(void *adapter, UINT driver, HMODULE software, UINT flags, const UINT *levels, UINT nlevels, UINT sdk, const void *swapdesc,
		void **swapchain, void **device, UINT *level, void **context);
} RXG_D3D;

/* win_d3d.so exports: const RXG_D3D *WINAPI win_d3d_init(const RXG_D3D_HOST *) */
typedef const RXG_D3D *(WINAPI *RXG_D3D_INIT)(const RXG_D3D_HOST *);

#endif
