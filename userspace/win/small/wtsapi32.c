/* SPDX-License-Identifier: EUPL-1.2 */
/* wtsapi32.dll: there is one session, it is never switched, locked or left, so a window that asks for news of it never gets any */
#include "small.h"
#include <wtsapi32.h>

static BOOL window(HWND w)
{
	typedef BOOL (WINAPI *is_window)(HWND);
	HMODULE m = GetModuleHandleW(L"user32.dll");
	is_window is = m ? (is_window)(void *)GetProcAddress(m, "IsWindow") : NULL;
	if (is && is(w)) return TRUE;
	SetLastError(ERROR_INVALID_WINDOW_HANDLE);
	return FALSE;
}
EXPORT WINBOOL WINAPI WTSRegisterSessionNotification(HWND w, DWORD flags)
{
	if (flags > 1) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
	return window(w);
}
EXPORT WINBOOL WINAPI WTSUnRegisterSessionNotification(HWND w) { return window(w); }
EXPORT VOID WINAPI WTSFreeMemory(PVOID p) { if (p) HeapFree(GetProcessHeap(), 0, p); }
EXPORT WINBOOL WINAPI WTSQuerySessionInformationW(HANDLE server, DWORD session, WTS_INFO_CLASS what, LPWSTR *out, DWORD *n)
{
	WCHAR t[256] = L"";
	DWORD k = COUNT(t), v = 0, size = sizeof v;
	(void)server;
	if (!out || !n || (session != 1 && session != WTS_CURRENT_SESSION)) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
	switch ((int)what) {
	case WTSUserName: k = GetEnvironmentVariableW(L"USERNAME", t, k); size = 0; break;
	case WTSDomainName: case WTSWinStationName:
		size = 0;
		if (what == WTSWinStationName) memcpy(t, L"Console", sizeof L"Console"); else if (!GetComputerNameW(t, &k)) t[0] = 0;
		break;
	case WTSSessionId: v = 1; break;
	case WTSConnectState: v = WTSActive; break;
	case WTSClientProtocolType: size = 2; break;            /* 0: the console */
	default: SetLastError(ERROR_NOT_SUPPORTED); return FALSE;
	}
	if (!size) size = ((DWORD)wcslen(t) + 1) * 2; else memcpy(t, &v, size);
	if (!(*out = HeapAlloc(GetProcessHeap(), 0, size))) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return FALSE; }
	memcpy(*out, t, size);
	*n = size;
	return TRUE;
}
DLL_MAIN
