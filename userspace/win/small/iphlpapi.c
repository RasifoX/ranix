/* SPDX-License-Identifier: EUPL-1.2 */
/* iphlpapi.dll: the network interfaces, from getifaddrs (unix/win_net.c) */
#include "small.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include "rxabi.h"
#include "rxlx.h"

NTDLL int strcmp(const char *, const char *);
NTDLL PVOID NTAPI RtxUnixOpen(const char *);
NTDLL PVOID NTAPI RtxUnixSym(PVOID, const char *);

/* one address of one interface, see win_net.c */
typedef struct { char name[16]; int index, up, loop, mtu, maclen; BYTE mac[8]; int family; BYTE addr[16]; ULONG scope; int prefix; } RXIF;
static int interfaces(RXIF **out)
{
	int (RX_SYSV *fn)(RXIF *, int) = NULL;
	void *l = RtxUnixOpen("win_net.so");
	int n;
	if (l) fn = RtxUnixSym(l, "rx_interfaces");
	if (!fn || (n = fn(NULL, 0)) < 0) return -1;
	*out = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, (n + 1) * sizeof **out);
	return *out ? fn(*out, n) : -1;
}

EXPORT DWORD WINAPI ConvertLengthToIpv4Mask(ULONG n, PULONG m) { if (n > 32) { *m = INADDR_NONE; return ERROR_INVALID_PARAMETER; } *m = n ? __builtin_bswap32(~0u << (32 - n)) : 0; return NO_ERROR; }

static void dotted(const BYTE *a, char *t) { _snprintf(t, 16, "%u.%u.%u.%u", a[0], a[1], a[2], a[3]); }

EXPORT ULONG WINAPI GetAdaptersInfo(PIP_ADAPTER_INFO out, PULONG size)
{
	RXIF *f;
	int n = interfaces(&f), k = 0;
	if (!size) return ERROR_INVALID_PARAMETER;
	if (n < 0) return ERROR_NOT_SUPPORTED;
	/* one entry for each interface but the loopback, its IPv4 addresses inside */
	ULONG room = *size, need = 0;
	for (int i = 0; i < n; i++) {
		BOOL first = TRUE;
		for (int j = 0; j < i; j++) if (f[j].index == f[i].index) first = FALSE;
		if (f[i].loop) continue;
		if (first) { need += sizeof(IP_ADAPTER_INFO); k++; }
		if (f[i].family == AF_INET) need += sizeof(IP_ADDR_STRING);
	}
	*size = need;
	if (!k) { HeapFree(GetProcessHeap(), 0, f); return ERROR_NO_DATA; }
	if (!out || room < need) { HeapFree(GetProcessHeap(), 0, f); return ERROR_BUFFER_OVERFLOW; }
	memset(out, 0, need);
	IP_ADAPTER_INFO *a = out;
	IP_ADDR_STRING *more = (void *)(out + k);
	for (int i = 0; i < n; i++) {
		BOOL first = TRUE;
		for (int j = 0; j < i; j++) if (f[j].index == f[i].index) first = FALSE;
		if (f[i].loop || !first) continue;
		lstrcpyA(a->AdapterName, f[i].name);
		lstrcpyA(a->Description, f[i].name);
		a->AddressLength = f[i].maclen;
		memcpy(a->Address, f[i].mac, f[i].maclen);
		a->Index = f[i].index;
		a->Type = MIB_IF_TYPE_ETHERNET;
		lstrcpyA(a->IpAddressList.IpAddress.String, "0.0.0.0");
		lstrcpyA(a->IpAddressList.IpMask.String, "0.0.0.0");
		lstrcpyA(a->GatewayList.IpAddress.String, "0.0.0.0");
		lstrcpyA(a->GatewayList.IpMask.String, "0.0.0.0");
		IP_ADDR_STRING *s = NULL;
		for (int j = i; j < n; j++) if (f[j].index == f[i].index && f[j].family == AF_INET) {
			ULONG m;
			if (s) { s->Next = more; s = more++; } else s = &a->IpAddressList;
			ConvertLengthToIpv4Mask(f[j].prefix, &m);
			dotted(f[j].addr, s->IpAddress.String);
			dotted((BYTE *)&m, s->IpMask.String);
		}
		if (--k) a->Next = a + 1;
		a++;
	}
	HeapFree(GetProcessHeap(), 0, f);
	return NO_ERROR;
}

