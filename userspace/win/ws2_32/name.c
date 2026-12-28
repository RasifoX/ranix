/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * name.c: names and addresses. Numbers are handled here; names go to the
 * resolver of the system (unix/win_net.c), so /etc/hosts and the rest count.
 */
#include "ws2.h"

typedef struct { int family; BYTE addr[16]; ULONG scope; } RXADDR;      /* family: AF_* of Windows */
static int (RX_SYSV *u_lookup)(const char *, int, RXADDR *, int, char *, int);
static int (RX_SYSV *u_reverse)(const RXADDR *, char *, int);
static int (RX_SYSV *u_service)(const char *, int, const char *, char *, int);

static BOOL unixside(void)
{
	if (!u_lookup) {
		void *l = RtxUnixOpen("win_net.so");
		if (!l) return FALSE;
		u_reverse = RtxUnixSym(l, "rx_reverse");
		u_service = RtxUnixSym(l, "rx_service");
		u_lookup = RtxUnixSym(l, "rx_lookup");
	}
	return u_lookup != NULL;
}

/* ---- text ------------------------------------------------------------------------------------------ */

/* dotted numbers as inet_addr takes them: 1 to 4 parts, decimal, octal or hexadecimal */
static const char *ipv4_parse(const char *s, ULONG *out, BOOL strict)
{
	ULONG64 part[4];
	int n = 0;
	for (;;) {
		ULONG64 v = 0;
		int base = 10;
		const char *b;
		if (!strict && *s == '0') { base = 8; if ((s[1] | 32) == 'x') { base = 16; s += 2; } }
		for (b = s; ; s++) {
			int d = *s >= '0' && *s <= '9' ? *s - '0' : (*s | 32) >= 'a' && (*s | 32) <= 'f' ? (*s | 32) - 'a' + 10 : 99;
			if (d >= base) break;
			v = v * base + d;
			if (v > 0xffffffff) return NULL;
		}
		if (s == b || (strict && s - b > 3)) return NULL;
		part[n++] = v;
		if (*s != '.' || n == 4) break;
		s++;
	}
	if (strict && n != 4) return NULL;
	ULONG r = 0;
	for (int i = 0; i < n - 1; i++) { if (part[i] > 255) return NULL; r |= (ULONG)part[i] << (24 - 8 * i); }
	if (part[n - 1] >> (8 * (5 - n))) return NULL;
	*out = __builtin_bswap32(r | (ULONG)part[n - 1]);
	return s;
}

static const char *ipv6_parse(const char *s, BYTE *out)
{
	WORD w[8] = { 0 };
	int n = 0, gap = -1;
	if (s[0] == ':') { if (s[1] != ':') return NULL; s += 2; gap = 0; }
	while (n < 8) {
		ULONG v = 0, v4;
		const char *b = s, *e;
		for (; ; s++) {
			int d = *s >= '0' && *s <= '9' ? *s - '0' : (*s | 32) >= 'a' && (*s | 32) <= 'f' ? (*s | 32) - 'a' + 10 : 99;
			if (d > 15) break;
			v = v * 16 + d;
			if (s - b > 3) return NULL;
		}
		if (s == b) { if (gap == n) break; return NULL; }
		if (*s == '.' && n <= 6 && (e = ipv4_parse(b, &v4, TRUE))) {
			memcpy(&w[n], &v4, 4);
			n += 2;
			s = e;
			break;
		}
		w[n++] = __builtin_bswap16(v);
		if (*s != ':' || n == 8) break;
		s++;
		if (*s == ':') { if (gap >= 0) return NULL; gap = n; s++; }
	}
	if (gap < 0 ? n != 8 : n > 7) return NULL;
	if (gap >= 0) { memmove(w + 8 - (n - gap), w + gap, (n - gap) * 2); memset(w + gap, 0, (8 - n) * 2); }
	memcpy(out, w, 16);
	return s;
}

