/* SPDX-License-Identifier: EUPL-1.2 */
/* t_sys.c: advapi32 (registry, security, hashes) and the small DLLs beside it */
#define _WIN32_WINNT 0x0A00
#include <winsock2.h>
#include <windows.h>
#include <sddl.h>
#include <aclapi.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <bcrypt.h>
#include <rpc.h>
#include <shlwapi.h>
#include <dbghelp.h>
#include <psapi.h>
#include "check.h"
#ifndef NTE_BAD_KEYSET
#define NTE_BAD_KEYSET 0x80090016
#endif

static void registry(void)
{
	HKEY k, s;
	DWORD how, type, n, v = 0x12345678, sub, vals;
	char b[64];
	WCHAR w[64];
#define ROOT "Software\\RanixTest\\sys"
	RegDeleteTreeA(HKEY_CURRENT_USER, ROOT);
	IS(RegOpenKeyExA(HKEY_CURRENT_USER, ROOT, 0, KEY_READ, &k) == ERROR_FILE_NOT_FOUND);
	IS(!RegCreateKeyExA(HKEY_CURRENT_USER, ROOT, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &k, &how) && how == REG_CREATED_NEW_KEY);
	IS(!RegSetValueExA(k, "Text", 0, REG_SZ, (BYTE *)"value", 6) && !RegSetValueExW(k, L"num", 0, REG_DWORD, (BYTE *)&v, 4) && !RegSetValueExW(k, NULL, 0, REG_SZ, (BYTE *)L"def", 8));
	n = sizeof b;
	IS(!RegQueryValueExA(k, "TEXT", NULL, &type, (BYTE *)b, &n) && type == REG_SZ && n == 6 && !strcmp(b, "value"));     /* names have no case */
	n = 4;
	IS(RegQueryValueExW(k, L"text", NULL, NULL, (BYTE *)w, &n) == ERROR_MORE_DATA && n == 12);
	n = 4; v = 0;
	IS(!RegQueryValueExA(k, "num", NULL, &type, (BYTE *)&v, &n) && type == REG_DWORD && v == 0x12345678);
	IS(RegQueryValueExA(k, "none", NULL, NULL, NULL, NULL) == ERROR_FILE_NOT_FOUND);
	IS(!RegCreateKeyExA(k, "a\\b/c", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &s, &how) && how == REG_CREATED_NEW_KEY);           /* a slash is a letter like others */
	RegCloseKey(s);
	IS(!RegQueryInfoKeyA(k, NULL, NULL, NULL, &sub, NULL, NULL, &vals, NULL, NULL, NULL, NULL) && sub == 1 && vals == 3);
	n = sizeof b;
	IS(!RegEnumKeyExA(k, 0, b, &n, NULL, NULL, NULL, NULL) && !strcmp(b, "a") && n == 1);
	n = sizeof b;
	IS(RegEnumKeyExA(k, 1, b, &n, NULL, NULL, NULL, NULL) == ERROR_NO_MORE_ITEMS);
	IS(RegDeleteKeyA(k, "a") == ERROR_ACCESS_DENIED);         /* it has a key in it */
	IS(!RegDeleteValueA(k, "text") && RegDeleteValueA(k, "text") == ERROR_FILE_NOT_FOUND);
	/* stored without its end */
	memset(w, 0x55, sizeof w);
	n = sizeof w;
	IS(!RegSetValueExW(k, L"open", 0, REG_SZ, (BYTE *)L"abc", 6) && !RegGetValueW(k, NULL, L"open", RRF_RT_REG_SZ, NULL, w, &n) && n == 8 && !wcscmp(w, L"abc"));
	n = 6;
	IS(RegGetValueW(k, NULL, L"open", RRF_RT_REG_SZ, NULL, w, &n) == ERROR_MORE_DATA && n == 8);
	RegCloseKey(k);
	IS(!RegDeleteTreeA(HKEY_CURRENT_USER, ROOT) && RegOpenKeyExA(HKEY_CURRENT_USER, ROOT, 0, KEY_READ, &k) == ERROR_FILE_NOT_FOUND);
	n = sizeof b;
	IS(!RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"CurrentBuild", RRF_RT_REG_SZ, NULL, w, (n = sizeof w, &n)) && !wcscmp(w, L"19045"));
}