EXPORT ULONG WINAPI GetAdaptersAddresses(ULONG family, ULONG flags, PVOID z, PIP_ADAPTER_ADDRESSES out, PULONG size)
{
	RXIF *f;
	int n, k = 0, u = 0;
	(void)z;
	if (!size || (family != AF_UNSPEC && family != AF_INET && family != AF_INET6)) return ERROR_INVALID_PARAMETER;
	if ((n = interfaces(&f)) < 0) return ERROR_NOT_SUPPORTED;
#define FIRST(i) ({ BOOL r_ = TRUE; for (int j_ = 0; j_ < i; j_++) if (f[j_].index == f[i].index) r_ = FALSE; r_; })
#define WANTED(i) (f[i].family && (family == AF_UNSPEC || (ULONG)f[i].family == family))
	for (int i = 0; i < n; i++) { k += FIRST(i); u += WANTED(i); }
	struct one { IP_ADAPTER_UNICAST_ADDRESS a; struct sockaddr_in6 s; };
	struct text { char id[16]; WCHAR name[16], none[2]; };
	ULONG room = *size, need = k * (sizeof(IP_ADAPTER_ADDRESSES) + sizeof(struct text)) + u * sizeof(struct one);
	*size = need;
	if (!k) { HeapFree(GetProcessHeap(), 0, f); return ERROR_NO_DATA; }
	if (!out || room < need) { HeapFree(GetProcessHeap(), 0, f); return ERROR_BUFFER_OVERFLOW; }
	memset(out, 0, need);
	IP_ADAPTER_ADDRESSES *a = out;
	struct one *o = (void *)(out + k);
	struct text *t = (void *)(o + u);
	for (int i = 0; i < n; i++) {
		if (!FIRST(i)) continue;
		a->Length = sizeof *a;
		a->IfIndex = a->Ipv6IfIndex = f[i].index;
		lstrcpyA(t->id, f[i].name);
		MultiByteToWideChar(CP_UTF8, 0, f[i].name, -1, t->name, 16);
		a->AdapterName = t->id;
		a->FriendlyName = a->Description = t->name;
		a->DnsSuffix = t->none;
		t++;
		a->PhysicalAddressLength = f[i].maclen;
		memcpy(a->PhysicalAddress, f[i].mac, f[i].maclen);
		a->Mtu = f[i].mtu;
		a->IfType = f[i].loop ? IF_TYPE_SOFTWARE_LOOPBACK : IF_TYPE_ETHERNET_CSMACD;
		a->OperStatus = f[i].up ? IfOperStatusUp : IfOperStatusDown;
		PIP_ADAPTER_UNICAST_ADDRESS *p = &a->FirstUnicastAddress;
		for (int j = i; j < n && !(flags & GAA_FLAG_SKIP_UNICAST); j++) {
			if (f[j].index != f[i].index || !WANTED(j)) continue;
			o->s.sin6_family = f[j].family;
			if (f[j].family == AF_INET) memcpy(&((struct sockaddr_in *)&o->s)->sin_addr, f[j].addr, 4);
			else { memcpy(&o->s.sin6_addr, f[j].addr, 16); o->s.sin6_scope_id = f[j].scope; }
			o->a.Length = sizeof o->a;
			o->a.Address.lpSockaddr = (void *)&o->s;
			o->a.Address.iSockaddrLength = f[j].family == AF_INET ? sizeof(struct sockaddr_in) : sizeof o->s;
			o->a.DadState = IpDadStatePreferred;
			o->a.ValidLifetime = o->a.PreferredLifetime = 0xffffffff;
			o->a.OnLinkPrefixLength = f[j].prefix;
			*p = &o->a;
			p = &o->a.Next;
			o++;
		}
		if (--k) a->Next = a + 1;
		a++;
	}
	HeapFree(GetProcessHeap(), 0, f);
	return NO_ERROR;
}
/* ---- interfaces by number and name ---------------------------------------------------------------------- */

