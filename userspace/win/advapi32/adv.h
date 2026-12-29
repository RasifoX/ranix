/* SPDX-License-Identifier: EUPL-1.2 */
/* adv.h: what the files of advapi32.dll share */
#ifndef RANIX_WIN_ADV_H
#define RANIX_WIN_ADV_H

#define WINADVAPI
#define WINIMPM
#define WINCRYPT32API
#include "../small/small.h"
#include "rxlx.h"
#include <wincrypt.h>
#include <aclapi.h>
#include <sddl.h>

NTDLL NTSTATUS NTAPI RtxDosToUnix(const WCHAR *, char *, ULONG);
NTDLL BOOLEAN NTAPI RtxElevated(void);
NTDLL NTSTATUS NTAPI NtRtxHandleToFd(HANDLE, ULONG, int *);

/* SIDs, ACLs and descriptors are built in ntdll */
#define R(n) NTDLL NTSTATUS NTAPI Rtl##n
#define B(n) NTDLL BOOLEAN NTAPI Rtl##n
B(ValidSid)(PSID); B(EqualSid)(PSID, PSID); B(EqualPrefixSid)(PSID, PSID); B(ValidAcl)(PACL); B(ValidSecurityDescriptor)(PSECURITY_DESCRIPTOR);
R(CopySid)(ULONG, PSID, PSID); R(InitializeSid)(PSID, PSID_IDENTIFIER_AUTHORITY, UCHAR); R(ConvertSidToUnicodeString)(PUNICODE_STRING, PSID, BOOLEAN);
R(AllocateAndInitializeSid)(PSID_IDENTIFIER_AUTHORITY, UCHAR, ULONG, ULONG, ULONG, ULONG, ULONG, ULONG, ULONG, ULONG, PSID *);
R(CreateAcl)(PACL, ULONG, ULONG); R(AddAce)(PACL, ULONG, ULONG, PVOID, ULONG); R(GetAce)(PACL, ULONG, PVOID *); R(DeleteAce)(PACL, ULONG); R(QueryInformationAcl)(PACL, PVOID, ULONG, ACL_INFORMATION_CLASS);
R(AddAccessAllowedAce)(PACL, ULONG, ACCESS_MASK, PSID); R(AddAccessAllowedAceEx)(PACL, ULONG, ULONG, ACCESS_MASK, PSID); R(AddAccessDeniedAce)(PACL, ULONG, ACCESS_MASK, PSID);
R(CreateSecurityDescriptor)(PSECURITY_DESCRIPTOR, ULONG); R(GetControlSecurityDescriptor)(PSECURITY_DESCRIPTOR, PSECURITY_DESCRIPTOR_CONTROL, PULONG);
R(SetControlSecurityDescriptor)(PSECURITY_DESCRIPTOR, SECURITY_DESCRIPTOR_CONTROL, SECURITY_DESCRIPTOR_CONTROL);
R(SetDaclSecurityDescriptor)(PSECURITY_DESCRIPTOR, BOOLEAN, PACL, BOOLEAN); R(GetDaclSecurityDescriptor)(PSECURITY_DESCRIPTOR, PBOOLEAN, PACL *, PBOOLEAN);
R(SetOwnerSecurityDescriptor)(PSECURITY_DESCRIPTOR, PSID, BOOLEAN); R(SetGroupSecurityDescriptor)(PSECURITY_DESCRIPTOR, PSID, BOOLEAN);
R(GetOwnerSecurityDescriptor)(PSECURITY_DESCRIPTOR, PSID *, PBOOLEAN); R(GetGroupSecurityDescriptor)(PSECURITY_DESCRIPTOR, PSID *, PBOOLEAN);
NTDLL ULONG NTAPI RtlLengthSid(PSID);
NTDLL ULONG NTAPI RtlLengthSecurityDescriptor(PSECURITY_DESCRIPTOR);
NTDLL PVOID NTAPI RtlFreeSid(PSID);
#undef R
#undef B

#define alloc(n) HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, n)
#define release(p) HeapFree(GetProcessHeap(), 0, p)
static inline BOOL fail(DWORD e) { SetLastError(e); return FALSE; }
/* wide copy of an ANSI string on the heap; NULL stays NULL */
static inline WCHAR *wide(const char *s)
{
	if (!s) return NULL;
	int n = MultiByteToWideChar(CP_ACP, 0, s, -1, NULL, 0);
	WCHAR *w = alloc(n * 2 + 2);
	if (w) MultiByteToWideChar(CP_ACP, 0, s, -1, w, n);
	return w;
}
/* a small file of the system, ended with 0; NULL when it cannot be read */
char *slurp(const char *path, SIZE_T *n);

#endif
