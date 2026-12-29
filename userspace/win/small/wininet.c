/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * wininet.dll: HTTP and HTTPS over winhttp.dll, and addresses taken apart. Sessions that wait
 * and sessions with callbacks: there a request goes out on a thread of its own, and reading
 * waits. Not here: FTP, a cache, cookies that outlive the session, and dialogs; what a
 * program would ask the user about a certificate is answered with no.
 */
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

/* ---- winhttp.dll; its header and wininet's do not go together ------------------------------------ */

#define HTTP(ret, name, ...) \
	typedef ret (WINAPI *name##_t)(__VA_ARGS__); \
	static name##_t name(void) { static name##_t f; if (!f) { HMODULE m = LoadLibraryW(L"winhttp.dll"); f = m ? (name##_t)(void *)GetProcAddress(m, #name) : NULL; } return f; }
HTTP(HINTERNET, WinHttpOpen, LPCWSTR, DWORD, LPCWSTR, LPCWSTR, DWORD)
HTTP(HINTERNET, WinHttpConnect, HINTERNET, LPCWSTR, INTERNET_PORT, DWORD)
HTTP(HINTERNET, WinHttpOpenRequest, HINTERNET, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR, LPCWSTR *, DWORD)
HTTP(WINBOOL, WinHttpCloseHandle, HINTERNET)
HTTP(WINBOOL, WinHttpAddRequestHeaders, HINTERNET, LPCWSTR, DWORD, DWORD)
HTTP(WINBOOL, WinHttpSendRequest, HINTERNET, LPCWSTR, DWORD, LPVOID, DWORD, DWORD, DWORD_PTR)
HTTP(WINBOOL, WinHttpWriteData, HINTERNET, LPCVOID, DWORD, LPDWORD)
HTTP(WINBOOL, WinHttpReceiveResponse, HINTERNET, LPVOID)
HTTP(WINBOOL, WinHttpQueryDataAvailable, HINTERNET, LPDWORD)
HTTP(WINBOOL, WinHttpReadData, HINTERNET, LPVOID, DWORD, LPDWORD)
HTTP(WINBOOL, WinHttpQueryHeaders, HINTERNET, DWORD, LPCWSTR, LPVOID, LPDWORD, LPDWORD)
HTTP(WINBOOL, WinHttpSetOption, HINTERNET, DWORD, LPVOID, DWORD)
HTTP(WINBOOL, WinHttpQueryOption, HINTERNET, DWORD, LPVOID, LPDWORD)
HTTP(WINBOOL, WinHttpSetCredentials, HINTERNET, DWORD, DWORD, LPCWSTR, LPCWSTR, LPVOID)
HTTP(WINBOOL, WinHttpTimeFromSystemTime, const SYSTEMTIME *, LPWSTR)
HTTP(WINBOOL, WinHttpTimeToSystemTime, LPCWSTR, SYSTEMTIME *)
enum { WH_CONNECT_TIMEOUT = 3, WH_SEND_TIMEOUT = 5, WH_RECEIVE_TIMEOUT = 6, WH_SECURITY = 31, WH_URL = 34, WH_AGENT = 41, WH_DISABLE = 63, WH_REDIRECT = 88, WH_DECODE = 118, WH_USER = 0x1000, WH_PASS = 0x1001 };

static BOOL fail(DWORD e) { SetLastError(e); return FALSE; }
/* the numbers are the same but for a certificate that is not good */
static BOOL done(BOOL ok) { if (!ok && GetLastError() == 12175) SetLastError(ERROR_INTERNET_INVALID_CA); return ok; }
static void *get(SIZE_T n) { return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n); }
static void put(void *p) { if (p) HeapFree(GetProcessHeap(), 0, p); }
static WCHAR *wide(const char *s, int n)
{
	if (!s) return NULL;
	if (n < 0) n = (int)strlen(s);
	int k = MultiByteToWideChar(CP_ACP, 0, s, n, NULL, 0);
	WCHAR *o = get(((SIZE_T)k + 1) * 2);
	if (o) MultiByteToWideChar(CP_ACP, 0, s, n, o, k);
	return o;
}
static WCHAR *copy(const WCHAR *s) { if (!s) return NULL; SIZE_T n = wcslen(s) + 1; WCHAR *o = get(n * 2); if (o) memcpy(o, s, n * 2); return o; }

/* ---- handles ------------------------------------------------------------------------------------- */

