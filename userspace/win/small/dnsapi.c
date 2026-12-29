/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * dnsapi.dll: addresses of names, from the resolver of the system (other kinds of records are not
 * asked for), and the services of the local network: DnsServiceBrowse and DnsServiceResolve ask by
 * multicast (RFC 6762, 6763). They ask from a port of their own, so the answers come straight back
 * and a responder of the system keeps its port 5353. Announcing a service is not here: the
 * functions for it are missing, and programs that look for them see that.
 */
#include <winsock2.h>
#include <ws2tcpip.h>
#include "small.h"
/* by our own hand: headers differ in what an address list is */
#define DnsQuery_A header_DnsQuery_A
#define DnsQuery_W header_DnsQuery_W
#define DnsQuery_UTF8 header_DnsQuery_UTF8
#include <windns.h>
#undef DnsQuery_A
#undef DnsQuery_W
#undef DnsQuery_UTF8
#ifndef DNS_REQUEST_PENDING
#define DNS_REQUEST_PENDING 9506L
#endif
#include <iphlpapi.h>

NTDLL LONG64 NTAPI RtxUnixCall(const char *, const char *, const LONG64 *, ULONG);
typedef struct { int family; BYTE addr[16]; ULONG scope; } RXADDR;

static void *get(SIZE_T n) { return HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n); }
static void put(void *p) { if (p) HeapFree(GetProcessHeap(), 0, p); }

/* ---- addresses of a name ------------------------------------------------------------------------ */

/* a record is one piece of memory, what it points to behind it */
static DNS_STATUS lookup(const char *name, const void *shown, int bytes, WORD type, PDNS_RECORD *out)
{
	RXADDR a[32];
	char canon[256];
	*out = NULL;
	if (type != DNS_TYPE_A && type != DNS_TYPE_AAAA) return DNS_ERROR_RCODE_NOT_IMPLEMENTED;
	int n = (int)RtxUnixCall("win_net.so", "rx_lookup", (LONG64[]){ (LONG64)(ULONG_PTR)name, type == DNS_TYPE_A ? 2 : 23, (LONG64)(ULONG_PTR)a, 32, (LONG64)(ULONG_PTR)canon, sizeof canon }, 6);
	if (n < 0) return n == -2 ? DNS_ERROR_RCODE_SERVER_FAILURE : n == -3 ? DNS_INFO_NO_RECORDS : DNS_ERROR_RCODE_NAME_ERROR;
	PDNS_RECORD *p = out;
	for (int i = 0; i < n; i++) {
		PDNS_RECORD r = get(sizeof *r + (SIZE_T)bytes);
		if (!r) break;
		r->pName = (void *)(r + 1);
		memcpy(r + 1, shown, (SIZE_T)bytes);
		r->wType = type;
		r->Flags.S.Section = DnsSectionAnswer;
		if (type == DNS_TYPE_A) { r->wDataLength = 4; memcpy(&r->Data.A, a[i].addr, 4); } else { r->wDataLength = 16; memcpy(&r->Data.AAAA, a[i].addr, 16); }
		*p = r;
		p = &r->pNext;
	}
	return ERROR_SUCCESS;
}
EXPORT DNS_STATUS WINAPI DnsQuery_A(PCSTR name, WORD type, DWORD opt, PVOID extra, PDNS_RECORD *out, PVOID *z)
{
	(void)opt; (void)extra; (void)z;
	return !name || !out ? ERROR_INVALID_PARAMETER : lookup(name, name, (int)strlen(name) + 1, type, out);
}
EXPORT DNS_STATUS WINAPI DnsQuery_UTF8(PCSTR name, WORD type, DWORD opt, PVOID extra, PDNS_RECORD *out, PVOID *z) { return DnsQuery_A(name, type, opt, extra, out, z); }
EXPORT DNS_STATUS WINAPI DnsQuery_W(PCWSTR name, WORD type, DWORD opt, PVOID extra, PDNS_RECORD *out, PVOID *z)
{
	char s[1024];
	(void)opt; (void)extra; (void)z;
	if (!name || !out) return ERROR_INVALID_PARAMETER;
	if (!WideCharToMultiByte(CP_UTF8, 0, name, -1, s, sizeof s, NULL, NULL)) return ERROR_INVALID_NAME;
	return lookup(s, name, ((int)wcslen(name) + 1) * 2, type, out);
}
EXPORT VOID WINAPI DnsFree(PVOID p, DNS_FREE_TYPE t)
{
	if (t == DnsFreeRecordList) for (PDNS_RECORD r = p, n; r; r = n) { n = r->pNext; put(r); }
	else put(p);
}
#undef DnsRecordListFree
EXPORT VOID WINAPI DnsRecordListFree(PVOID p, DNS_FREE_TYPE t) { DnsFree(p, t); }

