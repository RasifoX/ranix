/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * winhttp.dll: HTTP and HTTPS for programs, by unix/win_http.c and the system's libcurl:
 * its certificates, its proxies by environment. Sessions, connections and requests, waiting
 * or with callbacks; what a program sends after WinHttpSendRequest is gathered and goes out
 * whole. Not here: WebSockets, client certificates, Windows' own ways to log in, and what a
 * server certificate says.
 */
#include "small.h"
#include <winhttp.h>

NTDLL LONG64 NTAPI RtxUnixCall(const char *, const char *, const LONG64 *, ULONG);
#define P(p) ((LONG64)(ULONG_PTR)(p))
#define UNIX(name, ...) ((int)RtxUnixCall("win_http.so", name, (LONG64[]){ __VA_ARGS__ }, sizeof((LONG64[]){ __VA_ARGS__ }) / 8))

typedef struct { ULONG64 url, method, headers, body, proxy, userpwd, bodylen; ULONG follow, insecure, connect_ms, receive_ms, https_only, decode; } RXHTTP;

static void *get(SIZE_T n) { return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n); }
static void put(void *p) { if (p) HeapFree(GetProcessHeap(), 0, p); }
static int same_name(const char *a, const char *b, SIZE_T n) { for (SIZE_T i = 0; i < n; i++) { int x = a[i] | 32, y = b[i] | 32; if (x != y) return 1; } return 0; }       /* 0: alike */
static BOOL fail(DWORD e) { SetLastError(e); return FALSE; }

enum { SESSION = 0x53485452, CONNECTION, REQUEST };
struct handle {
	ULONG kind;
	LONG refs;
	struct handle *up;
	WINHTTP_STATUS_CALLBACK fn;
	DWORD want;
	DWORD_PTR ctx;
	BOOL async, secure, closed;
	DWORD connect_ms, receive_ms, redirect, security, disable, decode;
	char *agent, *proxy, *host;
	INTERNET_PORT port;
	/* a request */
	char *method, *path, *headers, *user, *pass, *raw, *url;
	BYTE *body;
	SIZE_T nbody, total;
	int id;                         /* win_http.so's, -1: not sent */
	BOOL sent;
	/* what the worker does; one thing at a time */
	int op;
	void *buf;
	DWORD len;
};
enum { OP_SEND = 1, OP_RECEIVE, OP_AVAILABLE, OP_READ };

static char *utf8(const WCHAR *s, int n)
{
	int k = WideCharToMultiByte(CP_UTF8, 0, s, n, NULL, 0, NULL, NULL);
	char *o = get((SIZE_T)k + 1);
	if (o) WideCharToMultiByte(CP_UTF8, 0, s, n, o, k, NULL, NULL);
	return o;
}
static char *join(const char *a, const char *b)
{
	SIZE_T n = a ? strlen(a) : 0, m = b ? strlen(b) : 0;
	char *o = get(n + m + 1);
	if (o) { memcpy(o, a, n); memcpy(o + n, b, m); }
	return o;
}
static void drop(struct handle *h)
{
	while (h && !InterlockedDecrement(&h->refs)) {
		struct handle *up = h->up;
		if (h->kind == REQUEST && h->id >= 0) UNIX("rx_http_end", h->id);
		put(h->agent); put(h->proxy); put(h->host); put(h->method); put(h->path); put(h->headers); put(h->user); put(h->pass); put(h->raw); put(h->url); put(h->body);
		h->kind = 0;
		put(h);
		h = up;
	}
}
static struct handle *make(ULONG kind, struct handle *up)
{
	struct handle *h = get(sizeof *h);
	if (!h) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
	if (up) {
		*h = (struct handle){ .fn = up->fn, .want = up->want, .ctx = up->ctx, .async = up->async, .secure = up->secure, .connect_ms = up->connect_ms, .receive_ms = up->receive_ms,
			.redirect = up->redirect, .security = up->security, .disable = up->disable, .decode = up->decode };
		InterlockedIncrement(&up->refs);
		h->up = up;
	}
	h->kind = kind; h->refs = 1; h->id = -1;
	return h;
}
static struct handle *is(HINTERNET x, ULONG kind)
{
	struct handle *h = x;
	if (!h || h->closed || h->kind < SESSION || h->kind > REQUEST) { SetLastError(ERROR_INVALID_HANDLE); return NULL; }
	if (kind && h->kind != kind) { SetLastError(ERROR_WINHTTP_INCORRECT_HANDLE_TYPE); return NULL; }
	return h;
}
static void tell(struct handle *h, DWORD status, void *info, DWORD n) { if (h->fn && h->want & status) h->fn(h, h->ctx, status, info, n); }

/* ---- sessions, connections, requests ------------------------------------------------------------- */

EXPORT WINBOOL WINAPI WinHttpCheckPlatform(void) { return TRUE; }
EXPORT HINTERNET WINAPI WinHttpOpen(LPCWSTR agent, DWORD type, LPCWSTR proxy, LPCWSTR bypass, DWORD flags)
{
	struct handle *h = make(SESSION, NULL);
	(void)bypass;
	if (!h) return NULL;
	h->async = !!(flags & WINHTTP_FLAG_ASYNC);
	h->connect_ms = 60000; h->receive_ms = 30000;
	h->redirect = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
	if (agent) h->agent = utf8(agent, -1);
	if (type == WINHTTP_ACCESS_TYPE_NAMED_PROXY && proxy) h->proxy = utf8(proxy, -1);
	else if (type == WINHTTP_ACCESS_TYPE_NO_PROXY) h->proxy = get(1);              /* "": none, whatever the environment says */
	return h;
}
EXPORT HINTERNET WINAPI WinHttpConnect(HINTERNET s, LPCWSTR host, INTERNET_PORT port, DWORD z)
{
	struct handle *u = is(s, SESSION), *h;
	(void)z;
	if (!u) return NULL;
	if (!host || !*host) { SetLastError(ERROR_WINHTTP_INVALID_URL); return NULL; }
	if (!(h = make(CONNECTION, u))) return NULL;
	h->host = utf8(host, -1);
	h->port = port;
	tell(u, WINHTTP_CALLBACK_STATUS_HANDLE_CREATED, &h, sizeof h);
	return h;
}

