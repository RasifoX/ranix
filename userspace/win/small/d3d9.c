/* SPDX-License-Identifier: EUPL-1.2 */
/* d3d9.dll: there is no Direct3D 9 here, only 11. NULL and this error are its own answers for a machine without. */
#include "small.h"
#define NOT_AVAILABLE ((HRESULT)0x8876086a)
EXPORT void *WINAPI Direct3DCreate9(UINT version) { (void)version; return NULL; }
EXPORT HRESULT WINAPI Direct3DCreate9Ex(UINT version, void **out) { (void)version; if (out) *out = NULL; return NOT_AVAILABLE; }
/* marks for a debugger: nobody reads them */
EXPORT int WINAPI D3DPERF_BeginEvent(DWORD c, LPCWSTR s) { (void)c; (void)s; return -1; }
EXPORT int WINAPI D3DPERF_EndEvent(void) { return -1; }
EXPORT DWORD WINAPI D3DPERF_GetStatus(void) { return 0; }
EXPORT void WINAPI D3DPERF_SetMarker(DWORD c, LPCWSTR s) { (void)c; (void)s; }
EXPORT void WINAPI D3DPERF_SetOptions(DWORD o) { (void)o; }
DLL_MAIN