/* ---- a service, as the program sees it: one piece of memory -------------------------------------- */

static WCHAR *text_at(WCHAR **room, const WCHAR *s) { SIZE_T n = wcslen(s) + 1; WCHAR *o = *room; memcpy(o, s, n * 2); *room += n; return o; }
EXPORT PDNS_SERVICE_INSTANCE WINAPI DnsServiceConstructInstance(PCWSTR name, PCWSTR host, PIP4_ADDRESS v4, PIP6_ADDRESS v6, WORD port, WORD priority, WORD weight, DWORD n, PCWSTR *keys, PCWSTR *values)
{
	if (!name || !host || n > 1024 || (n && !keys)) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
	SIZE_T chars = wcslen(name) + wcslen(host) + 2;
	for (DWORD i = 0; i < n; i++) chars += (keys[i] ? wcslen(keys[i]) : 0) + (values && values[i] ? wcslen(values[i]) : 0) + 2;
	PDNS_SERVICE_INSTANCE o = get(sizeof *o + sizeof(IP6_ADDRESS) + sizeof(IP4_ADDRESS) * 2 + 2 * n * sizeof(PWSTR) + chars * 2);
	if (!o) { SetLastError(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
	PWSTR *at = (void *)(o + 1);
	BYTE *b = (BYTE *)(at + 2 * n);
	if (v6) { o->ip6Address = (void *)b; memcpy(b, v6, sizeof *v6); }
	b += sizeof(IP6_ADDRESS);
	if (v4) { o->ip4Address = (void *)b; memcpy(b, v4, sizeof *v4); }
	WCHAR *room = (void *)(b + sizeof(IP4_ADDRESS) * 2);
	o->pszInstanceName = text_at(&room, name);
	o->pszHostName = text_at(&room, host);
	o->wPort = port; o->wPriority = priority; o->wWeight = weight; o->dwPropertyCount = n;
	if (n) { o->keys = at; o->values = at + n; }
	for (DWORD i = 0; i < n; i++) {
		o->keys[i] = text_at(&room, keys[i] ? keys[i] : L"");
		if (values && values[i]) o->values[i] = text_at(&room, values[i]);       /* a key without one has none */
	}
	return o;
}
EXPORT PDNS_SERVICE_INSTANCE WINAPI DnsServiceCopyInstance(PDNS_SERVICE_INSTANCE i)
{
	if (!i) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
	PDNS_SERVICE_INSTANCE o = DnsServiceConstructInstance(i->pszInstanceName, i->pszHostName ? i->pszHostName : L"", i->ip4Address, i->ip6Address, i->wPort, i->wPriority, i->wWeight, i->dwPropertyCount, (PCWSTR *)i->keys, (PCWSTR *)i->values);
	if (o) o->dwInterfaceIndex = i->dwInterfaceIndex;
	return o;
}
EXPORT VOID WINAPI DnsServiceFreeInstance(PDNS_SERVICE_INSTANCE i) { put(i); }

/* ---- the sockets: ws2_32 is loaded when it is needed ------------------------------------------------ */

static struct {
	int (WSAAPI *WSAStartup)(WORD, LPWSADATA), (WSAAPI *WSACleanup)(void), (WSAAPI *closesocket)(SOCKET), (WSAAPI *setsockopt)(SOCKET, int, int, const char *, int),
	    (WSAAPI *bind)(SOCKET, const struct sockaddr *, int), (WSAAPI *getsockname)(SOCKET, struct sockaddr *, int *), (WSAAPI *select)(int, fd_set *, fd_set *, fd_set *, const PTIMEVAL),
	    (WSAAPI *recvfrom)(SOCKET, char *, int, int, struct sockaddr *, int *), (WSAAPI *sendto)(SOCKET, const char *, int, int, const struct sockaddr *, int);
	SOCKET (WSAAPI *socket)(int, int, int);
	ULONG (WINAPI *adapters)(ULONG, ULONG, PVOID, PIP_ADAPTER_ADDRESSES, PULONG);
	BOOL ok;
} ws;
static BOOL CALLBACK ws_load(PINIT_ONCE o, void *a, void **b)
{
	HMODULE m = LoadLibraryW(L"ws2_32.dll"), i = LoadLibraryW(L"iphlpapi.dll");
	(void)o; (void)a; (void)b;
	if (!m || !i) return TRUE;
	BOOL ok = TRUE;
#define TAKE(f) ok &= (ws.f = (void *)GetProcAddress(m, #f)) != NULL
	TAKE(WSAStartup); TAKE(WSACleanup); TAKE(closesocket); TAKE(setsockopt); TAKE(bind); TAKE(getsockname); TAKE(select); TAKE(recvfrom); TAKE(sendto); TAKE(socket);
#undef TAKE
	ok &= (ws.adapters = (void *)GetProcAddress(i, "GetAdaptersAddresses")) != NULL;
	ws.ok = ok;
	return TRUE;
}

/* ---- messages ----------------------------------------------------------------------------------------- */

#define T_A 1
#define T_PTR 12
#define T_TXT 16
#define T_AAAA 28
#define T_SRV 33
#define NAMEMAX 512        /* WCHARs of a name as text: 255 bytes, each perhaps with a backslash before it */

/* a name, as text; where the next thing begins, or -1. A pointer only ever leads back, so this ends */
static int name_read(const BYTE *p, int n, int at, WCHAR *out)
{
	char s[NAMEMAX];
	int o = 0, end = -1, lowest = at;
	for (;;) {
		if (at >= n) return -1;
		int l = p[at++];
		if (!l) break;
		if (l >= 0xc0) {
			if (at >= n) return -1;
			int to = (l & 0x3f) << 8 | p[at++];
			if (end < 0) end = at;
			if (to >= lowest) return -1;
			at = lowest = to;
			continue;
		}
		if (l > 63 || at + l > n || o + 2 * l + 2 > (int)sizeof s) return -1;
		if (o) s[o++] = '.';
		for (; l--; at++) { if (p[at] == '.' || p[at] == '\\') s[o++] = '\\'; s[o++] = (char)p[at]; }
	}
	s[o] = 0;
	return MultiByteToWideChar(CP_UTF8, 0, s, -1, out, NAMEMAX) ? end < 0 ? at : end : -1;
}
static int name_write(BYTE *p, int max, const WCHAR *name)
{
	char s[NAMEMAX * 3];
	int o = 0, len = 0;
	if (!WideCharToMultiByte(CP_UTF8, 0, name, -1, s, sizeof s, NULL, NULL)) return -1;
	if (max < 256) return -1;
	for (const char *c = s; ; c++) {
		if (*c == '.' || !*c) {
			if (!len && *c) return -1;
			if (len) { p[o] = (BYTE)len; o += len + 1; len = 0; }
			if (!*c || !c[1]) break;
			continue;
		}
		if (*c == '\\' && c[1]) c++;
		if (++len > 63 || o + len > 253) return -1;
		p[o + len] = (BYTE)*c;
	}
	p[o++] = 0;
	return o;
}

/* what is known of the network: the records that came, until they are said to be gone */
struct rec { struct rec *next; WORD type; DWORD ttl, iface, told; WCHAR name[NAMEMAX], target[NAMEMAX]; WORD port, priority, weight; int n; BYTE data[]; };
#define RECMAX 2048

struct task {
	LONG refs;
	volatile LONG stop;
	HANDLE thread;
	DWORD tid, index;
	BOOL resolve;
	DNS_SERVICE_BROWSE_REQUEST b;
	PDNS_SERVICE_RESOLVE_COMPLETE done;
	PVOID ctx;
	WCHAR name[NAMEMAX];
	SOCKET wake, s[16];
	DWORD iface[16];
	int ns, nrec;
	struct sockaddr_in wakeat;
	struct rec *recs;
};

static struct rec *rec_find(struct task *t, WORD type, const WCHAR *name) { for (struct rec *r = t->recs; r; r = r->next) if (r->type == type && !_wcsicmp(r->name, name)) return r; return NULL; }
static BOOL rec_same(const struct rec *a, const struct rec *b)
{
	return a->type == b->type && !_wcsicmp(a->name, b->name) && !_wcsicmp(a->target, b->target) && a->port == b->port && a->n == b->n && !memcmp(a->data, b->data, (SIZE_T)a->n);
}
/* 1: new; 0: known; -1: it was known and is gone now. New ones of an owner that has just one push out the old */
static int rec_keep(struct task *t, struct rec *r)
{
	for (struct rec **p = &t->recs; *p; ) {
		struct rec *o = *p;
		BOOL same = rec_same(o, r);
		if (same && r->ttl) { o->ttl = r->ttl; put(r); return 0; }
		if (same || (r->ttl && (r->type == T_SRV || r->type == T_TXT) && o->type == r->type && !_wcsicmp(o->name, r->name))) { *p = o->next; put(o); t->nrec--; if (same) { put(r); return -1; } continue; }
		p = &o->next;
	}
	if (!r->ttl || t->nrec >= RECMAX) { put(r); return 0; }
	r->next = t->recs; t->recs = r; t->nrec++;
	return 1;
}

static PDNS_RECORD rec_out(const struct rec *r)
{
	int strings = 0;
	SIZE_T chars = wcslen(r->name) + wcslen(r->target) + 2;
	if (r->type == T_TXT) for (int i = 0; i < r->n; i += r->data[i] + 1) { strings++; chars += (SIZE_T)r->data[i] + 1; }
	SIZE_T head = sizeof(DNS_RECORDW) + (SIZE_T)strings * sizeof(PWSTR);
	DNS_RECORDW *o = get(head + chars * 2);
	if (!o) return NULL;
	WCHAR *room = (void *)((BYTE *)o + head), *end = room + chars;
	o->pName = text_at(&room, r->name);
	o->wType = r->type; o->dwTtl = r->ttl;
	o->Flags.S.Section = DnsSectionAnswer; o->Flags.S.CharSet = DnsCharSetUnicode;
	switch (r->type) {
	case T_PTR: o->Data.PTR.pNameHost = text_at(&room, r->target); o->wDataLength = sizeof o->Data.PTR; break;
	case T_SRV: o->Data.SRV.pNameTarget = text_at(&room, r->target); o->Data.SRV.wPort = r->port; o->Data.SRV.wPriority = r->priority; o->Data.SRV.wWeight = r->weight; o->wDataLength = sizeof o->Data.SRV; break;
	case T_A: memcpy(&o->Data.A, r->data, 4); o->wDataLength = 4; break;
	case T_AAAA: memcpy(&o->Data.AAAA, r->data, 16); o->wDataLength = 16; break;
	case T_TXT:
		o->Data.TXT.dwStringCount = (DWORD)strings;
		o->wDataLength = (WORD)(sizeof(DWORD) + (SIZE_T)strings * sizeof(PWSTR));
		for (int i = 0, k = 0; i < r->n; i += r->data[i] + 1) {
			o->Data.TXT.pStringArray[k++] = room;
			int l = r->data[i] ? MultiByteToWideChar(CP_UTF8, 0, (const char *)r->data + i + 1, r->data[i], room, (int)(end - room) - 1) : 0;
			room[l] = 0;
			room += l + 1;
		}
		break;
	}
	return (PDNS_RECORD)o;
}
static void rec_add(PDNS_RECORD **tail, const struct rec *r) { PDNS_RECORD o = r ? rec_out(r) : NULL; if (o) { **tail = o; *tail = &o->pNext; } }
static void rec_hosts(struct task *t, PDNS_RECORD **tail, const WCHAR *host) { for (struct rec *r = t->recs; r; r = r->next) if ((r->type == T_A || r->type == T_AAAA) && !_wcsicmp(r->name, host)) rec_add(tail, r); }

/* the list is the program's from here on */
static void browse_tell(struct task *t, PDNS_RECORD list)
{
	if (!list) return;
	if (t->stop) { DnsFree(list, DnsFreeRecordList); return; }
	if (t->b.Version == 1) { t->b.pBrowseCallback(ERROR_SUCCESS, t->ctx, list); return; }
	DNS_QUERY_RESULT q = { .Version = DNS_QUERY_RESULTS_VERSION1, .QueryStatus = ERROR_SUCCESS, .pQueryRecords = list };
	t->b.pBrowseCallbackV2(t->ctx, &q);
}

/* one message: what is new in it goes into recs; whether anything did */
static BOOL message(struct task *t, const BYTE *p, int n, DWORD iface)
{
	WCHAR *name = get(NAMEMAX * 2);
	BOOL news = FALSE;
	if (!name || n < 12 || !(p[2] & 0x80)) { put(name); return FALSE; }
	int at = 12, asked = p[4] << 8 | p[5], total = (p[6] << 8 | p[7]) + (p[8] << 8 | p[9]) + (p[10] << 8 | p[11]);
	while (asked-- && at >= 0) { at = name_read(p, n, at, name); if (at >= 0) at = at + 4 <= n ? at + 4 : -1; }
	while (at >= 0 && total--) {
		if ((at = name_read(p, n, at, name)) < 0 || at + 10 > n) break;
		const BYTE *h = p + at;
		int type = h[0] << 8 | h[1], len = h[8] << 8 | h[9], d = at + 10;
		at = d + len;
		if (at > n) break;
		if (((h[2] & 0x7f) << 8 | h[3]) != 1 || (type != T_A && type != T_AAAA && type != T_PTR && type != T_SRV && type != T_TXT)) continue;
		if ((type == T_A && len != 4) || (type == T_AAAA && len != 16) || (type == T_SRV && len < 7)) continue;
		BOOL data = type == T_A || type == T_AAAA || type == T_TXT;
		struct rec *r = get(sizeof *r + (data ? (SIZE_T)len : 0));
		if (!r) break;
		r->type = (WORD)type; r->iface = iface;
		r->ttl = (DWORD)h[4] << 24 | (DWORD)h[5] << 16 | (DWORD)h[6] << 8 | h[7];
		memcpy(r->name, name, NAMEMAX * 2);
		if (type == T_SRV) { r->priority = (WORD)(p[d] << 8 | p[d + 1]); r->weight = (WORD)(p[d + 2] << 8 | p[d + 3]); r->port = (WORD)(p[d + 4] << 8 | p[d + 5]); }
		BOOL good = TRUE;
		if (type == T_SRV || type == T_PTR) good = name_read(p, at, type == T_SRV ? d + 6 : d, r->target) >= 0;
		if (data) { memcpy(r->data, p + d, (SIZE_T)len); r->n = len; }
		if (type == T_TXT) for (int i = 0; i < len && good; i += r->data[i] + 1) good = i + r->data[i] < len;
		if (!good) { put(r); continue; }
		if (!t->resolve && type == T_PTR && !r->ttl && !_wcsicmp(r->name, t->name)) {
			/* it says goodbye */
			PDNS_RECORD list = NULL, *tail = &list;
			rec_add(&tail, r);
			if (rec_keep(t, r) < 0) browse_tell(t, list); else DnsFree(list, DnsFreeRecordList);
			continue;
		}
		news |= rec_keep(t, r) > 0;
	}
	put(name);
	return news;
}

static void ask(struct task *t, const WCHAR *name, const WORD *types, int n)
{
	BYTE m[1024] = { 0 };
	struct sockaddr_in to = { .sin_family = AF_INET, .sin_port = 0xe914 /* 5353 */, .sin_addr.s_addr = 0xfb0000e0 /* 224.0.0.251 */ };
	int o = 12, l = name_write(m + 12, 512, name);
	if (l < 0) return;
	m[5] = (BYTE)n;
	o += l;
	for (int i = 0; i < n; i++) {
		if (i) { m[o++] = 0xc0; m[o++] = 12; }
		m[o++] = 0; m[o++] = (BYTE)types[i]; m[o++] = 0; m[o++] = 1;
	}
	for (int i = 0; i < t->ns; i++) ws.sendto(t->s[i], (char *)m, o, 0, (void *)&to, sizeof to);
}
static const WORD PTRS[] = { T_PTR }, SERVICE[] = { T_SRV, T_TXT }, HOST[] = { T_A, T_AAAA };

/* a socket for each address of this computer, so that every network is asked */
static void sockets(struct task *t)
{
	ULONG n = 16384;
	IP_ADAPTER_ADDRESSES *a = NULL;
	for (int i = 0; i < 4 && !a; i++) {
		if (!(a = get(n))) return;
		if (ws.adapters(AF_INET, 0, NULL, a, &n) != ERROR_SUCCESS) { put(a); a = NULL; }
	}
	for (IP_ADAPTER_ADDRESSES *i = a; i; i = i->Next) {
		if (i->OperStatus != IfOperStatusUp || i->IfType == IF_TYPE_SOFTWARE_LOOPBACK || (t->index && i->IfIndex != t->index)) continue;
		for (IP_ADAPTER_UNICAST_ADDRESS *u = i->FirstUnicastAddress; u && t->ns < (int)COUNT(t->s); u = u->Next) {
			if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
			struct sockaddr_in me = { .sin_family = AF_INET, .sin_addr = ((struct sockaddr_in *)u->Address.lpSockaddr)->sin_addr };
			DWORD ttl = 255;
			SOCKET s = ws.socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
			if (s == INVALID_SOCKET) continue;
			if (ws.bind(s, (void *)&me, sizeof me) || ws.setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, (char *)&me.sin_addr, 4)) { ws.closesocket(s); continue; }
			ws.setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, (char *)&ttl, sizeof ttl);
			t->iface[t->ns] = i->IfIndex;
			t->s[t->ns++] = s;
		}
	}
	put(a);
}

