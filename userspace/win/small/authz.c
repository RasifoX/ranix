/* SPDX-License-Identifier: EUPL-1.2 */
/* authz.dll: what somebody else may do with an object. Only the kernel knows that here, and it is asked by trying. */
#include "small.h"
static BOOL no(void) { SetLastError(ERROR_NOT_SUPPORTED); return FALSE; }
EXPORT WINBOOL WINAPI AuthzInitializeResourceManager(DWORD f, void *a, void *b, void *c, PCWSTR name, HANDLE *out) { (void)f; (void)a; (void)b; (void)c; (void)name; if (out) *out = NULL; return no(); }
EXPORT WINBOOL WINAPI AuthzFreeResourceManager(HANDLE h) { (void)h; SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
EXPORT WINBOOL WINAPI AuthzInitializeContextFromSid(DWORD f, PSID s, HANDLE m, PLARGE_INTEGER t, LUID id, PVOID d, HANDLE *out) { (void)f; (void)s; (void)m; (void)t; (void)id; (void)d; if (out) *out = NULL; return no(); }
EXPORT WINBOOL WINAPI AuthzInitializeContextFromToken(DWORD f, HANDLE k, HANDLE m, PLARGE_INTEGER t, LUID id, PVOID d, HANDLE *out) { (void)f; (void)k; (void)m; (void)t; (void)id; (void)d; if (out) *out = NULL; return no(); }
EXPORT WINBOOL WINAPI AuthzFreeContext(HANDLE h) { (void)h; SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
EXPORT WINBOOL WINAPI AuthzAccessCheck(DWORD f, HANDLE h, void *q, HANDLE a, PSECURITY_DESCRIPTOR s, PSECURITY_DESCRIPTOR *o, DWORD n, void *r, HANDLE *c) { (void)f; (void)h; (void)q; (void)a; (void)s; (void)o; (void)n; (void)r; (void)c; return no(); }
DLL_MAIN