static int ipv4_text(const BYTE *a, char *t, int max) { return _snprintf(t, max, "%u.%u.%u.%u", a[0], a[1], a[2], a[3]); }
static int ipv6_text(const BYTE *a, char *t, int max)
{
	WORD w[8];
	int best = -1, len = 1, n = 0;
	for (int i = 0; i < 8; i++) w[i] = a[2 * i] << 8 | a[2 * i + 1];
	for (int i = 0; i < 8; i++) { int j = i; while (j < 8 && !w[j]) j++; if (j - i > len) { best = i; len = j - i; } if (j > i) i = j; }
	BOOL v4 = best == 0 && ((len == 5 && w[5] == 0xffff) || (len == 6 && w[6]));
	for (int i = 0; i < 8; ) {
		if (i == best) { n += _snprintf(t + n, max - n, i ? ":" : "::"); i += len; continue; }
		if (v4 && i == 6) { n += ipv4_text(a + 12, t + n, max - n); break; }
		n += _snprintf(t + n, max - n, "%x%s", w[i], i < 7 ? ":" : "");
		i++;
	}
	return n;
}

EXPORT unsigned long WSAAPI inet_addr(const char *s) { ULONG v; const char *e; if (!s) return INADDR_NONE; if (!*s || (*s == ' ' && !s[1])) return 0; e = ipv4_parse(s, &v, FALSE); return e && (!*e || *e == ' ') ? v : INADDR_NONE; }

EXPORT PCSTR WSAAPI inet_ntop(INT family, LPCVOID a, LPSTR out, size_t max)
{
	char t[64];
	int n = family == AF_INET ? ipv4_text(a, t, sizeof t) : family == AF_INET6 ? ipv6_text(a, t, sizeof t) : -1;
	if (n < 0) { SetLastError(WSAEAFNOSUPPORT); return NULL; }
	if ((size_t)n >= max || !out) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
	memcpy(out, t, n + 1);
	return out;
}
EXPORT PCWSTR WSAAPI InetNtopW(INT family, LPCVOID a, LPWSTR out, size_t max)
{
	char t[64];
	if (!inet_ntop(family, a, t, sizeof t)) return NULL;
	if (strlen(t) >= max || !out) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
	for (int i = 0; (out[i] = (BYTE)t[i]); i++) ;
	return out;
}
EXPORT INT WSAAPI inet_pton(INT family, PCSTR s, PVOID out)
{
	const char *e;
	BYTE a[16];
	if (family != AF_INET && family != AF_INET6) return no(WSAEAFNOSUPPORT);
	if (!s || !out) return no(WSAEFAULT);
	e = family == AF_INET ? ipv4_parse(s, (void *)a, TRUE) : ipv6_parse(s, a);
	if (!e || *e) return 0;
	memcpy(out, a, family == AF_INET ? 4 : 16);
	return 1;
}
static BOOL narrow(LPCWSTR w, char *a, int max) { return w && WideCharToMultiByte(CP_UTF8, 0, w, -1, a, max, NULL, NULL) > 0; }
EXPORT INT WSAAPI InetPtonW(INT family, PCWSTR s, PVOID out) { char t[80]; if (!narrow(s, t, sizeof t)) return 0; return inet_pton(family, t, out); }

