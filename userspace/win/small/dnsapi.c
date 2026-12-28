/* SPDX-License-Identifier: EUPL-1.2 */
/* dnsapi.dll: addresses of names, from the resolver of the system; other kinds of records are not asked for */
#include "small.h"
#include <windns.h>
#include "rxabi.h"

NTDLL PVOID NTAPI RtxUnixOpen(const char *);
NTDLL PVOID NTAPI RtxUnixSym(PVOID, const char *);
typedef struct { int family; BYTE addr[16]; ULONG scope; } RXADDR;

EXPORT DNS_STATUS WINAPI DnsQuery_A(PCSTR name, WORD type, DWORD opt, PIP4_ARRAY extra, PDNS_RECORD *out, PVOID *z)
{
	int (RX_SYSV *fn)(const char *, int, RXADDR *, int, char *, int) = NULL;
	RXADDR a[32];
	char canon[256];
	(void)opt; (void)extra; (void)z;
	if (!name || !out) return ERROR_INVALID_PARAMETER;
	*out = NULL;
	if (type != DNS_TYPE_A && type != DNS_TYPE_AAAA) return DNS_ERROR_RCODE_NOT_IMPLEMENTED;
	void *l = RtxUnixOpen("win_net.so");
	if (l) fn = RtxUnixSym(l, "rx_lookup");
	if (!fn) return DNS_ERROR_NO_DNS_SERVERS;
	int n = fn(name, type == DNS_TYPE_A ? 2 : 23, a, 32, canon, sizeof canon);
	if (n < 0) return n == -2 ? DNS_ERROR_RCODE_SERVER_FAILURE : n == -3 ? DNS_INFO_NO_RECORDS : DNS_ERROR_RCODE_NAME_ERROR;
	PDNS_RECORD *p = out;
	for (int i = 0; i < n; i++) {
		int k = (int)strlen(name) + 1;
		PDNS_RECORD r = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *r + k);
		if (!r) break;
		r->pName = (void *)(r + 1);
		memcpy(r + 1, name, k);
		r->wType = type;
		r->Flags.S.Section = DnsSectionAnswer;
		if (type == DNS_TYPE_A) { r->wDataLength = 4; memcpy(&r->Data.A, a[i].addr, 4); } else { r->wDataLength = 16; memcpy(&r->Data.AAAA, a[i].addr, 16); }
		*p = r;
		p = &r->pNext;
	}
	return ERROR_SUCCESS;
}
EXPORT VOID WINAPI DnsFree(PVOID p, DNS_FREE_TYPE t)
{
	if (t == DnsFreeRecordList) for (PDNS_RECORD r = p, n; r; r = n) { n = r->pNext; HeapFree(GetProcessHeap(), 0, r); }
	else if (p) HeapFree(GetProcessHeap(), 0, p);
}
DLL_MAIN
