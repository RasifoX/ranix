/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * version.dll: the version resource of a program.
 * A block is WORD bytes, WORD length of the value, WORD kind (1: text), a name,
 * the value and more blocks; name, value and blocks start at a multiple of 4.
 * What GetFileVersionInfo gives out is the resource and behind it twice as much
 * room, where VerQueryValueA puts the texts it has turned into the code page.
 */
#include "small.h"
#include <winver.h>

#define UP(n) (((n) + 3) & ~3u)
#define ROOM(n) (UP(n) * 3 + 4)	/* the last text ends in a 0 of its own */
static BOOL no(DWORD e) { SetLastError(e); return FALSE; }

/* the resource, 0 bytes if there is none; close *m when done */
static const void *resource(const WCHAR *name, HMODULE *m, DWORD *n)
{
	HRSRC r;
	const WORD *p;
	*n = 0;
	if (!(*m = LoadLibraryExW(name, NULL, LOAD_LIBRARY_AS_DATAFILE))) return NULL;
	r = FindResourceW(*m, MAKEINTRESOURCEW(1), MAKEINTRESOURCEW(16));
	p = r ? LoadResource(*m, r) : NULL;
	if (p && SizeofResource(*m, r) >= 8 && p[0] >= 8 && p[0] <= SizeofResource(*m, r)) { *n = p[0]; return p; }
	FreeLibrary(*m);
	SetLastError(ERROR_RESOURCE_TYPE_NOT_FOUND);
	return NULL;
}
EXPORT DWORD WINAPI GetFileVersionInfoSizeExW(DWORD f, LPCWSTR name, LPDWORD zero)
{
	HMODULE m;
	DWORD n;
	(void)f;
	if (zero) *zero = 0;
	if (!resource(name, &m, &n)) return 0;
	FreeLibrary(m);
	return ROOM(n);
}
EXPORT WINBOOL WINAPI GetFileVersionInfoExW(DWORD f, LPCWSTR name, DWORD zero, DWORD room, LPVOID out)
{
	HMODULE m;
	DWORD n;
	const void *p;
	(void)f; (void)zero;
	if (!out) return no(ERROR_INVALID_DATA);
	if (!(p = resource(name, &m, &n))) return FALSE;
	if (room >= ROOM(n)) { memset(out, 0, ROOM(n)); memcpy(out, p, n); }
	FreeLibrary(m);
	return room >= ROOM(n) ? TRUE : no(ERROR_INSUFFICIENT_BUFFER);
}
EXPORT DWORD WINAPI GetFileVersionInfoSizeW(LPCWSTR name, LPDWORD zero) { return GetFileVersionInfoSizeExW(0, name, zero); }
EXPORT WINBOOL WINAPI GetFileVersionInfoW(LPCWSTR name, DWORD zero, DWORD room, LPVOID out) { return GetFileVersionInfoExW(0, name, zero, room, out); }

static WCHAR *wide(const char *s)
{
	int n = s ? MultiByteToWideChar(CP_ACP, 0, s, -1, NULL, 0) : 0;
	WCHAR *w = n ? HeapAlloc(GetProcessHeap(), 0, n * sizeof *w) : NULL;
	if (w) MultiByteToWideChar(CP_ACP, 0, s, -1, w, n);
	else SetLastError(ERROR_INVALID_PARAMETER);
	return w;
}
EXPORT DWORD WINAPI GetFileVersionInfoSizeExA(DWORD f, LPCSTR name, LPDWORD zero)
{
	WCHAR *w = wide(name);
	DWORD r = w ? GetFileVersionInfoSizeExW(f, w, zero) : 0;
	if (w) HeapFree(GetProcessHeap(), 0, w);
	return r;
}
EXPORT WINBOOL WINAPI GetFileVersionInfoExA(DWORD f, LPCSTR name, DWORD zero, DWORD room, LPVOID out)
{
	WCHAR *w = wide(name);
	WINBOOL r = w && GetFileVersionInfoExW(f, w, zero, room, out);
	if (w) HeapFree(GetProcessHeap(), 0, w);
	return r;
}
EXPORT DWORD WINAPI GetFileVersionInfoSizeA(LPCSTR name, LPDWORD zero) { return GetFileVersionInfoSizeExA(0, name, zero); }
EXPORT WINBOOL WINAPI GetFileVersionInfoA(LPCSTR name, DWORD zero, DWORD room, LPVOID out) { return GetFileVersionInfoExA(0, name, zero, room, out); }