/* "1.2.3.4:80", "[::1%2]:80" */
EXPORT INT WSAAPI WSAStringToAddressA(LPSTR s, INT family, LPWSAPROTOCOL_INFOA i, LPSOCKADDR a, LPINT n)
{
	struct sockaddr_in6 t = { 0 };
	const char *e = NULL;
	BOOL br = *s == '[';
	int need = family == AF_INET ? sizeof(struct sockaddr_in) : sizeof t;
	(void)i;
	if (family == AF_INET) e = ipv4_parse(s, &((struct sockaddr_in *)&t)->sin_addr.s_addr, FALSE);
	else if (family == AF_INET6) {
		e = ipv6_parse(s + br, (void *)&t.sin6_addr);
		if (e && *e == '%') for (e++; *e >= '0' && *e <= '9'; e++) t.sin6_scope_id = t.sin6_scope_id * 10 + *e - '0';
		if (e && br) e = *e == ']' ? e + 1 : NULL;
	} else return no(WSAEAFNOSUPPORT);
	t.sin6_family = family;
	if (e && *e == ':' && (br || family == AF_INET)) { ULONG p = 0; for (e++; *e >= '0' && *e <= '9'; e++) p = p * 10 + *e - '0'; if (p > 65535) e = NULL; t.sin6_port = htons(p); }
	if (!e || *e) return no(WSAEINVAL);
	if (*n < need) { *n = need; return no(WSAEFAULT); }
	memcpy(a, &t, need);
	*n = need;
	return 0;
}
EXPORT INT WSAAPI WSAStringToAddressW(LPWSTR s, INT family, LPWSAPROTOCOL_INFOW i, LPSOCKADDR a, LPINT n) { char t[128]; (void)i; if (!narrow(s, t, sizeof t)) return no(WSAEINVAL); return WSAStringToAddressA(t, family, NULL, a, n); }

static int addr_text(const struct sockaddr *a, DWORD len, char *t, int max)
{
	const struct sockaddr_in *v4 = (const void *)a;
	const struct sockaddr_in6 *v6 = (const void *)a;
	int n = 0;
	if (!a || len < sizeof *v4) return -1;
	if (a->sa_family == AF_INET) { n = ipv4_text((void *)&v4->sin_addr, t, max); if (v4->sin_port) n += _snprintf(t + n, max - n, ":%u", ntohs(v4->sin_port)); return n; }
	if (a->sa_family != AF_INET6 || len < sizeof *v6) return -1;
	if (v6->sin6_port) t[n++] = '[';
	n += ipv6_text((void *)&v6->sin6_addr, t + n, max - n);
	if (v6->sin6_scope_id) n += _snprintf(t + n, max - n, "%%%u", v6->sin6_scope_id);
	if (v6->sin6_port) n += _snprintf(t + n, max - n, "]:%u", ntohs(v6->sin6_port));
	return n;
}
EXPORT INT WSAAPI WSAAddressToStringA(LPSOCKADDR a, DWORD len, LPWSAPROTOCOL_INFOA i, LPSTR out, LPDWORD max)
{
	char t[96];
	int n = addr_text(a, len, t, sizeof t);
	(void)i;
	if (n < 0) return no(WSAEINVAL);
	DWORD room = *max;
	*max = n + 1;
	if (room < (DWORD)n + 1) return no(WSAEFAULT);
	memcpy(out, t, n + 1);
	return 0;
}
EXPORT INT WSAAPI WSAAddressToStringW(LPSOCKADDR a, DWORD len, LPWSAPROTOCOL_INFOW i, LPWSTR out, LPDWORD max)
{
	char t[96];
	int n = addr_text(a, len, t, sizeof t);
	(void)i;
	if (n < 0) return no(WSAEINVAL);
	DWORD room = *max;
	*max = n + 1;
	if (room < (DWORD)n + 1) return no(WSAEFAULT);
	for (int j = 0; j <= n; j++) out[j] = (BYTE)t[j];
	return 0;
}

/* ---- this machine ------------------------------------------------------------------------------------- */

EXPORT int WSAAPI gethostname(char *out, int max)
{
	struct { char f[6][65]; } u;
	if (!started()) return SOCKET_ERROR;
	if (!out || max < 1) return no(WSAEFAULT);
	lx(LX_uname, &u);
	int n = strlen(u.f[1]);
	if (n >= max) return no(WSAEFAULT);
	memcpy(out, u.f[1], n + 1);
	return 0;
}
EXPORT int WSAAPI GetHostNameW(PWSTR out, int max) { char t[65]; if (gethostname(t, sizeof t)) return SOCKET_ERROR; return MultiByteToWideChar(CP_UTF8, 0, t, -1, out, max) ? 0 : no(WSAEFAULT); }

