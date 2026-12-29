/* SPDX-License-Identifier: EUPL-1.2 */
/* netapi32.dll: what this computer is in its network: one by itself, in a workgroup, for it can join no domain. */
#include "small.h"
#include <lm.h>
#include <dsrole.h>

#define GROUP L"WORKGROUP"

EXPORT NET_API_STATUS WINAPI NetApiBufferAllocate(DWORD n, LPVOID *out) { if (!out) return ERROR_INVALID_PARAMETER; *out = HeapAlloc(GetProcessHeap(), 0, n ? n : 1); return *out ? NERR_Success : ERROR_NOT_ENOUGH_MEMORY; }
EXPORT NET_API_STATUS WINAPI NetApiBufferFree(LPVOID p) { if (p) HeapFree(GetProcessHeap(), 0, p); return NERR_Success; }
EXPORT NET_API_STATUS WINAPI NetApiBufferSize(LPVOID p, LPDWORD n) { if (!p || !n) return ERROR_INVALID_PARAMETER; *n = (DWORD)HeapSize(GetProcessHeap(), 0, p); return NERR_Success; }
EXPORT NET_API_STATUS WINAPI NetApiBufferReallocate(LPVOID p, DWORD n, LPVOID *out)
{
	if (!out) return ERROR_INVALID_PARAMETER;
	void *q = p ? HeapReAlloc(GetProcessHeap(), 0, p, n ? n : 1) : HeapAlloc(GetProcessHeap(), 0, n ? n : 1);
	if (!q) return ERROR_NOT_ENOUGH_MEMORY;
	*out = q;
	return NERR_Success;
}

EXPORT NET_API_STATUS WINAPI NetGetJoinInformation(LPCWSTR server, LPWSTR *name, PNETSETUP_JOIN_STATUS how)
{
	(void)server;
	if (!name || !how) return ERROR_INVALID_PARAMETER;
	NET_API_STATUS s = NetApiBufferAllocate(sizeof GROUP, (void **)name);
	if (s) return s;
	memcpy(*name, GROUP, sizeof GROUP);
	*how = NetSetupWorkgroupName;
	return NERR_Success;
}

EXPORT NET_API_STATUS WINAPI NetWkstaGetInfo(LPWSTR server, DWORD level, LPBYTE *out)
{
	(void)server;
	if (!out) return ERROR_INVALID_PARAMETER;
	if (level != 100) return ERROR_INVALID_LEVEL;
	struct { WKSTA_INFO_100 i; WCHAR name[MAX_COMPUTERNAME_LENGTH + 1], group[COUNT(GROUP)]; } *b;
	NET_API_STATUS s = NetApiBufferAllocate(sizeof *b, (void **)&b);
	if (s) return s;
	DWORD n = COUNT(b->name);
	RTL_OSVERSIONINFOW v = { .dwOSVersionInfoSize = sizeof v };
	RtlGetVersion(&v);
	if (!GetComputerNameW(b->name, &n)) b->name[0] = 0;
	memcpy(b->group, GROUP, sizeof GROUP);
	b->i = (WKSTA_INFO_100){ PLATFORM_ID_NT, b->name, b->group, v.dwMajorVersion, v.dwMinorVersion };
	*out = (BYTE *)b;
	return NERR_Success;
}

/* no server of shares runs as part of this system */
EXPORT NET_API_STATUS WINAPI NetShareEnum(LPWSTR s, DWORD level, LPBYTE *b, DWORD max, LPDWORD n, LPDWORD all, LPDWORD at) { (void)s; (void)level; (void)max; (void)at; if (b) *b = NULL; if (n) *n = 0; if (all) *all = 0; return NERR_ServerNotStarted; }

EXPORT VOID WINAPI DsRoleFreeMemory(PVOID p) { NetApiBufferFree(p); }
EXPORT DWORD WINAPI DsRoleGetPrimaryDomainInformation(LPCWSTR server, DSROLE_PRIMARY_DOMAIN_INFO_LEVEL level, PBYTE *out)
{
	(void)server;
	if (!out) return ERROR_INVALID_PARAMETER;
	DWORD s;
	if (level == DsRolePrimaryDomainInfoBasic) {
		struct { DSROLE_PRIMARY_DOMAIN_INFO_BASIC i; WCHAR group[COUNT(GROUP)]; } *b;
		if ((s = NetApiBufferAllocate(sizeof *b, (void **)&b))) return s;
		memset(b, 0, sizeof *b);
		memcpy(b->group, GROUP, sizeof GROUP);
		b->i.MachineRole = DsRole_RoleStandaloneWorkstation;
		b->i.DomainNameFlat = b->group;
		*out = (BYTE *)b;
	} else if (level == DsRoleUpgradeStatus) {
		DSROLE_UPGRADE_STATUS_INFO *b;
		if ((s = NetApiBufferAllocate(sizeof *b, (void **)&b))) return s;
		memset(b, 0, sizeof *b);
		*out = (BYTE *)b;
	} else if (level == DsRoleOperationState) {
		DSROLE_OPERATION_STATE_INFO *b;
		if ((s = NetApiBufferAllocate(sizeof *b, (void **)&b))) return s;
		b->OperationState = DsRoleOperationIdle;
		*out = (BYTE *)b;
	} else return ERROR_INVALID_PARAMETER;
	return ERROR_SUCCESS;
}
DLL_MAIN
