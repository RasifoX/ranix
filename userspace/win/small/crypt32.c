/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * crypt32.dll: Base64, and certificate stores that are empty. Certificates are
 * not decoded, so no chain can be built and nothing is ever said to be valid.
 */
#define WINIMPM
#define WINCRYPT32API
#include "small.h"
#include <wincrypt.h>

#define STORE 0x524f5453u
struct store { DWORD magic; LONG refs; };
static BOOL no(DWORD e) { SetLastError(e); return FALSE; }
static struct store *store(HCERTSTORE h) { struct store *s = h; return s && !((ULONG_PTR)h & 7) && s->magic == STORE ? s : NULL; }
static HCERTSTORE fresh(void) { struct store *s = HeapAlloc(GetProcessHeap(), 0, sizeof *s); if (s) *s = (struct store){ STORE, 1 }; return s; }

EXPORT HCERTSTORE WINAPI CertOpenStore(LPCSTR prov, DWORD enc, HCRYPTPROV_LEGACY p, DWORD f, const void *a)
{
	(void)enc; (void)p; (void)a;
	/* in memory, or one of the system's, which has nothing in it */
	if (prov != CERT_STORE_PROV_MEMORY && prov != CERT_STORE_PROV_COLLECTION && prov != CERT_STORE_PROV_SYSTEM_A && prov != CERT_STORE_PROV_SYSTEM_W) { SetLastError(ERROR_FILE_NOT_FOUND); return NULL; }
	(void)f;
	return fresh();
}
EXPORT HCERTSTORE WINAPI CertOpenSystemStoreA(HCRYPTPROV_LEGACY p, LPCSTR n) { (void)p; (void)n; return fresh(); }
EXPORT HCERTSTORE WINAPI CertOpenSystemStoreW(HCRYPTPROV_LEGACY p, LPCWSTR n) { (void)p; (void)n; return fresh(); }
EXPORT HCERTSTORE WINAPI CertDuplicateStore(HCERTSTORE h) { struct store *s = store(h); if (s) InterlockedIncrement(&s->refs); return h; }
EXPORT WINBOOL WINAPI CertCloseStore(HCERTSTORE h, DWORD f) { struct store *s = store(h); (void)f; if (!h) return TRUE; if (!s) return no(ERROR_INVALID_HANDLE); if (!InterlockedDecrement(&s->refs)) { s->magic = 0; HeapFree(GetProcessHeap(), 0, s); } return TRUE; }
EXPORT PCCERT_CONTEXT WINAPI CertEnumCertificatesInStore(HCERTSTORE h, PCCERT_CONTEXT c) { (void)h; (void)c; SetLastError(CRYPT_E_NOT_FOUND); return NULL; }
/* a collection shows what its stores have: nothing */
EXPORT WINBOOL WINAPI CertAddStoreToCollection(HCERTSTORE all, HCERTSTORE one, DWORD f, DWORD prio) { (void)f; (void)prio; return store(all) && (!one || store(one)) ? TRUE : no(ERROR_INVALID_HANDLE); }
EXPORT VOID WINAPI CertRemoveStoreFromCollection(HCERTSTORE all, HCERTSTORE one) { (void)all; (void)one; }
EXPORT PCCRL_CONTEXT WINAPI CertEnumCRLsInStore(HCERTSTORE h, PCCRL_CONTEXT c) { (void)h; (void)c; SetLastError(CRYPT_E_NOT_FOUND); return NULL; }
EXPORT WINBOOL WINAPI CertFreeCRLContext(PCCRL_CONTEXT c) { (void)c; return TRUE; }
EXPORT PCCERT_CONTEXT WINAPI CertFindCertificateInStore(HCERTSTORE h, DWORD e, DWORD f, DWORD t, const void *p, PCCERT_CONTEXT c) { (void)h; (void)e; (void)f; (void)t; (void)p; (void)c; SetLastError(CRYPT_E_NOT_FOUND); return NULL; }
EXPORT PCCERT_CONTEXT WINAPI CertCreateCertificateContext(DWORD e, const BYTE *b, DWORD n) { (void)e; (void)b; (void)n; SetLastError(ERROR_NOT_SUPPORTED); return NULL; }
EXPORT PCCERT_CONTEXT WINAPI CertDuplicateCertificateContext(PCCERT_CONTEXT c) { return c; }
EXPORT WINBOOL WINAPI CertFreeCertificateContext(PCCERT_CONTEXT c) { (void)c; return TRUE; }
/* there are no certificates, so no names: the empty text, which counts as one */
EXPORT DWORD WINAPI CertGetNameStringA(PCCERT_CONTEXT c, DWORD t, DWORD f, void *p, LPSTR out, DWORD n) { (void)c; (void)t; (void)f; (void)p; if (out && n) *out = 0; return 1; }
EXPORT DWORD WINAPI CertGetNameStringW(PCCERT_CONTEXT c, DWORD t, DWORD f, void *p, LPWSTR out, DWORD n) { (void)c; (void)t; (void)f; (void)p; if (out && n) *out = 0; return 1; }
EXPORT PCERT_EXTENSION WINAPI CertFindExtension(LPCSTR oid, DWORD n, CERT_EXTENSION e[]) { for (; oid && n; n--, e++) if (e->pszObjId && !_stricmp(e->pszObjId, oid)) return e; return NULL; }
EXPORT HCERTSTORE WINAPI PFXImportCertStore(CRYPT_DATA_BLOB *b, LPCWSTR pw, DWORD f) { (void)b; (void)pw; (void)f; SetLastError(ERROR_NOT_SUPPORTED); return NULL; }
EXPORT WINBOOL WINAPI CertAddCertificateContextToStore(HCERTSTORE h, PCCERT_CONTEXT c, DWORD d, PCCERT_CONTEXT *out) { (void)h; (void)c; (void)d; (void)out; return no(ERROR_NOT_SUPPORTED); }
EXPORT WINBOOL WINAPI CertAddCRLContextToStore(HCERTSTORE h, PCCRL_CONTEXT c, DWORD d, PCCRL_CONTEXT *out) { (void)h; (void)c; (void)d; (void)out; return no(ERROR_NOT_SUPPORTED); }
EXPORT WINBOOL WINAPI CertGetCertificateContextProperty(PCCERT_CONTEXT c, DWORD i, void *d, DWORD *n) { (void)c; (void)i; (void)d; (void)n; return no(CRYPT_E_NOT_FOUND); }
EXPORT WINBOOL WINAPI CertSetCertificateContextProperty(PCCERT_CONTEXT c, DWORD i, DWORD f, const void *d) { (void)c; (void)i; (void)f; (void)d; return no(ERROR_NOT_SUPPORTED); }
EXPORT WINBOOL WINAPI CertGetIntendedKeyUsage(DWORD e, PCERT_INFO c, BYTE *b, DWORD n) { (void)e; (void)c; (void)b; (void)n; return no(CRYPT_E_NOT_FOUND); }
EXPORT WINBOOL WINAPI CertGetEnhancedKeyUsage(PCCERT_CONTEXT c, DWORD f, PCERT_ENHKEY_USAGE u, DWORD *n) { (void)c; (void)f; (void)u; (void)n; return no(CRYPT_E_NOT_FOUND); }
EXPORT WINBOOL WINAPI CertCreateCertificateChainEngine(PCERT_CHAIN_ENGINE_CONFIG c, HCERTCHAINENGINE *out) { (void)c; (void)out; return no(ERROR_NOT_SUPPORTED); }
EXPORT VOID WINAPI CertFreeCertificateChainEngine(HCERTCHAINENGINE h) { (void)h; }
EXPORT WINBOOL WINAPI CertGetCertificateChain(HCERTCHAINENGINE e, PCCERT_CONTEXT c, LPFILETIME t, HCERTSTORE s, PCERT_CHAIN_PARA p, DWORD f, LPVOID r, PCCERT_CHAIN_CONTEXT *out) { (void)e; (void)c; (void)t; (void)s; (void)p; (void)f; (void)r; if (out) *out = NULL; return no(ERROR_NOT_SUPPORTED); }
EXPORT VOID WINAPI CertFreeCertificateChain(PCCERT_CHAIN_CONTEXT c) { (void)c; }
EXPORT WINBOOL WINAPI CertVerifyCertificateChainPolicy(LPCSTR p, PCCERT_CHAIN_CONTEXT c, PCERT_CHAIN_POLICY_PARA a, PCERT_CHAIN_POLICY_STATUS s) { (void)p; (void)c; (void)a; if (s) s->dwError = CERT_E_CHAINING; return no(ERROR_NOT_SUPPORTED); }
EXPORT WINBOOL WINAPI CryptDecodeObjectEx(DWORD e, LPCSTR t, const BYTE *b, DWORD n, DWORD f, PCRYPT_DECODE_PARA p, void *out, DWORD *max) { (void)e; (void)t; (void)b; (void)n; (void)f; (void)p; (void)out; (void)max; return no(ERROR_FILE_NOT_FOUND); }
EXPORT WINBOOL WINAPI CryptImportPublicKeyInfoEx2(DWORD e, PCERT_PUBLIC_KEY_INFO i, DWORD f, void *a, BCRYPT_KEY_HANDLE *out) { (void)e; (void)i; (void)f; (void)a; (void)out; return no(ERROR_NOT_SUPPORTED); }
EXPORT WINBOOL WINAPI CryptQueryObject(DWORD t, const void *o, DWORD c, DWORD fm, DWORD f, DWORD *e, DWORD *ct, DWORD *ft, HCERTSTORE *s, HCRYPTMSG *m, const void **x) { (void)t; (void)o; (void)c; (void)fm; (void)f; (void)e; (void)ct; (void)ft; (void)s; (void)m; (void)x; return no(CRYPT_E_NO_MATCH); }

