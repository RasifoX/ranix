/* SPDX-License-Identifier: EUPL-1.2 */
/* wininet.dll: addresses taken apart */
#include "small.h"
#include <wininet.h>

static int find(const WCHAR *s, int n, const WCHAR *set) { for (int i = 0; i < n; i++) for (const WCHAR *c = set; *c; c++) if (s[i] == *c) return i; return n; }
static BOOL give(WCHAR **o, DWORD *n, const WCHAR *s, int len)
{
	/* room of the caller: a copy; none, but a length that is not 0: a place in the address */
	if (*o) { if ((DWORD)len >= *n) { *n = (DWORD)len + 1; SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; } for (int i = 0; i < len; i++) (*o)[i] = s[i]; (*o)[len] = 0; *n = (DWORD)len; }
	else if (*n) { *o = (WCHAR *)s; *n = (DWORD)len; }
	return TRUE;
}
EXPORT WINBOOL WINAPI InternetCrackUrlW(const WCHAR *u, DWORD len, DWORD f, URL_COMPONENTSW *o)
{
	static const struct { const WCHAR *s; int n; INTERNET_SCHEME k; INTERNET_PORT port; } known[] = { { L"http", 4, INTERNET_SCHEME_HTTP, 80 }, { L"https", 5, INTERNET_SCHEME_HTTPS, 443 }, { L"ftp", 3, INTERNET_SCHEME_FTP, 21 }, { L"file", 4, INTERNET_SCHEME_FILE, 0 }, { L"mailto", 6, INTERNET_SCHEME_MAILTO, 0 }, { L"gopher", 6, INTERNET_SCHEME_GOPHER, 70 }, { L"news", 4, INTERNET_SCHEME_NEWS, 0 }, { L"javascript", 10, INTERNET_SCHEME_JAVASCRIPT, 0 }, { L"res", 3, INTERNET_SCHEME_RES, 0 } };
	(void)f;
	if (!u || !o || o->dwStructSize != sizeof *o) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
	int n = (int)len;
	if (!n) while (u[n]) n++;
	int c = 0;
	while (c < n && (((u[c] | 32) >= 'a' && (u[c] | 32) <= 'z') || (c && (u[c] == '+' || u[c] == '-' || u[c] == '.' || (u[c] >= '0' && u[c] <= '9'))))) c++;
	if (!c || c == n || u[c] != ':') { SetLastError(ERROR_INTERNET_UNRECOGNIZED_SCHEME); return FALSE; }
	o->nScheme = INTERNET_SCHEME_UNKNOWN;
	o->nPort = 0;
	for (unsigned i = 0; i < sizeof known / sizeof *known; i++) { int k = 0; while (k < known[i].n && k < c && (u[k] | 32) == known[i].s[k]) k++; if (k == c && k == known[i].n) { o->nScheme = known[i].k; o->nPort = known[i].port; } }
	const WCHAR *p = u + c + 1, *end = u + n, *user = NULL, *pass = NULL, *host = p;
	int ul = 0, pl = 0, hl = 0;
	if (end - p >= 2 && p[0] == '/' && p[1] == '/') {
		p += 2;
		int a = find(p, (int)(end - p), L"/?#"), at = -1;
		for (int i = 0; i < a; i++) if (p[i] == '@') at = i;
		host = p; hl = a;
		if (at >= 0) { user = p; ul = find(p, at, L":"); if (ul < at) { pass = p + ul + 1; pl = at - ul - 1; } host = p + at + 1; hl = a - at - 1; }
		int k = 0;
		if (hl && *host == '[') k = find(host, hl, L"]");
		for (; k < hl; k++) if (host[k] == ':') { DWORD v = 0; for (int i = k + 1; i < hl; i++) { if (host[i] < '0' || host[i] > '9' || v > 65535) { SetLastError(ERROR_INTERNET_INVALID_URL); return FALSE; } v = v * 10 + host[i] - '0'; } if (k + 1 < hl) o->nPort = (INTERNET_PORT)v; hl = k; break; }
		p += a;
	}
	int path = find(p, (int)(end - p), o->lpszExtraInfo || o->dwExtraInfoLength ? L"?#" : L"");
	return give(&o->lpszScheme, &o->dwSchemeLength, u, c) && give(&o->lpszHostName, &o->dwHostNameLength, host, hl) && give(&o->lpszUserName, &o->dwUserNameLength, user ? user : host, ul) && give(&o->lpszPassword, &o->dwPasswordLength, pass ? pass : host, pl)
		&& give(&o->lpszUrlPath, &o->dwUrlPathLength, p, path) && give(&o->lpszExtraInfo, &o->dwExtraInfoLength, p + path, (int)(end - p) - path);
}
DLL_MAIN
