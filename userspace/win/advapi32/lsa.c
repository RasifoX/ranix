/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * lsa.c: the local security policy, and the rights of a file from a descriptor.
 * There is no policy that gives accounts rights: it can be opened, and a change
 * is refused.
 */
#include "adv.h"
#include <ntsecapi.h>

NTSYSAPI NTSTATUS NTAPI RtlGetSaclSecurityDescriptor(PSECURITY_DESCRIPTOR, PBOOLEAN, PACL *, PBOOLEAN);

static int policy;
EXPORT NTSTATUS NTAPI LsaOpenPolicy(PLSA_UNICODE_STRING sys, PLSA_OBJECT_ATTRIBUTES a, ACCESS_MASK m, PLSA_HANDLE h) { (void)a; (void)m; if (!h) return STATUS_INVALID_PARAMETER; if (sys && sys->Length) return STATUS_NOT_SUPPORTED; *h = &policy; return 0; }
EXPORT NTSTATUS NTAPI LsaClose(LSA_HANDLE h) { return h == &policy ? 0 : STATUS_INVALID_HANDLE; }
EXPORT NTSTATUS NTAPI LsaAddAccountRights(LSA_HANDLE h, PSID who, PLSA_UNICODE_STRING r, ULONG n) { (void)who; (void)r; (void)n; return h == &policy ? STATUS_NOT_SUPPORTED : STATUS_INVALID_HANDLE; }
EXPORT NTSTATUS NTAPI LsaRemoveAccountRights(LSA_HANDLE h, PSID who, BOOLEAN all, PLSA_UNICODE_STRING r, ULONG n) { (void)all; return LsaAddAccountRights(h, who, r, n); }

EXPORT WINBOOL WINAPI GetSecurityDescriptorSacl(PSECURITY_DESCRIPTOR s, LPBOOL present, PACL *a, LPBOOL def)
{
	BOOLEAN p, d = 0;
	NTSTATUS r = RtlGetSaclSecurityDescriptor(s, &p, a, &d);
	if (r) { SetLastError(RtlNtStatusToDosError(r)); return FALSE; }
	*present = p;
	if (def) *def = d;
	return TRUE;
}
EXPORT WINBOOL WINAPI SetFileSecurityW(LPCWSTR name, SECURITY_INFORMATION what, PSECURITY_DESCRIPTOR sd)
{
	PSID o = NULL, g = NULL;
	PACL d = NULL, s = NULL;
	WINBOOL x, y;
	if (!name || !sd || !IsValidSecurityDescriptor(sd)) { SetLastError(name ? ERROR_INVALID_SECURITY_DESCR : ERROR_INVALID_PARAMETER); return FALSE; }
	if (!GetSecurityDescriptorOwner(sd, &o, &x) || !GetSecurityDescriptorGroup(sd, &g, &x) || !GetSecurityDescriptorDacl(sd, &y, &d, &x) || !GetSecurityDescriptorSacl(sd, &y, &s, &x)) return FALSE;
	DWORD e = SetNamedSecurityInfoW((LPWSTR)name, SE_FILE_OBJECT, what, o, g, d, s);
	SetLastError(e);
	return !e;
}
EXPORT WINBOOL WINAPI SetFileSecurityA(LPCSTR name, SECURITY_INFORMATION what, PSECURITY_DESCRIPTOR sd)
{
	WCHAR *w = wide(name);
	WINBOOL r = SetFileSecurityW(w, what, sd);
	release(w);
	return r;
}