static int b64(char c) { return c >= 'A' && c <= 'Z' ? c - 'A' : c >= 'a' && c <= 'z' ? c - 'a' + 26 : c >= '0' && c <= '9' ? c - '0' + 52 : c == '+' ? 62 : c == '/' ? 63 : -1; }
static const char *header(const char *s, const char *end, BOOL first)
{
	/* behind the line "-----BEGIN ...-----", or where "-----END" starts */
	int k = first ? 10 : 8;
	for (; end - s >= k; s++) if (!memcmp(s, first ? "-----BEGIN" : "-----END", k)) {
		if (!first) return s;
		for (s += 10; s + 5 <= end; s++) if (!memcmp(s, "-----", 5)) return s + 5;
	}
	return NULL;
}
EXPORT WINBOOL WINAPI CryptStringToBinaryA(LPCSTR s, DWORD n, DWORD f, BYTE *out, DWORD *max, DWORD *skip, DWORD *used)
{
	const char *p = s, *end, *h;
	DWORD k = 0, room = max ? *max : 0, v = 0, bits = 0, kind = f & 0xffff, pad = 0;
	if (!s || !max) return no(ERROR_INVALID_PARAMETER);
	end = s + (n ? n : strlen(s));
	if (kind == CRYPT_STRING_BINARY) { k = (DWORD)(end - s); *max = k; if (!out) return TRUE; if (room < k) return no(ERROR_MORE_DATA); memcpy(out, s, k); return TRUE; }
	if (kind != CRYPT_STRING_BASE64 && kind != CRYPT_STRING_BASE64HEADER && kind != CRYPT_STRING_ANY && kind != CRYPT_STRING_BASE64_ANY) return no(ERROR_NOT_SUPPORTED);
	if (kind != CRYPT_STRING_BASE64) {
		h = header(s, end, TRUE);
		if (!h && kind == CRYPT_STRING_BASE64HEADER) return no(ERROR_INVALID_DATA);
		if (h) { p = h; if ((h = header(p, end, FALSE))) end = h; kind = CRYPT_STRING_BASE64HEADER; } else kind = CRYPT_STRING_BASE64;
	}
	if (skip) *skip = (DWORD)(p - s);
	for (; p < end; p++) {
		int d = b64(*p);
		if (*p == '\r' || *p == '\n' || *p == ' ' || *p == '\t') continue;
		if (*p == '=') { pad++; continue; }
		if (d < 0 || pad) return no(ERROR_INVALID_DATA);
		v = v << 6 | d;
		if ((bits += 6) >= 8) { bits -= 8; if (out && k < room) out[k] = (BYTE)(v >> bits); k++; }
	}
	*max = k;
	if (used) *used = kind;
	return out && room < k ? no(ERROR_MORE_DATA) : TRUE;
}
/* no message is ever opened (CryptQueryObject finds none) */
EXPORT WINBOOL WINAPI CryptMsgClose(HCRYPTMSG m) { (void)m; return TRUE; }
EXPORT WINBOOL WINAPI CryptMsgGetParam(HCRYPTMSG m, DWORD t, DWORD i, void *o, DWORD *n) { (void)m; (void)t; (void)i; (void)o; (void)n; SetLastError(ERROR_INVALID_HANDLE); return FALSE; }
EXPORT DWORD WINAPI CertNameToStrW(DWORD e, PCERT_NAME_BLOB b, DWORD t, LPWSTR o, DWORD n) { (void)e; (void)b; (void)t; if (o && n) *o = 0; return 1; }
EXPORT WINBOOL WINAPI CertAddEncodedCertificateToStore(HCERTSTORE h, DWORD enc, const BYTE *b, DWORD n, DWORD d, PCCERT_CONTEXT *out) { (void)h; (void)enc; (void)b; (void)n; (void)d; if (out) *out = NULL; return no(ERROR_NOT_SUPPORTED); }
DLL_MAIN
