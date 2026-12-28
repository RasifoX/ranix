/* SPDX-License-Identifier: EUPL-1.2 */
/* avrt.dll: threads that play sound ask to run on time */
#define _AVRT_PRIORITY_LOCAL
#include "nt.h"
#include <avrt.h>
#include "guidll.h"

#ifndef ERROR_INVALID_TASK_NAME
#define ERROR_INVALID_TASK_NAME 1550
#define ERROR_INVALID_TASK_INDEX 1551
#endif

static LONG tasks;
static int level(LPCWSTR n) { return !n ? 0 : !_wcsicmp(n, L"Pro Audio") ? THREAD_PRIORITY_TIME_CRITICAL : !_wcsicmp(n, L"Audio") || !_wcsicmp(n, L"Games") || !_wcsicmp(n, L"Playback") || !_wcsicmp(n, L"Capture") || !_wcsicmp(n, L"Low Latency") || !_wcsicmp(n, L"DisplayPostProcessing") || !_wcsicmp(n, L"Window Manager") || !_wcsicmp(n, L"Distribution") ? THREAD_PRIORITY_HIGHEST : -100; }
EXPORT HANDLE WINAPI AvSetMmThreadCharacteristicsW(LPCWSTR n, LPDWORD i)
{
	int p = level(n);
	if (p == -100) { SetLastError(ERROR_INVALID_TASK_NAME); return NULL; }
	if (!i) { SetLastError(ERROR_INVALID_TASK_INDEX); return NULL; }
	if (!*i) *i = (DWORD)InterlockedIncrement(&tasks);
	int was = GetThreadPriority(GetCurrentThread());
	SetThreadPriority(GetCurrentThread(), p);
	return (HANDLE)(ULONG_PTR)(0x4d4d0000u | (BYTE)(was + 64));    /* what to go back to */
}
EXPORT HANDLE WINAPI AvSetMmThreadCharacteristicsA(LPCSTR n, LPDWORD i) { AUTOFREE WCHAR *w = n ? wide_of(CP_ACP, n, -1) : NULL; return AvSetMmThreadCharacteristicsW(w, i); }
EXPORT HANDLE WINAPI AvSetMmMaxThreadCharacteristicsW(LPCWSTR a, LPCWSTR b, LPDWORD i) { UNUSED(b); return AvSetMmThreadCharacteristicsW(a, i); }
EXPORT HANDLE WINAPI AvSetMmMaxThreadCharacteristicsA(LPCSTR a, LPCSTR b, LPDWORD i) { UNUSED(b); return AvSetMmThreadCharacteristicsA(a, i); }
EXPORT WINBOOL WINAPI AvRevertMmThreadCharacteristics(HANDLE h) { ULONG_PTR v = (ULONG_PTR)h; if (v >> 16 != 0x4d4d) return fail(ERROR_INVALID_HANDLE); SetThreadPriority(GetCurrentThread(), (int)(v & 0xff) - 64); return TRUE; }
EXPORT WINBOOL WINAPI AvSetMmThreadPriority(HANDLE h, int p) { if ((ULONG_PTR)h >> 16 != 0x4d4d) return fail(ERROR_INVALID_HANDLE); SetThreadPriority(GetCurrentThread(), p == AVRT_PRIORITY_CRITICAL ? THREAD_PRIORITY_TIME_CRITICAL : p == AVRT_PRIORITY_HIGH ? THREAD_PRIORITY_HIGHEST : p == AVRT_PRIORITY_NORMAL ? THREAD_PRIORITY_ABOVE_NORMAL : THREAD_PRIORITY_NORMAL); return TRUE; }
EXPORT WINBOOL WINAPI AvQuerySystemResponsiveness(HANDLE h, PULONG v) { UNUSED(h); if (!v) return fail(ERROR_INVALID_PARAMETER); *v = 20; return TRUE; }
EXPORT WINBOOL WINAPI AvRtCreateThreadOrderingGroup(PHANDLE h, PLARGE_INTEGER p, GUID *g, PLARGE_INTEGER t) { UNUSED(p); UNUSED(g); UNUSED(t); if (h) *h = NULL; return fail(ERROR_CALL_NOT_IMPLEMENTED); }

BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID r) { UNUSED(r); if (why == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(h); return TRUE; }