/* lines ended by \r\n; those there already with the same name go when repl */
static BOOL add_headers(struct handle *h, const char *s, DWORD flags)
{
	while (*s) {
		SIZE_T n = 0, name = 0;
		while (s[n] && s[n] != '\r' && s[n] != '\n') n++;
		while (name < n && s[name] != ':') name++;
		if (n && name == n) return fail(ERROR_INVALID_PARAMETER);
		if (n) {
			char *old = h->headers, *o = get((old ? strlen(old) : 0) + n + 3), *w = o;
			BOOL had = FALSE, bare = TRUE;
			if (!o) return fail(ERROR_NOT_ENOUGH_MEMORY);
			for (SIZE_T i = name + 1; i < n; i++) bare &= s[i] == ' ';
			for (const char *l = old; l && *l; ) {
				SIZE_T k = 0;
				while (l[k] != '\n') k++;
				k++;
				BOOL same = k > name && l[name] == ':' && !same_name(l, s, name);
				had |= same;
				if (!(same && flags & WINHTTP_ADDREQ_FLAG_REPLACE)) { memcpy(w, l, k); w += k; }
				l += k;
			}
			if (had && flags & WINHTTP_ADDREQ_FLAG_ADD_IF_NEW) { put(o); return fail(ERROR_WINHTTP_HEADER_ALREADY_EXISTS); }
			/* replaced by nothing: taken out */
			if (!(bare && flags & WINHTTP_ADDREQ_FLAG_REPLACE)) { memcpy(w, s, n); w += n; *w++ = '\r'; *w++ = '\n'; }
			*w = 0;
			h->headers = o;
			put(old);
		}
		s += n;
		while (*s == '\r' || *s == '\n') s++;
	}
	return TRUE;
}
EXPORT WINBOOL WINAPI WinHttpAddRequestHeaders(HINTERNET r, LPCWSTR s, DWORD n, DWORD flags)
{
	struct handle *h = is(r, REQUEST);
	if (!h) return FALSE;
	if (!s) return fail(ERROR_INVALID_PARAMETER);
	char *t = utf8(s, n == ~0u ? -1 : (int)n);
	BOOL ok = t ? add_headers(h, t, flags) : fail(ERROR_NOT_ENOUGH_MEMORY);
	put(t);
	return ok;
}
EXPORT HINTERNET WINAPI WinHttpOpenRequest(HINTERNET c, LPCWSTR verb, LPCWSTR path, LPCWSTR version, LPCWSTR referrer, LPCWSTR *types, DWORD flags)
{
	struct handle *u = is(c, CONNECTION), *h;
	(void)version;
	if (!u || !(h = make(REQUEST, u))) return NULL;
	h->secure = !!(flags & WINHTTP_FLAG_SECURE);
	h->method = verb && *verb ? utf8(verb, -1) : join("GET", "");
	char *p = path ? utf8(path, -1) : NULL;
	/* spaces and what is not ASCII cannot stand in a request */
	SIZE_T n = p ? strlen(p) : 0;
	char *q = h->path = get(n * 3 + 2);
	if (!p || *p != '/') *q++ = '/';
	for (SIZE_T i = 0; i < n; i++) {
		BYTE b = (BYTE)p[i];
		if (b == '#') break;
		if (b > ' ' && b < 0x7f) { *q++ = (char)b; continue; }
		*q++ = '%'; *q++ = "0123456789ABCDEF"[b >> 4]; *q++ = "0123456789ABCDEF"[b & 15];
	}
	put(p);
	if (referrer) { char *r = utf8(referrer, -1), *l = join("Referer: ", r); add_headers(h, l, 0); put(r); put(l); }
	for (; types && *types; types++) { char *t = utf8(*types, -1), *l = join("Accept: ", t); add_headers(h, l, 0); put(t); put(l); }
	tell(u, WINHTTP_CALLBACK_STATUS_HANDLE_CREATED, &h, sizeof h);
	return h;
}
EXPORT WINBOOL WINAPI WinHttpCloseHandle(HINTERNET x)
{
	struct handle *h = is(x, 0);
	if (!h) return FALSE;
	h->closed = TRUE;
	if (h->kind == REQUEST && h->id >= 0) UNIX("rx_http_end", h->id);           /* whoever waits comes back now */
	HINTERNET self = h;
	tell(h, WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING, &self, sizeof self);
	drop(h);
	return TRUE;
}

/* ---- on its way ------------------------------------------------------------------------------------ */

static DWORD error_of(int r)
{
	switch (-r) {
	case 5: case 6: return ERROR_WINHTTP_NAME_NOT_RESOLVED;
	case 7: return ERROR_WINHTTP_CANNOT_CONNECT;
	case 28: return ERROR_WINHTTP_TIMEOUT;
	case 3: return ERROR_WINHTTP_INVALID_URL;
	case 1: return ERROR_WINHTTP_UNRECOGNIZED_SCHEME;
	case 27: return ERROR_NOT_ENOUGH_MEMORY;
	case 47: return ERROR_WINHTTP_REDIRECT_FAILED;
	case 35: case 51: case 53: case 58: case 59: case 60: case 66: case 77: case 80: case 83: case 90: case 91: return ERROR_WINHTTP_SECURE_FAILURE;
	case 8: return ERROR_WINHTTP_INVALID_SERVER_RESPONSE;
	case 1000: return ERROR_WINHTTP_OPERATION_CANCELLED;
	}
	return ERROR_WINHTTP_CONNECTION_ERROR;
}

