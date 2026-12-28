/* SPDX-License-Identifier: EUPL-1.2 */
/* mpr.dll: shares of other computers as drives. There is no provider of such a network; every call says so in the way it is documented. */
#include "small.h"
#include <winnetwk.h>

static DWORD none(DWORD e) { SetLastError(e); return e; }
EXPORT DWORD WINAPI WNetOpenEnumW(DWORD scope, DWORD type, DWORD use, LPNETRESOURCEW r, LPHANDLE h) { (void)scope; (void)type; (void)use; (void)r; if (!h) return none(ERROR_INVALID_PARAMETER); *h = NULL; return none(ERROR_NO_NETWORK); }
EXPORT DWORD WINAPI WNetOpenEnumA(DWORD scope, DWORD type, DWORD use, LPNETRESOURCEA r, LPHANDLE h) { (void)r; return WNetOpenEnumW(scope, type, use, NULL, h); }
EXPORT DWORD WINAPI WNetEnumResourceW(HANDLE h, LPDWORD n, LPVOID b, LPDWORD k) { (void)h; (void)n; (void)b; (void)k; return none(ERROR_INVALID_HANDLE); }
EXPORT DWORD WINAPI WNetEnumResourceA(HANDLE h, LPDWORD n, LPVOID b, LPDWORD k) { return WNetEnumResourceW(h, n, b, k); }
EXPORT DWORD WINAPI WNetCloseEnum(HANDLE h) { (void)h; return none(ERROR_INVALID_HANDLE); }
EXPORT DWORD WINAPI WNetAddConnection2W(LPNETRESOURCEW r, LPCWSTR pass, LPCWSTR user, DWORD f) { (void)r; (void)pass; (void)user; (void)f; return none(ERROR_NO_NETWORK); }
EXPORT DWORD WINAPI WNetAddConnection2A(LPNETRESOURCEA r, LPCSTR pass, LPCSTR user, DWORD f) { (void)r; (void)pass; (void)user; (void)f; return none(ERROR_NO_NETWORK); }
EXPORT DWORD WINAPI WNetCancelConnection2W(LPCWSTR s, DWORD f, WINBOOL force) { (void)s; (void)f; (void)force; return none(ERROR_NOT_CONNECTED); }
EXPORT DWORD WINAPI WNetCancelConnection2A(LPCSTR s, DWORD f, WINBOOL force) { (void)s; (void)f; (void)force; return none(ERROR_NOT_CONNECTED); }
EXPORT DWORD WINAPI WNetGetConnectionW(LPCWSTR drive, LPWSTR to, LPDWORD n) { (void)drive; (void)to; (void)n; return none(ERROR_NOT_CONNECTED); }
EXPORT DWORD WINAPI WNetGetConnectionA(LPCSTR drive, LPSTR to, LPDWORD n) { (void)drive; (void)to; (void)n; return none(ERROR_NOT_CONNECTED); }
EXPORT DWORD WINAPI WNetGetResourceParentW(LPNETRESOURCEW r, LPVOID b, LPDWORD k) { (void)r; (void)b; (void)k; return none(ERROR_NO_NETWORK); }
EXPORT DWORD WINAPI WNetGetResourceInformationW(LPNETRESOURCEW r, LPVOID b, LPDWORD k, LPWSTR *sys) { (void)r; (void)b; (void)k; (void)sys; return none(ERROR_NO_NETWORK); }
EXPORT DWORD WINAPI WNetGetUniversalNameW(LPCWSTR p, DWORD level, LPVOID b, LPDWORD k) { (void)p; (void)level; (void)b; (void)k; return none(ERROR_NOT_CONNECTED); }
DLL_MAIN
