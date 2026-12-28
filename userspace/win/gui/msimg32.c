/* SPDX-License-Identifier: EUPL-1.2 */
/* msimg32.dll: three drawing calls gdi32.dll has */
#define _GDI32_
#include "nt.h"
#include "guidll.h"
__declspec(dllimport) BOOL WINAPI GdiAlphaBlend(HDC, int, int, int, int, HDC, int, int, int, int, BLENDFUNCTION);
__declspec(dllimport) BOOL WINAPI GdiTransparentBlt(HDC, int, int, int, int, HDC, int, int, int, int, UINT);
__declspec(dllimport) BOOL WINAPI GdiGradientFill(HDC, PTRIVERTEX, ULONG, PVOID, ULONG, ULONG);
EXPORT WINBOOL WINAPI AlphaBlend(HDC d, int x, int y, int w, int h, HDC s, int a, int b, int c, int e, BLENDFUNCTION f) { return GdiAlphaBlend(d, x, y, w, h, s, a, b, c, e, f); }
EXPORT WINBOOL WINAPI TransparentBlt(HDC d, int x, int y, int w, int h, HDC s, int a, int b, int c, int e, UINT k) { return GdiTransparentBlt(d, x, y, w, h, s, a, b, c, e, k); }
EXPORT WINBOOL WINAPI GradientFill(HDC d, PTRIVERTEX v, ULONG n, PVOID m, ULONG k, ULONG f) { return GdiGradientFill(d, v, n, m, k, f); }
BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID r) { UNUSED(r); if (why == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(h); return TRUE; }