static DWORD begin(struct handle *h)
{
	struct handle *c = h->up, *s = c->up;
	char port[16], *a, *b, *up = NULL, *hd = NULL;
	BOOL six = FALSE;
	for (const char *p = c->host; *p; p++) six |= *p == ':';
	INTERNET_PORT n = c->port ? c->port : h->secure ? 443 : 80;
	_snprintf(port, sizeof port, ":%u", n);
	a = join(h->secure ? "https://" : "http://", six && *c->host != '[' ? "[" : "");
	b = join(a, c->host); put(a);
	a = join(b, six && *c->host != '[' ? "]" : ""); put(b);
	b = n == (h->secure ? 443 : 80) ? join(a, "") : join(a, port); put(a);
	put(h->url);
	h->url = join(b, h->path); put(b);
	if (s->agent && *s->agent) { a = join("User-Agent: ", s->agent); add_headers(h, a, WINHTTP_ADDREQ_FLAG_ADD_IF_NEW); put(a); }
	if (h->user) { a = join(h->user, ":"); up = join(a, h->pass); put(a); }
	hd = h->headers;
	RXHTTP q = { .url = P(h->url), .method = P(h->method), .headers = P(hd ? hd : ""), .body = P(h->body), .proxy = P(s->proxy), .userpwd = P(up), .bodylen = h->nbody,
		.follow = h->redirect != WINHTTP_OPTION_REDIRECT_POLICY_NEVER && !(h->disable & WINHTTP_DISABLE_REDIRECTS), .https_only = h->secure && h->redirect != WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS,
		.insecure = !!(h->security & (SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_CN_INVALID | SECURITY_FLAG_IGNORE_CERT_DATE_INVALID | SECURITY_FLAG_IGNORE_CERT_WRONG_USAGE)),
		.connect_ms = h->connect_ms, .receive_ms = h->receive_ms, .decode = h->decode };
	if (h->id >= 0) UNIX("rx_http_end", h->id);
	h->id = UNIX("rx_http_begin", P(&q));
	put(up);
	return h->id < 0 ? ERROR_NOT_SUPPORTED : 0;
}

/* sent, and the head of the answer is here */
static DWORD send_now(struct handle *h)
{
	DWORD e = begin(h);
	char one;
	if (e) return e;
	int n = UNIX("rx_http_headers", h->id, P(&one), 0);
	if (n < 0) return error_of(n);
	put(h->raw);
	h->raw = get((SIZE_T)n + 1);
	if (!h->raw) return ERROR_NOT_ENOUGH_MEMORY;
	UNIX("rx_http_headers", h->id, P(h->raw), n);
	h->sent = TRUE;
	return 0;
}

static DWORD WINAPI work(LPVOID v)
{
	struct handle *h = v;
	static const DWORD api[] = { 0, API_SEND_REQUEST, API_RECEIVE_RESPONSE, API_QUERY_DATA_AVAILABLE, API_READ_DATA };
	int op = h->op, n = 0;
	void *buf = h->buf;
	DWORD e = 0, len = h->len;
	if (op == OP_SEND) { if (h->nbody >= h->total) e = send_now(h); }
	else if (op == OP_RECEIVE) { if (!h->sent) e = send_now(h); }
	else if (op == OP_AVAILABLE) { n = UNIX("rx_http_read", h->id, 0, 1 << 20); if (n < 0) e = error_of(n); }
	else { n = UNIX("rx_http_read", h->id, P(buf), len > 1 << 30 ? 1 << 30 : len); if (n < 0) e = error_of(n); }
	h->op = 0;
	if (h->closed) e = ERROR_WINHTTP_OPERATION_CANCELLED;
	if (e) { WINHTTP_ASYNC_RESULT r = { api[op], e }; tell(h, WINHTTP_CALLBACK_STATUS_REQUEST_ERROR, &r, sizeof r); }
	else if (op == OP_SEND) tell(h, WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE, NULL, 0);
	else if (op == OP_RECEIVE) tell(h, WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE, NULL, 0);
	else if (op == OP_AVAILABLE) { DWORD k = (DWORD)n; tell(h, WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE, &k, sizeof k); }
	else tell(h, WINHTTP_CALLBACK_STATUS_READ_COMPLETE, buf, (DWORD)n);
	drop(h);
	return 0;
}
static BOOL later(struct handle *h, int op, void *buf, DWORD len)
{
	if (InterlockedCompareExchange((LONG *)&h->op, op, 0)) return fail(ERROR_WINHTTP_INCORRECT_HANDLE_STATE);
	h->buf = buf;
	h->len = len;
	InterlockedIncrement(&h->refs);
	if (QueueUserWorkItem(work, h, WT_EXECUTELONGFUNCTION)) return TRUE;
	h->op = 0;
	drop(h);
	return FALSE;
}