/* every service of which name, port and address are known, and that has something new; what is missing is asked for */
static void browse_news(struct task *t, BOOL again)
{
	struct rec **found = get(RECMAX * sizeof *found);
	int n = 0;
	if (!found) return;
	for (struct rec *r = t->recs; r && n < RECMAX; r = r->next) if (r->type == T_PTR && !_wcsicmp(r->name, t->name)) found[n++] = r;
	for (int i = 0; i < n && !t->stop; i++) {
		struct rec *srv = rec_find(t, T_SRV, found[i]->target);
		if (!srv) { if (again) ask(t, found[i]->target, SERVICE, 2); continue; }
		if (!rec_find(t, T_A, srv->target) && !rec_find(t, T_AAAA, srv->target)) { if (again) ask(t, srv->target, HOST, 2); continue; }
		PDNS_RECORD list = NULL, *tail = &list;
		rec_add(&tail, found[i]);
		rec_add(&tail, srv);
		rec_add(&tail, rec_find(t, T_TXT, found[i]->target));
		rec_hosts(t, &tail, srv->target);
		/* told once for each state of it: a sum of what was told */
		DWORD sum = 1;
		for (PDNS_RECORD r = list; r; r = r->pNext) {
			sum = sum * 31 + r->wType;
			if (r->wType == T_A) sum = sum * 31 + r->Data.A.IpAddress;
			if (r->wType == T_SRV) sum = sum * 31 + r->Data.SRV.wPort;
		}
		struct rec *txt = rec_find(t, T_TXT, found[i]->target);
		for (int k = 0; txt && k < txt->n; k++) sum = sum * 31 + txt->data[k];
		if (found[i]->told == sum) { DnsFree(list, DnsFreeRecordList); continue; }
		found[i]->told = sum;
		browse_tell(t, list);
	}
	put(found);
}

