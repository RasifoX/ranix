/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * crypt.c: the old CryptoAPI: random numbers and hashes. There are no keys and
 * no key containers; calls about them say that the provider has no such thing.
 */
#include "adv.h"
#include "../small/hash.h"

#define PROV 0x564f5250u
#define HASH 0x48534148u
struct prov { DWORD magic, type; };
struct hashobj { DWORD magic; ALG_ID alg; BOOL done; struct hash c; BYTE v[32]; };
static const char provider[] = "Microsoft Enhanced RSA and AES Cryptographic Provider";

static struct prov *prov(HCRYPTPROV h) { struct prov *p = (void *)h; if (h > 0xffff && !(h & 7) && p->magic == PROV) return p; SetLastError(NTE_BAD_UID); return NULL; }
static struct hashobj *obj(HCRYPTHASH h) { struct hashobj *p = (void *)h; if (h > 0xffff && !(h & 7) && p->magic == HASH) return p; SetLastError(NTE_BAD_HASH); return NULL; }

EXPORT WINBOOL WINAPI CryptAcquireContextW(HCRYPTPROV *out, LPCWSTR box, LPCWSTR name, DWORD type, DWORD flags)
{
	(void)name;
	if (!out) return fail(ERROR_INVALID_PARAMETER);
	*out = 0;
	if (type != PROV_RSA_FULL && type != PROV_RSA_AES) return fail(NTE_PROV_TYPE_NOT_DEF);
	/* a container keeps keys: a named one is never there, and none can be made */
	if (flags & CRYPT_NEWKEYSET) return fail(NTE_PERM);
	if (flags & CRYPT_DELETEKEYSET || (box && *box && !(flags & CRYPT_VERIFYCONTEXT))) return fail(NTE_BAD_KEYSET);
	struct prov *p = alloc(sizeof *p);
	if (!p) return fail(ERROR_NOT_ENOUGH_MEMORY);
	*p = (struct prov){ PROV, type };
	*out = (HCRYPTPROV)p;
	return TRUE;
}
EXPORT WINBOOL WINAPI CryptAcquireContextA(HCRYPTPROV *out, LPCSTR box, LPCSTR name, DWORD type, DWORD flags) { (void)name; return CryptAcquireContextW(out, box && *box ? L"?" : NULL, NULL, type, flags); }
EXPORT WINBOOL WINAPI CryptReleaseContext(HCRYPTPROV h, DWORD f) { struct prov *p = prov(h); (void)f; if (!p) return FALSE; p->magic = 0; release(p); return TRUE; }
EXPORT WINBOOL WINAPI CryptGenRandom(HCRYPTPROV h, DWORD n, BYTE *b) { return prov(h) && RtxRandom(b, n); }
EXPORT WINBOOL WINAPI CryptEnumProvidersW(DWORD i, DWORD *z, DWORD f, DWORD *type, LPWSTR out, DWORD *n)
{
	DWORD need = sizeof provider * 2, room = n ? *n : 0;
	(void)z; (void)f;
	if (!n || !type) return fail(ERROR_INVALID_PARAMETER);
	if (i) return fail(ERROR_NO_MORE_ITEMS);
	*type = PROV_RSA_AES;
	*n = need;
	if (!out) return TRUE;
	if (room < need) return fail(ERROR_MORE_DATA);
	for (ULONG k = 0; k < sizeof provider; k++) out[k] = provider[k];
	return TRUE;
}
EXPORT WINBOOL WINAPI CryptGetProvParam(HCRYPTPROV h, DWORD what, BYTE *out, DWORD *n, DWORD f)
{
	struct prov *p = prov(h);
	DWORD v = 0, need = 4, room = n ? *n : 0;
	(void)f;
	if (!p) return FALSE;
	if (!n) return fail(ERROR_INVALID_PARAMETER);
	switch (what) {
	case PP_NAME: need = sizeof provider; break;
	case PP_IMPTYPE: v = CRYPT_IMPL_SOFTWARE; break;
	case PP_VERSION: v = 0x200; break;
	case PP_PROVTYPE: v = p->type; break;
	case PP_ENUMCONTAINERS: return fail(ERROR_NO_MORE_ITEMS);
	default: return fail(NTE_BAD_TYPE);
	}
	*n = need;
	if (!out) return TRUE;
	if (room < need) return fail(ERROR_MORE_DATA);
	memcpy(out, what == PP_NAME ? (void *)provider : (void *)&v, need);
	return TRUE;
}