static void security(void)
{
	HANDLE t;
	BYTE b[512], e[SECURITY_MAX_SID_SIZE];
	DWORD n, m = sizeof e;
	char *s, name[64], dom[64];
	SID_NAME_USE use;
	PSID p;
	IS(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t));
	NOT(GetTokenInformation(t, TokenUser, NULL, 0, &n), ERROR_INSUFFICIENT_BUFFER);
	IS(GetTokenInformation(t, TokenUser, b, sizeof b, &n));
	PSID me = ((TOKEN_USER *)b)->User.Sid;
	IS(IsValidSid(me) && ConvertSidToStringSidA(me, &s) && !strncmp(s, "S-1-", 4) && ConvertStringSidToSidA(s, &p) && EqualSid(p, me));
	LocalFree(p);
	LocalFree(s);
	n = sizeof name; m = sizeof dom;
	IS(LookupAccountSidA(NULL, me, name, &n, dom, &m, &use) && use == SidTypeUser);
	char user[64];
	n = sizeof user;
	IS(GetUserNameA(user, &n) && !strcmp(user, name) && n == strlen(user) + 1);
	m = sizeof e;
	IS(CreateWellKnownSid(WinWorldSid, NULL, e, &m) && ConvertSidToStringSidA(e, &s) && !strcmp(s, "S-1-1-0"));
	BOOL in = FALSE;
	IS(CheckTokenMembership(NULL, e, &in) && in);
	NOT(ConvertStringSidToSidA("S-1-x", &p), ERROR_INVALID_SID);
	/* a descriptor of one's own */
	BYTE a[256];
	SECURITY_DESCRIPTOR d;
	PACL got;
	BOOL there, def;
	void *ace;
	IS(InitializeAcl((ACL *)a, sizeof a, ACL_REVISION) && AddAccessAllowedAce((ACL *)a, ACL_REVISION, GENERIC_READ, e) && AddAccessDeniedAce((ACL *)a, ACL_REVISION, DELETE, me));
	IS(((ACL *)a)->AceCount == 2 && GetAce((ACL *)a, 1, &ace) && ((ACE_HEADER *)ace)->AceType == ACCESS_DENIED_ACE_TYPE && EqualSid(&((ACCESS_DENIED_ACE *)ace)->SidStart, me));
	IS(InitializeSecurityDescriptor(&d, SECURITY_DESCRIPTOR_REVISION) && SetSecurityDescriptorDacl(&d, TRUE, (ACL *)a, FALSE) && IsValidSecurityDescriptor(&d));
	IS(GetSecurityDescriptorDacl(&d, &there, &got, &def) && there && got == (ACL *)a);
	/* what may be read only is not granted for writing, whatever else is asked */
	GENERIC_MAPPING map = { FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS };
	PRIVILEGE_SET ps;
	DWORD granted, np = sizeof ps;
	BOOL status;
	HANDLE imp;
	IS(InitializeAcl((ACL *)a, sizeof a, ACL_REVISION) && AddAccessAllowedAce((ACL *)a, ACL_REVISION, FILE_GENERIC_READ, e) && SetSecurityDescriptorOwner(&d, e, FALSE) && SetSecurityDescriptorGroup(&d, e, FALSE));
	IS(ImpersonateSelf(SecurityImpersonation) && OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &imp));
	IS(AccessCheck(&d, imp, MAXIMUM_ALLOWED, &map, &ps, &np, &granted, &status) && status && (granted & FILE_GENERIC_READ) == FILE_GENERIC_READ && !(granted & FILE_WRITE_DATA));
	IS(AccessCheck(&d, imp, MAXIMUM_ALLOWED | FILE_WRITE_DATA, &map, &ps, &np, &granted, &status) && !status && !granted);
	IS(AccessCheck(&d, imp, FILE_READ_DATA, &map, &ps, &np, &granted, &status) && status && granted == FILE_READ_DATA);
	CloseHandle(imp);
	IS(RevertToSelf());
	NOT(OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &imp), ERROR_NO_TOKEN);
	/* the owner of a file made here is this user */
	PSECURITY_DESCRIPTOR sd;
	CloseHandle(CreateFileA("own.tmp", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL));
	IS(!GetNamedSecurityInfoA("own.tmp", SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &p, NULL, &got, NULL, &sd) && EqualSid(p, me) && got && got->AceCount);
	LocalFree(sd);
	DeleteFileA("own.tmp");
	CloseHandle(t);
	NOT(OpenSCManagerA(NULL, NULL, SC_MANAGER_CONNECT), RPC_S_SERVER_UNAVAILABLE);           /* there is no service manager */
}

