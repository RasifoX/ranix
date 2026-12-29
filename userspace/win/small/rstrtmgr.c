/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * rstrtmgr.dll, the Restart Manager: an installer names the files it will replace and asks
 * which programs have them open, to close and start them again. A file that is in use can be
 * replaced here (the old one lives on for who has it), so the answer is that nobody is in
 * the way, and there is nobody to close.
 */
#include "small.h"
#include <restartmanager.h>
#ifndef ERROR_MAX_SESSIONS_REACHED
#define ERROR_MAX_SESSIONS_REACHED 353         /* not in every mingw */
#endif

static LONG sessions;           /* which are open, a bit each, as many as Windows allows a user */

EXPORT DWORD WINAPI RmStartSession(DWORD *h, DWORD flags, WCHAR key[CCH_RM_SESSION_KEY + 1])
{
	if (!h || !key || flags) return ERROR_BAD_ARGUMENTS;
	for (DWORD i = 0; i < 31; i++) {
		if (InterlockedOr(&sessions, 1L << i) & 1L << i) continue;
		*h = i;
		DWORD n = GetCurrentProcessId() ^ GetTickCount() << 5 ^ i;
		for (int k = 0; k < CCH_RM_SESSION_KEY; k++) { key[k] = L"0123456789abcdef"[n >> 28]; n = n * 1664525 + 1013904223; }
		key[CCH_RM_SESSION_KEY] = 0;
		return ERROR_SUCCESS;
	}
	return ERROR_MAX_SESSIONS_REACHED;
}
static BOOL open(DWORD h) { return h < 31 && sessions >> h & 1; }
EXPORT DWORD WINAPI RmJoinSession(DWORD *h, const WCHAR *key) { (void)h; (void)key; return ERROR_SESSION_CREDENTIAL_CONFLICT; }
EXPORT DWORD WINAPI RmEndSession(DWORD h) { if (!open(h)) return ERROR_INVALID_HANDLE; InterlockedAnd(&sessions, ~(1L << h)); return ERROR_SUCCESS; }
EXPORT DWORD WINAPI RmRegisterResources(DWORD h, UINT nf, LPCWSTR *f, UINT np, RM_UNIQUE_PROCESS *p, UINT ns, LPCWSTR *s)
{
	if (!open(h)) return ERROR_INVALID_HANDLE;
	return (nf && !f) || (np && !p) || (ns && !s) ? ERROR_BAD_ARGUMENTS : ERROR_SUCCESS;
}
EXPORT DWORD WINAPI RmGetList(DWORD h, UINT *needed, UINT *n, RM_PROCESS_INFO *list, LPDWORD reasons)
{
	(void)list;
	if (!open(h)) return ERROR_INVALID_HANDLE;
	if (!needed || !n || !reasons) return ERROR_BAD_ARGUMENTS;
	*needed = *n = 0;
	*reasons = RmRebootReasonNone;
	return ERROR_SUCCESS;
}
EXPORT DWORD WINAPI RmShutdown(DWORD h, ULONG flags, RM_WRITE_STATUS_CALLBACK f) { (void)flags; if (!open(h)) return ERROR_INVALID_HANDLE; if (f) f(100); return ERROR_SUCCESS; }
EXPORT DWORD WINAPI RmRestart(DWORD h, DWORD flags, RM_WRITE_STATUS_CALLBACK f) { if (!open(h)) return ERROR_INVALID_HANDLE; if (flags) return ERROR_BAD_ARGUMENTS; if (f) f(100); return ERROR_SUCCESS; }
EXPORT DWORD WINAPI RmCancelCurrentTask(DWORD h) { return open(h) ? ERROR_SUCCESS : ERROR_INVALID_HANDLE; }
DLL_MAIN