/* ---- name to address ------------------------------------------------------------------------------------ */

static BOOL is_localhost(const char *n) { int l = strlen(n); return !_stricmp(n, "localhost") || (l > 10 && !_stricmp(n + l - 10, ".localhost")); }

/* addresses of a name; numbers and localhost are known here. A WSAE* or 0, *n = how many */
static int lookup(const char *node, int family, BOOL numeric, RXADDR *a, int max, char *canon, int cmax, int *n)
{
	const char *e;
	ULONG v4;
	*n = 0;
	memset(a, 0, sizeof *a);
	_snprintf(canon, cmax, "%s", node);
	canon[cmax - 1] = 0;
	if ((e = ipv4_parse(node, &v4, FALSE)) && !*e) {
		if (family == AF_INET6) return WSAHOST_NOT_FOUND;
		a->family = AF_INET;
		memcpy(a->addr, &v4, 4);
		*n = 1;
		return 0;
	}
	BOOL br = *node == '[';
	if ((e = ipv6_parse(node + br, a->addr))) {
		if (*e == '%') for (e++; *e >= '0' && *e <= '9'; e++) a->scope = a->scope * 10 + *e - '0';
		if (br && *e == ']') e++;
		if (!*e) { if (family == AF_INET) return WSAHOST_NOT_FOUND; a->family = AF_INET6; *n = 1; return 0; }
	}
	if (numeric) return WSAHOST_NOT_FOUND;
	if (is_localhost(node)) {
		static const RXADDR six = { AF_INET6, { [15] = 1 }, 0 }, four = { AF_INET, { 127, 0, 0, 1 }, 0 };
		if (family != AF_INET) a[(*n)++] = six;
		if (family != AF_INET6) a[(*n)++] = four;
		return 0;
	}
	if (!unixside()) return WSANO_RECOVERY;
	int r = u_lookup(node, family, a, max, canon, cmax);
	if (r < 0) return r == -2 ? WSATRY_AGAIN : r == -3 ? WSANO_DATA : WSAHOST_NOT_FOUND;
	*n = r;
	return r ? 0 : WSAHOST_NOT_FOUND;
}

static int port_of(const char *service, const char *proto, BOOL numeric)
{
	ULONG v = 0;
	const char *p = service;
	char real[8];
	if (!service || !*service) return 0;
	for (; *p >= '0' && *p <= '9'; p++) v = v * 10 + *p - '0';
	if (!*p) return v < 65536 ? (int)v : -1;
	static const struct { const char *n; int p; } known[] = { { "http", 80 }, { "https", 443 }, { "ftp", 21 }, { "ssh", 22 }, { "smtp", 25 }, { "domain", 53 }, { "pop3", 110 }, { "ntp", 123 }, { "imap", 143 } };
	if (numeric) return -1;
	for (ULONG i = 0; i < COUNT(known); i++) if (!_stricmp(service, known[i].n)) return known[i].p;
	return unixside() ? u_service(service, 0, proto, real, sizeof real) : -1;
}

