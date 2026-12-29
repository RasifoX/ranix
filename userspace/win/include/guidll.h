/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * guidll.h: what the window, sound and input DLLs take from ntdll beside the
 * documented functions, and small helpers they all use. After nt.h.
 */
#ifndef RANIX_WIN_GUIDLL_H
#define RANIX_WIN_GUIDLL_H

#define EXPORT __declspec(dllexport)
#define COUNT(a) ((int)(sizeof(a) / sizeof *(a)))
#define UNUSED(x) ((void)(x))
#define abs(x) __builtin_abs(x)

#define NTDLL __declspec(dllimport)
NTDLL void *memcpy(void *, const void *, size_t);
NTDLL void *memmove(void *, const void *, size_t);
NTDLL void *memset(void *, int, size_t);
NTDLL int memcmp(const void *, const void *, size_t);
NTDLL size_t strlen(const char *);
NTDLL int strcmp(const char *, const char *);
NTDLL int strncmp(const char *, const char *, size_t);
NTDLL char *strcpy(char *, const char *);
NTDLL char *strcat(char *, const char *);
NTDLL char *strchr(const char *, int);
NTDLL char *strrchr(const char *, int);
NTDLL char *strstr(const char *, const char *);
NTDLL int _stricmp(const char *, const char *);
NTDLL int _strnicmp(const char *, const char *, size_t);
NTDLL size_t wcslen(const WCHAR *);
NTDLL int wcscmp(const WCHAR *, const WCHAR *);
NTDLL int wcsncmp(const WCHAR *, const WCHAR *, size_t);
NTDLL int _wcsicmp(const WCHAR *, const WCHAR *);
NTDLL int _wcsnicmp(const WCHAR *, const WCHAR *, size_t);
NTDLL WCHAR *wcscpy(WCHAR *, const WCHAR *);
NTDLL WCHAR *wcscat(WCHAR *, const WCHAR *);
NTDLL WCHAR *wcschr(const WCHAR *, WCHAR);
NTDLL WCHAR *wcsrchr(const WCHAR *, WCHAR);
NTDLL WCHAR *wcsstr(const WCHAR *, const WCHAR *);
NTDLL int _snprintf(char *, size_t, const char *, ...);
NTDLL int _snwprintf(WCHAR *, size_t, const WCHAR *, ...);
NTDLL void RtxLog(const char *, ...);
NTDLL ULONG NTAPI RtxTrace(void);
NTDLL PVOID NTAPI RtxUnixOpen(const char *);
NTDLL PVOID NTAPI RtxUnixSym(PVOID, const char *);
NTDLL const char *NTAPI RtxUnixEnv(const char *);
NTDLL BOOLEAN NTAPI RtxElevated(void);

/* an ELF function by name, as a pointer of the given variable's type */
#define UNIXSYM(lib, var, name) ((var) = (__typeof__(var))RtxUnixSym(lib, name))

static inline void *mem_get(SIZE_T n) { return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n); }
static inline void *mem_raw(SIZE_T n) { return HeapAlloc(GetProcessHeap(), 0, n); }
static inline void *mem_grow(void *p, SIZE_T n)
{
	return p ? HeapReAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, p, n) : HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n);
}
static inline void mem_put(void *p) { if (p) HeapFree(GetProcessHeap(), 0, p); }
static inline BOOL fail(DWORD e) { SetLastError(e); return FALSE; }

/* UTF-16 copies; free with mem_put */
static inline WCHAR *wide_of(UINT cp, const char *s, int n)
{
	int k = MultiByteToWideChar(cp, 0, s, n, NULL, 0);
	WCHAR *w = mem_raw((SIZE_T)(k + 1) * 2);
	if (w) w[MultiByteToWideChar(cp, 0, s, n, w, k)] = 0;
	return w;
}
static inline char *ansi_of(UINT cp, const WCHAR *s, int n)
{
	int k = WideCharToMultiByte(cp, 0, s, n, NULL, 0, NULL, NULL);
	char *a = mem_raw((SIZE_T)k + 1);
	if (a) a[WideCharToMultiByte(cp, 0, s, n, a, k, NULL, NULL)] = 0;
	return a;
}
static inline void mem_put_ptr(void *pp) { mem_put(*(void **)pp); }
#define AUTOFREE __attribute__((cleanup(mem_put_ptr)))

static inline WCHAR *wcs_dup(const WCHAR *s)
{
	if (!s) return NULL;
	SIZE_T n = (wcslen(s) + 1) * 2;
	WCHAR *d = mem_raw(n);
	return d ? memcpy(d, s, n) : NULL;
}

/* at most n characters with the final 0 */
static inline void wcs_copy(WCHAR *d, const WCHAR *s, SIZE_T n)
{
	SIZE_T i = 0;
	if (!n) return;
	for (; i + 1 < n && s[i]; i++) d[i] = s[i];
	d[i] = 0;
}

#endif