enum { SESSION = 0x494e4554, CONNECTION, REQUEST };
struct inet {
	ULONG kind;
	LONG refs, closed;
	struct inet *up;
	HINTERNET h;
	INTERNET_STATUS_CALLBACK fn;
	DWORD_PTR ctx;
	BOOL async;
	WCHAR *user, *pass;
};
static DWORD limits[3];         /* connect, send, receive: set for the whole program */

static void tell(struct inet *i, DWORD status, void *info, DWORD n) { if (i->fn && i->ctx) i->fn(i, i->ctx, status, info, n); }
static void drop(struct inet *i)
{
	while (i && !InterlockedDecrement(&i->refs)) {
		struct inet *up = i->up;
		HINTERNET self = i;
		if (i->h) WinHttpCloseHandle()(i->h);
		tell(i, INTERNET_STATUS_HANDLE_CLOSING, &self, sizeof self);
		put(i->user); put(i->pass);
		i->kind = 0;
		put(i);
		i = up;
	}
}
static struct inet *is(HINTERNET x, ULONG kind)
{
	struct inet *i = x;
	if (!i || i->kind < SESSION || i->kind > REQUEST || i->closed) { SetLastError(ERROR_INVALID_HANDLE); return NULL; }
	if (kind && i->kind != kind) { SetLastError(ERROR_INTERNET_INCORRECT_HANDLE_TYPE); return NULL; }
	return i;
}
static struct inet *make(ULONG kind, struct inet *up, HINTERNET h, DWORD_PTR ctx)
{
	if (!h) { done(FALSE); return NULL; }
	struct inet *i = get(sizeof *i);
	if (!i) { WinHttpCloseHandle()(h); SetLastError(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
	*i = (struct inet){ .kind = kind, .refs = 1, .up = up, .h = h, .ctx = ctx };
	if (up) { InterlockedIncrement(&up->refs); i->fn = up->fn; i->async = up->async; }
	INTERNET_ASYNC_RESULT r = { (DWORD_PTR)i, 0 };
	if (up) tell(up->ctx ? up : i, INTERNET_STATUS_HANDLE_CREATED, &r, sizeof r);
	return i;
}

EXPORT HINTERNET WINAPI InternetOpenW(LPCWSTR agent, DWORD type, LPCWSTR proxy, LPCWSTR bypass, DWORD flags)
{
	if (!WinHttpOpen()) return NULL;
	if (type != INTERNET_OPEN_TYPE_DIRECT && type != INTERNET_OPEN_TYPE_PROXY) type = 0;
	struct inet *i = make(SESSION, NULL, WinHttpOpen()(agent, type, type == INTERNET_OPEN_TYPE_PROXY ? proxy : NULL, type == INTERNET_OPEN_TYPE_PROXY ? bypass : NULL, 0), 0);
	static const DWORD o[3] = { WH_CONNECT_TIMEOUT, WH_SEND_TIMEOUT, WH_RECEIVE_TIMEOUT };
	if (!i) return NULL;
	i->async = !!(flags & INTERNET_FLAG_ASYNC);
	for (int k = 0; k < 3; k++) if (limits[k]) WinHttpSetOption()(i->h, o[k], &limits[k], 4);
	return i;
}
EXPORT HINTERNET WINAPI InternetOpenA(LPCSTR agent, DWORD type, LPCSTR proxy, LPCSTR bypass, DWORD flags)
{
	WCHAR *a = wide(agent, -1), *p = wide(proxy, -1), *b = wide(bypass, -1);
	HINTERNET r = InternetOpenW(a, type, p, b, flags);
	put(a); put(p); put(b);
	return r;
}
EXPORT HINTERNET WINAPI InternetConnectW(HINTERNET s, LPCWSTR host, INTERNET_PORT port, LPCWSTR user, LPCWSTR pass, DWORD service, DWORD flags, DWORD_PTR ctx)
{
	struct inet *up = is(s, SESSION), *i;
	(void)flags;
	if (!up) return NULL;
	if (service != INTERNET_SERVICE_HTTP) { SetLastError(ERROR_NOT_SUPPORTED); return NULL; }
	if (!(i = make(CONNECTION, up, WinHttpConnect()(up->h, host, port, 0), ctx))) return NULL;
	i->user = copy(user); i->pass = copy(pass);
	return i;
}
EXPORT HINTERNET WINAPI InternetConnectA(HINTERNET s, LPCSTR host, INTERNET_PORT port, LPCSTR user, LPCSTR pass, DWORD service, DWORD flags, DWORD_PTR ctx)
{
	WCHAR *h = wide(host, -1), *u = wide(user, -1), *p = wide(pass, -1);
	HINTERNET r = InternetConnectW(s, h, port, u, p, service, flags, ctx);
	put(h); put(u); put(p);
	return r;
}
EXPORT HINTERNET WINAPI HttpOpenRequestW(HINTERNET c, LPCWSTR verb, LPCWSTR path, LPCWSTR version, LPCWSTR from, LPCWSTR *types, DWORD flags, DWORD_PTR ctx)
{
	struct inet *up = is(c, CONNECTION), *i;
	if (!up || !(i = make(REQUEST, up, WinHttpOpenRequest()(up->h, verb, path, version, from, types, flags & INTERNET_FLAG_SECURE), ctx))) return NULL;
	DWORD off = (flags & INTERNET_FLAG_NO_COOKIES ? 1 : 0) | (flags & INTERNET_FLAG_NO_AUTO_REDIRECT ? 2 : 0), always = 2;
	DWORD lax = flags & (INTERNET_FLAG_IGNORE_CERT_CN_INVALID | INTERNET_FLAG_IGNORE_CERT_DATE_INVALID);
	if (off) WinHttpSetOption()(i->h, WH_DISABLE, &off, 4);
	if (flags & INTERNET_FLAG_IGNORE_REDIRECT_TO_HTTP) WinHttpSetOption()(i->h, WH_REDIRECT, &always, 4);
	if (lax) WinHttpSetOption()(i->h, WH_SECURITY, &lax, 4);
	if (up->user && *up->user) WinHttpSetCredentials()(i->h, 0, 1, up->user, up->pass ? up->pass : L"", NULL);
	return i;
}
EXPORT HINTERNET WINAPI HttpOpenRequestA(HINTERNET c, LPCSTR verb, LPCSTR path, LPCSTR version, LPCSTR from, LPCSTR *types, DWORD flags, DWORD_PTR ctx)
{
	WCHAR *v = wide(verb, -1), *p = wide(path, -1), *n = wide(version, -1), *f = wide(from, -1), *t[17] = { 0 };
	for (int k = 0; types && types[k] && k < 16; k++) t[k] = wide(types[k], -1);
	HINTERNET r = HttpOpenRequestW(c, v, p, n, f, types ? (LPCWSTR *)t : NULL, flags, ctx);
	put(v); put(p); put(n); put(f);
	for (int k = 0; k < 16; k++) put(t[k]);
	return r;
}
EXPORT WINBOOL WINAPI InternetCloseHandle(HINTERNET x)
{
	struct inet *i = is(x, 0);
	if (!i || InterlockedExchange(&i->closed, 1)) return fail(ERROR_INVALID_HANDLE);
	drop(i);        /* a request under way ends first, on its thread */
	return TRUE;
}

/* ---- sending ------------------------------------------------------------------------------------- */

struct job { struct inet *i; BOOL opened; WCHAR *headers; DWORD nh; void *body; DWORD n; };
static BOOL go(struct inet *i, const WCHAR *headers, DWORD nh, void *body, DWORD n)
{
	return done(WinHttpSendRequest()(i->h, headers && nh ? headers : NULL, headers ? nh : 0, body, body ? n : 0, body ? n : 0, 0) && WinHttpReceiveResponse()(i->h, NULL));
}
static DWORD WINAPI worker(void *arg)
{
	struct job *j = arg;
	BOOL ok = go(j->i, j->headers, j->nh, j->body, j->n);
	INTERNET_ASYNC_RESULT r = { ok ? j->opened ? (DWORD_PTR)j->i : TRUE : 0, ok ? 0 : GetLastError() };
	tell(j->i, INTERNET_STATUS_REQUEST_COMPLETE, &r, sizeof r);
	/* an address that could not be opened: nobody got this handle */
	if (!ok && j->opened && !InterlockedExchange(&j->i->closed, 1)) drop(j->i);
	drop(j->i);
	put(j->headers); put(j);
	return 0;
}
/* as Windows, the body stays the caller's and in place until the request is complete */
static BOOL start(struct inet *i, BOOL opened, const WCHAR *headers, DWORD nh, void *body, DWORD n)
{
	if (!i->async || !i->fn || !i->ctx) return go(i, headers, nh, body, n);
	struct job *j = get(sizeof *j);
	if (!j) return fail(ERROR_NOT_ENOUGH_MEMORY);
	*j = (struct job){ i, opened, NULL, nh, body, n };
	if (headers && nh) {
		SIZE_T k = nh == (DWORD)-1 ? wcslen(headers) : nh;
		if (!(j->headers = get((k + 1) * 2))) { put(j); return fail(ERROR_NOT_ENOUGH_MEMORY); }
		memcpy(j->headers, headers, k * 2);
		j->nh = (DWORD)k;
	}
	InterlockedIncrement(&i->refs);
	HANDLE t = CreateThread(NULL, 0, worker, j, 0, NULL);
	if (!t) { put(j->headers); put(j); drop(i); return fail(ERROR_NOT_ENOUGH_MEMORY); }
	CloseHandle(t);
	return fail(ERROR_IO_PENDING);
}
EXPORT WINBOOL WINAPI HttpSendRequestW(HINTERNET r, LPCWSTR headers, DWORD nh, LPVOID body, DWORD n) { struct inet *i = is(r, REQUEST); return i && start(i, FALSE, headers, nh, body, n); }
EXPORT WINBOOL WINAPI HttpSendRequestA(HINTERNET r, LPCSTR headers, DWORD nh, LPVOID body, DWORD n)
{
	WCHAR *h = wide(headers, (int)nh);
	BOOL ok = HttpSendRequestW(r, h, h ? (DWORD)wcslen(h) : 0, body, n);
	DWORD e = GetLastError();
	put(h);
	SetLastError(e);
	return ok;
}
EXPORT WINBOOL WINAPI HttpAddRequestHeadersW(HINTERNET r, LPCWSTR s, DWORD n, DWORD f) { struct inet *i = is(r, REQUEST); return i && done(WinHttpAddRequestHeaders()(i->h, s, n, f)); }
EXPORT WINBOOL WINAPI HttpAddRequestHeadersA(HINTERNET r, LPCSTR s, DWORD n, DWORD f) { WCHAR *h = wide(s, (int)n); BOOL ok = HttpAddRequestHeadersW(r, h, (DWORD)-1, f); put(h); return ok; }

/* in parts: gathered by winhttp.dll, and out with HttpEndRequest */
EXPORT WINBOOL WINAPI HttpSendRequestExW(HINTERNET r, LPINTERNET_BUFFERSW in, LPINTERNET_BUFFERSW out, DWORD f, DWORD_PTR ctx)
{
	struct inet *i = is(r, REQUEST);
	(void)out; (void)f; (void)ctx;
	if (!i) return FALSE;
	/* a length nobody has said: until HttpEndRequest */
	if (!in) return done(WinHttpSendRequest()(i->h, NULL, 0, NULL, 0, ~0u, 0));
	DWORD total = in->dwBufferTotal ? in->dwBufferTotal : ~0u;
	return done(WinHttpSendRequest()(i->h, in->dwHeadersLength ? in->lpcszHeader : NULL, in->lpcszHeader ? in->dwHeadersLength : 0, in->lpvBuffer, in->lpvBuffer ? in->dwBufferLength : 0, total, 0));
}
EXPORT WINBOOL WINAPI HttpSendRequestExA(HINTERNET r, LPINTERNET_BUFFERSA in, LPINTERNET_BUFFERSA out, DWORD f, DWORD_PTR ctx)
{
	(void)out;
	if (!in) return HttpSendRequestExW(r, NULL, NULL, f, ctx);
	WCHAR *h = wide(in->lpcszHeader, (int)in->dwHeadersLength);
	INTERNET_BUFFERSW w = { .dwStructSize = sizeof w, .lpcszHeader = h, .dwHeadersLength = h ? (DWORD)wcslen(h) : 0, .lpvBuffer = in->lpvBuffer, .dwBufferLength = in->dwBufferLength, .dwBufferTotal = in->dwBufferTotal };
	BOOL ok = HttpSendRequestExW(r, &w, NULL, f, ctx);
	put(h);
	return ok;
}
EXPORT WINBOOL WINAPI InternetWriteFile(HINTERNET r, LPCVOID p, DWORD n, LPDWORD put_) { struct inet *i = is(r, REQUEST); return i && done(WinHttpWriteData()(i->h, p, n, put_)); }
EXPORT WINBOOL WINAPI HttpEndRequestW(HINTERNET r, LPINTERNET_BUFFERSW out, DWORD f, DWORD_PTR ctx) { struct inet *i = is(r, REQUEST); (void)out; (void)f; (void)ctx; return i && done(WinHttpReceiveResponse()(i->h, NULL)); }
EXPORT WINBOOL WINAPI HttpEndRequestA(HINTERNET r, LPINTERNET_BUFFERSA out, DWORD f, DWORD_PTR ctx) { (void)out; return HttpEndRequestW(r, NULL, f, ctx); }

EXPORT HINTERNET WINAPI InternetOpenUrlW(HINTERNET s, LPCWSTR url, LPCWSTR headers, DWORD nh, DWORD flags, DWORD_PTR ctx)
{
	struct inet *up = is(s, SESSION);
	URL_COMPONENTSW u = { .dwStructSize = sizeof u, .dwHostNameLength = 1, .dwUrlPathLength = 1, .dwUserNameLength = 1, .dwPasswordLength = 1 };
	if (!up || !InternetCrackUrlW(url, 0, 0, &u)) return NULL;
	if (u.nScheme != INTERNET_SCHEME_HTTP && u.nScheme != INTERNET_SCHEME_HTTPS) { SetLastError(ERROR_INTERNET_UNRECOGNIZED_SCHEME); return NULL; }
	WCHAR *all = copy(url), *path = NULL;
	if (!all) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
	path = copy(u.dwUrlPathLength ? u.lpszUrlPath : L"/");
	for (WCHAR *p = path; p && *p; p++) if (*p == '#') { *p = 0; break; }
	WCHAR *host = all + (u.lpszHostName - url), *user = all + (u.lpszUserName - url), *pass = all + (u.lpszPassword - url);
	HINTERNET r = NULL;
	host[u.dwHostNameLength] = 0;
	if (u.dwUserNameLength) { user[u.dwUserNameLength] = 0; if (u.dwPasswordLength) pass[u.dwPasswordLength] = 0; }
	struct inet *c = InternetConnectW(s, host, u.nPort, u.dwUserNameLength ? user : NULL, u.dwPasswordLength ? pass : NULL, INTERNET_SERVICE_HTTP, 0, 0);
	if (c) {
		if (u.nScheme == INTERNET_SCHEME_HTTPS) flags |= INTERNET_FLAG_SECURE;
		r = HttpOpenRequestW(c, NULL, path, NULL, NULL, NULL, flags, ctx);
		InterlockedExchange(&c->closed, 1);
		DWORD e = GetLastError();
		drop(c);                /* the request keeps it */
		SetLastError(e);
		if (r && !start(r, TRUE, headers, headers ? nh : 0, NULL, 0)) {
			e = GetLastError();
			if (e != ERROR_IO_PENDING) InternetCloseHandle(r);
			SetLastError(e);
			r = NULL;
		}
	}
	DWORD e = GetLastError();
	put(all); put(path);
	SetLastError(e);
	return r;
}
EXPORT HINTERNET WINAPI InternetOpenUrlA(HINTERNET s, LPCSTR url, LPCSTR headers, DWORD nh, DWORD flags, DWORD_PTR ctx)
{
	WCHAR *u = wide(url, -1), *h = wide(headers, (int)nh);
	HINTERNET r = InternetOpenUrlW(s, u, h, h ? (DWORD)wcslen(h) : 0, flags, ctx);
	DWORD e = GetLastError();
	put(u); put(h);
	SetLastError(e);
	return r;
}

/* ---- answers ------------------------------------------------------------------------------------- */

EXPORT WINBOOL WINAPI InternetReadFile(HINTERNET r, LPVOID p, DWORD n, LPDWORD got) { struct inet *i = is(r, REQUEST); if (got) *got = 0; return i && done(WinHttpReadData()(i->h, p, n, got)); }
EXPORT WINBOOL WINAPI InternetReadFileExW(HINTERNET r, LPINTERNET_BUFFERSW b, DWORD f, DWORD_PTR c) { (void)f; (void)c; return b ? InternetReadFile(r, b->lpvBuffer, b->dwBufferLength, &b->dwBufferLength) : fail(ERROR_INVALID_PARAMETER); }
EXPORT WINBOOL WINAPI InternetReadFileExA(HINTERNET r, LPINTERNET_BUFFERSA b, DWORD f, DWORD_PTR c) { (void)f; (void)c; return b ? InternetReadFile(r, b->lpvBuffer, b->dwBufferLength, &b->dwBufferLength) : fail(ERROR_INVALID_PARAMETER); }
EXPORT WINBOOL WINAPI InternetQueryDataAvailable(HINTERNET r, LPDWORD n, DWORD f, DWORD_PTR c) { struct inet *i = is(r, REQUEST); (void)f; (void)c; return i && done(WinHttpQueryDataAvailable()(i->h, n)); }
EXPORT DWORD WINAPI InternetSetFilePointer(HINTERNET r, LONG at, PVOID high, DWORD from, DWORD_PTR c) { (void)r; (void)at; (void)high; (void)from; (void)c; SetLastError(ERROR_INTERNET_INVALID_OPERATION); return INVALID_SET_FILE_POINTER; }
EXPORT WINBOOL WINAPI HttpQueryInfoW(HINTERNET r, DWORD what, LPVOID out, LPDWORD n, LPDWORD index)
{
	struct inet *i = is(r, REQUEST);
	if (!i) return FALSE;
	WCHAR *name = (what & 0xffff) == HTTP_QUERY_CUSTOM ? copy(out) : NULL;       /* asked for where the answer goes */
	BOOL ok = done(WinHttpQueryHeaders()(i->h, what, name, out, n, index));
	DWORD e = GetLastError();
	put(name);
	SetLastError(e);
	return ok;
}
EXPORT WINBOOL WINAPI HttpQueryInfoA(HINTERNET r, DWORD what, LPVOID out, LPDWORD n, LPDWORD index)
{
	struct inet *i = is(r, REQUEST);
	if (!i) return FALSE;
	if (!n) return fail(ERROR_INVALID_PARAMETER);
	WCHAR *name = (what & 0xffff) == HTTP_QUERY_CUSTOM ? wide(out, -1) : NULL, *w = NULL;
	BOOL ok;
	if (what & (HTTP_QUERY_FLAG_NUMBER | HTTP_QUERY_FLAG_SYSTEMTIME)) ok = done(WinHttpQueryHeaders()(i->h, what, name, out, n, index));
	else {
		DWORD size = 0, at = index ? *index : 0;
		ok = done(WinHttpQueryHeaders()(i->h, what, name, NULL, &size, &at));
		if (!ok && GetLastError() == ERROR_INSUFFICIENT_BUFFER && (w = get(size + 2))) {
			at = index ? *index : 0;
			ok = done(WinHttpQueryHeaders()(i->h, what, name, w, &size, &at));
			if (ok) {
				int k = (int)(size / 2), need = k ? WideCharToMultiByte(CP_ACP, 0, w, k, NULL, 0, NULL, NULL) : 0;
				if (!out || *n <= (DWORD)need) { *n = (DWORD)need + 1; ok = fail(ERROR_INSUFFICIENT_BUFFER); }
				else { WideCharToMultiByte(CP_ACP, 0, w, k, out, need, NULL, NULL); ((char *)out)[need] = 0; *n = (DWORD)need; if (index) *index = at; }
			}
		}
	}
	DWORD e = GetLastError();
	put(name); put(w);
	SetLastError(e);
	return ok;
}

/* ---- settings ------------------------------------------------------------------------------------ */

#undef InternetSetStatusCallback
EXPORT INTERNET_STATUS_CALLBACK WINAPI InternetSetStatusCallbackW(HINTERNET x, INTERNET_STATUS_CALLBACK fn)
{
	struct inet *i = is(x, 0);
	if (!i) return INTERNET_INVALID_STATUS_CALLBACK;
	INTERNET_STATUS_CALLBACK old = i->fn;
	i->fn = fn;
	return old;
}
EXPORT INTERNET_STATUS_CALLBACK WINAPI InternetSetStatusCallbackA(HINTERNET x, INTERNET_STATUS_CALLBACK fn) { return InternetSetStatusCallbackW(x, fn); }
EXPORT INTERNET_STATUS_CALLBACK WINAPI InternetSetStatusCallback(HINTERNET x, INTERNET_STATUS_CALLBACK fn) { return InternetSetStatusCallbackW(x, fn); }

static DWORD option(DWORD o)
{
	switch (o) {
	case INTERNET_OPTION_CONNECT_TIMEOUT: return WH_CONNECT_TIMEOUT;
	case INTERNET_OPTION_SEND_TIMEOUT: return WH_SEND_TIMEOUT;
	case INTERNET_OPTION_RECEIVE_TIMEOUT: return WH_RECEIVE_TIMEOUT;
	case INTERNET_OPTION_SECURITY_FLAGS: return WH_SECURITY;
	case INTERNET_OPTION_URL: return WH_URL;
	case INTERNET_OPTION_USER_AGENT: return WH_AGENT;
	case INTERNET_OPTION_USERNAME: return WH_USER;
	case INTERNET_OPTION_PASSWORD: return WH_PASS;
	case INTERNET_OPTION_HTTP_DECODING: return WH_DECODE;
	}
	return 0;
}
EXPORT WINBOOL WINAPI InternetSetOptionW(HINTERNET x, DWORD o, LPVOID p, DWORD n)
{
	/* no settings are kept that would have to be read again, and connections are not counted */
	if (o == INTERNET_OPTION_SETTINGS_CHANGED || o == INTERNET_OPTION_REFRESH || o == INTERNET_OPTION_MAX_CONNS_PER_SERVER || o == INTERNET_OPTION_MAX_CONNS_PER_1_0_SERVER) return TRUE;
	DWORD k = option(o);
	if (!k) return fail(ERROR_INTERNET_INVALID_OPTION);
	if (!x) {
		if (k != WH_CONNECT_TIMEOUT && k != WH_SEND_TIMEOUT && k != WH_RECEIVE_TIMEOUT) return fail(ERROR_INTERNET_INCORRECT_HANDLE_TYPE);
		if (!p || n != 4) return fail(ERROR_INTERNET_BAD_OPTION_LENGTH);
		limits[k == WH_CONNECT_TIMEOUT ? 0 : k == WH_SEND_TIMEOUT ? 1 : 2] = *(DWORD *)p;
		return TRUE;
	}
	struct inet *i = is(x, 0);
	if (!i) return FALSE;
	DWORD yes = 3;                  /* gzip and deflate */
	if (k == WH_DECODE) { if (!p || !*(BOOL *)p) return TRUE; p = &yes; n = 4; }
	return done(WinHttpSetOption()(i->h, k, p, n));
}
static BOOL is_text(DWORD o) { return o == INTERNET_OPTION_URL || o == INTERNET_OPTION_USER_AGENT || o == INTERNET_OPTION_USERNAME || o == INTERNET_OPTION_PASSWORD; }
EXPORT WINBOOL WINAPI InternetSetOptionA(HINTERNET x, DWORD o, LPVOID p, DWORD n)
{
	if (!is_text(o) || !p) return InternetSetOptionW(x, o, p, n);
	WCHAR *w = wide(p, (int)strnlen(p, n));
	BOOL ok = w && InternetSetOptionW(x, o, w, (DWORD)wcslen(w));
	DWORD e = GetLastError();
	put(w);
	SetLastError(e);
	return ok;
}
EXPORT WINBOOL WINAPI InternetQueryOptionW(HINTERNET x, DWORD o, LPVOID out, LPDWORD n)
{
	if (!n) return fail(ERROR_INVALID_PARAMETER);
	if (o == INTERNET_OPTION_PROXY || o == INTERNET_OPTION_CONNECTED_STATE) {
		INTERNET_PROXY_INFO none = { .dwAccessType = INTERNET_OPEN_TYPE_DIRECT };
		DWORD state = INTERNET_STATE_CONNECTED, need = o == INTERNET_OPTION_PROXY ? sizeof none : sizeof state;
		if (!out || *n < need) { *n = need; return fail(ERROR_INSUFFICIENT_BUFFER); }
		memcpy(out, o == INTERNET_OPTION_PROXY ? (void *)&none : (void *)&state, need);
		*n = need;
		return TRUE;
	}
	DWORD k = option(o);
	if (!k || k == WH_DECODE) return fail(ERROR_INTERNET_INVALID_OPTION);
	struct inet *i = is(x, 0);
	return i && done(WinHttpQueryOption()(i->h, k, out, n));
}
EXPORT WINBOOL WINAPI InternetQueryOptionA(HINTERNET x, DWORD o, LPVOID out, LPDWORD n)
{
	if (!is_text(o) || !n) return InternetQueryOptionW(x, o, out, n);
	DWORD size = 65536;
	WCHAR *w = get(size + 2);
	if (!w) return fail(ERROR_NOT_ENOUGH_MEMORY);
	BOOL ok = InternetQueryOptionW(x, o, w, &size);
	if (ok) {
		int need = WideCharToMultiByte(CP_ACP, 0, w, -1, NULL, 0, NULL, NULL);
		if (!out || *n < (DWORD)need) { *n = (DWORD)need; ok = fail(ERROR_INSUFFICIENT_BUFFER); }
		else { WideCharToMultiByte(CP_ACP, 0, w, -1, out, need, NULL, NULL); *n = (DWORD)need - 1; }
	}
	DWORD e = GetLastError();
	put(w);
	SetLastError(e);
	return ok;
}

/* ---- the rest ------------------------------------------------------------------------------------ */

static BOOL alive(void) { BOOL (WINAPI *f)(LPDWORD); HMODULE m = LoadLibraryW(L"sensapi.dll"); DWORD how = 0; f = m ? (void *)GetProcAddress(m, "IsNetworkAlive") : NULL; return f && f(&how); }
EXPORT WINBOOL WINAPI InternetGetConnectedState(LPDWORD how, DWORD z) { BOOL on = alive(); (void)z; if (how) *how = on ? INTERNET_CONNECTION_LAN : INTERNET_CONNECTION_OFFLINE; return on; }
EXPORT DWORD WINAPI InternetAttemptConnect(DWORD z) { (void)z; return alive() ? ERROR_SUCCESS : ERROR_INTERNET_DISCONNECTED; }
EXPORT WINBOOL WINAPI InternetGoOnlineW(LPWSTR url, HWND w, DWORD f) { (void)url; (void)w; (void)f; return alive(); }
EXPORT DWORD WINAPI InternetErrorDlg(HWND w, HINTERNET r, DWORD e, DWORD f, LPVOID *data) { (void)w; (void)r; (void)f; (void)data; return e ? ERROR_CANCELLED : ERROR_SUCCESS; }
EXPORT WINBOOL WINAPI InternetGetLastResponseInfoW(LPDWORD e, LPWSTR s, LPDWORD n) { if (e) *e = 0; if (s && n && *n) *s = 0; if (n) *n = 0; return TRUE; }
EXPORT WINBOOL WINAPI InternetGetLastResponseInfoA(LPDWORD e, LPSTR s, LPDWORD n) { if (e) *e = 0; if (s && n && *n) *s = 0; if (n) *n = 0; return TRUE; }
EXPORT WINBOOL WINAPI InternetTimeFromSystemTimeW(const SYSTEMTIME *t, DWORD rfc, LPWSTR out, DWORD bytes)
{
	if (!t || !out || rfc != INTERNET_RFC1123_FORMAT) return fail(ERROR_INVALID_PARAMETER);
	return bytes < INTERNET_RFC1123_BUFSIZE * 2 ? fail(ERROR_INSUFFICIENT_BUFFER) : WinHttpTimeFromSystemTime()(t, out);
}
EXPORT WINBOOL WINAPI InternetTimeToSystemTimeW(LPCWSTR s, SYSTEMTIME *t, DWORD z) { (void)z; return s && t ? WinHttpTimeToSystemTime()(s, t) : fail(ERROR_INVALID_PARAMETER); }

EXPORT WINBOOL WINAPI InternetCrackUrlA(LPCSTR url, DWORD len, DWORD f, LPURL_COMPONENTSA o)
{
	if (!url || !o || o->dwStructSize != sizeof *o) return fail(ERROR_INVALID_PARAMETER);
	WCHAR *w = wide(url, len ? (int)len : -1);
	if (!w) return fail(ERROR_NOT_ENOUGH_MEMORY);
	URL_COMPONENTSW u = { .dwStructSize = sizeof u, .dwSchemeLength = 1, .dwHostNameLength = 1, .dwUserNameLength = 1, .dwPasswordLength = 1, .dwUrlPathLength = 1, .dwExtraInfoLength = o->lpszExtraInfo || o->dwExtraInfoLength };
	BOOL ok = InternetCrackUrlW(w, 0, f, &u);
	struct { WCHAR *s; DWORD n; char **to; DWORD *max; } part[] = {
		{ u.lpszScheme, u.dwSchemeLength, &o->lpszScheme, &o->dwSchemeLength }, { u.lpszHostName, u.dwHostNameLength, &o->lpszHostName, &o->dwHostNameLength },
		{ u.lpszUserName, u.dwUserNameLength, &o->lpszUserName, &o->dwUserNameLength }, { u.lpszPassword, u.dwPasswordLength, &o->lpszPassword, &o->dwPasswordLength },
		{ u.lpszUrlPath, u.dwUrlPathLength, &o->lpszUrlPath, &o->dwUrlPathLength }, { u.lpszExtraInfo, u.dwExtraInfoLength, &o->lpszExtraInfo, &o->dwExtraInfoLength },
	};
	for (int i = 0; ok && i < 6; i++) {
		if (!part[i].s) continue;
		DWORD n = part[i].n ? (DWORD)WideCharToMultiByte(CP_ACP, 0, part[i].s, (int)part[i].n, NULL, 0, NULL, NULL) : 0;
		if (*part[i].to) {
			if (n >= *part[i].max) { *part[i].max = n + 1; ok = fail(ERROR_INSUFFICIENT_BUFFER); break; }
			if (n) WideCharToMultiByte(CP_ACP, 0, part[i].s, (int)part[i].n, *part[i].to, (int)n, NULL, NULL);
			(*part[i].to)[n] = 0;
		} else if (*part[i].max) {
			int before = (int)(part[i].s - w);
			*part[i].to = (char *)url + (before ? WideCharToMultiByte(CP_ACP, 0, w, before, NULL, 0, NULL, NULL) : 0);
		} else continue;
		*part[i].max = n;
	}
	if (ok) { o->nScheme = u.nScheme; o->nPort = u.nPort; }
	DWORD e = GetLastError();
	put(w);
	SetLastError(e);
	return ok;
}
DLL_MAIN