/* one block for each: the address and the name lie behind the ADDRINFO, which has one layout for both alphabets */
static int info(const char *node, const char *service, const ADDRINFOA *hint, void **out, BOOL wide)
{
	RXADDR a[32];
	char canon[256];
	int n = 0, port, e, family = hint ? hint->ai_family : AF_UNSPEC, flags = hint ? hint->ai_flags : 0, type = hint ? hint->ai_socktype : 0, proto = hint ? hint->ai_protocol : 0;
	*out = NULL;
	if (!started()) return WSANOTINITIALISED;
	if ((!node || !*node) && (!service || !*service) && !node) return WSAHOST_NOT_FOUND;
	if (family != AF_UNSPEC && family != AF_INET && family != AF_INET6) return WSAEAFNOSUPPORT;
	if (flags & AI_CANONNAME && !node) return WSAEINVAL;
	if (type && type != SOCK_STREAM && type != SOCK_DGRAM && type != SOCK_RAW) return WSAESOCKTNOSUPPORT;
	port = port_of(service, type == SOCK_DGRAM || proto == IPPROTO_UDP ? "udp" : "tcp", flags & AI_NUMERICSERV);
	if (port < 0) return WSATYPE_NOT_FOUND;
	if (!node) {
		memset(a, 0, sizeof a[0] * 2);
		if (family != AF_INET) { a[n].family = AF_INET6; if (!(flags & AI_PASSIVE)) a[n].addr[15] = 1; n++; }
		if (family != AF_INET6) { a[n].family = AF_INET; if (!(flags & AI_PASSIVE)) { a[n].addr[0] = 127; a[n].addr[3] = 1; } n++; }
		canon[0] = 0;
	} else {
		if (!*node) { gethostname(canon, sizeof canon); node = canon; }
		char name[256];
		_snprintf(name, sizeof name, "%s", node);
		name[255] = 0;
		if ((e = lookup(name, family, flags & AI_NUMERICHOST, a, 32, canon, sizeof canon, &n))) return e;
	}
	ADDRINFOA **t = (ADDRINFOA **)out;
	for (int i = 0; i < n; i++) {
		int len = a[i].family == AF_INET6 ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in), clen = 0;
		if (!i && flags & AI_CANONNAME) clen = wide ? MultiByteToWideChar(CP_UTF8, 0, canon, -1, NULL, 0) * 2 : (int)strlen(canon) + 1;
		ADDRINFOA *p = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *p + sizeof(struct sockaddr_in6) + 4 + clen);
		if (!p) { if (*out) freeaddrinfo(*out); *out = NULL; return WSA_NOT_ENOUGH_MEMORY; }
		struct sockaddr_in6 *s = (void *)(p + 1);
		p->ai_flags = flags & AI_CANONNAME;
		p->ai_family = a[i].family;
		p->ai_socktype = type;
		p->ai_protocol = proto;
		p->ai_addrlen = len;
		p->ai_addr = (void *)s;
		s->sin6_family = a[i].family;
		s->sin6_port = htons(port);
		if (a[i].family == AF_INET6) { memcpy(&s->sin6_addr, a[i].addr, 16); s->sin6_scope_id = a[i].scope; }
		else memcpy(&((struct sockaddr_in *)s)->sin_addr, a[i].addr, 4);
		if (clen) {
			p->ai_canonname = (char *)(s + 1) + 4;
			if (wide) MultiByteToWideChar(CP_UTF8, 0, canon, -1, (WCHAR *)p->ai_canonname, clen / 2); else memcpy(p->ai_canonname, canon, clen);
		}
		*t = p;
		t = &p->ai_next;
	}
	return 0;
}
EXPORT INT WSAAPI getaddrinfo(PCSTR node, PCSTR service, const ADDRINFOA *hint, PADDRINFOA *out) { int e = info(node, service, hint, (void **)out, FALSE); if (e) SetLastError(e); return e; }
EXPORT INT WSAAPI GetAddrInfoW(PCWSTR node, PCWSTR service, const ADDRINFOW *hint, PADDRINFOW *out)
{
	char n[256], s[64];
	if ((node && !narrow(node, n, sizeof n)) || (service && !narrow(service, s, sizeof s))) return no(WSAHOST_NOT_FOUND), WSAHOST_NOT_FOUND;
	int e = info(node ? n : NULL, service ? s : NULL, (const void *)hint, (void **)out, TRUE);
	if (e) SetLastError(e);
	return e;
}
EXPORT void WSAAPI freeaddrinfo(PADDRINFOA p) { while (p) { PADDRINFOA n = p->ai_next; HeapFree(GetProcessHeap(), 0, p); p = n; } }
EXPORT void WSAAPI FreeAddrInfoW(PADDRINFOW p) { freeaddrinfo((void *)p); }

/* ---- address to name ------------------------------------------------------------------------------------- */

