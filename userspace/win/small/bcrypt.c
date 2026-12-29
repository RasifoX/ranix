/* SPDX-License-Identifier: EUPL-1.2 */
/* bcrypt.dll: random numbers and hashes; other algorithms are not found */
#include "small.h"
#include <bcrypt.h>
#include "hash.h"

#define ALG 0x474c4142u
#define OBJ 0x48534842u
#define NOT_FOUND ((NTSTATUS)0xC0000225)
struct alg { DWORD magic; int kind; };          /* kind 0: random numbers */
struct obj { DWORD magic; BOOL done; struct hash c; };

static struct alg *alg(PVOID h) { struct alg *a = h; return a && !((ULONG_PTR)h & 7) && a->magic == ALG ? a : NULL; }
static struct obj *obj(PVOID h) { struct obj *a = h; return a && !((ULONG_PTR)h & 7) && a->magic == OBJ ? a : NULL; }

EXPORT NTSTATUS WINAPI BCryptGenRandom(BCRYPT_ALG_HANDLE h, PUCHAR p, ULONG n, ULONG f)
{
	if (!h ? !(f & BCRYPT_USE_SYSTEM_PREFERRED_RNG) : !alg(h)) return STATUS_INVALID_HANDLE;
	if (!p && n) return STATUS_INVALID_PARAMETER;
	return RtxRandom(p, n) ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}
