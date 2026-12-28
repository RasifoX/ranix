/* SPDX-License-Identifier: EUPL-1.2 */
/* wtsapi32.dll: there is one session, it is never switched, locked or left, so a window that asks for news of it never gets any */
#include "small.h"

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
DLL_MAIN