/* the LUID holds the number of the interface and its kind */
static NET_LUID luid_of(const RXIF *f) { NET_LUID l = { 0 }; l.Info.NetLuidIndex = f->index; l.Info.IfType = f->loop ? IF_TYPE_SOFTWARE_LOOPBACK : IF_TYPE_ETHERNET_CSMACD; return l; }
static BOOL find(ULONG index, const char *name, RXIF *out)
{
	RXIF *f = NULL;
	int n = interfaces(&f), i;
	for (i = 0; i < n; i++) if (name ? !strcmp(f[i].name, name) : (ULONG)f[i].index == index) { *out = f[i]; break; }
	if (f) HeapFree(GetProcessHeap(), 0, f);
	return i < n;
}
EXPORT NET_IFINDEX WINAPI if_nametoindex(PCSTR name) { RXIF f; return name && find(0, name, &f) ? f.index : 0; }
EXPORT PCHAR WINAPI if_indextoname(NET_IFINDEX i, PCHAR name) { RXIF f; if (!name || !find(i, NULL, &f)) return NULL; lstrcpyA(name, f.name); return name; }
EXPORT NETIO_STATUS WINAPI ConvertInterfaceIndexToLuid(NET_IFINDEX i, PNET_LUID l) { RXIF f; if (!l) return ERROR_INVALID_PARAMETER; l->Value = 0; if (!find(i, NULL, &f)) return ERROR_FILE_NOT_FOUND; *l = luid_of(&f); return NO_ERROR; }
static DWORD by_luid(const NET_LUID *l, RXIF *f) { return !l ? ERROR_INVALID_PARAMETER : find((ULONG)l->Info.NetLuidIndex, NULL, f) && luid_of(f).Value == l->Value ? NO_ERROR : ERROR_INVALID_PARAMETER; }
EXPORT NETIO_STATUS WINAPI ConvertInterfaceLuidToIndex(const NET_LUID *l, PNET_IFINDEX i) { RXIF f; DWORD e = by_luid(l, &f); if (!i) return ERROR_INVALID_PARAMETER; *i = e ? 0 : f.index; return e; }
EXPORT NETIO_STATUS WINAPI ConvertInterfaceLuidToNameA(const NET_LUID *l, PSTR s, SIZE_T n)
{
	RXIF f;
	DWORD e = by_luid(l, &f);
	if (e || !s) return ERROR_INVALID_PARAMETER;
	if (strlen(f.name) >= n) return ERROR_NOT_ENOUGH_MEMORY;
	lstrcpyA(s, f.name);
	return NO_ERROR;
}
static NETIO_STATUS name_w(const NET_LUID *l, PWSTR s, SIZE_T n)
{
	RXIF f;
	DWORD e = by_luid(l, &f);
	if (e || !s) return ERROR_INVALID_PARAMETER;
	if (!n) return ERROR_NOT_ENOUGH_MEMORY;
	return MultiByteToWideChar(CP_UTF8, 0, f.name, -1, s, n > 256 ? 256 : (int)n) ? NO_ERROR : ERROR_NOT_ENOUGH_MEMORY;
}
EXPORT NETIO_STATUS WINAPI ConvertInterfaceLuidToNameW(const NET_LUID *l, PWSTR s, SIZE_T n) { return name_w(l, s, n); }
EXPORT NETIO_STATUS WINAPI ConvertInterfaceLuidToAlias(const NET_LUID *l, PWSTR s, SIZE_T n) { return name_w(l, s, n); }
EXPORT NETIO_STATUS WINAPI ConvertInterfaceNameToLuidA(const CHAR *s, NET_LUID *l) { RXIF f; if (!l || !s) return ERROR_INVALID_PARAMETER; l->Value = 0; if (!find(0, s, &f)) return ERROR_INVALID_NAME; *l = luid_of(&f); return NO_ERROR; }
EXPORT NETIO_STATUS WINAPI ConvertInterfaceNameToLuidW(const WCHAR *s, NET_LUID *l) { char b[64]; if (!l || !s) return ERROR_INVALID_PARAMETER; l->Value = 0; return WideCharToMultiByte(CP_UTF8, 0, s, -1, b, sizeof b, NULL, NULL) ? ConvertInterfaceNameToLuidA(b, l) : ERROR_INVALID_NAME; }
EXPORT NETIO_STATUS WINAPI ConvertInterfaceAliasToLuid(const WCHAR *s, NET_LUID *l) { return ConvertInterfaceNameToLuidW(s, l); }

