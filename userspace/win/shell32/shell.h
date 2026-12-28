/* SPDX-License-Identifier: EUPL-1.2 */
/* shell.h: what the files of shell32.dll share */
#ifndef RANIX_WIN_SHELL_H
#define RANIX_WIN_SHELL_H
#define _SHELL32_
#define _SHFOLDER_
#define COBJMACROS
#define _WIN32_WINNT 0x0A00
#define NTDDI_VERSION 0x0A000006
#include <stdarg.h>
#include "nt.h"
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <propsys.h>
#include "guidll.h"
#define SAME(a, b) (!memcmp(a, b, sizeof(GUID)))
static inline HRESULT got(void **out, void *p) { *out = p; IUnknown_AddRef((IUnknown *)p); return S_OK; }

/* an item list holds one item: the full path. "" is the desktop itself. */
LPITEMIDLIST idl_of(const WCHAR *path);
BOOL idl_path(LPCITEMIDLIST, WCHAR *out, int n);
HRESULT folder_path(int csidl, BOOL dflt, WCHAR *out);          /* MAX_PATH characters */
BOOL make_dirs(const WCHAR *path);
HRESULT item_new(const WCHAR *path, REFIID, void **);
HRESULT taskbar_new(REFIID, void **), link_new(REFIID, void **), desktop_new(REFIID, void **), draghelper_new(REFIID, void **), destlist_new(REFIID, void **), folders_new(REFIID, void **);
HRESULT store_new(REFIID, void **);
static inline int to_ansi(const WCHAR *w, char *a, int n) { int k = WideCharToMultiByte(CP_ACP, 0, w, -1, a, n, NULL, NULL); if (!k && n) a[n - 1] = 0; return k; }
void icon_files(const WCHAR *path, WCHAR *file, int *index);
NTDLL LONG NTAPI RtxDosToUnix(const WCHAR *, char *, ULONG);
__declspec(dllimport) UINT WINAPI PrivateExtractIconExW(LPCWSTR, int, HICON *, HICON *, UINT);
__declspec(dllimport) int _vsnwprintf(WCHAR *, SIZE_T, const WCHAR *, va_list);          /* msvcrt */
/* always ends with 0 */
static inline int wfmt(WCHAR *o, SIZE_T n, const WCHAR *f, ...) { va_list a; va_start(a, f); int r = _vsnwprintf(o, n, f, a); va_end(a); o[n - 1] = 0; return r; }
extern HINSTANCE self;
#endif