/* all of it is known: tell, once */
static BOOL resolve_news(struct task *t, BOOL again, BOOL last)
{
	struct rec *srv = rec_find(t, T_SRV, t->name), *txt = rec_find(t, T_TXT, t->name);
	struct rec *a = srv ? rec_find(t, T_A, srv->target) : NULL, *a6 = srv ? rec_find(t, T_AAAA, srv->target) : NULL;
	if (!srv && again) ask(t, t->name, SERVICE, 2);
	else if (srv && !a && !a6 && again) ask(t, srv->target, HOST, 2);
	if (!last && (!srv || (!a && !a6) || !txt)) return FALSE;
	if (t->stop) return TRUE;
	if (!srv || (!a && !a6)) { t->done(ERROR_TIMEOUT, t->ctx, NULL); return TRUE; }
	WCHAR *text = get((SIZE_T)(txt ? txt->n + 1 : 1) * 4 + 4), *room = text;
	PCWSTR keys[256], values[256];
	DWORD n = 0;
	for (int i = 0; txt && text && i < txt->n && n < 256; i += txt->data[i] + 1) {
		int l = txt->data[i];
		if (!l) continue;
		l = MultiByteToWideChar(CP_UTF8, 0, (const char *)txt->data + i + 1, l, room, l);
		room[l] = 0;
		WCHAR *eq = wcschr(room, '=');
		if (eq == room) continue;              /* no key: to be passed over */
		if (eq) *eq = 0;
		keys[n] = room;
		values[n++] = eq ? eq + 1 : NULL;
		room += l + 1;
	}
	IP4_ADDRESS v4 = 0;
	IP6_ADDRESS v6;
	if (a) memcpy(&v4, a->data, 4);
	if (a6) memcpy(&v6, a6->data, 16);
	PDNS_SERVICE_INSTANCE o = DnsServiceConstructInstance(srv->name, srv->target, a ? &v4 : NULL, a6 ? &v6 : NULL, srv->port, srv->priority, srv->weight, n, keys, values);
	put(text);
	if (o) o->dwInterfaceIndex = srv->iface;
	t->done(o ? ERROR_SUCCESS : ERROR_NOT_ENOUGH_MEMORY, t->ctx, o);
	return TRUE;
}