/* one block at at, inside end: where its value and the blocks in it start. FALSE: it does not fit */
struct block { DWORD end, value, sub; WORD n, text; const WCHAR *name; DWORD chars; };
static BOOL block(const BYTE *b, DWORD at, DWORD end, struct block *k)
{
	const WORD *h = (const WORD *)(b + at);
	DWORD i = at + 6;
	if (at > end || end - at < 8 || h[0] < 8 || h[0] > end - at) return FALSE;
	k->end = at + h[0];
	k->n = h[1];
	k->text = h[2];
	k->name = (const WCHAR *)(b + i);
	for (k->chars = 0; ; k->chars++, i += 2) {
		if (i + 2 > k->end) return FALSE;
		if (!*(const WCHAR *)(b + i)) break;
	}
	k->value = UP(i + 2);
	if (k->text) {	/* some tools count bytes there: no more than the block has */
		DWORD room = k->value < k->end ? (k->end - k->value) / 2 : 0;
		if (k->n > room) k->n = (WORD)room;
	}
	k->sub = k->value + k->n * (k->text ? 2u : 1u);
	if (k->n && k->sub > k->end) return FALSE;
	k->sub = UP(k->sub);
	return TRUE;
}
EXPORT WINBOOL WINAPI VerQueryValueW(LPCVOID data, LPCWSTR path, LPVOID *out, PUINT n)
{
	const BYTE *b = data;
	struct block k, c;
	if (!b || !path || !out) return no(ERROR_INVALID_PARAMETER);
	if (!block(b, 0, *(const WORD *)b, &k)) return no(ERROR_INVALID_DATA);
	for (;;) {
		DWORD len = 0, at;
		while (*path == '\\') path++;
		if (!*path) break;
		while (path[len] && path[len] != '\\') len++;
		for (at = k.sub; ; at = UP(c.end)) {
			if (at >= k.end || !block(b, at, k.end, &c)) { if (n) *n = 0; return no(ERROR_RESOURCE_TYPE_NOT_FOUND); }
			if (c.chars == len && !_wcsnicmp(c.name, path, len)) break;
		}
		k = c;
		path += len;
	}
	*out = (void *)(b + (k.n ? k.value : (DWORD)((const BYTE *)(k.name + k.chars) - b)));
	if (n) *n = k.n;
	return TRUE;
}
EXPORT WINBOOL WINAPI VerQueryValueA(LPCVOID data, LPCSTR path, LPVOID *out, PUINT n)
{
	BYTE *b = (BYTE *)data;
	WCHAR *w = wide(path), *p;
	UINT k = 0;
	DWORD at, len;
	if (!w) return FALSE;
	WINBOOL r = VerQueryValueW(data, w, out, &k);
	/* only what is in a table of strings is text */
	BOOL text = r && k && !_wcsnicmp(w + (*w == '\\'), L"StringFileInfo\\", 15);
	HeapFree(GetProcessHeap(), 0, w);
	if (n) *n = k;
	if (!text) return r;
	p = *out;
	at = (DWORD)((BYTE *)p - b);
	for (len = 0; len < k && at + len * 2 < *(WORD *)b && p[len]; len++) ;
	char *to = (char *)b + UP(*(WORD *)b) + at * 2;	/* two bytes for each of the resource's: enough for any code page */
	int m = WideCharToMultiByte(CP_ACP, 0, p, (int)len, to, (int)len * 4, NULL, NULL);
	to[m] = 0;
	*out = to;
	if (n) *n = m + 1;
	return TRUE;
}
EXPORT DWORD WINAPI VerLanguageNameW(DWORD lang, LPWSTR out, DWORD n) { return GetLocaleInfoW(lang & 0xffff, LOCALE_SLANGUAGE, out, n); }
EXPORT DWORD WINAPI VerLanguageNameA(DWORD lang, LPSTR out, DWORD n) { return GetLocaleInfoA(lang & 0xffff, LOCALE_SLANGUAGE, out, n); }
DLL_MAIN