static int same(const BYTE *v, const char *hex) { char t[3]; for (int i = 0; hex[2 * i]; i++) { sprintf(t, "%02x", v[i]); if (memcmp(t, hex + 2 * i, 2)) return 0; } return 1; }
static void hashes(void)
{
	static const struct { ALG_ID a; const WCHAR *n; const char *abc, *many; } h[] = {     /* of "abc" and of a million times 'a': RFC 1321, FIPS 180 */
		{ CALG_MD5, BCRYPT_MD5_ALGORITHM, "900150983cd24fb0d6963f7d28e17f72", "7707d6ae4e027c70eea2a935c2296f21" },
		{ CALG_SHA1, BCRYPT_SHA1_ALGORITHM, "a9993e364706816aba3e25717850c26c9cd0d89d", "34aa973cd4c4daa4f61eeb2bdbad27316534016f" },
		{ CALG_SHA_256, BCRYPT_SHA256_ALGORITHM, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0" } };
	static BYTE many[1000];
	HCRYPTPROV p;
	HCRYPTHASH x;
	BYTE v[32], r[16] = { 0 }, r2[16] = { 0 };
	DWORD n;
	memset(many, 'a', sizeof many);
	NOT(CryptAcquireContextA(&p, "no such container", NULL, PROV_RSA_AES, 0), NTE_BAD_KEYSET);
	IS(CryptAcquireContextA(&p, NULL, NULL, PROV_RSA_AES, CRYPT_VERIFYCONTEXT));
	IS(CryptGenRandom(p, 16, r) && !BCryptGenRandom(NULL, r2, 16, BCRYPT_USE_SYSTEM_PREFERRED_RNG) && memcmp(r, r2, 16));
	for (int i = 0; i < 3; i++) {
		BCRYPT_ALG_HANDLE a;
		BCRYPT_HASH_HANDLE bh;
		IS(CryptCreateHash(p, h[i].a, 0, 0, &x) && CryptHashData(x, (BYTE *)"abc", 3, 0) && (n = 32, CryptGetHashParam(x, HP_HASHVAL, v, &n, 0)) && n == strlen(h[i].abc) / 2 && same(v, h[i].abc));
		CryptDestroyHash(x);
		IS(!BCryptOpenAlgorithmProvider(&a, h[i].n, NULL, 0) && !BCryptCreateHash(a, &bh, NULL, 0, NULL, 0, 0));
		for (int k = 0; k < 1000; k++) BCryptHashData(bh, many, k & 1 ? 999 : 1000, 0);
		for (int k = 0; k < 500; k++) BCryptHashData(bh, many, 1, 0);
		IS(!BCryptFinishHash(bh, v, n, 0) && same(v, h[i].many));
		IS(BCryptFinishHash(bh, v, n, 0) < 0 && BCryptHashData(bh, many, 1, 0) < 0);                /* once only */
		BCryptDestroyHash(bh);
		BCryptCloseAlgorithmProvider(a, 0);
	}
	CryptReleaseContext(p, 0);
	n = sizeof v;
	IS(CryptStringToBinaryA("-----BEGIN X-----\r\nSGVsbG8=\r\n-----END X-----\r\n", 0, CRYPT_STRING_BASE64HEADER, v, &n, NULL, NULL) && n == 5 && !memcmp(v, "Hello", 5));
	NOT(CryptStringToBinaryA("SG*s", 0, CRYPT_STRING_BASE64, v, &n, NULL, NULL), ERROR_INVALID_DATA);
}

static void others(void)
{
	ULONG n = 0, m;
	IS(GetAdaptersAddresses(AF_UNSPEC, 0, NULL, NULL, &n) == ERROR_BUFFER_OVERFLOW && n);
	IP_ADAPTER_ADDRESSES *a = HeapAlloc(GetProcessHeap(), 0, n), *i;
	int loop = 0;
	IS(!GetAdaptersAddresses(AF_UNSPEC, 0, NULL, a, &n));
	for (i = a; i; i = i->Next) if (i->IfType == IF_TYPE_SOFTWARE_LOOPBACK) loop++;
	IS(loop == 1);
	IS(!ConvertLengthToIpv4Mask(20, &m) && m == htonl(0xfffff000));
	UUID u, v;
	RPC_STATUS st;
	IS(!UuidCreate(&u) && !UuidCreate(&v) && !UuidEqual(&u, &v, &st) && u.Data3 >> 12 == 4);
	char p[64] = "C:\\dir\\file.txt", q[8] = "C:\\";
	IS(!strcmp(PathFindFileNameA(p), "file.txt") && !strcmp(PathFindExtensionA(p), ".txt") && PathRemoveFileSpecA(p) && !strcmp(p, "C:\\dir") && PathRemoveFileSpecA(p) && !strcmp(p, "C:\\") && !PathRemoveFileSpecA(q));
	static const char *const canon[][2] = { { "C:\\a\\..\\b\\.\\c", "C:\\b\\c" }, { "C:\\a\\..", "C:\\" }, { "C:\\..\\..\\x", "C:\\x" }, { "C:\\a\\b\\", "C:\\a\\b\\" }, { "\\\\s\\h\\..\\x", "\\\\s\\h\\x" }, { "a\\..", "\\" }, { "C:", "C:\\" } };
	static const char *const comb[][3] = { { "C:\\a", "b.txt", "C:\\a\\b.txt" }, { "C:\\a\\", "..\\b", "C:\\b" }, { "C:\\a", "\\b", "C:\\b" }, { "C:\\a", "D:\\b", "D:\\b" }, { "C:\\a", "", "C:\\a" }, { "", "b", "b" } };
	char o[MAX_PATH], lng[2 * MAX_PATH];
	for (unsigned k = 0; k < sizeof canon / sizeof *canon; k++) IS(PathCanonicalizeA(o, canon[k][0]) && !strcmp(o, canon[k][1]));
	for (unsigned k = 0; k < sizeof comb / sizeof *comb; k++) IS(PathCombineA(o, comb[k][0], comb[k][1]) == o && !strcmp(o, comb[k][2]));
	strcpy(o, "C:\\a");
	IS(PathAppendA(o, "\\b\\c.txt") && !strcmp(o, "C:\\a\\b\\c.txt"));
	memset(lng, 'x', sizeof lng); lng[sizeof lng - 1] = 0;
	IS(!PathAppendA(o, lng) && !*o);
	/* a version resource made by hand: nothing of it may be read or written past its end */
	{
		static const WCHAR name[][20] = { L"VS_VERSION_INFO", L"StringFileInfo", L"040904b0", L"ProductName" };
		static WORD d[700];
		DWORD at[4], i = 0, len = 0;
		void *v;
		UINT vn;
		for (int k = 0; k < 4; k++) { at[k] = i; d[i / 2 + 1] = k == 3 ? 4 : 0; d[i / 2 + 2] = k > 0; wcscpy((WCHAR *)&d[i / 2 + 3], name[k]); i = (i + 6 + 2 * ((DWORD)wcslen(name[k]) + 1) + 3) & ~3u; }
		memcpy(&d[i / 2], L"L\x00fc" L"a", 8); i += 8; len = i;
		for (int k = 0; k < 4; k++) d[at[k] / 2] = (WORD)(i - at[k]);
		memset((char *)d + len, 0x5a, sizeof d - len);
		IS(VerQueryValueW(d, L"\\StringFileInfo\\040904B0\\productname", &v, &vn) && vn == 4 && !wcscmp(v, L"L\x00fc" L"a"));
		IS(VerQueryValueA(d, "\\StringFileInfo\\040904b0\\ProductName", &v, &vn) && vn == strlen(v) + 1 && *(char *)v == 'L' && ((BYTE *)d)[3 * ((len + 3) & ~3u) + 4] == 0x5a);
		IS(!VerQueryValueA(d, "\\StringFileInfo\\040904b0\\Nothing", &v, &vn));
		/* a text that says it has a character and has no room for one */
		for (int k = 0; k < 4; k++) d[at[k] / 2] -= 8;
		d[at[3] / 2 + 1] = 1;
		len -= 8;
		memset((char *)d + len, 0x5a, sizeof d - len);
		v = NULL; vn = 77;
		IS(VerQueryValueW(d, L"\\StringFileInfo\\040904b0\\ProductName", &v, &vn) && !vn);
		vn = 77;
		IS(VerQueryValueA(d, "\\StringFileInfo\\040904b0\\ProductName", &v, &vn) && !vn);
		vn = 1;
		for (DWORD k = len; k < sizeof d; k++) vn &= ((BYTE *)d)[k] == 0x5a;
		IS(vn);
		d[at[3] / 2] = 0x7ff0;
		IS(!VerQueryValueA(d, "\\StringFileInfo\\040904b0\\ProductName", &v, &vn));
	}
	DWORD kind = 99;
	char self[MAX_PATH];
	GetModuleFileNameA(NULL, self, sizeof self);
	IS(GetBinaryTypeA(self, &kind) && kind == SCS_64BIT_BINARY && !GetBinaryTypeA("C:\\nothing.exe", &kind));
	WCHAR w[64];
	IS(IdnToAscii(0, L"b\x00fc" L"cher.example", -1, w, 64) == 22 && !wcscmp(w, L"xn--bcher-kva.example"));
	IS(IdnToUnicode(0, L"xn--bcher-kva.example", -1, w, 64) == 15 && !wcscmp(w, L"b\x00fc" L"cher.example"));
	/* LDAP: no call without a session says that it worked; the numbers are those of wldap32 */
	HMODULE ld = LoadLibraryA("wldap32.dll");
	int yes = 0, found = 0;
	for (int k = 10; ld && k < 327; k++) { ULONG_PTR (*fn)(void *) = (void *)GetProcAddress(ld, (LPCSTR)(ULONG_PTR)k); if (fn) { found++; yes += !fn(NULL); } }
	IS(found == 317 && !yes);
	PROCESS_MEMORY_COUNTERS c = { .cb = sizeof c };
	IS(GetProcessMemoryInfo(GetCurrentProcess(), &c, sizeof c) && c.WorkingSetSize);
	/* the stack from here: the first frame in this program, then the C runtime, then kernel32 */
	CONTEXT x;
	STACKFRAME64 f = { 0 };
	int frames = 0, mine = 0;
	RtlCaptureContext(&x);
	SymInitialize(GetCurrentProcess(), NULL, TRUE);
	while (frames < 50 && StackWalk64(IMAGE_FILE_MACHINE_AMD64, GetCurrentProcess(), GetCurrentThread(), &f, &x, NULL, NULL, NULL, NULL)) { frames++; mine += SymGetModuleBase64(GetCurrentProcess(), f.AddrPC.Offset) == (DWORD64)GetModuleHandleA(NULL); }
	IS(frames >= 3 && frames < 50 && mine >= 2);
}

/* ---- a completion port with many threads ---- */
static HANDLE port, turn;
static LONG taken, sum, last, plain;
static DWORD WINAPI worker(LPVOID me)
{
	DWORD n; ULONG_PTR key; LPOVERLAPPED ov;
	while (GetQueuedCompletionStatus(port, &n, &key, &ov, INFINITE) && key) {
		InterlockedIncrement(&taken);
		InterlockedExchangeAdd(&sum, n);
		InterlockedExchange(&last, (LONG)(LONG_PTR)me);
		if (key == 2) SetEvent(turn);
	}
	return 0;
}
static DWORD WINAPI several(LPVOID me)
{
	OVERLAPPED_ENTRY e[5];
	ULONG n, i;
	for (;;) {
		if (!GetQueuedCompletionStatusEx(port, e, 5, &n, 3, FALSE)) { if (GetLastError() == WAIT_TIMEOUT) continue; return 1; }
		for (i = 0; i < n; i++) {
			if (!e[i].lpCompletionKey) { while (++i < n) PostQueuedCompletionStatus(port, e[i].dwNumberOfBytesTransferred, e[i].lpCompletionKey, NULL); return 0; }
			InterlockedIncrement(&taken);
			InterlockedExchangeAdd(&sum, e[i].dwNumberOfBytesTransferred);
		}
	}
}
static DWORD WINAPI poster(LPVOID x) { (void)x; for (int i = 1; i <= 5000; i++) PostQueuedCompletionStatus(port, i, 1, NULL); return 0; }
static DWORD WINAPI looks(LPVOID x) { (void)x; if (WaitForSingleObject(port, 5000) == WAIT_OBJECT_0) plain = 1; return 0; }
static void ports(void)
{
	HANDLE t[40], p[4];
	DWORD n; ULONG_PTR key; LPOVERLAPPED ov;
	port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0);
	turn = CreateEventW(NULL, FALSE, FALSE, NULL);
	for (int i = 0; i < 40; i++) { t[i] = CreateThread(NULL, 65536, worker, (void *)(LONG_PTR)(i + 1), 0, NULL); Sleep(2); }
	Sleep(50);
	/* the thread that waited last gets the work, and does so again */
	for (int i = 0; i < 3; i++) { PostQueuedCompletionStatus(port, 0, 2, NULL); IS(WaitForSingleObject(turn, 5000) == WAIT_OBJECT_0 && last == 40); Sleep(20); }
	taken = sum = 0;
	for (int i = 0; i < 30; i++) PostQueuedCompletionStatus(port, 0, 0, NULL);
	IS(WaitForMultipleObjects(30, t + 10, TRUE, 10000) == WAIT_OBJECT_0);
	for (int i = 10; i < 40; i++) { CloseHandle(t[i]); t[i] = CreateThread(NULL, 65536, several, NULL, 0, NULL); }
	for (int i = 0; i < 4; i++) p[i] = CreateThread(NULL, 0, poster, NULL, 0, NULL);
	IS(WaitForMultipleObjects(4, p, TRUE, 30000) == WAIT_OBJECT_0);
	for (int i = 0; i < 1000 && taken < 20000; i++) Sleep(10);
	IS(taken == 20000 && sum == 4 * 12502500);
	for (int i = 0; i < 40; i++) PostQueuedCompletionStatus(port, 0, 0, NULL);
	IS(WaitForMultipleObjects(40, t, TRUE, 10000) == WAIT_OBJECT_0);
	for (int i = 0; i < 40; i++) CloseHandle(t[i]);
	for (int i = 0; i < 4; i++) CloseHandle(p[i]);
	/* a wait for the port itself takes nothing */
	t[0] = CreateThread(NULL, 0, looks, NULL, 0, NULL);
	Sleep(20);
	PostQueuedCompletionStatus(port, 7, 1, NULL);
	IS(WaitForSingleObject(t[0], 5000) == WAIT_OBJECT_0 && plain);
	IS(GetQueuedCompletionStatus(port, &n, &key, &ov, 0) && n == 7);
	NOT(GetQueuedCompletionStatus(port, &n, &key, &ov, 0), WAIT_TIMEOUT);
	CloseHandle(t[0]);
	CloseHandle(port);
	CloseHandle(turn);
}

/* ---- what Python and Node ask for ---- */
#include <aclapi.h>
#include <evntprov.h>
#include <netioapi.h>
#include <pathcch.h>
static int canon_is(const WCHAR *in, const WCHAR *more, ULONG f, const WCHAR *want)
{
	WCHAR b[400];
	HRESULT e = PathCchCombineEx(b, 400, in, more, f);
	if (!e && !wcscmp(b, want)) return 1;
	printf("%ls + %ls: %lx %ls, not %ls\n", in, more ? more : L"", e, b, want);
	return 0;
}
static void paths(void)
{
	static const struct { const WCHAR *p; int root; } r[] = { { L"C:\\a", 3 }, { L"C:a", 2 }, { L"\\a", 1 }, { L"\\\\srv\\share\\a", 12 }, { L"\\\\?\\C:\\a", 7 }, { L"\\\\?\\UNC\\srv\\share\\a", 18 } };
	const WCHAR *e;
	WCHAR b[400], *l;
	for (int i = 0; i < 6; i++) IS(PathCchSkipRoot(r[i].p, &e) == S_OK && e - r[i].p == r[i].root);
	IS(PathCchSkipRoot(L"a\\b", &e) == E_INVALIDARG && PathCchSkipRoot(L"", &e) == E_INVALIDARG);
	IS(canon_is(L"C:\\a\\.\\b\\..\\c", NULL, 0, L"C:\\a\\c") && canon_is(L"C:\\..\\..\\x", NULL, 0, L"C:\\x") && canon_is(L"C:", NULL, 0, L"C:\\") && canon_is(L"", NULL, 0, L"\\"));
	IS(canon_is(L"C:\\a", L"b\\", 0, L"C:\\a\\b\\") && canon_is(L"C:\\a", L"..", 0, L"C:\\") && canon_is(L"C:\\a\\b", L"\\c", 0, L"C:\\c") && canon_is(L"C:\\a", L"D:\\c", 0, L"D:\\c"));
	IS(canon_is(L"\\\\srv\\share\\a", L"..\\..\\b", 0, L"\\\\srv\\share\\b") && canon_is(L"C:\\a. \\b", NULL, 0, L"C:\\a\\b") && canon_is(L"C:\\a", NULL, 0x10 /* extended */, L"\\\\?\\C:\\a"));
	for (int i = 0; i < 300; i++) b[i] = 'x';
	b[300] = 0;
	IS(PathCchCombine(b + 301, 99, L"C:\\", b) == HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE) && !b[301]);
	IS(PathAllocCombine(L"C:\\", b, PATHCCH_ALLOW_LONG_PATHS, &l) == S_OK && !wcsncmp(l, L"\\\\?\\C:\\xxx", 10) && wcslen(l) == 307);
	LocalFree(l);
	IS(PathCchCombine(b, 5, L"C:\\a", L"b") == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER) && !*b);
	wcscpy(b, L"C:\\a\\b.txt");
	IS(PathCchRenameExtension(b, 400, L"py") == S_OK && !wcscmp(b, L"C:\\a\\b.py") && PathCchAddExtension(b, 400, L".x") == S_FALSE && PathCchRemoveExtension(b, 400) == S_OK && PathCchRemoveFileSpec(b, 400) == S_OK && !wcscmp(b, L"C:\\a"));
	IS(PathCchAppend(b, 400, L"\\z") == S_OK && !wcscmp(b, L"C:\\a\\z") && PathCchStripToRoot(b, 400) == S_OK && PathCchIsRoot(b) && PathCchRemoveBackslash(b, 400) == S_FALSE && PathCchRemoveFileSpec(b, 400) == S_FALSE);
}
static LONG told_first, told_type = -1, told_index;
static VOID NETIOAPI_API_ changed(PVOID c, PMIB_IPINTERFACE_ROW r, MIB_NOTIFICATION_TYPE t) { (void)c; if (t == MibInitialNotification) InterlockedIncrement(&told_first); else { told_index = r->InterfaceIndex; told_type = t; } }
static void interfaces(void)
{
	MIB_IF_TABLE2 *t;
	char a[IF_MAX_STRING_SIZE + 1];
	WCHAR w[IF_MAX_STRING_SIZE + 1];
	NET_LUID l, m;
	NET_IFINDEX i;
	HANDLE h;
	IS(!GetIfTable2(&t) && t->NumEntries > 0);
	int loop = 0;
	for (ULONG k = 0; k < t->NumEntries; k++) {
		MIB_IF_ROW2 *r = &t->Table[k];
		loop += r->Type == IF_TYPE_SOFTWARE_LOOPBACK;
		IS(if_indextoname(r->InterfaceIndex, a) == a && if_nametoindex(a) == r->InterfaceIndex);
		IS(!ConvertInterfaceIndexToLuid(r->InterfaceIndex, &l) && l.Value == r->InterfaceLuid.Value && !ConvertInterfaceLuidToIndex(&l, &i) && i == r->InterfaceIndex);
		IS(!ConvertInterfaceLuidToNameW(&l, w, 257) && !ConvertInterfaceNameToLuidW(w, &m) && m.Value == l.Value && ConvertInterfaceLuidToNameA(&l, a, 1) == ERROR_NOT_ENOUGH_MEMORY);
	}
	IS(loop == 1);
	FreeMibTable(t);
	IS(!if_nametoindex("no-such-one") && !if_indextoname(99999, a) && ConvertInterfaceIndexToLuid(99999, &l) == ERROR_FILE_NOT_FOUND);
	SOCKADDR_INET to = { .Ipv4 = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) } }, best;
	MIB_IPFORWARD_ROW2 r;
	IS(!GetBestRoute2(NULL, 0, NULL, &to, 0, &r, &best) && r.Loopback && r.InterfaceIndex && best.Ipv4.sin_addr.s_addr == htonl(INADDR_LOOPBACK) && !r.NextHop.Ipv4.sin_addr.s_addr);
	IS(!NotifyIpInterfaceChange(AF_UNSPEC, changed, NULL, TRUE, &h) && h);
	for (int k = 0; k < 200 && !told_first; k++) Sleep(5);
	IS(told_first == 1 && !CancelMibChangeNotify2(h) && told_type == -1);
}
static void lists(void)
{
	BYTE me[SECURITY_MAX_SID_SIZE], all[SECURITY_MAX_SID_SIZE];
	DWORD n = sizeof all;
	PACL a = NULL, b = NULL, d;
	PSID own;
	PSECURITY_DESCRIPTOR sd;
	ACCESS_ALLOWED_ACE *e;
	EXPLICIT_ACCESSW x[2] = { 0 };
	HANDLE f = CreateFileW(L"acl.tmp", GENERIC_READ | GENERIC_WRITE | WRITE_DAC, 0, NULL, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, NULL);
	IS(CreateWellKnownSid(WinWorldSid, NULL, all, &n));
	IS(!GetSecurityInfo(f, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &own, NULL, &d, NULL, &sd) && CopySid(sizeof me, me, own));
	x[0] = (EXPLICIT_ACCESSW){ GENERIC_READ, SET_ACCESS, 0, { .TrusteeForm = TRUSTEE_IS_SID, .ptstrName = (LPWSTR)all } };
	x[1] = (EXPLICIT_ACCESSW){ GENERIC_ALL, SET_ACCESS, 0, { .TrusteeForm = TRUSTEE_IS_SID, .ptstrName = (LPWSTR)me } };
	IS(!SetEntriesInAclW(2, x, NULL, &a) && a->AceCount == 2);
	/* added to it, one denied and first, one taken away */
	x[0].grfAccessMode = GRANT_ACCESS; x[0].grfAccessPermissions = GENERIC_WRITE;
	IS(!SetEntriesInAclW(1, x, a, &b) && b->AceCount == 2 && GetAce(b, 0, (void **)&e) && e->Mask == (GENERIC_READ | GENERIC_WRITE) && EqualSid(&e->SidStart, all));
	LocalFree(b);
	x[0].grfAccessMode = DENY_ACCESS;
	IS(!SetEntriesInAclW(1, x, a, &b) && b->AceCount == 3 && GetAce(b, 0, (void **)&e) && e->Header.AceType == ACCESS_DENIED_ACE_TYPE);
	LocalFree(b);
	x[0].grfAccessMode = REVOKE_ACCESS;
	IS(!SetEntriesInAclW(1, x, a, &b) && b->AceCount == 1 && GetAce(b, 0, (void **)&e) && EqualSid(&e->SidStart, me));
	/* the list becomes the rights of the file, and is read back */
	for (int i = 0; i < 2; i++) {
		TRUSTEEW t = { .TrusteeForm = TRUSTEE_IS_SID, .ptstrName = (LPWSTR)all };
		ACCESS_MASK m = 0xdead;
		PSECURITY_DESCRIPTOR s2;
		IS(!SetSecurityInfo(f, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, i ? b : a, NULL));
		IS(!GetSecurityInfo(f, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &d, NULL, &s2) && !GetEffectiveRightsFromAclW(d, &t, &m) && !(m & FILE_WRITE_DATA) && !!(m & FILE_READ_DATA) == !i);
		LocalFree(s2);
	}
	/* denied to a group that I am in, allowed to everyone: a mode would turn it round */
	BYTE users[SECURITY_MAX_SID_SIZE], auth[SECURITY_MAX_SID_SIZE];
	DWORD k1 = sizeof users, k2 = sizeof auth;
	IS(CreateWellKnownSid(WinBuiltinUsersSid, NULL, users, &k1) && CreateWellKnownSid(WinAuthenticatedUserSid, NULL, auth, &k2));
	for (int i = 0; i < 2; i++) {
		TRUSTEEW t = { .TrusteeForm = TRUSTEE_IS_SID, .ptstrName = (LPWSTR)all };
		ACCESS_MASK m = 0xdead;
		PSECURITY_DESCRIPTOR s2;
		PACL c = NULL;
		x[0] = (EXPLICIT_ACCESSW){ FILE_WRITE_DATA, DENY_ACCESS, 0, { .TrusteeForm = TRUSTEE_IS_SID, .ptstrName = (LPWSTR)(i ? auth : users) } };
		x[1] = (EXPLICIT_ACCESSW){ GENERIC_READ | GENERIC_WRITE, SET_ACCESS, 0, { .TrusteeForm = TRUSTEE_IS_SID, .ptstrName = (LPWSTR)all } };
		IS(!SetEntriesInAclW(2, x, NULL, &c) && SetSecurityInfo(f, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, c, NULL) == ERROR_NOT_SUPPORTED);
		IS(!GetSecurityInfo(f, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, NULL, NULL, &d, NULL, &s2) && !GetEffectiveRightsFromAclW(d, &t, &m) && !(m & FILE_WRITE_DATA));
		LocalFree(s2);
		LocalFree(c);
	}
	/* a grant takes away only its own part of a deny */
	PACL c = NULL, g = NULL;
	x[0] = (EXPLICIT_ACCESSW){ FILE_READ_DATA | FILE_WRITE_DATA, DENY_ACCESS, 0, { .TrusteeForm = TRUSTEE_IS_SID, .ptstrName = (LPWSTR)me } };
	IS(!SetEntriesInAclW(1, x, NULL, &c));
	x[0].grfAccessMode = GRANT_ACCESS; x[0].grfAccessPermissions = FILE_READ_DATA;
	IS(!SetEntriesInAclW(1, x, c, &g) && g->AceCount == 2 && GetAce(g, 0, (void **)&e) && e->Header.AceType == ACCESS_DENIED_ACE_TYPE && e->Mask == FILE_WRITE_DATA && GetAce(g, 1, (void **)&e) && e->Header.AceType == ACCESS_ALLOWED_ACE_TYPE && e->Mask == FILE_READ_DATA);
	LocalFree(g);
	x[0].grfAccessPermissions = GENERIC_READ;
	IS(!SetEntriesInAclW(1, x, c, &g) && g->AceCount == 2 && GetAce(g, 0, (void **)&e) && e->Mask == (FILE_READ_DATA | FILE_WRITE_DATA));
	LocalFree(g);
	x[0].grfAccessPermissions = GENERIC_ALL;
	IS(!SetEntriesInAclW(1, x, c, &g) && g->AceCount == 1);
	LocalFree(g);
	/* a grant for the children only leaves the deny on the object itself */
	x[0].grfInheritance = SUB_CONTAINERS_AND_OBJECTS_INHERIT | INHERIT_ONLY;
	IS(!SetEntriesInAclW(1, x, c, &g) && g->AceCount == 2 && GetAce(g, 0, (void **)&e) && e->Header.AceType == ACCESS_DENIED_ACE_TYPE && e->Mask == (FILE_READ_DATA | FILE_WRITE_DATA));
	LocalFree(g);
	LocalFree(c);
	IS(SetSecurityInfo(f, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION, all, NULL, NULL, NULL) == ERROR_INVALID_OWNER);
	LocalFree(a); LocalFree(b); LocalFree(sd);
	CloseHandle(f);
}
static void small_ones(void)
{
	static const GUID id = { 1, 2, 3, { 4 } };
	static const EVENT_DESCRIPTOR ev = { 0 };
	REGHANDLE h;
	UUID u, v;
	HKEY k;
	char s[100];
	IS(!EventRegister(&id, NULL, NULL, &h) && !EventEnabled(h, &ev) && !EventWriteTransfer(h, &ev, NULL, NULL, 0, NULL) && !EventUnregister(h) && EventWrite(0, &ev, 0, NULL) == ERROR_INVALID_HANDLE);
	IS(!RegConnectRegistryW(NULL, HKEY_LOCAL_MACHINE, &k) && k && !RegCloseKey(k) && RegConnectRegistryW(L"\\\\no-such-computer", HKEY_LOCAL_MACHINE, &k) == ERROR_BAD_NETPATH);
	IS(RegSaveKeyW(HKEY_CURRENT_USER, L"x", NULL) == ERROR_PRIVILEGE_NOT_HELD);
	IS(UnDecorateSymbolName("?run@Isolate@v8@@QEAAXXZ", s, 100, UNDNAME_NAME_ONLY) == 16 && !strcmp(s, "v8::Isolate::run"));
	IS(UnDecorateSymbolName("??1Foo@bar@@QEAA@XZ", s, 100, UNDNAME_NAME_ONLY) && !strcmp(s, "bar::Foo::~Foo") && UnDecorateSymbolName("??2@YAPEAX_K@Z", s, 100, UNDNAME_NAME_ONLY) && !strcmp(s, "operator new"));
	IS(UnDecorateSymbolName("?a@b@@YAXXZ", s, 3, 0) == 2 && !strcmp(s, "b:") && UnDecorateSymbolName("main", s, 100, 0) == 4 && !strcmp(s, "main") && UnDecorateSymbolName("?a", s, 100, 0) == 2);
	IS(UuidCreateSequential(&u) == RPC_S_UUID_LOCAL_ONLY && UuidCreateSequential(&v) == RPC_S_UUID_LOCAL_ONLY && memcmp(&u, &v, 16) && !memcmp(u.Data4, v.Data4, 8) && u.Data3 >> 12 == 1);
	IS(!UuidFromStringW((RPC_WSTR)L"00112233-4455-6677-8899-AABBccddeeff", &u) && u.Data1 == 0x112233 && u.Data3 == 0x6677 && u.Data4[7] == 0xff && UuidFromStringW((RPC_WSTR)L"00112233-4455-6677-8899-AABBccddeef", &u) == RPC_S_INVALID_STRING_UUID);
	HCERTSTORE c = CertOpenStore(CERT_STORE_PROV_COLLECTION, 0, 0, 0, NULL), r = CertOpenSystemStoreA(0, "ROOT");
	IS(c && r && CertAddStoreToCollection(c, r, 0, 0) && !CertEnumCertificatesInStore(c, NULL) && GetLastError() == (DWORD)CRYPT_E_NOT_FOUND && !CertEnumCRLsInStore(c, NULL));
	CertCloseStore(r, 0);
	CertCloseStore(c, 0);
	/* one key for each processor */
	SYSTEM_INFO si;
	DWORD mhz, m = 4;
	GetSystemInfo(&si);
	for (DWORD i = 0; i <= si.dwNumberOfProcessors; i++) {
		snprintf(s, sizeof s, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\%lu", i);
		LSTATUS e = RegGetValueA(HKEY_LOCAL_MACHINE, s, "~MHz", RRF_RT_REG_DWORD, NULL, &mhz, &m);
		if (i == si.dwNumberOfProcessors) IS(e == ERROR_FILE_NOT_FOUND); else if (e || !mhz) IS(!e && mhz);
	}
	m = sizeof s;
	IS(!RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "VendorIdentifier", RRF_RT_REG_SZ, NULL, s, &m) && m == 13 && strlen(s) == 12);
	m = 5;
	IS(RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", "VendorIdentifier", RRF_RT_REG_SZ, NULL, s, &m) == ERROR_MORE_DATA && m == 13);
	IS(GetModuleHandleA("kernelbase.dll") && GetProcAddress(GetModuleHandleA("kernelbase"), "PathCchSkipRoot"));
	/* without a console there is no title, and it is said why */
	WCHAR w[300];
	SetLastError(0);
	DWORD n = GetConsoleTitleW(w, 300);
	IS(n || GetLastError() == ERROR_INVALID_HANDLE);
}

int main(void)
{
	ports();
	setvbuf(stdout, NULL, _IONBF, 0);
	registry();
	security();
	hashes();
	others();
	paths();
	interfaces();
	lists();
	small_ones();
	return END("t_sys");
}