static int names(const SOCKADDR *a, socklen_t len, char *host, DWORD nh, char *serv, DWORD ns, int flags)
{
	RXADDR x = { 0 };
	const struct sockaddr_in *v4 = (const void *)a;
	const struct sockaddr_in6 *v6 = (const void *)a;
	char t[256];
	int port;
	if (!started()) return WSANOTINITIALISED;
	if (!a || len < (int)sizeof *v4) return WSAEFAULT;
	x.family = a->sa_family;
	if (x.family == AF_INET) { memcpy(x.addr, &v4->sin_addr, 4); port = ntohs(v4->sin_port); }
	else if (x.family == AF_INET6 && len >= (int)sizeof *v6) { memcpy(x.addr, &v6->sin6_addr, 16); x.scope = v6->sin6_scope_id; port = ntohs(v6->sin6_port); }
	else return WSAEAFNOSUPPORT;
	if (host && nh) {
		int n = -1;
		if (!(flags & NI_NUMERICHOST) && unixside()) n = u_reverse(&x, t, sizeof t);
		if (n < 0) {
			if (flags & NI_NAMEREQD) return WSAHOST_NOT_FOUND;
			n = x.family == AF_INET ? ipv4_text(x.addr, t, sizeof t) : ipv6_text(x.addr, t, sizeof t);
			if (x.family == AF_INET6 && x.scope) n += _snprintf(t + n, sizeof t - n, "%%%u", x.scope);
		}
		n = strlen(t);
		if ((DWORD)n >= nh) return ERROR_INSUFFICIENT_BUFFER;
		memcpy(host, t, n + 1);
	}
	if (serv && ns) {
		if (flags & NI_NUMERICSERV || !unixside() || u_service(NULL, port, flags & NI_DGRAM ? "udp" : "tcp", t, sizeof t) < 0) _snprintf(t, sizeof t, "%d", port);
		if (strlen(t) >= ns) return ERROR_INSUFFICIENT_BUFFER;
		memcpy(serv, t, strlen(t) + 1);
	}
	return 0;
}
EXPORT INT WSAAPI getnameinfo(const SOCKADDR *a, socklen_t len, PCHAR host, DWORD nh, PCHAR serv, DWORD ns, INT flags) { int e = names(a, len, host, nh, serv, ns, flags); if (e) SetLastError(e); return e; }
EXPORT INT WSAAPI GetNameInfoW(const SOCKADDR *a, socklen_t len, PWCHAR host, DWORD nh, PWCHAR serv, DWORD ns, INT flags)
{
	char h[256], s[64];
	int e = names(a, len, host ? h : NULL, sizeof h, serv ? s : NULL, sizeof s, flags);
	if (!e && host && nh && !MultiByteToWideChar(CP_UTF8, 0, h, -1, host, nh)) e = ERROR_INSUFFICIENT_BUFFER;
	if (!e && serv && ns && !MultiByteToWideChar(CP_UTF8, 0, s, -1, serv, ns)) e = ERROR_INSUFFICIENT_BUFFER;
	if (e) SetLastError(e);
	return e;
}

/* ---- the old functions: their answer lies in the thread until the next call --------------------------------- */

