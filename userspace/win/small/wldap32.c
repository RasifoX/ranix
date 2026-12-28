/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * wldap32.dll: no directory server can be reached. Opening a session gives NULL,
 * the answer of the documentation for a failure. Programs link by number and the
 * numbers are in no header, so wldap32.def gives all of them this one function.
 * It cannot tell which one was meant: what comes with a NULL session, or with
 * the error it gave for one, is refused with LDAP_PARAM_ERROR, so that nobody
 * hears that a login worked.
 */
#include "small.h"

#define PARAM_ERROR 0x59
ULONG_PTR no_session(void *first);
ULONG_PTR no_session(void *first)
{
	SetLastError(ERROR_HOST_UNREACHABLE);
	return !first || first == (void *)PARAM_ERROR ? PARAM_ERROR : 0;
}
EXPORT ULONG __cdecl LdapGetLastError(void) { return 0x51; }            /* LDAP_SERVER_DOWN */
DLL_MAIN
