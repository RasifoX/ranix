/* SPDX-License-Identifier: EUPL-1.2 */
/* kobj.c: the descriptor of an object that is held by a handle */
#include "adv.h"

EXPORT WINBOOL WINAPI SetKernelObjectSecurity(HANDLE h, SECURITY_INFORMATION what, PSECURITY_DESCRIPTOR sd)
{
	PSID o = NULL, g = NULL;
	PACL d = NULL, s = NULL;
	WINBOOL has, def;
	if (!sd || !IsValidSecurityDescriptor(sd)) { SetLastError(ERROR_INVALID_SECURITY_DESCR); return FALSE; }
	if (!GetSecurityDescriptorOwner(sd, &o, &def) || !GetSecurityDescriptorGroup(sd, &g, &def) ||
		!GetSecurityDescriptorDacl(sd, &has, &d, &def) || !GetSecurityDescriptorSacl(sd, &has, &s, &def)) return FALSE;
	DWORD e = SetSecurityInfo(h, SE_KERNEL_OBJECT, what, o, g, d, s);
	SetLastError(e);
	return !e;
}