static BOOL gather(struct handle *h, const void *p, SIZE_T n)
{
	BYTE *b = get(h->nbody + n + 1);
	if (!b) return fail(ERROR_NOT_ENOUGH_MEMORY);
	memcpy(b, h->body, h->nbody);
	memcpy(b + h->nbody, p, n);
	put(h->body);
	h->body = b;
	h->nbody += n;
	return TRUE;
}
EXPORT WINBOOL WINAPI WinHttpSendRequest(HINTERNET r, LPCWSTR s, DWORD ns, LPVOID opt, DWORD nopt, DWORD total, DWORD_PTR ctx)
{
	struct handle *h = is(r, REQUEST);
	if (!h) return FALSE;
	if (h->op) return fail(ERROR_WINHTTP_INCORRECT_HANDLE_STATE);
	if (s && ns && !WinHttpAddRequestHeaders(r, s, ns, WINHTTP_ADDREQ_FLAG_ADD)) return FALSE;
	if (ctx) h->ctx = ctx;
	put(h->body);
	h->body = NULL; h->nbody = 0; h->sent = FALSE;
	h->total = total > nopt ? total : nopt;
	if (opt && nopt && !gather(h, opt, nopt)) return FALSE;
	if (h->async) return later(h, OP_SEND, NULL, 0);
	DWORD e = h->nbody >= h->total ? send_now(h) : 0;
	return e ? fail(e) : TRUE;
}
EXPORT WINBOOL WINAPI WinHttpWriteData(HINTERNET r, LPCVOID p, DWORD n, LPDWORD done)
{
	struct handle *h = is(r, REQUEST);
	if (!h) return FALSE;
	if (h->sent || h->op) return fail(ERROR_WINHTTP_INCORRECT_HANDLE_STATE);
	if (!gather(h, p, n)) return FALSE;
	if (done) *done = n;
	if (h->async) tell(h, WINHTTP_CALLBACK_STATUS_WRITE_COMPLETE, &n, sizeof n);
	return TRUE;
}
EXPORT WINBOOL WINAPI WinHttpReceiveResponse(HINTERNET r, LPVOID z)
{
	struct handle *h = is(r, REQUEST);
	(void)z;
	if (!h) return FALSE;
	if (h->async) return later(h, OP_RECEIVE, NULL, 0);
	DWORD e = h->sent ? 0 : send_now(h);
	return e ? fail(e) : TRUE;
}
EXPORT WINBOOL WINAPI WinHttpQueryDataAvailable(HINTERNET r, LPDWORD out)
{
	struct handle *h = is(r, REQUEST);
	if (!h) return FALSE;
	if (!h->sent) return fail(ERROR_WINHTTP_INCORRECT_HANDLE_STATE);
	if (h->async) return later(h, OP_AVAILABLE, NULL, 0);
	int n = UNIX("rx_http_read", h->id, 0, 1 << 20);
	if (n < 0) return fail(error_of(n));
	if (out) *out = (DWORD)n;
	return TRUE;
}
EXPORT WINBOOL WINAPI WinHttpReadData(HINTERNET r, LPVOID p, DWORD len, LPDWORD out)
{
	struct handle *h = is(r, REQUEST);
	if (!h) return FALSE;
	if (!h->sent) return fail(ERROR_WINHTTP_INCORRECT_HANDLE_STATE);
	if (h->async) return later(h, OP_READ, p, len);
	/* a reader that waits gets what it asked for, less only at the end */
	DWORD got = 0;
	while (got < len) {
		int n = UNIX("rx_http_read", h->id, P((BYTE *)p + got), len - got > 1 << 30 ? 1 << 30 : len - got);
		if (n < 0) return fail(error_of(n));
		if (!n) break;
		got += (DWORD)n;
	}
	if (out) *out = got;
	return TRUE;
}

/* ---- the answer's head ------------------------------------------------------------------------------- */