/* the counters and the speed are not read: they stay 0 */
static void row(const RXIF *f, MIB_IF_ROW2 *r)
{
	memset(r, 0, sizeof *r);
	r->InterfaceLuid = luid_of(f);
	r->InterfaceIndex = f->index;
	MultiByteToWideChar(CP_UTF8, 0, f->name, -1, r->Alias, COUNT(r->Alias));
	MultiByteToWideChar(CP_UTF8, 0, f->name, -1, r->Description, COUNT(r->Description));
	r->PhysicalAddressLength = f->maclen;
	memcpy(r->PhysicalAddress, f->mac, f->maclen);
	memcpy(r->PermanentPhysicalAddress, f->mac, f->maclen);
	r->Mtu = f->mtu;
	r->Type = f->loop ? IF_TYPE_SOFTWARE_LOOPBACK : IF_TYPE_ETHERNET_CSMACD;
	r->MediaType = f->loop ? NdisMediumLoopback : NdisMedium802_3;
	r->AccessType = f->loop ? NET_IF_ACCESS_LOOPBACK : NET_IF_ACCESS_BROADCAST;
	r->DirectionType = NET_IF_DIRECTION_SENDRECEIVE;
	r->ConnectionType = NET_IF_CONNECTION_DEDICATED;
	r->OperStatus = f->up ? IfOperStatusUp : IfOperStatusDown;
	r->AdminStatus = f->up ? NET_IF_ADMIN_STATUS_UP : NET_IF_ADMIN_STATUS_DOWN;
	r->MediaConnectState = MediaConnectStateUnknown;
}
EXPORT NETIO_STATUS WINAPI GetIfEntry2(PMIB_IF_ROW2 r)
{
	RXIF f;
	if (!r) return ERROR_INVALID_PARAMETER;
	if (!find(r->InterfaceLuid.Value ? (ULONG)r->InterfaceLuid.Info.NetLuidIndex : r->InterfaceIndex, NULL, &f)) return ERROR_FILE_NOT_FOUND;
	row(&f, r);
	return NO_ERROR;
}
EXPORT NETIO_STATUS WINAPI GetIfTable2(PMIB_IF_TABLE2 *out)
{
	RXIF *f = NULL;
	int n;
	MIB_IF_TABLE2 *t;
	if (!out) return ERROR_INVALID_PARAMETER;
	*out = NULL;
	if ((n = interfaces(&f)) < 0) return ERROR_NOT_SUPPORTED;
	t = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *t + n * sizeof(MIB_IF_ROW2));
	for (int i = 0; t && i < n; i++) if (FIRST(i)) row(&f[i], &t->Table[t->NumEntries++]);
	HeapFree(GetProcessHeap(), 0, f);
	*out = t;
	return t ? NO_ERROR : ERROR_NOT_ENOUGH_MEMORY;
}
EXPORT NETIO_STATUS WINAPI GetIfTable2Ex(MIB_IF_TABLE_LEVEL l, PMIB_IF_TABLE2 *out) { return (ULONG)l > 2 /* normal, raw, without counters */ ? ERROR_INVALID_PARAMETER : GetIfTable2(out); }
EXPORT VOID WINAPI FreeMibTable(PVOID p) { if (p) HeapFree(GetProcessHeap(), 0, p); }

/* ---- routes ------------------------------------------------------------------------------------------------ */