static void task_drop(struct task *t)
{
	if (InterlockedDecrement(&t->refs)) return;
	for (struct rec *r = t->recs, *n; r; r = n) { n = r->next; put(r); }
	if (t->wake != INVALID_SOCKET) ws.closesocket(t->wake);
	ws.WSACleanup();
	if (t->thread) CloseHandle(t->thread);
	put(t);
}
static DWORD WINAPI task_run(LPVOID v)
{
	struct task *t = v;
	BYTE *m = get(9000);
	ULONGLONG begin = GetTickCount64(), next = begin;
	DWORD wait = 1000;
	sockets(t);
	while (m && !t->stop) {
		ULONGLONG now = GetTickCount64();
		BOOL last = t->resolve && now - begin >= 10000;
		if (now >= next || last) {
			/* after one second, two, four ... and then once a minute */
			if (!t->resolve) { ask(t, t->name, PTRS, 1); browse_news(t, TRUE); }
			else if (resolve_news(t, TRUE, last)) break;
			next = now + wait;
			if (wait < 60000) wait = wait * 2 > 60000 ? 60000 : wait * 2;
		}
		fd_set f = { .fd_count = 1, .fd_array = { t->wake } };
		for (int i = 0; i < t->ns; i++) f.fd_array[f.fd_count++] = t->s[i];
		ULONGLONG until = t->resolve && begin + 10000 < next ? begin + 10000 : next;
		DWORD ms = until > now ? (DWORD)(until - now) : 0;
		struct timeval tv = { (long)(ms / 1000), (long)(ms % 1000 * 1000) };
		int r = ws.select(0, &f, NULL, NULL, &tv);
		if (r < 0) { Sleep(100); continue; }
		for (u_int i = 0; r > 0 && i < f.fd_count && !t->stop; i++) {
			if (f.fd_array[i] == t->wake) continue;
			int n = ws.recvfrom(f.fd_array[i], (char *)m, 9000, 0, NULL, NULL);
			DWORD iface = 0;
			for (int k = 0; k < t->ns; k++) if (t->s[k] == f.fd_array[i]) iface = t->iface[k];
			if (n <= 0 || !message(t, m, n, iface)) continue;
			if (!t->resolve) browse_news(t, TRUE);
			else if (resolve_news(t, TRUE, FALSE)) t->stop = 1;
		}
	}
	for (int i = 0; i < t->ns; i++) ws.closesocket(t->s[i]);
	put(m);
	task_drop(t);
	return 0;
}
static DNS_STATUS task_start(struct task *from, PDNS_SERVICE_CANCEL c)
{
	static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
	WSADATA d;
	int n = sizeof(struct sockaddr_in);
	InitOnceExecuteOnce(&once, ws_load, NULL, NULL);
	if (!ws.ok || ws.WSAStartup(0x202, &d)) return ERROR_NOT_SUPPORTED;
	struct task *t = get(sizeof *t);
	if (!t) { ws.WSACleanup(); return ERROR_NOT_ENOUGH_MEMORY; }
	*t = *from;
	t->refs = 2;                    /* the thread's, and that of what the program cancels it with */
	t->wakeat = (struct sockaddr_in){ .sin_family = AF_INET, .sin_addr.s_addr = 0x0100007f };
	t->wake = ws.socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (t->wake == INVALID_SOCKET || ws.bind(t->wake, (void *)&t->wakeat, n) || ws.getsockname(t->wake, (void *)&t->wakeat, &n)) { t->refs = 1; task_drop(t); return ERROR_NOT_SUPPORTED; }
	c->reserved = t;
	t->thread = CreateThread(NULL, 0, task_run, t, CREATE_SUSPENDED, &t->tid);
	if (!t->thread) { c->reserved = NULL; t->refs = 1; task_drop(t); return ERROR_NOT_ENOUGH_MEMORY; }
	ResumeThread(t->thread);
	return DNS_REQUEST_PENDING;
}
/* once this returns, the program is not called any more */
static DNS_STATUS task_cancel(PDNS_SERVICE_CANCEL c)
{
	struct task *t = c ? InterlockedExchangePointer(&c->reserved, NULL) : NULL;
	if (!t) return ERROR_INVALID_PARAMETER;
	InterlockedExchange(&t->stop, 1);
	ws.sendto(t->wake, "", 1, 0, (void *)&t->wakeat, sizeof t->wakeat);
	if (GetCurrentThreadId() != t->tid) WaitForSingleObject(t->thread, INFINITE);
	task_drop(t);
	return ERROR_SUCCESS;
}
/* a dot at the end says nothing more */
static BOOL task_name(struct task *t, PCWSTR s)
{
	BYTE m[512];
	SIZE_T n = s ? wcslen(s) : 0;
	if (n && s[n - 1] == '.' && (n < 2 || s[n - 2] != '\\')) n--;
	if (!n || n >= NAMEMAX) return FALSE;
	memcpy(t->name, s, n * 2);
	return name_write(m, sizeof m, t->name) > 1;
}

