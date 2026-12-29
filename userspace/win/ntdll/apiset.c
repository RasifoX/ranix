/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * apiset.c: which DLL plays an API set contract ("api-ms-win-core-file-l1-2-0"),
 * and which names always come from the system directory. Keep the first table in
 * step with tools/peinfo.py.
 */
#include "ntdll.h"
#include "loader.h"

static const struct { const char *prefix, *dll; } sets[] = {
	{ "api-ms-win-crt-", "ucrtbase.dll" },
	{ "api-ms-win-core-registry-", "advapi32.dll" },
	{ "api-ms-win-security-", "advapi32.dll" },
	{ "api-ms-win-shcore-", "shcore.dll" },
	{ "api-ms-win-eventing-", "advapi32.dll" },
	{ "api-ms-win-core-com-", "ole32.dll" },
	{ "api-ms-win-core-winrt-", "combase.dll" },
	{ "api-ms-win-core-shlwapi-", "shlwapi.dll" },
	{ "api-ms-win-core-version-", "version.dll" },
	{ "api-ms-win-core-path-", "kernel32.dll" },
	{ "api-ms-win-core-rtlsupport-", "ntdll.dll" },
	{ "api-ms-win-core-", "kernel32.dll" },
};

/* "known DLLs": a copy beside the program is not taken, as on Windows */
static const char *const known[] = { "ntdll", "kernel32", "kernelbase", "user32", "gdi32", "gdi32full", "win32u", "advapi32", "sechost", "msvcrt",
	"ucrtbase", "rpcrt4", "ole32", "oleaut32", "combase", "shell32", "shlwapi", "comdlg32", "imm32", "ws2_32", "setupapi", "psapi",
	"normaliz", "bcryptprimitives", "crypt32", "wldap32", "nsi", "msctf", "coml2", "difxapi", "imagehlp", "clbcatq", "shcore" };

static BOOL starts(const WCHAR *s, const char *p)
{
	for (; *p; s++, p++) if ((*s | (*s >= 'A' && *s <= 'Z' ? 32 : 0)) != *p) return FALSE;
	return TRUE;
}

/* the host of a contract, or NULL when the name is an ordinary DLL */
const char *apiset_host(const WCHAR *name)
{
	/* there both have the same functions; here one DLL does */
	if (starts(name, "kernelbase") && (!name[10] || !wicmp(name + 10, L".dll"))) return "kernel32.dll";
	if (!starts(name, "api-") && !starts(name, "ext-")) return NULL;
	for (ULONG i = 0; i < COUNT(sets); i++) if (starts(name, sets[i].prefix)) return sets[i].dll;
	return NULL;
}

/* one of those that kernelbase.dll plays there */
BOOL apiset_is_core(const WCHAR *name)
{
	return starts(name, "api-ms-win-core-") || starts(name, "api-ms-win-security-") || starts(name, "api-ms-win-eventing-") ||
		(starts(name, "kernelbase") && (!name[10] || !wicmp(name + 10, L".dll")));
}

BOOL dll_known(const WCHAR *name)
{
	for (ULONG i = 0; i < COUNT(known); i++) {
		SIZE_T n = strlen(known[i]);
		if (starts(name, known[i]) && (!name[n] || !wicmp(name + n, L".dll"))) return TRUE;
	}
	return FALSE;
}

/* TRUE for a contract that exists here (IsApiSetImplemented) */
EXPORT BOOL NTAPI ApiSetQueryApiSetPresence(PCUNICODE_STRING name, BOOLEAN *present)
{
	WCHAR t[128];
	SIZE_T n = name->Length / 2 < 127 ? name->Length / 2 : 127;
	memcpy(t, name->Buffer, n * 2);
	t[n] = 0;
	*present = apiset_host(t) != NULL;
	return STATUS_SUCCESS;
}