EXPORT WINBOOL WINAPI CryptCreateHash(HCRYPTPROV h, ALG_ID alg, HCRYPTKEY key, DWORD f, HCRYPTHASH *out)
{
	int kind = alg == CALG_MD5 ? HASH_MD5 : alg == CALG_SHA1 ? HASH_SHA1 : alg == CALG_SHA_256 ? HASH_SHA256 : 0;
	(void)f;
	if (!prov(h)) return FALSE;
	if (!kind || key) return fail(NTE_BAD_ALGID);
	struct hashobj *o = alloc(sizeof *o);
	if (!o) return fail(ERROR_NOT_ENOUGH_MEMORY);
	o->magic = HASH;
	o->alg = alg;
	hash_start(&o->c, kind);
	*out = (HCRYPTHASH)o;
	return TRUE;
}
EXPORT WINBOOL WINAPI CryptHashData(HCRYPTHASH h, const BYTE *d, DWORD n, DWORD f) { struct hashobj *o = obj(h); (void)f; if (!o) return FALSE; if (o->done) return fail(NTE_BAD_HASH_STATE); hash_add(&o->c, d, n); return TRUE; }
EXPORT WINBOOL WINAPI CryptGetHashParam(HCRYPTHASH h, DWORD what, BYTE *out, DWORD *n, DWORD f)
{
	struct hashobj *o = obj(h);
	(void)f;
	if (!o) return FALSE;
	if (!n) return fail(ERROR_INVALID_PARAMETER);
	DWORD v = what == HP_ALGID ? o->alg : hash_size(o->c.kind), need = what == HP_HASHVAL ? v : 4, room = *n;
	if (what != HP_ALGID && what != HP_HASHSIZE && what != HP_HASHVAL) return fail(NTE_BAD_TYPE);
	*n = need;
	if (!out) return TRUE;
	if (room < need) return fail(ERROR_MORE_DATA);
	if (what == HP_HASHVAL) { if (!o->done) { hash_end(&o->c, o->v); o->done = TRUE; } memcpy(out, o->v, need); } else memcpy(out, &v, 4);
	return TRUE;
}
EXPORT WINBOOL WINAPI CryptDestroyHash(HCRYPTHASH h) { struct hashobj *o = obj(h); if (!o) return FALSE; o->magic = 0; release(o); return TRUE; }
/* only signing would use a value set from outside */
EXPORT WINBOOL WINAPI CryptSetHashParam(HCRYPTHASH h, DWORD what, const BYTE *d, DWORD f) { (void)what; (void)d; (void)f; return obj(h) ? fail(NTE_BAD_TYPE) : FALSE; }
EXPORT WINBOOL WINAPI CryptSignHashW(HCRYPTHASH h, DWORD spec, LPCWSTR t, DWORD f, BYTE *out, DWORD *n) { (void)spec; (void)t; (void)f; (void)out; (void)n; return obj(h) ? fail(NTE_NO_KEY) : FALSE; }
EXPORT WINBOOL WINAPI CryptGetUserKey(HCRYPTPROV h, DWORD spec, HCRYPTKEY *out) { (void)spec; if (out) *out = 0; return prov(h) ? fail(NTE_NO_KEY) : FALSE; }
EXPORT WINBOOL WINAPI CryptGenKey(HCRYPTPROV h, ALG_ID a, DWORD f, HCRYPTKEY *out) { (void)a; (void)f; if (out) *out = 0; return prov(h) ? fail(NTE_BAD_ALGID) : FALSE; }
EXPORT WINBOOL WINAPI CryptImportKey(HCRYPTPROV h, const BYTE *d, DWORD n, HCRYPTKEY k, DWORD f, HCRYPTKEY *out) { (void)d; (void)n; (void)k; (void)f; if (out) *out = 0; return prov(h) ? fail(NTE_BAD_ALGID) : FALSE; }
/* no key was ever handed out */
EXPORT WINBOOL WINAPI CryptDestroyKey(HCRYPTKEY k) { (void)k; return fail(NTE_BAD_KEY); }
EXPORT WINBOOL WINAPI CryptExportKey(HCRYPTKEY k, HCRYPTKEY e, DWORD t, DWORD f, BYTE *d, DWORD *n) { (void)k; (void)e; (void)t; (void)f; (void)d; (void)n; return fail(NTE_BAD_KEY); }
EXPORT WINBOOL WINAPI CryptEncrypt(HCRYPTKEY k, HCRYPTHASH h, WINBOOL last, DWORD f, BYTE *d, DWORD *n, DWORD m) { (void)k; (void)h; (void)last; (void)f; (void)d; (void)n; (void)m; return fail(NTE_BAD_KEY); }
EXPORT WINBOOL WINAPI CryptDecrypt(HCRYPTKEY k, HCRYPTHASH h, WINBOOL last, DWORD f, BYTE *d, DWORD *n) { (void)k; (void)h; (void)last; (void)f; (void)d; (void)n; return fail(NTE_BAD_KEY); }
/* RtlGenRandom */
EXPORT BOOLEAN WINAPI SystemFunction036(PVOID p, ULONG n) { return RtxRandom(p, n); }