EXPORT DNS_STATUS WINAPI DnsServiceBrowse(PDNS_SERVICE_BROWSE_REQUEST q, PDNS_SERVICE_CANCEL c)
{
	if (!q || !c || (q->Version != 1 && q->Version != 2) || !q->pBrowseCallback) return ERROR_INVALID_PARAMETER;
	struct task *t = get(sizeof *t);
	if (!t) return ERROR_NOT_ENOUGH_MEMORY;
	t->b = *q; t->ctx = q->pQueryContext; t->index = q->InterfaceIndex;
	DNS_STATUS r = task_name(t, q->QueryName) ? task_start(t, c) : ERROR_INVALID_PARAMETER;
	put(t);
	return r;
}
EXPORT DNS_STATUS WINAPI DnsServiceBrowseCancel(PDNS_SERVICE_CANCEL c) { return task_cancel(c); }
EXPORT DNS_STATUS WINAPI DnsServiceResolve(PDNS_SERVICE_RESOLVE_REQUEST q, PDNS_SERVICE_CANCEL c)
{
	if (!q || !c || q->Version != 1 || !q->pResolveCompletionCallback) return ERROR_INVALID_PARAMETER;
	struct task *t = get(sizeof *t);
	if (!t) return ERROR_NOT_ENOUGH_MEMORY;
	t->resolve = TRUE; t->done = q->pResolveCompletionCallback; t->ctx = q->pQueryContext; t->index = q->InterfaceIndex;
	DNS_STATUS r = task_name(t, q->QueryName) ? task_start(t, c) : ERROR_INVALID_PARAMETER;
	put(t);
	return r;
}
EXPORT DNS_STATUS WINAPI DnsServiceResolveCancel(PDNS_SERVICE_CANCEL c) { return task_cancel(c); }
DLL_MAIN
