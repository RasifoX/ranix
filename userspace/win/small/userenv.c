/* SPDX-License-Identifier: EUPL-1.2 */
/* userenv.dll: where the files of a user are */
#include "small.h"
#include <userenv.h>

static BOOL folder(const WCHAR *var, const WCHAR *def, LPWSTR out, LPDWORD n)
{
	WCHAR b[MAX_PATH];
	DWORD k = GetEnvironmentVariableW(var, b, MAX_PATH);
	if (!k || k >= MAX_PATH) lstrcpyW(b, def);
	k = lstrlenW(b) + 1;
	if (!n) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
	if (!out || *n < k) { *n = k; SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
	lstrcpyW(out, b);
	*n = k;
	return TRUE;
}
static BOOL folder_a(BOOL (WINAPI *fn)(LPWSTR, LPDWORD), LPSTR out, LPDWORD n)
{
	WCHAR b[MAX_PATH];
	DWORD k = MAX_PATH;
	if (!fn(b, &k)) return FALSE;
	k = WideCharToMultiByte(CP_ACP, 0, b, -1, NULL, 0, NULL, NULL);
	if (!out || *n < k) { *n = k; SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
	WideCharToMultiByte(CP_ACP, 0, b, -1, out, *n, NULL, NULL);
	*n = k;
	return TRUE;
}

static BOOL WINAPI profile(LPWSTR out, LPDWORD n) { return folder(L"USERPROFILE", L"C:\\Users\\user", out, n); }
static BOOL WINAPI everyone(LPWSTR out, LPDWORD n) { return folder(L"ALLUSERSPROFILE", L"C:\\ProgramData", out, n); }
static BOOL WINAPI fresh(LPWSTR out, LPDWORD n) { return folder(L"DefaultUserProfile", L"C:\\Users\\Default", out, n); }
static BOOL WINAPI root(LPWSTR out, LPDWORD n) { return folder(L"ProfilesDirectory", L"C:\\Users", out, n); }
EXPORT BOOL WINAPI GetUserProfileDirectoryW(HANDLE t, LPWSTR out, LPDWORD n) { (void)t; return profile(out, n); }
EXPORT BOOL WINAPI GetUserProfileDirectoryA(HANDLE t, LPSTR out, LPDWORD n) { (void)t; return folder_a(profile, out, n); }
EXPORT BOOL WINAPI GetAllUsersProfileDirectoryW(LPWSTR out, LPDWORD n) { return everyone(out, n); }
EXPORT BOOL WINAPI GetAllUsersProfileDirectoryA(LPSTR out, LPDWORD n) { return folder_a(everyone, out, n); }
EXPORT BOOL WINAPI GetDefaultUserProfileDirectoryW(LPWSTR out, LPDWORD n) { return fresh(out, n); }
EXPORT BOOL WINAPI GetDefaultUserProfileDirectoryA(LPSTR out, LPDWORD n) { return folder_a(fresh, out, n); }
EXPORT BOOL WINAPI GetProfilesDirectoryW(LPWSTR out, LPDWORD n) { return root(out, n); }
EXPORT BOOL WINAPI GetProfilesDirectoryA(LPSTR out, LPDWORD n) { return folder_a(root, out, n); }
EXPORT BOOL WINAPI GetProfileType(DWORD *t) { *t = 0; return TRUE; }
EXPORT BOOL WINAPI LoadUserProfileW(HANDLE t, LPPROFILEINFOW p) { (void)t; p->hProfile = HKEY_CURRENT_USER; return TRUE; }
EXPORT BOOL WINAPI UnloadUserProfile(HANDLE t, HANDLE p) { (void)t; (void)p; return TRUE; }
EXPORT BOOL WINAPI ExpandEnvironmentStringsForUserW(HANDLE t, LPCWSTR s, LPWSTR out, DWORD n) { (void)t; DWORD k = ExpandEnvironmentStringsW(s, out, n); return k && k <= n; }
EXPORT BOOL WINAPI CreateEnvironmentBlock(LPVOID *out, HANDLE t, BOOL inherit)
{
	WCHAR *e = GetEnvironmentStringsW(), *p = e;
	(void)t; (void)inherit;
	while (*p) p += lstrlenW(p) + 1;
	SIZE_T n = (p - e + 1) * 2;
	*out = HeapAlloc(GetProcessHeap(), 0, n);
	if (*out) memcpy(*out, e, n);
	FreeEnvironmentStringsW(e);
	return *out != NULL;
}
EXPORT BOOL WINAPI DestroyEnvironmentBlock(LPVOID e) { return HeapFree(GetProcessHeap(), 0, e); }
EXPORT BOOL WINAPI RefreshPolicy(BOOL m) { (void)m; return TRUE; }
DLL_MAIN