static int lower(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
/* the at-th value of name in the raw head, *n its length; NULL */
static const char *find(const char *raw, const char *name, DWORD at, SIZE_T *n)
{
	SIZE_T k = strlen(name);
	for (const char *l = raw; *l; ) {
		SIZE_T len = 0, i = 0;
		while (l[len] && l[len] != '\r' && l[len] != '\n') len++;
		while (i < k && i < len && lower(l[i]) == lower(name[i])) i++;
		if (i == k && l[k] == ':' && !at--) {
			SIZE_T b = k + 1;
			while (b < len && (l[b] == ' ' || l[b] == '\t')) b++;
			while (len > b && l[len - 1] == ' ') len--;
			*n = len - b;
			return l + b;
		}
		l += len;
		while (*l == '\r' || *l == '\n') l++;
	}
	return NULL;
}
static const char *name_of(DWORD q)
{
	static const struct { DWORD id; const char *s; } t[] = { { WINHTTP_QUERY_CONTENT_TYPE, "Content-Type" }, { WINHTTP_QUERY_CONTENT_LENGTH, "Content-Length" }, { WINHTTP_QUERY_CONTENT_ENCODING, "Content-Encoding" },
		{ WINHTTP_QUERY_CONTENT_DISPOSITION, "Content-Disposition" }, { WINHTTP_QUERY_CONTENT_RANGE, "Content-Range" }, { WINHTTP_QUERY_CONTENT_LANGUAGE, "Content-Language" }, { WINHTTP_QUERY_CONTENT_LOCATION, "Content-Location" },
		{ WINHTTP_QUERY_DATE, "Date" }, { WINHTTP_QUERY_EXPIRES, "Expires" }, { WINHTTP_QUERY_LAST_MODIFIED, "Last-Modified" }, { WINHTTP_QUERY_CACHE_CONTROL, "Cache-Control" }, { WINHTTP_QUERY_CONNECTION, "Connection" },
		{ WINHTTP_QUERY_ACCEPT_RANGES, "Accept-Ranges" }, { WINHTTP_QUERY_AGE, "Age" }, { WINHTTP_QUERY_ALLOW, "Allow" }, { WINHTTP_QUERY_ETAG, "ETag" }, { WINHTTP_QUERY_LOCATION, "Location" }, { WINHTTP_QUERY_RETRY_AFTER, "Retry-After" },
		{ WINHTTP_QUERY_SERVER, "Server" }, { WINHTTP_QUERY_SET_COOKIE, "Set-Cookie" }, { WINHTTP_QUERY_TRANSFER_ENCODING, "Transfer-Encoding" }, { WINHTTP_QUERY_VARY, "Vary" }, { WINHTTP_QUERY_VIA, "Via" }, { WINHTTP_QUERY_WARNING, "Warning" },
		{ WINHTTP_QUERY_WWW_AUTHENTICATE, "WWW-Authenticate" }, { WINHTTP_QUERY_PROXY_AUTHENTICATE, "Proxy-Authenticate" }, { WINHTTP_QUERY_PRAGMA, "Pragma" }, { WINHTTP_QUERY_REFRESH, "Refresh" }, { WINHTTP_QUERY_UPGRADE, "Upgrade" } };
	for (int i = 0; i < (int)COUNT(t); i++) if (t[i].id == q) return t[i].s;
	return NULL;
}
static BOOL wide_out(const char *s, SIZE_T n, WCHAR *out, DWORD *bytes, int ends)
{
	int k = n ? MultiByteToWideChar(28591, 0, s, (int)n, NULL, 0) : 0;
	DWORD need = ((DWORD)k + (DWORD)ends) * 2;
	if (!out || *bytes < need) { *bytes = need; return fail(ERROR_INSUFFICIENT_BUFFER); }
	if (k) MultiByteToWideChar(28591, 0, s, (int)n, out, k);
	for (int i = 0; i < ends; i++) out[k + i] = 0;
	*bytes = (DWORD)k * 2;
	return TRUE;
}
EXPORT WINBOOL WINAPI WinHttpQueryHeaders(HINTERNET r, DWORD level, LPCWSTR custom, LPVOID out, LPDWORD bytes, LPDWORD index)
{
	struct handle *h = is(r, REQUEST);
	DWORD q = level & 0xffff, at = index ? *index : 0;
	if (!h) return FALSE;
	const char *raw = level & WINHTTP_QUERY_FLAG_REQUEST_HEADERS ? h->headers ? h->headers : "" : h->raw, *v = NULL;
	SIZE_T n = 0;
	if (!raw) return fail(ERROR_WINHTTP_INCORRECT_HANDLE_STATE);
	if (!bytes) return fail(ERROR_INVALID_PARAMETER);
	/* HTTP/1.1 200 OK */
	const char *code = raw, *text, *end = raw;
	while (*code && *code != ' ' && *code != '\r') code++;
	SIZE_T nversion = (SIZE_T)(code - raw);
	while (*code == ' ') code++;
	for (text = code; *text >= '0' && *text <= '9'; ) text++;
	SIZE_T ncode = (SIZE_T)(text - code);
	while (*text == ' ') text++;
	for (end = text; *end && *end != '\r' && *end != '\n'; ) end++;
	if (q == WINHTTP_QUERY_RAW_HEADERS_CRLF) return wide_out(raw, strlen(raw), out, bytes, 1);
	if (q == WINHTTP_QUERY_RAW_HEADERS) {
		SIZE_T k = 0, m = strlen(raw);
		char *t = get(m + 1);
		if (!t) return fail(ERROR_NOT_ENOUGH_MEMORY);
		for (SIZE_T i = 0; i < m; i++) if (raw[i] == '\n') { if (k && t[k - 1]) t[k++] = 0; } else if (raw[i] != '\r') t[k++] = raw[i];
		BOOL ok = wide_out(t, k, out, bytes, 1);
		put(t);
		return ok;
	}
	if (q == WINHTTP_QUERY_STATUS_CODE) { v = code; n = ncode; }
	else if (q == WINHTTP_QUERY_VERSION) { v = raw; n = nversion; }
	else if (q == WINHTTP_QUERY_STATUS_TEXT) { v = text; n = (SIZE_T)(end - text); }
	else {
		char *mine = q == WINHTTP_QUERY_CUSTOM && custom ? utf8(custom, -1) : NULL;
		const char *name = mine ? mine : name_of(q);
		if (name) v = find(raw, name, at, &n);
		put(mine);
		if (v && index) *index = at + 1;
	}
	if (!v) return fail(ERROR_WINHTTP_HEADER_NOT_FOUND);
	if (level & (WINHTTP_QUERY_FLAG_NUMBER | 0x08000000 /* NUMBER64 */)) {
		ULONG64 x = 0;
		DWORD size = level & 0x08000000 ? 8 : 4;
		if (!n || *v < '0' || *v > '9') return fail(ERROR_WINHTTP_INVALID_HEADER);
		for (SIZE_T i = 0; i < n && v[i] >= '0' && v[i] <= '9'; i++) x = x * 10 + (ULONG64)(v[i] - '0');
		if (!out || *bytes < size) { *bytes = size; return fail(ERROR_INSUFFICIENT_BUFFER); }
		if (size == 4 && x >> 32) return fail(ERROR_WINHTTP_INVALID_HEADER);
		memcpy(out, &x, size);
		*bytes = size;
		return TRUE;
	}
	if (level & WINHTTP_QUERY_FLAG_SYSTEMTIME) {
		WCHAR w[64];
		DWORD k = sizeof w;
		if (!out || *bytes < sizeof(SYSTEMTIME)) { *bytes = sizeof(SYSTEMTIME); return fail(ERROR_INSUFFICIENT_BUFFER); }
		*bytes = sizeof(SYSTEMTIME);
		return wide_out(v, n, w, &k, 1) && WinHttpTimeToSystemTime(w, out) ? TRUE : fail(ERROR_WINHTTP_INVALID_HEADER);
	}
	return wide_out(v, n, out, bytes, 1);
}

/* "Sun, 06 Nov 1994 08:49:37 GMT" */
static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec", days[] = "SunMonTueWedThuFriSat";
EXPORT WINBOOL WINAPI WinHttpTimeToSystemTime(LPCWSTR s, SYSTEMTIME *t)
{
	WORD v[6];
	int k = 0, month = -1;
	if (!s || !t) return fail(ERROR_INVALID_PARAMETER);
	for (int i = 0; s[i] && k < 5; ) {
		if (s[i] >= '0' && s[i] <= '9') { v[k] = 0; while (s[i] >= '0' && s[i] <= '9') v[k] = (WORD)(v[k] * 10 + (s[i++] - '0')); k++; continue; }
		for (int m = 0; k == 1 && month < 0 && m < 12; m++) if (s[i] == months[3 * m] && s[i + 1] == months[3 * m + 1] && s[i + 2] == months[3 * m + 2]) month = m;
		i++;
	}
	if (k < 5 || month < 0) return fail(ERROR_INVALID_PARAMETER);
	*t = (SYSTEMTIME){ .wYear = v[1], .wMonth = (WORD)(month + 1), .wDay = v[0], .wHour = v[2], .wMinute = v[3], .wSecond = v[4] };
	FILETIME f;
	return SystemTimeToFileTime(t, &f) && FileTimeToSystemTime(&f, t);
}
EXPORT WINBOOL WINAPI WinHttpTimeFromSystemTime(const SYSTEMTIME *t, LPWSTR out)
{
	char s[64];
	if (!t || !out || t->wMonth < 1 || t->wMonth > 12 || t->wDayOfWeek > 6) return fail(ERROR_INVALID_PARAMETER);
	int n = _snprintf(s, sizeof s, "%.3s, %02u %.3s %04u %02u:%02u:%02u GMT", days + 3 * t->wDayOfWeek, t->wDay, months + 3 * (t->wMonth - 1), t->wYear, t->wHour, t->wMinute, t->wSecond);
	for (int i = 0; i <= n; i++) out[i] = (BYTE)s[i];
	return TRUE;
}

/* ---- options --------------------------------------------------------------------------------------------- */

EXPORT WINHTTP_STATUS_CALLBACK WINAPI WinHttpSetStatusCallback(HINTERNET x, WINHTTP_STATUS_CALLBACK fn, DWORD want, DWORD_PTR z)
{
	struct handle *h = is(x, 0);
	(void)z;
	if (!h) return WINHTTP_INVALID_STATUS_CALLBACK;
	WINHTTP_STATUS_CALLBACK was = h->fn;
	h->fn = fn;
	h->want = want;
	return was;
}
EXPORT WINBOOL WINAPI WinHttpSetTimeouts(HINTERNET x, int resolve, int connect, int send, int receive)
{
	struct handle *h = is(x, 0);
	if (!h) return FALSE;
	if (resolve < -1 || connect < -1 || send < -1 || receive < -1) return fail(ERROR_INVALID_PARAMETER);
	h->connect_ms = connect > 0 ? (DWORD)connect : 0;
	h->receive_ms = receive > 0 ? (DWORD)receive : 0;
	return TRUE;
}
EXPORT WINBOOL WINAPI WinHttpSetOption(HINTERNET x, DWORD o, LPVOID p, DWORD n)
{
	struct handle *h = is(x, 0);
	if (!h) return FALSE;
	DWORD v = p && n >= 4 ? *(DWORD *)p : 0;
	char **to = NULL;
	switch (o) {
	case WINHTTP_OPTION_CONNECT_TIMEOUT: h->connect_ms = v == ~0u ? 0 : v; return TRUE;
	case WINHTTP_OPTION_RECEIVE_TIMEOUT: case WINHTTP_OPTION_RECEIVE_RESPONSE_TIMEOUT: h->receive_ms = v == ~0u ? 0 : v; return TRUE;
	case WINHTTP_OPTION_RESOLVE_TIMEOUT: case WINHTTP_OPTION_SEND_TIMEOUT: case WINHTTP_OPTION_CONNECT_RETRIES: return TRUE;     /* part of the whole wait */
	case WINHTTP_OPTION_REDIRECT_POLICY: if (v > WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS) return fail(ERROR_INVALID_PARAMETER); h->redirect = v; return TRUE;
	case WINHTTP_OPTION_SECURITY_FLAGS: h->security = v; return TRUE;
	case WINHTTP_OPTION_DISABLE_FEATURE: h->disable |= v; return TRUE;
	case WINHTTP_OPTION_CONTEXT_VALUE: if (!p || n < sizeof h->ctx) return fail(ERROR_INSUFFICIENT_BUFFER); h->ctx = *(DWORD_PTR *)p; return TRUE;
	case 118: h->decode = v; return TRUE;                          /* DECOMPRESSION */
	/* how libcurl does it, or more careful: which TLS and HTTP it speaks, how many connections it has */
	case WINHTTP_OPTION_SECURE_PROTOCOLS: case WINHTTP_OPTION_ENABLE_FEATURE: case WINHTTP_OPTION_MAX_CONNS_PER_SERVER: case WINHTTP_OPTION_MAX_CONNS_PER_1_0_SERVER: case WINHTTP_OPTION_AUTOLOGON_POLICY:
	case WINHTTP_OPTION_READ_BUFFER_SIZE: case WINHTTP_OPTION_WRITE_BUFFER_SIZE: case 133: case 160: case 152: case 140: return TRUE;
	case WINHTTP_OPTION_USER_AGENT: to = &h->agent; break;
	case WINHTTP_OPTION_USERNAME: to = &h->user; break;
	case WINHTTP_OPTION_PASSWORD: to = &h->pass; break;
	case WINHTTP_OPTION_PROXY: {
		WINHTTP_PROXY_INFO *i = p;
		if (!p || n < sizeof *i) return fail(ERROR_INSUFFICIENT_BUFFER);
		if (h->kind != SESSION) h = h->up->kind == SESSION ? h->up : h->up->up;        /* one for all of its requests */
		char *was = h->proxy;
		h->proxy = i->dwAccessType == WINHTTP_ACCESS_TYPE_NAMED_PROXY && i->lpszProxy ? utf8(i->lpszProxy, -1) : i->dwAccessType == WINHTTP_ACCESS_TYPE_NO_PROXY ? get(1) : NULL;
		put(was);
		return TRUE;
	}
	}
	if (!to) { if (RtxTrace()) RtxLog("winhttp: option %u is not known", o); return fail(ERROR_WINHTTP_INVALID_OPTION); }
	char *was = *to;
	*to = p ? utf8(p, (int)n) : NULL;
	put(was);
	return TRUE;
}
static BOOL value(void *out, DWORD *n, const void *p, DWORD size)
{
	if (!n) return fail(ERROR_INVALID_PARAMETER);
	if (!out || *n < size) { *n = size; return fail(ERROR_INSUFFICIENT_BUFFER); }
	memcpy(out, p, size);
	*n = size;
	return TRUE;
}
EXPORT WINBOOL WINAPI WinHttpQueryOption(HINTERNET x, DWORD o, LPVOID out, LPDWORD n)
{
	struct handle *h = is(x, 0);
	if (!h) return FALSE;
	DWORD v;
	switch (o) {
	case WINHTTP_OPTION_CONNECT_TIMEOUT: return value(out, n, &h->connect_ms, 4);
	case WINHTTP_OPTION_RECEIVE_TIMEOUT: case WINHTTP_OPTION_RECEIVE_RESPONSE_TIMEOUT: return value(out, n, &h->receive_ms, 4);
	case WINHTTP_OPTION_REDIRECT_POLICY: return value(out, n, &h->redirect, 4);
	case WINHTTP_OPTION_SECURITY_FLAGS: v = h->security | (h->secure ? SECURITY_FLAG_SECURE | SECURITY_FLAG_STRENGTH_STRONG : 0); return value(out, n, &v, 4);
	case WINHTTP_OPTION_CONTEXT_VALUE: return value(out, n, &h->ctx, sizeof h->ctx);
	case WINHTTP_OPTION_HANDLE_TYPE: v = h->kind == SESSION ? WINHTTP_HANDLE_TYPE_SESSION : h->kind == CONNECTION ? WINHTTP_HANDLE_TYPE_CONNECT : WINHTTP_HANDLE_TYPE_REQUEST; return value(out, n, &v, 4);
	case WINHTTP_OPTION_PARENT_HANDLE: { HINTERNET u = h->up; return value(out, n, &u, sizeof u); }
	case WINHTTP_OPTION_URL: {
		char u[4096];
		if (h->kind != REQUEST || !h->sent) return fail(ERROR_WINHTTP_INCORRECT_HANDLE_STATE);
		int k = UNIX("rx_http_url", h->id, P(u), sizeof u);
		return n ? wide_out(u, k > 0 ? min((SIZE_T)k, sizeof u - 1) : 0, out, n, 1) : fail(ERROR_INVALID_PARAMETER);
	}
	}
	if (RtxTrace()) RtxLog("winhttp: option %u is not known", o);
	return fail(ERROR_WINHTTP_INVALID_OPTION);
}
EXPORT WINBOOL WINAPI WinHttpSetCredentials(HINTERNET r, DWORD target, DWORD scheme, LPCWSTR user, LPCWSTR pass, LPVOID z)
{
	struct handle *h = is(r, REQUEST);
	(void)z;
	if (!h) return FALSE;
	if (target != WINHTTP_AUTH_TARGET_SERVER || scheme != WINHTTP_AUTH_SCHEME_BASIC || !user) return fail(ERROR_NOT_SUPPORTED);
	put(h->user); put(h->pass);
	h->user = utf8(user, -1);
	h->pass = utf8(pass ? pass : L"", -1);
	return TRUE;
}
EXPORT WINBOOL WINAPI WinHttpQueryAuthSchemes(HINTERNET r, LPDWORD all, LPDWORD first, LPDWORD target)
{
	struct handle *h = is(r, REQUEST);
	SIZE_T n;
	if (!h) return FALSE;
	const char *v = h->raw ? find(h->raw, "WWW-Authenticate", 0, &n) : NULL;
	if (!v) return fail(ERROR_INVALID_OPERATION);
	DWORD s = lower(*v) == 'b' ? WINHTTP_AUTH_SCHEME_BASIC : lower(*v) == 'd' ? WINHTTP_AUTH_SCHEME_DIGEST : lower(*v) == 'n' ? n > 2 && lower(v[1]) == 't' ? WINHTTP_AUTH_SCHEME_NTLM : WINHTTP_AUTH_SCHEME_NEGOTIATE : 0;
	*all = *first = s;
	*target = WINHTTP_AUTH_TARGET_SERVER;
	return TRUE;
}

/* ---- proxies: what the environment says is libcurl's to find ------------------------------------------------- */

EXPORT WINBOOL WINAPI WinHttpGetIEProxyConfigForCurrentUser(WINHTTP_CURRENT_USER_IE_PROXY_CONFIG *o)
{
	if (!o) return fail(ERROR_INVALID_PARAMETER);
	*o = (WINHTTP_CURRENT_USER_IE_PROXY_CONFIG){ 0 };
	return TRUE;
}
EXPORT WINBOOL WINAPI WinHttpGetDefaultProxyConfiguration(WINHTTP_PROXY_INFO *o)
{
	if (!o) return fail(ERROR_INVALID_PARAMETER);
	*o = (WINHTTP_PROXY_INFO){ .dwAccessType = WINHTTP_ACCESS_TYPE_NO_PROXY };
	return TRUE;
}
EXPORT WINBOOL WINAPI WinHttpGetProxyForUrl(HINTERNET h, LPCWSTR u, WINHTTP_AUTOPROXY_OPTIONS *o, WINHTTP_PROXY_INFO *i) { (void)h; (void)u; (void)o; (void)i; return fail(ERROR_WINHTTP_AUTODETECTION_FAILED); }
EXPORT WINBOOL WINAPI WinHttpDetectAutoProxyConfigUrl(DWORD f, LPWSTR *u) { (void)f; if (u) *u = NULL; return fail(ERROR_WINHTTP_AUTODETECTION_FAILED); }

/* ---- URLs -------------------------------------------------------------------------------------------------------- */

struct part { const WCHAR *s; DWORD n; };
static BOOL part_out(LPWSTR *to, DWORD *n, struct part p, BOOL *small_)
{
	if (*to) {
		if (*n <= p.n) { *n = p.n + 1; *small_ = TRUE; return FALSE; }
		memcpy(*to, p.s, p.n * 2);
		(*to)[p.n] = 0;
		*n = p.n;
	} else if (*n) { *to = (LPWSTR)p.s; *n = p.n; }
	return TRUE;
}
EXPORT WINBOOL WINAPI WinHttpCrackUrl(LPCWSTR url, DWORD len, DWORD flags, LPURL_COMPONENTS c)
{
	if (!url || !c || c->dwStructSize != sizeof *c) return fail(ERROR_INVALID_PARAMETER);
	(void)flags;
	const WCHAR *e = url + (len ? len : wcslen(url)), *p = url, *a, *h, *q;
	struct part scheme, user = { url, 0 }, pass = { url, 0 }, host, path, extra;
	while (p < e && *p != ':') p++;
	if (e - p < 3 || p[1] != '/' || p[2] != '/') return fail(ERROR_WINHTTP_UNRECOGNIZED_SCHEME);
	scheme = (struct part){ url, (DWORD)(p - url) };
	BOOL s = scheme.n == 5 && !_wcsnicmp(url, L"https", 5);
	if (!s && !(scheme.n == 4 && !_wcsnicmp(url, L"http", 4))) return fail(ERROR_WINHTTP_UNRECOGNIZED_SCHEME);
	h = p + 3;
	for (a = h; a < e && *a != '/' && *a != '?' && *a != '#'; ) a++;
	for (q = a; q > h && q[-1] != '@'; ) q--;
	if (q > h) {
		const WCHAR *k = h;
		while (k < q - 1 && *k != ':') k++;
		user = (struct part){ h, (DWORD)(k - h) };
		if (k < q - 1) pass = (struct part){ k + 1, (DWORD)(q - 1 - (k + 1)) };
		h = q;
	}
	const WCHAR *he = a, *k = a;
	while (k > h && k[-1] >= '0' && k[-1] <= '9') k--;
	DWORD port = s ? 443 : 80;
	if (k > h && k[-1] == ':') { he = k - 1; if (k < a) port = 0; for (; k < a; k++) if ((port = port * 10 + (*k - '0')) > 65535) return fail(ERROR_WINHTTP_INVALID_URL); }
	if (he == h) return fail(ERROR_WINHTTP_INVALID_URL);
	host = (struct part){ h, (DWORD)(he - h) };
	for (q = a; q < e && *q != '?' && *q != '#'; ) q++;
	path = (struct part){ a, (DWORD)(q - a) };
	extra = (struct part){ q, (DWORD)(e - q) };
	/* nobody asks for what follows the path by itself: it is part of it */
	if (!c->lpszExtraInfo && !c->dwExtraInfoLength) path.n += extra.n;
	BOOL low = FALSE;
	c->nScheme = s ? INTERNET_SCHEME_HTTPS : INTERNET_SCHEME_HTTP;
	c->nPort = (INTERNET_PORT)port;
	part_out(&c->lpszScheme, &c->dwSchemeLength, scheme, &low);
	part_out(&c->lpszHostName, &c->dwHostNameLength, host, &low);
	part_out(&c->lpszUserName, &c->dwUserNameLength, user, &low);
	part_out(&c->lpszPassword, &c->dwPasswordLength, pass, &low);
	part_out(&c->lpszUrlPath, &c->dwUrlPathLength, path, &low);
	part_out(&c->lpszExtraInfo, &c->dwExtraInfoLength, extra, &low);
	return low ? fail(ERROR_INSUFFICIENT_BUFFER) : TRUE;
}
EXPORT WINBOOL WINAPI WinHttpCreateUrl(LPURL_COMPONENTS c, DWORD flags, LPWSTR out, LPDWORD n)
{
	(void)flags;
	if (!c || !n || c->dwStructSize != sizeof *c || !c->lpszHostName) return fail(ERROR_INVALID_PARAMETER);
	BOOL s = c->nScheme == INTERNET_SCHEME_HTTPS || (c->lpszScheme && !_wcsnicmp(c->lpszScheme, L"https", 5));
	char port[16] = "";
	if (c->nPort && c->nPort != (s ? 443 : 80)) _snprintf(port, sizeof port, ":%u", c->nPort);
	WCHAR wport[16];
	int np = 0;
	for (; port[np]; np++) wport[np] = (WCHAR)port[np];
#define LEN(p, l) (p ? l ? l : (DWORD)wcslen(p) : 0)
	struct part v[] = { { s ? L"https://" : L"http://", s ? 8 : 7 }, { c->lpszUserName, LEN(c->lpszUserName, c->dwUserNameLength) }, { L":", 0 }, { c->lpszPassword, LEN(c->lpszPassword, c->dwPasswordLength) }, { L"@", 0 },
		{ c->lpszHostName, LEN(c->lpszHostName, c->dwHostNameLength) }, { wport, (DWORD)np }, { c->lpszUrlPath, LEN(c->lpszUrlPath, c->dwUrlPathLength) }, { c->lpszExtraInfo, LEN(c->lpszExtraInfo, c->dwExtraInfoLength) } };
	if (v[1].n) { v[4].n = 1; v[2].n = v[3].n != 0; }
	DWORD all = 0;
	for (int i = 0; i < (int)COUNT(v); i++) all += v[i].n;
	if (!out || *n <= all) { *n = all + 1; return fail(ERROR_INSUFFICIENT_BUFFER); }
	for (int i = 0; i < (int)COUNT(v); i++) { if (v[i].n) memcpy(out, v[i].s, v[i].n * 2); out += v[i].n; }
	*out = 0;
	*n = all;
	return TRUE;
}
DLL_MAIN