struct old { HOSTENT h; SERVENT s; PROTOENT p; char *none[1], *list[33]; BYTE addr[32][16]; char name[256], proto[8], ip[16]; };
static DWORD slot = TLS_OUT_OF_INDEXES;
static struct old *old(void)
{
	static LONG once;
	if (slot == TLS_OUT_OF_INDEXES && !InterlockedExchange(&once, 1)) slot = TlsAlloc();
	while (slot == TLS_OUT_OF_INDEXES) Sleep(0);
	struct old *o = TlsGetValue(slot);
	if (!o) { o = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *o); TlsSetValue(slot, o); }
	return o;
}
EXPORT char *WSAAPI inet_ntoa(struct in_addr a) { struct old *o = old(); if (!o) return NULL; ipv4_text((void *)&a, o->ip, sizeof o->ip); return o->ip; }
static HOSTENT *hostent_of(struct old *o, const RXADDR *a, int n, int family)
{
	int k = 0;
	for (int i = 0; i < n && k < 32; i++) if (a[i].family == family) { memcpy(o->addr[k], a[i].addr, 16); o->list[k] = (char *)o->addr[k]; k++; }
	o->list[k] = NULL;
	o->h = (HOSTENT){ o->name, o->none, family, family == AF_INET ? 4 : 16, o->list };
	if (!k) { SetLastError(WSANO_DATA); return NULL; }
	return &o->h;
}
EXPORT struct hostent *WSAAPI gethostbyname(const char *name)
{
	struct old *o = old();
	RXADDR a[32];
	char self[65];
	int n, e;
	if (!started() || !o) return NULL;
	if (!name || !*name) { gethostname(self, sizeof self); name = self; }
	if ((e = lookup(name, AF_INET, FALSE, a, 32, o->name, sizeof o->name, &n))) { SetLastError(e); return NULL; }
	return hostent_of(o, a, n, AF_INET);
}
EXPORT struct hostent *WSAAPI gethostbyaddr(const char *p, int len, int family)
{
	struct old *o = old();
	RXADDR a = { family, { 0 }, 0 };
	if (!started() || !o) return NULL;
	if (!p || len != (family == AF_INET ? 4 : 16)) { SetLastError(WSAEFAULT); return NULL; }
	memcpy(a.addr, p, len);
	if (!unixside() || u_reverse(&a, o->name, sizeof o->name) < 0) { SetLastError(WSAHOST_NOT_FOUND); return NULL; }
	return hostent_of(o, &a, 1, family);
}
static SERVENT *servent_of(struct old *o, int port, const char *proto)
{
	_snprintf(o->proto, sizeof o->proto, "%s", proto ? proto : "tcp");
	o->s = (SERVENT){ .s_name = o->name, .s_aliases = o->none, .s_port = htons(port), .s_proto = o->proto };
	return &o->s;
}
EXPORT struct servent *WSAAPI getservbyname(const char *name, const char *proto)
{
	struct old *o = old();
	int p;
	if (!started() || !o) return NULL;
	if (!name || (p = port_of(name, proto ? proto : "tcp", FALSE)) <= 0) { SetLastError(WSANO_DATA); return NULL; }
	_snprintf(o->name, sizeof o->name, "%s", name);
	return servent_of(o, p, proto);
}
EXPORT struct servent *WSAAPI getservbyport(int port, const char *proto)
{
	struct old *o = old();
	if (!started() || !o) return NULL;
	if (!unixside() || u_service(NULL, ntohs(port), proto ? proto : "tcp", o->name, sizeof o->name) < 0) { SetLastError(WSANO_DATA); return NULL; }
	return servent_of(o, ntohs(port), proto);
}
static const struct { const char *n; short p; } protos[] = { { "ip", 0 }, { "icmp", 1 }, { "tcp", 6 }, { "udp", 17 }, { "ipv6", 41 }, { "ipv6-icmp", 58 } };
static struct protoent *protoent_of(int i)
{
	struct old *o = old();
	if (!started() || !o) return NULL;
	if (i >= (int)COUNT(protos)) { SetLastError(WSANO_DATA); return NULL; }
	_snprintf(o->name, sizeof o->name, "%s", protos[i].n);
	o->p = (PROTOENT){ o->name, o->none, protos[i].p };
	return &o->p;
}
EXPORT struct protoent *WSAAPI getprotobyname(const char *n) { int i = 0; while (n && i < (int)COUNT(protos) && _stricmp(n, protos[i].n)) i++; return protoent_of(n ? i : 99); }
EXPORT struct protoent *WSAAPI getprotobynumber(int p) { int i = 0; while (i < (int)COUNT(protos) && p != protos[i].p) i++; return protoent_of(i); }