EXPORT NTSTATUS WINAPI BCryptOpenAlgorithmProvider(BCRYPT_ALG_HANDLE *out, LPCWSTR id, LPCWSTR impl, ULONG f)
{
	int k;
	(void)impl;
	if (!out || !id) return STATUS_INVALID_PARAMETER;
	if (!_wcsicmp(id, BCRYPT_RNG_ALGORITHM)) k = 0;
	else if (!_wcsicmp(id, BCRYPT_MD5_ALGORITHM)) k = HASH_MD5;
	else if (!_wcsicmp(id, BCRYPT_SHA1_ALGORITHM)) k = HASH_SHA1;
	else if (!_wcsicmp(id, BCRYPT_SHA256_ALGORITHM)) k = HASH_SHA256;
	else return NOT_FOUND;
	if (f & BCRYPT_ALG_HANDLE_HMAC_FLAG) return STATUS_NOT_SUPPORTED;
	struct alg *a = HeapAlloc(GetProcessHeap(), 0, sizeof *a);
	if (!a) return STATUS_NO_MEMORY;
	*a = (struct alg){ ALG, k };
	*out = a;
	return STATUS_SUCCESS;
}
EXPORT NTSTATUS WINAPI BCryptCloseAlgorithmProvider(BCRYPT_ALG_HANDLE h, ULONG f) { struct alg *a = alg(h); (void)f; if (!a) return STATUS_INVALID_HANDLE; a->magic = 0; HeapFree(GetProcessHeap(), 0, a); return STATUS_SUCCESS; }
EXPORT NTSTATUS WINAPI BCryptGetProperty(BCRYPT_HANDLE h, LPCWSTR what, PUCHAR out, ULONG max, ULONG *got, ULONG f)
{
	struct alg *a = alg(h);
	struct obj *o = obj(h);
	int kind = a ? a->kind : o ? o->c.kind : 0;
	DWORD v;
	(void)f;
	if (!a && !o) return STATUS_INVALID_HANDLE;
	if (!got || !what) return STATUS_INVALID_PARAMETER;
	if (!kind) return STATUS_NOT_SUPPORTED;
	if (!_wcsicmp(what, BCRYPT_HASH_LENGTH)) v = hash_size(kind);
	else if (!_wcsicmp(what, BCRYPT_OBJECT_LENGTH)) v = sizeof(struct obj);
	else if (!_wcsicmp(what, BCRYPT_HASH_BLOCK_LENGTH)) v = 64;
	else return STATUS_NOT_SUPPORTED;
	*got = 4;
	if (!out) return STATUS_SUCCESS;
	if (max < 4) return STATUS_BUFFER_TOO_SMALL;
	memcpy(out, &v, 4);
	return STATUS_SUCCESS;
}
/* the object lives on the heap, whatever room the caller gives */
EXPORT NTSTATUS WINAPI BCryptCreateHash(BCRYPT_ALG_HANDLE h, BCRYPT_HASH_HANDLE *out, PUCHAR b, ULONG n, PUCHAR key, ULONG nk, ULONG f)
{
	struct alg *a = alg(h);
	(void)b; (void)n; (void)f;
	if (!a) return STATUS_INVALID_HANDLE;
	if (!a->kind || key || nk) return STATUS_NOT_SUPPORTED;
	struct obj *o = HeapAlloc(GetProcessHeap(), 0, sizeof *o);
	if (!o) return STATUS_NO_MEMORY;
	o->magic = OBJ;
	o->done = FALSE;
	hash_start(&o->c, a->kind);
	*out = o;
	return STATUS_SUCCESS;
}
EXPORT NTSTATUS WINAPI BCryptHashData(BCRYPT_HASH_HANDLE h, PUCHAR p, ULONG n, ULONG f) { struct obj *o = obj(h); (void)f; if (!o || o->done) return STATUS_INVALID_HANDLE; hash_add(&o->c, p, n); return STATUS_SUCCESS; }
EXPORT NTSTATUS WINAPI BCryptFinishHash(BCRYPT_HASH_HANDLE h, PUCHAR p, ULONG n, ULONG f) { struct obj *o = obj(h); (void)f; if (!o || o->done) return STATUS_INVALID_HANDLE; if (n != hash_size(o->c.kind)) return STATUS_INVALID_PARAMETER; hash_end(&o->c, p); o->done = TRUE; return STATUS_SUCCESS; }
EXPORT NTSTATUS WINAPI BCryptDestroyHash(BCRYPT_HASH_HANDLE h) { struct obj *o = obj(h); if (!o) return STATUS_INVALID_HANDLE; o->magic = 0; HeapFree(GetProcessHeap(), 0, o); return STATUS_SUCCESS; }
/* no provider hands out keys */
EXPORT NTSTATUS WINAPI BCryptDestroyKey(BCRYPT_KEY_HANDLE h) { (void)h; return STATUS_INVALID_HANDLE; }
EXPORT NTSTATUS WINAPI BCryptEncrypt(BCRYPT_KEY_HANDLE h, PUCHAR in, ULONG n, VOID *pad, PUCHAR iv, ULONG niv, PUCHAR out, ULONG max, ULONG *got, ULONG f) { (void)h; (void)in; (void)n; (void)pad; (void)iv; (void)niv; (void)out; (void)max; (void)got; (void)f; return STATUS_INVALID_HANDLE; }
EXPORT NTSTATUS WINAPI BCryptDecrypt(BCRYPT_KEY_HANDLE h, PUCHAR in, ULONG n, VOID *pad, PUCHAR iv, ULONG niv, PUCHAR out, ULONG max, ULONG *got, ULONG f) { (void)h; (void)in; (void)n; (void)pad; (void)iv; (void)niv; (void)out; (void)max; (void)got; (void)f; return STATUS_INVALID_HANDLE; }
/* which algorithms an administrator has put in order for TLS: nothing is configured */
EXPORT NTSTATUS WINAPI BCryptEnumContextFunctions(ULONG table, LPCWSTR ctx, ULONG itf, ULONG *n, PCRYPT_CONTEXT_FUNCTIONS *out)
{
	(void)table; (void)ctx; (void)itf;
	if (!n) return STATUS_INVALID_PARAMETER;
	*n = 0;
	if (out) *out = NULL;
	return STATUS_NOT_FOUND;
}
EXPORT VOID WINAPI BCryptFreeBuffer(PVOID p) { if (p) HeapFree(GetProcessHeap(), 0, p); }
DLL_MAIN
