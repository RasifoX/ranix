/* SPDX-License-Identifier: EUPL-1.2 */
/* small.h: for the DLLs that are one file */
#ifndef RANIX_WIN_SMALL_H
#define RANIX_WIN_SMALL_H

#define _USERENV_
#include "nt.h"

#define EXPORT __declspec(dllexport)
#define COUNT(a) (sizeof(a) / sizeof *(a))
#define NTDLL __declspec(dllimport)
NTDLL void *memcpy(void *, const void *, size_t);
NTDLL void *memmove(void *, const void *, size_t);
NTDLL void *memset(void *, int, size_t);
NTDLL int memcmp(const void *, const void *, size_t);
NTDLL size_t strlen(const char *);
NTDLL size_t wcslen(const WCHAR *);
NTDLL WCHAR *wcschr(const WCHAR *, WCHAR);
NTDLL WCHAR *wcsrchr(const WCHAR *, WCHAR);
NTDLL int _wcsicmp(const WCHAR *, const WCHAR *);
NTDLL int _wcsnicmp(const WCHAR *, const WCHAR *, size_t);
NTDLL int _stricmp(const char *, const char *);
NTDLL int _snprintf(char *, size_t, const char *, ...);
NTDLL void RtxLog(const char *, ...);
NTDLL BOOLEAN NTAPI RtxRandom(PVOID, SIZE_T);
NTDLL ULONG NTAPI RtxTrace(void);

/* one address to mend, so that the linker makes a table of them: a library without one cannot be moved */
static const void *const movable_ __attribute__((used)) = &movable_;
#define DLL_MAIN BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID r) { (void)r; if (why == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(h); return TRUE; }

#endif
