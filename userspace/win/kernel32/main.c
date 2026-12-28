/* SPDX-License-Identifier: EUPL-1.2 */
/* main.c: start and end of kernel32.dll, activation contexts */
#include "k32.h"

BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID r)
{
	(void)r;
	switch (why) {
	case DLL_PROCESS_ATTACH:
		DisableThreadLibraryCalls(h);
		console_init();
		exceptions_init();
		break;
	case DLL_PROCESS_DETACH:
		console_end();
		break;
	}
	return TRUE;
}

/* ---- activation contexts ---------------------------------------------------------------------- */

/*
 * A context names the versions of side-by-side DLLs (common controls 6, old
 * C runtimes) for a part of a program. There is one version of each DLL here,
 * so contexts are only counted, and lookups in them find nothing.
 */
struct actctx { LONG refs; };
static struct actctx none = { 1 << 30 };

EXPORT HANDLE WINAPI CreateActCtxW(PCACTCTXW a)
{
	if (!a || (a->cbSize != sizeof *a && a->cbSize != sizeof *a - 8)) { set_error(ERROR_INVALID_PARAMETER); return INVALID_HANDLE_VALUE; }
	struct actctx *c = mem_get(sizeof *c);
	c->refs = 1;
	return c;
}
EXPORT HANDLE WINAPI CreateActCtxA(PCACTCTXA a) { return CreateActCtxW((PCACTCTXW)a); }
EXPORT VOID WINAPI AddRefActCtx(HANDLE h) { if (h && h != INVALID_HANDLE_VALUE) InterlockedIncrement(&((struct actctx *)h)->refs); }
EXPORT VOID WINAPI ReleaseActCtx(HANDLE h) { if (h && h != INVALID_HANDLE_VALUE && h != &none && !InterlockedDecrement(&((struct actctx *)h)->refs)) mem_put(h); }
EXPORT WINBOOL WINAPI ActivateActCtx(HANDLE h, ULONG_PTR *cookie) { (void)h; static LONG n; *cookie = 0x10000000 | InterlockedIncrement(&n); return TRUE; }
EXPORT WINBOOL WINAPI DeactivateActCtx(DWORD flags, ULONG_PTR cookie) { (void)flags; (void)cookie; return TRUE; }
EXPORT WINBOOL WINAPI ZombifyActCtx(HANDLE h) { (void)h; return TRUE; }
EXPORT WINBOOL WINAPI GetCurrentActCtx(HANDLE *h) { *h = NULL; return TRUE; }
EXPORT WINBOOL WINAPI FindActCtxSectionStringW(DWORD f, const GUID *g, ULONG id, LPCWSTR s, PACTCTX_SECTION_KEYED_DATA d) { (void)f; (void)g; (void)id; (void)s; (void)d; return fail(ERROR_SXS_KEY_NOT_FOUND); }
EXPORT WINBOOL WINAPI FindActCtxSectionStringA(DWORD f, const GUID *g, ULONG id, LPCSTR s, PACTCTX_SECTION_KEYED_DATA d) { (void)f; (void)g; (void)id; (void)s; (void)d; return fail(ERROR_SXS_KEY_NOT_FOUND); }
EXPORT WINBOOL WINAPI FindActCtxSectionGuid(DWORD f, const GUID *g, ULONG id, const GUID *k, PACTCTX_SECTION_KEYED_DATA d) { (void)f; (void)g; (void)id; (void)k; (void)d; return fail(ERROR_SXS_KEY_NOT_FOUND); }
EXPORT WINBOOL WINAPI QueryActCtxW(DWORD f, HANDLE h, PVOID i, ULONG c, PVOID b, SIZE_T n, SIZE_T *need) { (void)f; (void)h; (void)i; (void)c; if (b) memset(b, 0, n); if (need) *need = n; return TRUE; }
EXPORT WINBOOL WINAPI QueryActCtxSettingsW(DWORD f, HANDLE h, PCWSTR ns, PCWSTR name, PWSTR b, SIZE_T n, SIZE_T *need) { (void)f; (void)h; (void)ns; (void)name; (void)b; (void)n; (void)need; return fail(ERROR_SXS_KEY_NOT_FOUND); }