typedef struct { int index, prefix, gateway; ULONG metric; BYTE src[16], gw[16], dst[16]; } RXROUTE;           /* see win_net.c */
static void inet(SOCKADDR_INET *s, int family, const BYTE *a)
{
	memset(s, 0, sizeof *s);
	s->si_family = (ADDRESS_FAMILY)family;
	if (family == AF_INET) memcpy(&s->Ipv4.sin_addr, a, 4); else memcpy(&s->Ipv6.sin6_addr, a, 16);
}
EXPORT NETIO_STATUS WINAPI GetBestRoute2(NET_LUID *l, NET_IFINDEX index, const SOCKADDR_INET *from, const SOCKADDR_INET *to, ULONG sort, PMIB_IPFORWARD_ROW2 out, SOCKADDR_INET *best)
{
	int (RX_SYSV *fn)(int, const void *, const void *, int, RXROUTE *) = NULL;
	void *lib = RtxUnixOpen("win_net.so");
	RXROUTE r;
	RXIF f;
	(void)sort;
	if (!to || !out || !best || (to->si_family != AF_INET && to->si_family != AF_INET6) || (from && from->si_family != to->si_family && from->si_family)) return ERROR_INVALID_PARAMETER;
	int v4 = to->si_family == AF_INET;
	if (l && l->Value) { if (by_luid(l, &f)) return ERROR_FILE_NOT_FOUND; index = f.index; }
	if (lib) fn = RtxUnixSym(lib, "rx_route");
	if (!fn) return ERROR_NOT_SUPPORTED;
	const void *src = !from || !from->si_family ? NULL : v4 ? (void *)&from->Ipv4.sin_addr : (void *)&from->Ipv6.sin6_addr;
	int e = fn(to->si_family, v4 ? (void *)&to->Ipv4.sin_addr : (void *)&to->Ipv6.sin6_addr, src, index, &r);
	if (e == 101 || e == 113) return ERROR_NETWORK_UNREACHABLE;
	if (e == 19) return ERROR_FILE_NOT_FOUND;
	if (e) return e == 22 ? ERROR_INVALID_PARAMETER : ERROR_NOT_SUPPORTED;
	memset(out, 0, sizeof *out);
	if (find(r.index, NULL, &f)) { out->InterfaceLuid = luid_of(&f); out->Loopback = (BOOLEAN)f.loop; }
	out->InterfaceIndex = r.index;
	inet(&out->DestinationPrefix.Prefix, to->si_family, r.dst);
	out->DestinationPrefix.PrefixLength = (UINT8)r.prefix;
	inet(&out->NextHop, to->si_family, r.gw);
	out->ValidLifetime = out->PreferredLifetime = 0xffffffff;
	out->Metric = r.metric;
	out->Protocol = r.gateway ? (NL_ROUTE_PROTOCOL)MIB_IPPROTO_NETMGMT : (NL_ROUTE_PROTOCOL)MIB_IPPROTO_LOCAL;
	/* a source that was given is not always told again */
	static const BYTE none[16];
	inet(best, to->si_family, src && !memcmp(r.src, none, 16) ? src : r.src);
	return NO_ERROR;
}

/* ---- to be told of changes ------------------------------------------------------------------------------------- */

