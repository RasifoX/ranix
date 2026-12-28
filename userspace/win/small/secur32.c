/* SPDX-License-Identifier: EUPL-1.2 */
/* secur32.dll: there is no security package (TLS, Kerberos, NTLM); everybody hears so */
#include "small.h"
#define SECURITY_WIN32
#include <sspi.h>

EXPORT SECURITY_STATUS SEC_ENTRY AcquireCredentialsHandleA(LPSTR who, LPSTR pack, ULONG use, void *id, void *auth, SEC_GET_KEY_FN f, void *arg, PCredHandle h, PTimeStamp t) { (void)who; (void)pack; (void)use; (void)id; (void)auth; (void)f; (void)arg; (void)h; (void)t; return SEC_E_SECPKG_NOT_FOUND; }
EXPORT SECURITY_STATUS SEC_ENTRY AcquireCredentialsHandleW(LPWSTR who, LPWSTR pack, ULONG use, void *id, void *auth, SEC_GET_KEY_FN f, void *arg, PCredHandle h, PTimeStamp t) { (void)who; (void)pack; (void)use; (void)id; (void)auth; (void)f; (void)arg; (void)h; (void)t; return SEC_E_SECPKG_NOT_FOUND; }
EXPORT SECURITY_STATUS SEC_ENTRY InitializeSecurityContextA(PCredHandle c, PCtxtHandle x, SEC_CHAR *to, ULONG req, ULONG z, ULONG rep, PSecBufferDesc in, ULONG z2, PCtxtHandle n, PSecBufferDesc out, ULONG *attr, PTimeStamp t) { (void)c; (void)x; (void)to; (void)req; (void)z; (void)rep; (void)in; (void)z2; (void)n; (void)out; (void)attr; (void)t; return SEC_E_INVALID_HANDLE; }
EXPORT SECURITY_STATUS SEC_ENTRY FreeCredentialsHandle(PCredHandle h) { (void)h; return SEC_E_INVALID_HANDLE; }
EXPORT SECURITY_STATUS SEC_ENTRY DeleteSecurityContext(PCtxtHandle h) { (void)h; return SEC_E_INVALID_HANDLE; }
EXPORT SECURITY_STATUS SEC_ENTRY FreeContextBuffer(PVOID p) { (void)p; return SEC_E_INVALID_HANDLE; }
EXPORT SECURITY_STATUS SEC_ENTRY QueryContextAttributesA(PCtxtHandle h, ULONG a, void *b) { (void)h; (void)a; (void)b; return SEC_E_INVALID_HANDLE; }
EXPORT SECURITY_STATUS SEC_ENTRY EncryptMessage(PCtxtHandle h, ULONG q, PSecBufferDesc m, ULONG n) { (void)h; (void)q; (void)m; (void)n; return SEC_E_INVALID_HANDLE; }
EXPORT SECURITY_STATUS SEC_ENTRY DecryptMessage(PCtxtHandle h, PSecBufferDesc m, ULONG n, ULONG *q) { (void)h; (void)m; (void)n; (void)q; return SEC_E_INVALID_HANDLE; }
EXPORT SECURITY_STATUS SEC_ENTRY EnumerateSecurityPackagesA(PULONG n, PSecPkgInfoA *p) { *n = 0; *p = NULL; return SEC_E_OK; }
EXPORT SECURITY_STATUS SEC_ENTRY EnumerateSecurityPackagesW(PULONG n, PSecPkgInfoW *p) { *n = 0; *p = NULL; return SEC_E_OK; }
EXPORT SECURITY_STATUS SEC_ENTRY QuerySecurityPackageInfoA(LPSTR n, PSecPkgInfoA *p) { (void)n; *p = NULL; return SEC_E_SECPKG_NOT_FOUND; }
EXPORT SECURITY_STATUS SEC_ENTRY QuerySecurityPackageInfoW(LPWSTR n, PSecPkgInfoW *p) { (void)n; *p = NULL; return SEC_E_SECPKG_NOT_FOUND; }
/* what a table entry says that has no function of its own here */
static SECURITY_STATUS SEC_ENTRY absent(void) { return SEC_E_UNSUPPORTED_FUNCTION; }
#define FILL(X, T) \
	static T t; \
	void **p = (void **)&t.EnumerateSecurityPackages##X; \
	t.dwVersion = SECURITY_SUPPORT_PROVIDER_INTERFACE_VERSION; \
	while ((BYTE *)p < (BYTE *)(&t + 1)) *p++ = absent; \
	t.EnumerateSecurityPackages##X = EnumerateSecurityPackages##X; \
	t.QuerySecurityPackageInfo##X = QuerySecurityPackageInfo##X; \
	t.AcquireCredentialsHandle##X = AcquireCredentialsHandle##X; \
	t.FreeCredentialsHandle = FreeCredentialsHandle; \
	t.DeleteSecurityContext = DeleteSecurityContext; \
	t.FreeContextBuffer = FreeContextBuffer; \
	return &t
EXPORT PSecurityFunctionTableA SEC_ENTRY InitSecurityInterfaceA(void) { FILL(A, SecurityFunctionTableA); }
EXPORT PSecurityFunctionTableW SEC_ENTRY InitSecurityInterfaceW(void) { FILL(W, SecurityFunctionTableW); }
DLL_MAIN