#define NOTIFY 0x5946494eu
struct notify { DWORD magic, tid; int nl, stop; ADDRESS_FAMILY family; PIPINTERFACE_CHANGE_CALLBACK fn; void *ctx; BOOLEAN first; HANDLE thread; };
static void tell(struct notify *w, int family, int index, MIB_NOTIFICATION_TYPE t)
{
	MIB_IPINTERFACE_ROW r;
	RXIF f;
	if (w->family != AF_UNSPEC && family != w->family) return;
	memset(&r, 0, sizeof r);
	r.Family = (ADDRESS_FAMILY)family;
	r.InterfaceIndex = index;
	r.InterfaceLuid.Info.NetLuidIndex = index;
	r.InterfaceLuid.Info.IfType = IF_TYPE_ETHERNET_CSMACD;
	if (find(index, NULL, &f)) r.InterfaceLuid = luid_of(&f);
	w->fn(w->ctx, &r, t);
}
/* rtnetlink: links and addresses that come and go */
static DWORD WINAPI listener(LPVOID p)
{
	struct notify *w = p;
	struct { int fd; SHORT want, got; } q[2] = { { w->nl, 1, 0 }, { w->stop, 1, 0 } };
	BYTE *b = HeapAlloc(GetProcessHeap(), 0, 32768);
	w->tid = GetCurrentThreadId();
	if (w->first) w->fn(w->ctx, NULL, MibInitialNotification);
	while (b) {
		LONG_PTR n = lx(LX_poll, q, 2, -1);
		if (n == -4) continue;
		if (n < 0 || q[1].got) break;
		if ((n = lx(LX_read, w->nl, b, 32768)) <= 0) { if (n == -4 || n == -105) continue; break; }
		for (LONG_PTR at = 0; at + 16 <= n; ) {
			ULONG len = *(ULONG *)(b + at);
			WORD type = *(WORD *)(b + at + 4);
			BYTE *m = b + at + 16;
			if (len < 24 || at + (LONG_PTR)len > n) break;
			if ((type == 16 || type == 17) && len >= 32) {
				MIB_NOTIFICATION_TYPE t = type == 17 ? MibDeleteInstance : *(ULONG *)(m + 12) == ~0u ? MibAddInstance : MibParameterNotification;
				tell(w, AF_INET, *(int *)(m + 4), t);
				tell(w, AF_INET6, *(int *)(m + 4), t);
			} else if (type == 20 || type == 21) tell(w, m[0] == 2 ? AF_INET : AF_INET6, *(int *)(m + 4), MibParameterNotification);
			at += (len + 3) & ~3u;
		}
	}
	if (b) HeapFree(GetProcessHeap(), 0, b);
	return 0;
}
static void notify_free(struct notify *w) { w->magic = 0; if (w->nl >= 0) lx(LX_close, w->nl); if (w->stop >= 0) lx(LX_close, w->stop); HeapFree(GetProcessHeap(), 0, w); }
EXPORT NETIO_STATUS WINAPI NotifyIpInterfaceChange(ADDRESS_FAMILY family, PIPINTERFACE_CHANGE_CALLBACK fn, PVOID ctx, BOOLEAN first, HANDLE *out)
{
	struct { WORD family, pad; ULONG pid, groups; } a = { 16, 0, 0, 0x1 | 0x10 | 0x100 };
	struct notify *w;
	if (!fn || !out || (family != AF_UNSPEC && family != AF_INET && family != AF_INET6)) return ERROR_INVALID_PARAMETER;
	*out = NULL;
	if (!(w = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *w))) return ERROR_NOT_ENOUGH_MEMORY;
	*w = (struct notify){ .magic = NOTIFY, .family = family, .fn = fn, .ctx = ctx, .first = first };
	w->nl = (int)lx(LX_socket, 16, 3 | 0x80000, 0);
	w->stop = (int)lx(LX_eventfd2, 0, 0x80000);
	if (w->nl < 0 || w->stop < 0 || lx(LX_bind, w->nl, &a, sizeof a) < 0) { notify_free(w); return ERROR_NOT_SUPPORTED; }
	*out = w;
	if (!(w->thread = CreateThread(NULL, 0, listener, w, 0, NULL))) { *out = NULL; notify_free(w); return ERROR_NOT_ENOUGH_MEMORY; }
	return NO_ERROR;
}
/* when it comes back, no callback runs any more: so not from the callback itself */
EXPORT NETIO_STATUS WINAPI CancelMibChangeNotify2(HANDLE h)
{
	struct notify *w = h;
	ULONG64 one = 1;
	if (!w || (ULONG_PTR)w & 7 || w->magic != NOTIFY || w->tid == GetCurrentThreadId()) return ERROR_INVALID_PARAMETER;
	lx(LX_write, w->stop, &one, 8);
	WaitForSingleObject(w->thread, INFINITE);
	CloseHandle(w->thread);
	notify_free(w);
	return NO_ERROR;
}
DLL_MAIN
