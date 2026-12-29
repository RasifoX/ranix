/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * sec.c: who somebody is and what somebody may do. The users and groups of the
 * system have the SIDs S-1-22-1-UID and S-1-22-2-GID, and the security of a file
 * is made from its owner, group and mode. Every process and thread acts as the
 * user it was started by; there is one token, and any handle to it is good.
 */
#include "adv.h"

static DWORD acting;                    /* TLS: this thread was given a token */
BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID r) { (void)r; if (why == DLL_PROCESS_ATTACH) { DisableThreadLibraryCalls(h); acting = TlsAlloc(); } return acting != TLS_OUT_OF_INDEXES; }

static BOOL ok(NTSTATUS st) { return NT_SUCCESS(st) ? TRUE : fail(RtlNtStatusToDosError(st)); }

/* a SID with room for eight numbers */
typedef union { SID s; struct { BYTE rev, count; SID_IDENTIFIER_AUTHORITY a; DWORD sub[8]; }; } SIDBUF;
static void sid_set(SIDBUF *b, BYTE auth, BYTE n, DWORD s0, DWORD s1) { memset(b, 0, sizeof *b); b->rev = 1; b->count = n; b->a.Value[5] = auth; b->sub[0] = s0; b->sub[1] = s1; }
static void sid_unix(SIDBUF *b, int kind, DWORD id) { sid_set(b, 22, 2, kind, id); }
static void sid_one(SIDBUF *b, BYTE auth, DWORD sub) { sid_set(b, auth, 1, sub, 0); }
static void sid_builtin(SIDBUF *b, DWORD rid) { sid_set(b, 5, 2, 32, rid); }

/* ---- SIDs ------------------------------------------------------------------------------------------- */

EXPORT WINBOOL WINAPI IsValidSid(PSID s) { return RtlValidSid(s); }
EXPORT WINBOOL WINAPI EqualSid(PSID a, PSID b) { return RtlEqualSid(a, b); }
EXPORT WINBOOL WINAPI EqualPrefixSid(PSID a, PSID b) { return RtlEqualPrefixSid(a, b); }
EXPORT DWORD WINAPI GetLengthSid(PSID s) { return RtlLengthSid(s); }
EXPORT DWORD WINAPI GetSidLengthRequired(UCHAR n) { return 8 + 4 * n; }
EXPORT WINBOOL WINAPI CopySid(DWORD max, PSID d, PSID s) { return ok(RtlCopySid(max, d, s)); }
EXPORT WINBOOL WINAPI InitializeSid(PSID s, PSID_IDENTIFIER_AUTHORITY a, BYTE n) { return ok(RtlInitializeSid(s, a, n)); }
EXPORT PSID_IDENTIFIER_AUTHORITY WINAPI GetSidIdentifierAuthority(PSID s) { return &((SID *)s)->IdentifierAuthority; }
EXPORT PDWORD WINAPI GetSidSubAuthority(PSID s, DWORD i) { return &((SID *)s)->SubAuthority[i]; }
EXPORT PUCHAR WINAPI GetSidSubAuthorityCount(PSID s) { return &((SID *)s)->SubAuthorityCount; }
EXPORT PVOID WINAPI FreeSid(PSID s) { return RtlFreeSid(s); }
EXPORT WINBOOL WINAPI AllocateAndInitializeSid(PSID_IDENTIFIER_AUTHORITY a, BYTE n, DWORD s0, DWORD s1, DWORD s2, DWORD s3, DWORD s4, DWORD s5, DWORD s6, DWORD s7, PSID *out) { return ok(RtlAllocateAndInitializeSid(a, n, s0, s1, s2, s3, s4, s5, s6, s7, out)); }
EXPORT WINBOOL WINAPI CreateWellKnownSid(WELL_KNOWN_SID_TYPE t, PSID domain, PSID out, DWORD *n)
{
	SIDBUF b;
	(void)domain;
	switch (t) {
	case WinNullSid: sid_one(&b, 0, 0); break;
	case WinWorldSid: sid_one(&b, 1, 0); break;
	case WinCreatorOwnerSid: sid_one(&b, 3, 0); break;
	case WinCreatorGroupSid: sid_one(&b, 3, 1); break;
	case WinNetworkSid: sid_one(&b, 5, 2); break;
	case WinInteractiveSid: sid_one(&b, 5, 4); break;
	case WinServiceSid: sid_one(&b, 5, 6); break;
	case WinAnonymousSid: sid_one(&b, 5, 7); break;
	case WinAuthenticatedUserSid: sid_one(&b, 5, 11); break;
	case WinLocalSystemSid: sid_one(&b, 5, 18); break;
	case WinLocalServiceSid: sid_one(&b, 5, 19); break;
	case WinNetworkServiceSid: sid_one(&b, 5, 20); break;
	case WinBuiltinAdministratorsSid: sid_builtin(&b, 544); break;
	case WinBuiltinUsersSid: sid_builtin(&b, 545); break;
	case WinBuiltinGuestsSid: sid_builtin(&b, 546); break;
	default: return fail(ERROR_INVALID_PARAMETER);
	}
	DWORD k = RtlLengthSid(&b.s), room = *n;
	*n = k;
	if (!out || room < k) return fail(ERROR_INSUFFICIENT_BUFFER);
	memcpy(out, &b, k);
	return TRUE;
}

EXPORT WINBOOL WINAPI ConvertSidToStringSidW(PSID s, LPWSTR *out)
{
	WCHAR t[256];
	UNICODE_STRING u = { 0, sizeof t, t };
	if (!out) return fail(ERROR_INVALID_PARAMETER);
	if (!ok(RtlConvertSidToUnicodeString(&u, s, FALSE))) return FALSE;
	if (!(*out = LocalAlloc(LPTR, u.Length + 2))) return FALSE;
	memcpy(*out, t, u.Length);
	return TRUE;
}
EXPORT WINBOOL WINAPI ConvertSidToStringSidA(PSID s, LPSTR *out)
{
	WCHAR *w;
	if (!out) return fail(ERROR_INVALID_PARAMETER);
	if (!ConvertSidToStringSidW(s, &w)) return FALSE;
	int n = lstrlenW(w) + 1;
	if ((*out = LocalAlloc(LPTR, n))) for (int i = 0; i < n; i++) (*out)[i] = (char)w[i];
	LocalFree(w);
	return *out != NULL;
}

static ULONG64 num(const WCHAR **s, BOOL *good)
{
	ULONG64 v = 0;
	int base = 10;
	const WCHAR *p = *s;
	if (p[0] == '0' && (p[1] | 32) == 'x') { base = 16; p += 2; }
	const WCHAR *b = p;
	for (;; p++) {
		int d = *p >= '0' && *p <= '9' ? *p - '0' : (*p | 32) >= 'a' && (*p | 32) <= 'f' ? (*p | 32) - 'a' + 10 : 99;
		if (d >= base) break;
		v = v * base + d;
	}
	if (p == b) *good = FALSE;
	*s = p;
	return v;
}
/* "S-1-..." or two letters of SDDL; *s goes behind it */
static BOOL sid_parse(const WCHAR **s, SIDBUF *b)
{
	static const struct { char n[3]; BYTE a, builtin; WORD r; } two[] = {
		{ "WD", 1, 0, 0 }, { "CO", 3, 0, 0 }, { "CG", 3, 0, 1 }, { "NU", 5, 0, 2 }, { "IU", 5, 0, 4 }, { "SU", 5, 0, 6 }, { "AN", 5, 0, 7 }, { "AU", 5, 0, 11 }, { "RC", 5, 0, 12 },
		{ "SY", 5, 0, 18 }, { "LS", 5, 0, 19 }, { "NS", 5, 0, 20 }, { "BA", 5, 1, 544 }, { "BU", 5, 1, 545 }, { "BG", 5, 1, 546 }, { "PU", 5, 1, 547 },
		{ "LW", 16, 0, 4096 }, { "ME", 16, 0, 8192 }, { "HI", 16, 0, 12288 }, { "SI", 16, 0, 16384 } };
	const WCHAR *p = *s;
	BOOL good = TRUE;
	for (ULONG i = 0; i < COUNT(two); i++) if (p[0] == two[i].n[0] && p[1] == two[i].n[1]) {
		if (two[i].builtin) sid_builtin(b, two[i].r); else sid_one(b, two[i].a, two[i].r);
		*s = p + 2;
		return TRUE;
	}
	if ((p[0] | 32) != 's' || p[1] != '-' || p[2] != '1' || p[3] != '-') return FALSE;
	p += 4;
	ULONG64 a = num(&p, &good);
	memset(b, 0, sizeof *b);
	b->rev = 1;
	for (int i = 0; i < 6; i++) b->a.Value[i] = (BYTE)(a >> (40 - 8 * i));
	while (good && *p == '-' && b->count < 8) { p++; b->sub[b->count++] = (DWORD)num(&p, &good); }
	*s = p;
	return good && b->count && *p != '-';
}
EXPORT WINBOOL WINAPI ConvertStringSidToSidW(LPCWSTR s, PSID *out)
{
	SIDBUF b;
	if (!s || !out) return fail(ERROR_INVALID_PARAMETER);
	if (!sid_parse(&s, &b) || *s) return fail(ERROR_INVALID_SID);
	if (!(*out = LocalAlloc(LPTR, RtlLengthSid(&b.s)))) return FALSE;
	memcpy(*out, &b, RtlLengthSid(&b.s));
	return TRUE;
}
EXPORT WINBOOL WINAPI ConvertStringSidToSidA(LPCSTR s, PSID *out) { WCHAR *w = wide(s); BOOL r = ConvertStringSidToSidW(w, out); release(w); return r; }

/* ---- names of users and groups --------------------------------------------------------------------------- */

char *slurp(const char *path, SIZE_T *n)
{
	int fd = (int)lx(LX_open, path, 0x80000, 0);
	SIZE_T max = 65536, k = 0;
	char *b;
	if (fd < 0 || !(b = alloc(max))) return NULL;
	for (;;) {
		LONG_PTR r = lx(LX_read, fd, b + k, max - k - 1);
		if (r <= 0) break;
		k += r;
		if (k == max - 1) { char *c = HeapReAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, b, max *= 2); if (!c) break; b = c; }
	}
	lx(LX_close, fd);
	b[k] = 0;
	if (n) *n = k;
	return b;
}
/* name: the id of a line "name:x:id:"; no name: the name of *id goes to out */
static BOOL account(BOOL group, const char *name, DWORD *id, char *out, int max)
{
	char *b = slurp(group ? "/etc/group" : "/etc/passwd", NULL), *p = b;
	BOOL hit = FALSE;
	while (p && *p && !hit) {
		char *end = p, *f[3] = { p, NULL, NULL };
		int k = 1;
		for (; *end && *end != '\n'; end++) if (*end == ':') { *end = 0; if (k < 3) f[k++] = end + 1; }
		BOOL more = *end;
		*end = 0;
		if (k == 3) {
			DWORD v = 0;
			for (char *q = f[2]; *q >= '0' && *q <= '9'; q++) v = v * 10 + *q - '0';
			if (name ? !_stricmp(name, f[0]) : v == *id) { hit = TRUE; if (name) *id = v; if (out) lstrcpynA(out, f[0], max); }
		}
		p = more ? end + 1 : end;
	}
	release(b);
	return hit;
}

static BOOL give_text(const char *s, void *out, DWORD *max, BOOL w)
{
	DWORD n = w ? (DWORD)MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0) : (DWORD)strlen(s) + 1, room = *max;
	if (!out || room < n) { *max = n; return FALSE; }
	if (w) MultiByteToWideChar(CP_UTF8, 0, s, -1, out, n); else memcpy(out, s, n);
	*max = n - 1;
	return TRUE;
}
static BOOL user_name(void *out, DWORD *max, BOOL w)
{
	char t[128];
	DWORD id = (DWORD)lx(LX_geteuid);
	if (!max) return fail(ERROR_INVALID_PARAMETER);
	if (!account(FALSE, NULL, &id, t, sizeof t)) _snprintf(t, sizeof t, "%u", id);
	if (!give_text(t, out, max, w)) return fail(ERROR_INSUFFICIENT_BUFFER);
	++*max;                                 /* here the count has the 0 in it */
	return TRUE;
}
EXPORT WINBOOL WINAPI GetUserNameW(LPWSTR out, LPDWORD max) { return user_name(out, max, TRUE); }
EXPORT WINBOOL WINAPI GetUserNameA(LPSTR out, LPDWORD max) { return user_name(out, max, FALSE); }

static const struct { const char *name, *domain; BYTE a, builtin; WORD r; BYTE use; } known[] = {
	{ "Everyone", "", 1, 0, 0, SidTypeWellKnownGroup }, { "Authenticated Users", "NT AUTHORITY", 5, 0, 11, SidTypeWellKnownGroup }, { "SYSTEM", "NT AUTHORITY", 5, 0, 18, SidTypeWellKnownGroup },
	{ "LOCAL SERVICE", "NT AUTHORITY", 5, 0, 19, SidTypeWellKnownGroup }, { "NETWORK SERVICE", "NT AUTHORITY", 5, 0, 20, SidTypeWellKnownGroup },
	{ "Administrators", "BUILTIN", 5, 1, 544, SidTypeAlias }, { "Users", "BUILTIN", 5, 1, 545, SidTypeAlias }, { "Guests", "BUILTIN", 5, 1, 546, SidTypeAlias } };

static BOOL sid_name(PSID s, void *name, DWORD *nn, void *dom, DWORD *nd, PSID_NAME_USE use, BOOL w)
{
	const SID *p = s;
	char t[128];
	const char *d = "";
	if (!RtlValidSid(s) || !nn || !nd) return fail(ERROR_INVALID_PARAMETER);
	if (p->SubAuthorityCount == 2 && p->IdentifierAuthority.Value[5] == 22 && (p->SubAuthority[0] == 1 || p->SubAuthority[0] == 2)) {
		DWORD id = p->SubAuthority[1];
		if (!account(p->SubAuthority[0] == 2, NULL, &id, t, sizeof t)) return fail(ERROR_NONE_MAPPED);
		*use = p->SubAuthority[0] == 2 ? SidTypeGroup : SidTypeUser;
		d = p->SubAuthority[0] == 2 ? "Unix Group" : "Unix User";
	} else {
		ULONG i;
		SIDBUF b;
		for (i = 0; i < COUNT(known); i++) {
			if (known[i].builtin) sid_builtin(&b, known[i].r); else sid_one(&b, known[i].a, known[i].r);
			if (RtlEqualSid(&b.s, s)) break;
		}
		if (i == COUNT(known)) return fail(ERROR_NONE_MAPPED);
		lstrcpyA(t, known[i].name);
		d = known[i].domain;
		*use = known[i].use;
	}
	BOOL a = give_text(t, name, nn, w), b = give_text(d, dom, nd, w);
	return a && b ? TRUE : fail(ERROR_INSUFFICIENT_BUFFER);
}
EXPORT WINBOOL WINAPI LookupAccountSidW(LPCWSTR sys, PSID s, LPWSTR name, LPDWORD nn, LPWSTR dom, LPDWORD nd, PSID_NAME_USE use) { (void)sys; return sid_name(s, name, nn, dom, nd, use, TRUE); }
EXPORT WINBOOL WINAPI LookupAccountSidA(LPCSTR sys, PSID s, LPSTR name, LPDWORD nn, LPSTR dom, LPDWORD nd, PSID_NAME_USE use) { (void)sys; return sid_name(s, name, nn, dom, nd, use, FALSE); }

static BOOL name_sid(const char *name, PSID out, DWORD *n, void *dom, DWORD *nd, PSID_NAME_USE use, BOOL w)
{
	SIDBUF b;
	DWORD id;
	const char *d;
	ULONG i;
	if (!name || !n || !nd) return fail(ERROR_INVALID_PARAMETER);
	for (const char *p = name; *p; p++) if (*p == '\\') name = p + 1;
	for (i = 0; i < COUNT(known) && _stricmp(name, known[i].name); i++) ;
	if (i < COUNT(known)) { if (known[i].builtin) sid_builtin(&b, known[i].r); else sid_one(&b, known[i].a, known[i].r); d = known[i].domain; *use = known[i].use; }
	else if (account(FALSE, name, &id, NULL, 0)) { sid_unix(&b, 1, id); d = "Unix User"; *use = SidTypeUser; }
	else if (account(TRUE, name, &id, NULL, 0)) { sid_unix(&b, 2, id); d = "Unix Group"; *use = SidTypeGroup; }
	else return fail(ERROR_NONE_MAPPED);
	DWORD k = RtlLengthSid(&b.s), room = *n;
	BOOL a = give_text(d, dom, nd, w);
	*n = k;
	if (!out || room < k || !a) return fail(ERROR_INSUFFICIENT_BUFFER);
	memcpy(out, &b, k);
	return TRUE;
}
EXPORT WINBOOL WINAPI LookupAccountNameA(LPCSTR sys, LPCSTR name, PSID s, LPDWORD n, LPSTR dom, LPDWORD nd, PSID_NAME_USE use) { (void)sys; return name_sid(name, s, n, dom, nd, use, FALSE); }
EXPORT WINBOOL WINAPI LookupAccountNameW(LPCWSTR sys, LPCWSTR name, PSID s, LPDWORD n, LPWSTR dom, LPDWORD nd, PSID_NAME_USE use)
{
	char t[256];
	(void)sys;
	if (!name || !WideCharToMultiByte(CP_UTF8, 0, name, -1, t, sizeof t, NULL, NULL)) return fail(ERROR_NONE_MAPPED);
	return name_sid(t, s, n, dom, nd, use, TRUE);
}

/* ---- the token ---------------------------------------------------------------------------------------------- */

static BOOL token(HANDLE *out) { if (!out) return fail(ERROR_INVALID_PARAMETER); *out = CreateEventW(NULL, TRUE, FALSE, NULL); return *out != NULL; }
EXPORT WINBOOL WINAPI OpenProcessToken(HANDLE p, DWORD access, PHANDLE out)
{
	(void)access;
	/* another process may belong to somebody else, and nobody can tell here */
	if (GetProcessId(p) != GetCurrentProcessId()) return fail(ERROR_ACCESS_DENIED);
	return token(out);
}
/* only the thread that asks: what the others do is not known here */
EXPORT WINBOOL WINAPI OpenThreadToken(HANDLE t, DWORD access, WINBOOL self, PHANDLE out)
{
	(void)access; (void)self;
	if (out) *out = NULL;
	return GetThreadId(t) == GetCurrentThreadId() && TlsGetValue(acting) ? token(out) : fail(ERROR_NO_TOKEN);
}
EXPORT WINBOOL WINAPI SetThreadToken(PHANDLE t, HANDLE k)
{
	DWORD f;
	if (t && GetThreadId(*t) != GetCurrentThreadId()) return fail(ERROR_NOT_SUPPORTED);
	return (!k || GetHandleInformation(k, &f)) && TlsSetValue(acting, k ? (void *)1 : NULL);
}
EXPORT WINBOOL WINAPI DuplicateToken(HANDLE t, SECURITY_IMPERSONATION_LEVEL l, PHANDLE out) { DWORD f; (void)l; if (!GetHandleInformation(t, &f)) return FALSE; return token(out); }
EXPORT WINBOOL WINAPI DuplicateTokenEx(HANDLE t, DWORD a, LPSECURITY_ATTRIBUTES sa, SECURITY_IMPERSONATION_LEVEL l, TOKEN_TYPE y, PHANDLE out) { (void)a; (void)sa; (void)y; return DuplicateToken(t, l, out); }
/* every token is the one of this user, so nothing changes but that the thread has one */
EXPORT WINBOOL WINAPI ImpersonateLoggedOnUser(HANDLE t) { return t ? SetThreadToken(NULL, t) : fail(ERROR_INVALID_HANDLE); }
EXPORT WINBOOL WINAPI ImpersonateSelf(SECURITY_IMPERSONATION_LEVEL l) { (void)l; return TlsSetValue(acting, (void *)1); }
EXPORT WINBOOL WINAPI RevertToSelf(void) { return SetThreadToken(NULL, NULL); }
/* no passwords are looked at */
EXPORT WINBOOL WINAPI LogonUserW(LPCWSTR u, LPCWSTR d, LPCWSTR p, DWORD type, DWORD prov, PHANDLE out) { (void)u; (void)d; (void)p; (void)type; (void)prov; if (out) *out = NULL; return fail(ERROR_LOGON_FAILURE); }
EXPORT WINBOOL WINAPI LogonUserA(LPCSTR u, LPCSTR d, LPCSTR p, DWORD type, DWORD prov, PHANDLE out) { (void)u; (void)d; (void)p; (void)type; (void)prov; if (out) *out = NULL; return fail(ERROR_LOGON_FAILURE); }
EXPORT WINBOOL WINAPI CreateProcessAsUserW(HANDLE t, LPCWSTR app, LPWSTR cmd, LPSECURITY_ATTRIBUTES a, LPSECURITY_ATTRIBUTES b, WINBOOL inherit, DWORD flags, LPVOID env, LPCWSTR dir, LPSTARTUPINFOW si, LPPROCESS_INFORMATION pi)
{
	DWORD f;
	if (t && !GetHandleInformation(t, &f)) return FALSE;
	return CreateProcessW(app, cmd, a, b, inherit, flags, env, dir, si, pi);
}

#define MAXGROUPS 64
static int groups(DWORD *g)
{
	int n = (int)lx(LX_getgroups, MAXGROUPS, g);
	DWORD e = (DWORD)lx(LX_getegid);
	if (n < 0) n = 0;
	for (int i = 0; i < n; i++) if (g[i] == e) return n;
	if (n < MAXGROUPS) g[n++] = e;
	return n;
}
static BOOL is_me(PSID s)
{
	SIDBUF b;
	DWORD g[MAXGROUPS];
	int n;
	sid_unix(&b, 1, (DWORD)lx(LX_geteuid));
	if (RtlEqualSid(&b.s, s)) return TRUE;
	sid_one(&b, 1, 0);
	if (RtlEqualSid(&b.s, s)) return TRUE;
	sid_one(&b, 5, 11);
	if (RtlEqualSid(&b.s, s)) return TRUE;
	sid_builtin(&b, RtxElevated() ? 544 : 545);
	if (RtlEqualSid(&b.s, s)) return TRUE;
	n = groups(g);
	for (int i = 0; i < n; i++) { sid_unix(&b, 2, g[i]); if (RtlEqualSid(&b.s, s)) return TRUE; }
	return FALSE;
}
EXPORT WINBOOL WINAPI CheckTokenMembership(HANDLE t, PSID s, PBOOL is) { (void)t; if (!RtlValidSid(s) || !is) return fail(ERROR_INVALID_PARAMETER); *is = is_me(s); return TRUE; }

/* the names of the documentation, from number 2 on */
static const WCHAR *const privs[] = { L"SeCreateTokenPrivilege", L"SeAssignPrimaryTokenPrivilege", L"SeLockMemoryPrivilege", L"SeIncreaseQuotaPrivilege", L"SeMachineAccountPrivilege", L"SeTcbPrivilege",
	L"SeSecurityPrivilege", L"SeTakeOwnershipPrivilege", L"SeLoadDriverPrivilege", L"SeSystemProfilePrivilege", L"SeSystemtimePrivilege", L"SeProfileSingleProcessPrivilege", L"SeIncreaseBasePriorityPrivilege",
	L"SeCreatePagefilePrivilege", L"SeCreatePermanentPrivilege", L"SeBackupPrivilege", L"SeRestorePrivilege", L"SeShutdownPrivilege", L"SeDebugPrivilege", L"SeAuditPrivilege", L"SeSystemEnvironmentPrivilege",
	L"SeChangeNotifyPrivilege", L"SeRemoteShutdownPrivilege", L"SeUndockPrivilege", L"SeSyncAgentPrivilege", L"SeEnableDelegationPrivilege", L"SeManageVolumePrivilege", L"SeImpersonatePrivilege",
	L"SeCreateGlobalPrivilege", L"SeTrustedCredManAccessPrivilege", L"SeRelabelPrivilege", L"SeIncreaseWorkingSetPrivilege", L"SeTimeZonePrivilege", L"SeCreateSymbolicLinkPrivilege" };
#define CHANGE_NOTIFY 23                /* the only one held: what is not there cannot be used for anything */
EXPORT WINBOOL WINAPI LookupPrivilegeValueW(LPCWSTR sys, LPCWSTR name, PLUID out)
{
	(void)sys;
	for (ULONG i = 0; name && i < COUNT(privs); i++) if (!_wcsicmp(name, privs[i])) { *out = (LUID){ i + 2, 0 }; return TRUE; }
	return fail(ERROR_NO_SUCH_PRIVILEGE);
}
EXPORT WINBOOL WINAPI LookupPrivilegeValueA(LPCSTR sys, LPCSTR name, PLUID out) { WCHAR *w = wide(name); BOOL r; (void)sys; r = LookupPrivilegeValueW(NULL, w, out); DWORD e = GetLastError(); release(w); if (!r) SetLastError(e); return r; }
EXPORT WINBOOL WINAPI AdjustTokenPrivileges(HANDLE t, WINBOOL none, PTOKEN_PRIVILEGES p, DWORD max, PTOKEN_PRIVILEGES old, PDWORD need)
{
	BOOL all = TRUE;
	(void)t; (void)none;
	if (old && max >= 4) { old->PrivilegeCount = 0; if (need) *need = 4; }
	for (DWORD i = 0; !none && p && i < p->PrivilegeCount; i++) if (p->Privileges[i].Luid.LowPart != CHANGE_NOTIFY) all = FALSE;
	SetLastError(all ? ERROR_SUCCESS : ERROR_NOT_ALL_ASSIGNED);
	return TRUE;
}
EXPORT WINBOOL WINAPI PrivilegeCheck(HANDLE t, PPRIVILEGE_SET p, LPBOOL out)
{
	DWORD have = 0;
	(void)t;
	if (!p || !out) return fail(ERROR_INVALID_PARAMETER);
	for (DWORD i = 0; i < p->PrivilegeCount; i++) if (p->Privilege[i].Luid.LowPart == CHANGE_NOTIFY && !p->Privilege[i].Luid.HighPart) { p->Privilege[i].Attributes |= SE_PRIVILEGE_USED_FOR_ACCESS; have++; }
	*out = p->Control & PRIVILEGE_SET_ALL_NECESSARY ? have == p->PrivilegeCount : have > 0;
	return TRUE;
}

EXPORT WINBOOL WINAPI GetTokenInformation(HANDLE t, TOKEN_INFORMATION_CLASS cls, LPVOID out, DWORD max, PDWORD need)
{
	union { TOKEN_USER u; TOKEN_GROUPS g; TOKEN_PRIVILEGES p; TOKEN_STATISTICS st; DWORD d; BYTE b[3200]; } r;
	SIDBUF b;
	DWORD n = 4, g[MAXGROUPS], f, uid = (DWORD)lx(LX_geteuid);
	/* pointers in the answer are kept as offsets until its place is known */
	if (!GetHandleInformation(t, &f)) return FALSE;
	memset(&r, 0, sizeof r);
	switch ((int)cls) {
	case TokenUser: sid_unix(&b, 1, uid); memcpy(r.b + 16, &b, 16); r.u.User.Sid = (PSID)16; n = 32; break;
	case TokenOwner: sid_unix(&b, 1, uid); memcpy(r.b + 8, &b, 16); *(ULONG64 *)r.b = 8; n = 24; break;
	case TokenPrimaryGroup: sid_unix(&b, 2, (DWORD)lx(LX_getegid)); memcpy(r.b + 8, &b, 16); *(ULONG64 *)r.b = 8; n = 24; break;
	case TokenGroups: {
		int k = groups(g), all = k + 3;
		r.g.GroupCount = all;
		n = offsetof(TOKEN_GROUPS, Groups) + all * sizeof(SID_AND_ATTRIBUTES);
		for (int i = 0; i < all; i++, n += 16) {
			if (i < k) sid_unix(&b, 2, g[i]); else if (i == k) sid_one(&b, 1, 0); else if (i == k + 1) sid_one(&b, 5, 11); else sid_builtin(&b, RtxElevated() ? 544 : 545);
			memcpy(r.b + n, &b, 16);
			r.g.Groups[i] = (SID_AND_ATTRIBUTES){ (PSID)(ULONG_PTR)n, SE_GROUP_MANDATORY | SE_GROUP_ENABLED_BY_DEFAULT | SE_GROUP_ENABLED };
		}
		break;
	}
	case TokenPrivileges: r.p.PrivilegeCount = 1; r.p.Privileges[0] = (LUID_AND_ATTRIBUTES){ { CHANGE_NOTIFY, 0 }, SE_PRIVILEGE_ENABLED | SE_PRIVILEGE_ENABLED_BY_DEFAULT }; n = sizeof r.p; break;
	case TokenType: r.d = TokenPrimary; break;
	case TokenStatistics: r.st.TokenId.LowPart = GetCurrentProcessId(); r.st.AuthenticationId.LowPart = uid; r.st.TokenType = TokenPrimary; r.st.GroupCount = groups(g) + 3; r.st.PrivilegeCount = 1; n = sizeof r.st; break;
	case TokenSessionId: r.d = 1; break;
	case TokenElevationType: r.d = RtxElevated() && uid ? TokenElevationTypeFull : TokenElevationTypeDefault; break;
	case TokenElevation: r.d = RtxElevated(); break;
	case TokenHasRestrictions: case TokenVirtualizationAllowed: case TokenVirtualizationEnabled: case TokenUIAccess: case 29 /* TokenIsAppContainer */: r.d = 0; break;
	case TokenIntegrityLevel: sid_one(&b, 16, RtxElevated() ? 12288 : 8192); memcpy(r.b + 16, &b, 16); r.u.User = (SID_AND_ATTRIBUTES){ (PSID)16, SE_GROUP_INTEGRITY }; n = 28; break;
	default: return fail(ERROR_INVALID_PARAMETER);
	}
	if (need) *need = n;
	if (!out || max < n) return fail(ERROR_INSUFFICIENT_BUFFER);
	if (cls == TokenUser || cls == TokenIntegrityLevel || cls == TokenOwner || cls == TokenPrimaryGroup) *(ULONG64 *)r.b += (ULONG_PTR)out;
	else if (cls == TokenGroups) for (DWORD i = 0; i < r.g.GroupCount; i++) r.g.Groups[i].Sid = (BYTE *)out + (ULONG_PTR)r.g.Groups[i].Sid;
	memcpy(out, &r, n);
	return TRUE;
}

/* ---- ACLs and descriptors ------------------------------------------------------------------------------------- */

EXPORT WINBOOL WINAPI InitializeAcl(PACL a, DWORD n, DWORD rev) { return ok(RtlCreateAcl(a, n, rev)); }
EXPORT WINBOOL WINAPI IsValidAcl(PACL a) { return RtlValidAcl(a); }
EXPORT WINBOOL WINAPI AddAccessAllowedAce(PACL a, DWORD rev, DWORD m, PSID s) { return ok(RtlAddAccessAllowedAce(a, rev, m, s)); }
EXPORT WINBOOL WINAPI AddAccessAllowedAceEx(PACL a, DWORD rev, DWORD f, DWORD m, PSID s) { return ok(RtlAddAccessAllowedAceEx(a, rev, f, m, s)); }
EXPORT WINBOOL WINAPI AddAccessDeniedAce(PACL a, DWORD rev, DWORD m, PSID s) { return ok(RtlAddAccessDeniedAce(a, rev, m, s)); }
EXPORT WINBOOL WINAPI AddAce(PACL a, DWORD rev, DWORD at, LPVOID l, DWORD n) { return ok(RtlAddAce(a, rev, at, l, n)); }
EXPORT WINBOOL WINAPI GetAce(PACL a, DWORD i, LPVOID *out) { return ok(RtlGetAce(a, i, out)); }
EXPORT WINBOOL WINAPI DeleteAce(PACL a, DWORD i) { return ok(RtlDeleteAce(a, i)); }
EXPORT WINBOOL WINAPI GetAclInformation(PACL a, LPVOID out, DWORD n, ACL_INFORMATION_CLASS c) { return ok(RtlQueryInformationAcl(a, out, n, c)); }
EXPORT WINBOOL WINAPI InitializeSecurityDescriptor(PSECURITY_DESCRIPTOR s, DWORD rev) { return ok(RtlCreateSecurityDescriptor(s, rev)); }
EXPORT WINBOOL WINAPI IsValidSecurityDescriptor(PSECURITY_DESCRIPTOR s) { return RtlValidSecurityDescriptor(s); }
EXPORT DWORD WINAPI GetSecurityDescriptorLength(PSECURITY_DESCRIPTOR s) { return RtlLengthSecurityDescriptor(s); }
EXPORT WINBOOL WINAPI GetSecurityDescriptorControl(PSECURITY_DESCRIPTOR s, PSECURITY_DESCRIPTOR_CONTROL c, LPDWORD rev) { return ok(RtlGetControlSecurityDescriptor(s, c, rev)); }
EXPORT WINBOOL WINAPI SetSecurityDescriptorControl(PSECURITY_DESCRIPTOR s, SECURITY_DESCRIPTOR_CONTROL m, SECURITY_DESCRIPTOR_CONTROL v) { return ok(RtlSetControlSecurityDescriptor(s, m, v)); }
EXPORT WINBOOL WINAPI SetSecurityDescriptorDacl(PSECURITY_DESCRIPTOR s, WINBOOL present, PACL a, WINBOOL def) { return ok(RtlSetDaclSecurityDescriptor(s, present, a, def)); }
EXPORT WINBOOL WINAPI GetSecurityDescriptorDacl(PSECURITY_DESCRIPTOR s, LPBOOL present, PACL *a, LPBOOL def) { BOOLEAN p, d = 0; if (!ok(RtlGetDaclSecurityDescriptor(s, &p, a, &d))) return FALSE; *present = p; if (def) *def = d; return TRUE; }
EXPORT WINBOOL WINAPI SetSecurityDescriptorOwner(PSECURITY_DESCRIPTOR s, PSID o, WINBOOL def) { return ok(RtlSetOwnerSecurityDescriptor(s, o, def)); }
EXPORT WINBOOL WINAPI SetSecurityDescriptorGroup(PSECURITY_DESCRIPTOR s, PSID g, WINBOOL def) { return ok(RtlSetGroupSecurityDescriptor(s, g, def)); }
EXPORT WINBOOL WINAPI GetSecurityDescriptorOwner(PSECURITY_DESCRIPTOR s, PSID *o, LPBOOL def) { BOOLEAN d; if (!ok(RtlGetOwnerSecurityDescriptor(s, o, &d))) return FALSE; if (def) *def = d; return TRUE; }
EXPORT WINBOOL WINAPI GetSecurityDescriptorGroup(PSECURITY_DESCRIPTOR s, PSID *g, LPBOOL def) { BOOLEAN d; if (!ok(RtlGetGroupSecurityDescriptor(s, g, &d))) return FALSE; if (def) *def = d; return TRUE; }
EXPORT VOID WINAPI MapGenericMask(PDWORD m, PGENERIC_MAPPING g)
{
	DWORD v = *m;
	if (v & GENERIC_READ) v |= g->GenericRead;
	if (v & GENERIC_WRITE) v |= g->GenericWrite;
	if (v & GENERIC_EXECUTE) v |= g->GenericExecute;
	if (v & GENERIC_ALL) v |= g->GenericAll;
	*m = v & 0x0fffffff;
}

static BOOL for_me(PSID s, PSID x) { (void)x; return is_me(s); }
/* rights of a DACL for whoever `counts` says; no DACL = everything */
static DWORD rights(PACL a, BOOL (*counts)(PSID, PSID), PSID who, const GENERIC_MAPPING *g)
{
	DWORD yes = 0, never = 0;
	if (!a) return 0x1fffff;
	for (ULONG i = 0; i < a->AceCount; i++) {
		ACCESS_ALLOWED_ACE *e;
		if (!NT_SUCCESS(RtlGetAce(a, i, (void **)&e)) || e->Header.AceFlags & INHERIT_ONLY_ACE || e->Header.AceType > ACCESS_DENIED_ACE_TYPE || !counts((PSID)&e->SidStart, who)) continue;
		DWORD m = e->Mask;
		if (g) MapGenericMask(&m, (GENERIC_MAPPING *)g);
		if (e->Header.AceType == ACCESS_ALLOWED_ACE_TYPE) yes |= m & ~never; else never |= m & ~yes;
	}
	return yes;
}
EXPORT WINBOOL WINAPI AccessCheck(PSECURITY_DESCRIPTOR s, HANDLE t, DWORD want, PGENERIC_MAPPING g, PPRIVILEGE_SET p, LPDWORD np, LPDWORD granted, LPBOOL status)
{
	BOOLEAN present, def;
	PACL a = NULL;
	PSID owner = NULL;
	DWORD f, have;
	if (!GetHandleInformation(t, &f)) return FALSE;
	if (!RtlValidSecurityDescriptor(s) || !g || !granted || !status) return fail(ERROR_INVALID_SECURITY_DESCR);
	if (np && *np < sizeof(PRIVILEGE_SET)) { *np = sizeof(PRIVILEGE_SET); return fail(ERROR_INSUFFICIENT_BUFFER); }
	if (want & 0xf0000000) return fail(ERROR_GENERIC_NOT_MAPPED);
	if (p) memset(p, 0, sizeof *p);
	RtlGetDaclSecurityDescriptor(s, &present, &a, &def);
	RtlGetOwnerSecurityDescriptor(s, &owner, &def);
	have = present ? rights(a, for_me, NULL, g) : 0x1fffff;
	if (owner && is_me(owner)) have |= READ_CONTROL | WRITE_DAC;
	if (want & MAXIMUM_ALLOWED) { *status = have && !(want & ~MAXIMUM_ALLOWED & ~have); *granted = *status ? have : 0; }
	else { *status = !(want & ~have); *granted = *status ? want : 0; }
	if (!*status) SetLastError(ERROR_ACCESS_DENIED);
	return TRUE;
}

/* ---- files ---------------------------------------------------------------------------------------------------------- */

struct lxstat { ULONG64 dev, ino, nlink; ULONG mode, uid, gid, pad; ULONG64 rdev; LONG64 size, blksize, blocks, t[9]; };

/*
 * The mode as a DACL. Unix looks only at the first class that fits, so what the
 * others have and the owner has not is denied to the owner first. Whoever can
 * read a program can run it here, so execute goes with read for files.
 */
static DWORD mode_rights(ULONG m, BOOL dir)
{
	return (m & 4 ? FILE_GENERIC_READ : 0) | (m & (dir ? 1 : 4) ? FILE_GENERIC_EXECUTE : 0) | (m & 2 ? FILE_GENERIC_WRITE | DELETE | (dir ? FILE_DELETE_CHILD : 0) : 0) | (m & 6 ? SYNCHRONIZE | READ_CONTROL : 0);
}
static BOOL describe(const struct lxstat *st, SECURITY_INFORMATION want, void *out, DWORD max, DWORD *need)
{
	struct { SECURITY_DESCRIPTOR_RELATIVE d; SIDBUF own, grp; union { ACL a; BYTE b[256]; } acl; } r;
	SIDBUF o, g, w, root;
	BOOL dir = (st->mode & 0170000) == 0040000;
	DWORD u = mode_rights(st->mode >> 6, dir), k = mode_rights(st->mode >> 3, dir), e = mode_rights(st->mode, dir), n;
	memset(&r, 0, sizeof r);
	sid_unix(&o, 1, st->uid);
	sid_unix(&g, 2, st->gid);
	sid_unix(&root, 1, 0);
	sid_one(&w, 1, 0);
	r.d.Revision = 1;
	r.d.Control = SE_SELF_RELATIVE;
	n = sizeof r.d;
	if (want & OWNER_SECURITY_INFORMATION) { memcpy((BYTE *)&r + n, &o, 16); r.d.Owner = n; n += 16; }
	if (want & GROUP_SECURITY_INFORMATION) { memcpy((BYTE *)&r + n, &g, 16); r.d.Group = n; n += 16; }
	if (want & DACL_SECURITY_INFORMATION) {
		ACL *a = &r.acl.a;
		RtlCreateAcl(a, sizeof r.acl, ACL_REVISION);
		if (st->uid) {
			if ((k | e) & ~u) RtlAddAccessDeniedAce(a, ACL_REVISION, (k | e) & ~u, &o.s);
			RtlAddAccessAllowedAce(a, ACL_REVISION, u | READ_CONTROL | WRITE_DAC | FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES, &o.s);
		}
		RtlAddAccessAllowedAce(a, ACL_REVISION, FILE_ALL_ACCESS, &root.s);
		if (e & ~k) RtlAddAccessDeniedAce(a, ACL_REVISION, e & ~k, &g.s);
		if (k) RtlAddAccessAllowedAce(a, ACL_REVISION, k, &g.s);
		if (e) RtlAddAccessAllowedAce(a, ACL_REVISION, e, &w.s);
		ACL_SIZE_INFORMATION i;
		RtlQueryInformationAcl(a, &i, sizeof i, AclSizeInformation);
		a->AclSize = (WORD)i.AclBytesInUse;
		memmove((BYTE *)&r + n, a, a->AclSize);
		r.d.Dacl = n;
		r.d.Control |= SE_DACL_PRESENT;
		n += i.AclBytesInUse;
	}
	if (need) *need = n;
	if (!out || max < n) return fail(ERROR_INSUFFICIENT_BUFFER);
	memcpy(out, &r, n);
	return TRUE;
}
static DWORD stat_name(const WCHAR *name, struct lxstat *st)
{
	char p[4096];
	NTSTATUS e = name ? RtxDosToUnix(name, p, sizeof p) : STATUS_INVALID_PARAMETER;
	if (!NT_SUCCESS(e)) return RtlNtStatusToDosError(e);
	LONG_PTR r = lx(LX_stat, p, st);
	return r < 0 ? r == -13 ? ERROR_ACCESS_DENIED : ERROR_FILE_NOT_FOUND : 0;
}
EXPORT WINBOOL WINAPI GetFileSecurityW(LPCWSTR name, SECURITY_INFORMATION want, PSECURITY_DESCRIPTOR out, DWORD max, LPDWORD need)
{
	struct lxstat st;
	DWORD e = stat_name(name, &st);
	return e ? fail(e) : describe(&st, want, out, max, need);
}
EXPORT WINBOOL WINAPI GetFileSecurityA(LPCSTR name, SECURITY_INFORMATION want, PSECURITY_DESCRIPTOR out, DWORD max, LPDWORD need)
{
	WCHAR *w = wide(name);
	struct lxstat st;
	DWORD e = stat_name(w, &st);
	release(w);
	return e ? fail(e) : describe(&st, want, out, max, need);
}
static DWORD hand_out(const struct lxstat *st, SECURITY_INFORMATION want, PSID *o, PSID *g, PACL *d, PACL *sacl, PSECURITY_DESCRIPTOR *sd)
{
	DWORD n = 512;
	BYTE *b = LocalAlloc(LPTR, n);
	if (!b) return ERROR_NOT_ENOUGH_MEMORY;
	if (!describe(st, want, b, n, NULL)) { LocalFree(b); return GetLastError(); }
	SECURITY_DESCRIPTOR_RELATIVE *r = (void *)b;
	if (o) *o = r->Owner ? b + r->Owner : NULL;
	if (g) *g = r->Group ? b + r->Group : NULL;
	if (d) *d = r->Dacl ? (PACL)(b + r->Dacl) : NULL;
	if (sacl) *sacl = NULL;
	if (sd) *sd = b;                        /* without it the parts could not be freed: the caller loses them, as documented */
	return 0;
}
EXPORT DWORD WINAPI GetNamedSecurityInfoW(LPCWSTR name, SE_OBJECT_TYPE t, SECURITY_INFORMATION want, PSID *o, PSID *g, PACL *d, PACL *s, PSECURITY_DESCRIPTOR *sd)
{
	struct lxstat st;
	if (t != SE_FILE_OBJECT) return ERROR_NOT_SUPPORTED;
	DWORD e = stat_name(name, &st);
	return e ? e : hand_out(&st, want, o, g, d, s, sd);
}
EXPORT DWORD WINAPI GetNamedSecurityInfoA(LPCSTR name, SE_OBJECT_TYPE t, SECURITY_INFORMATION want, PSID *o, PSID *g, PACL *d, PACL *s, PSECURITY_DESCRIPTOR *sd)
{
	WCHAR *w = wide(name);
	DWORD e = GetNamedSecurityInfoW(w, t, want, o, g, d, s, sd);
	release(w);
	return e;
}
EXPORT DWORD WINAPI GetSecurityInfo(HANDLE h, SE_OBJECT_TYPE t, SECURITY_INFORMATION want, PSID *o, PSID *g, PACL *d, PACL *s, PSECURITY_DESCRIPTOR *sd)
{
	struct lxstat st;
	int fd;
	if (t != SE_FILE_OBJECT && t != SE_KERNEL_OBJECT) return ERROR_NOT_SUPPORTED;
	NTSTATUS e = NtRtxHandleToFd(h, 1, &fd);
	if (!NT_SUCCESS(e)) return RtlNtStatusToDosError(e);
	if (lx(LX_fstat, fd, &st) < 0) return ERROR_INVALID_HANDLE;
	return hand_out(&st, want, o, g, d, s, sd);
}

static BOOL for_asked(PSID s, PSID asked)
{
	SIDBUF b;
	if (RtlEqualSid(s, asked)) return TRUE;
	sid_one(&b, 1, 0);
	if (RtlEqualSid(&b.s, s)) return TRUE;
	/* of others the groups are not known */
	sid_unix(&b, 1, (DWORD)lx(LX_geteuid));
	return RtlEqualSid(&b.s, asked) && is_me(s);
}
EXPORT DWORD WINAPI GetEffectiveRightsFromAclW(PACL a, PTRUSTEE_W t, PACCESS_MASK out)
{
	if (!a || !t || !out) return ERROR_INVALID_PARAMETER;
	if (t->TrusteeForm != TRUSTEE_IS_SID) return ERROR_NOT_SUPPORTED;
	if (!RtlValidSid(t->ptstrName)) return ERROR_INVALID_SID;
	*out = rights(a, for_asked, t->ptstrName, NULL);
	return 0;
}

/* ---- changing them ------------------------------------------------------------------------------------------------------ */

struct entry { SIDBUF sid; DWORD mask, inherit, asked; int mode; };
/* what an old deny still says after a grant for the same one. Generic and single rights are not compared: in doubt the deny stays */
static DWORD left_of(const ACCESS_ALLOWED_ACE *deny, const struct entry *x) { return (deny->Header.AceFlags & VALID_INHERIT_FLAGS) != x->inherit ? deny->Mask : x->asked & GENERIC_ALL ? 0 : deny->Mask & ~x->asked; }
static DWORD entries(ULONG n, struct entry *x, PACL old, PACL *out)
{
	ULONG size = sizeof(ACL) + 8;
	ACE_HEADER *h;
	ACL *a;
	NTSTATUS st = 0;
	for (ULONG i = 0; i < n; i++) size += sizeof(ACCESS_ALLOWED_ACE) + sizeof(SIDBUF);
	if (old) size += old->AclSize;
	if (size > 65535) return ERROR_INVALID_ACL;
	if (!(a = LocalAlloc(LPTR, size))) return ERROR_NOT_ENOUGH_MEMORY;
	RtlCreateAcl(a, size & ~3u, ACL_REVISION);
	/* what is granted is added to what that one has already */
	for (ULONG i = 0; i < n; i++) for (ULONG k = 0; old && x[i].mode == GRANT_ACCESS && k < old->AceCount; k++) {
		if (!NT_SUCCESS(RtlGetAce(old, k, (void **)&h)) || h->AceFlags & INHERITED_ACE) continue;
		ACCESS_ALLOWED_ACE *e = (void *)h;
		if (h->AceType == ACCESS_ALLOWED_ACE_TYPE && (h->AceFlags & (VALID_INHERIT_FLAGS & ~INHERITED_ACE)) == x[i].inherit && RtlEqualSid(&e->SidStart, &x[i].sid.s)) x[i].mask |= e->Mask;
	}
	/* first who is denied, then who may, then the old ones that are not replaced */
	for (ULONG i = 0; i < n && NT_SUCCESS(st); i++) if (x[i].mode == DENY_ACCESS) { st = RtlAddAccessDeniedAce(a, ACL_REVISION, x[i].mask, &x[i].sid.s); if (NT_SUCCESS(st) && NT_SUCCESS(RtlGetAce(a, a->AceCount - 1, (void **)&h))) h->AceFlags = (BYTE)x[i].inherit; }
	for (int pass = 0; pass < 3; pass++) {
		if (pass == 1) for (ULONG i = 0; i < n && NT_SUCCESS(st); i++) if (x[i].mode == GRANT_ACCESS || x[i].mode == SET_ACCESS) st = RtlAddAccessAllowedAceEx(a, ACL_REVISION, x[i].inherit, x[i].mask, &x[i].sid.s);
		for (ULONG k = 0; old && k < old->AceCount && NT_SUCCESS(st); k++) {
			BOOL gone = FALSE;
			ACCESS_ALLOWED_ACE deny;
			DWORD left = 0;
			if (!NT_SUCCESS(RtlGetAce(old, k, (void **)&h))) continue;
			if (pass != (h->AceFlags & INHERITED_ACE ? 2 : h->AceType == ACCESS_DENIED_ACE_TYPE ? 0 : 1)) continue;
			if (h->AceType == ACCESS_DENIED_ACE_TYPE) left = ((ACCESS_ALLOWED_ACE *)h)->Mask;
			if (h->AceType <= ACCESS_DENIED_ACE_TYPE && !(h->AceFlags & INHERITED_ACE)) for (ULONG i = 0; i < n; i++) {
				if (!RtlEqualSid(&((ACCESS_ALLOWED_ACE *)h)->SidStart, &x[i].sid.s)) continue;
				gone |= x[i].mode == SET_ACCESS || x[i].mode == REVOKE_ACCESS || (x[i].mode == GRANT_ACCESS && h->AceType == ACCESS_ALLOWED_ACE_TYPE && (h->AceFlags & VALID_INHERIT_FLAGS) == x[i].inherit);
				if (x[i].mode == GRANT_ACCESS && h->AceType == ACCESS_DENIED_ACE_TYPE) {
					deny = *(ACCESS_ALLOWED_ACE *)h;
					deny.Mask = left;
					left = left_of(&deny, &x[i]);
					gone |= !left;
				}
			}
			if (gone) continue;
			st = RtlAddAce(a, ACL_REVISION, MAXDWORD, h, h->AceSize);
			if (h->AceType == ACCESS_DENIED_ACE_TYPE && NT_SUCCESS(st) && NT_SUCCESS(RtlGetAce(a, a->AceCount - 1, (void **)&h))) ((ACCESS_ALLOWED_ACE *)h)->Mask = left;
		}
	}
	if (!NT_SUCCESS(st)) { LocalFree(a); return RtlNtStatusToDosError(st); }
	*out = a;
	return 0;
}
static DWORD trustee(TRUSTEE_FORM form, const void *name, BOOL w, SIDBUF *b)
{
	DWORD n = sizeof *b, nd = 256;
	WCHAR dom[256];
	SID_NAME_USE use;
	if (!name) return ERROR_INVALID_PARAMETER;
	if (form == TRUSTEE_IS_SID) { if (!RtlValidSid((PSID)name) || RtlLengthSid((PSID)name) > sizeof *b) return ERROR_INVALID_SID; memcpy(b, name, RtlLengthSid((PSID)name)); return 0; }
	if (form != TRUSTEE_IS_NAME) return ERROR_NOT_SUPPORTED;
	return (w ? LookupAccountNameW(NULL, name, b, &n, dom, &nd, &use) : LookupAccountNameA(NULL, name, b, &n, (char *)dom, &nd, &use)) ? 0 : GetLastError();
}
#define SET_ENTRIES(S, w) EXPORT DWORD WINAPI SetEntriesInAcl##S(ULONG n, PEXPLICIT_ACCESS_##S l, PACL old, PACL *out) \
{ \
	DWORD e = 0; \
	if (!out || (n && !l) || (old && !RtlValidAcl(old))) return ERROR_INVALID_PARAMETER; \
	*out = NULL; \
	if (n > 1000) return ERROR_INVALID_PARAMETER; \
	struct entry *x = alloc((n + 1) * sizeof *x); \
	if (!x) return ERROR_NOT_ENOUGH_MEMORY; \
	for (ULONG i = 0; i < n && !e; i++) { \
		x[i].mask = x[i].asked = l[i].grfAccessPermissions; x[i].inherit = l[i].grfInheritance & (VALID_INHERIT_FLAGS & ~INHERITED_ACE); x[i].mode = l[i].grfAccessMode; \
		e = x[i].mode < GRANT_ACCESS || x[i].mode > REVOKE_ACCESS ? ERROR_NOT_SUPPORTED : trustee(l[i].Trustee.TrusteeForm, l[i].Trustee.ptstrName, w, &x[i].sid); \
	} \
	if (!e) e = entries(n, x, old, out); \
	release(x); \
	return e; \
}
SET_ENTRIES(W, TRUE)
SET_ENTRIES(A, FALSE)

/*
 * Unix keeps three classes and no list. Each class gets what the list gives it.
 * Whoever else is allowed something does not get it; whoever else is denied
 * something could still have it as one of the others, so that is refused.
 */
struct classes { SIDBUF own, grp, all; BOOL mine; };
static BOOL for_owner(PSID s, PSID p) { struct classes *c = p; return RtlEqualSid(s, &c->own.s) || RtlEqualSid(s, &c->all.s) || (c->mine ? is_me(s) : RtlEqualSid(s, &c->grp.s)); }
static BOOL for_group(PSID s, PSID p) { struct classes *c = p; return RtlEqualSid(s, &c->grp.s) || RtlEqualSid(s, &c->all.s); }
static BOOL for_others(PSID s, PSID p) { struct classes *c = p; return RtlEqualSid(s, &c->all.s); }
static DWORD list_mode(PACL a, const struct lxstat *st, ULONG *mode)
{
	static const GENERIC_MAPPING g = { FILE_GENERIC_READ, FILE_GENERIC_WRITE, FILE_GENERIC_EXECUTE, FILE_ALL_ACCESS };
	static BOOL (*const who[3])(PSID, PSID) = { for_owner, for_group, for_others };
	struct classes c;
	BOOL dir = (st->mode & 0170000) == 0040000;
	sid_unix(&c.own, 1, st->uid);
	sid_unix(&c.grp, 2, st->gid);
	sid_one(&c.all, 1, 0);
	c.mine = st->uid == (ULONG)lx(LX_geteuid);
	if (a && !RtlValidAcl(a)) return ERROR_INVALID_ACL;
	for (ULONG i = 0; a && i < a->AceCount; i++) {
		ACCESS_ALLOWED_ACE *e;
		if (!NT_SUCCESS(RtlGetAce(a, i, (void **)&e)) || e->Header.AceFlags & INHERIT_ONLY_ACE) continue;
		PSID s = (PSID)&e->SidStart;
		/* a group that the owner is in as well is not the owner: the others would get what it is denied */
		if (e->Header.AceType == ACCESS_DENIED_ACE_TYPE ? !RtlEqualSid(s, &c.own.s) && !RtlEqualSid(s, &c.grp.s) && !RtlEqualSid(s, &c.all.s) :
			e->Header.AceType == ACCESS_DENIED_OBJECT_ACE_TYPE || e->Header.AceType == ACCESS_DENIED_CALLBACK_ACE_TYPE || e->Header.AceType == ACCESS_DENIED_CALLBACK_OBJECT_ACE_TYPE) return ERROR_NOT_SUPPORTED;
	}
	*mode = st->mode & 07000;
	for (int i = 0; i < 3; i++) {
		DWORD r = rights(a, who[i], &c, &g);
		/* reading a program is enough to run it here, so x is not made for files that never had it */
		*mode |= ((r & FILE_READ_DATA ? 4 : 0) | (r & FILE_WRITE_DATA ? 2 : 0) | (r & FILE_EXECUTE && (dir || st->mode & 0111) ? 1 : 0)) << (6 - 3 * i);
	}
	return 0;
}
static DWORD change(int fd, const char *path, SECURITY_INFORMATION what, PSID o, PSID g, PACL d)
{
	struct lxstat st;
	SIDBUF b;
	ULONG m;
	DWORD e;
	LONG_PTR r = path ? lx(LX_stat, path, &st) : lx(LX_fstat, fd, &st);
	if (r < 0) return r == -13 ? ERROR_ACCESS_DENIED : path ? ERROR_FILE_NOT_FOUND : ERROR_INVALID_HANDLE;
	if ((st.mode & 0170000) != 0100000 && (st.mode & 0170000) != 0040000) return ERROR_NOT_SUPPORTED;
	/* nobody gives files away here */
	sid_unix(&b, 1, st.uid);
	if (what & OWNER_SECURITY_INFORMATION && (!o || !RtlEqualSid(o, &b.s))) return ERROR_INVALID_OWNER;
	sid_unix(&b, 2, st.gid);
	if (what & GROUP_SECURITY_INFORMATION && (!g || !RtlEqualSid(g, &b.s))) return ERROR_INVALID_PRIMARY_GROUP;
	if (what & SACL_SECURITY_INFORMATION) return ERROR_PRIVILEGE_NOT_HELD;
	if (!(what & DACL_SECURITY_INFORMATION)) return 0;
	/* with a list of its own beside the mode, others could get more than was said */
	if ((path ? lx(LX_getxattr, path, "system.posix_acl_access", NULL, 0) : lx(LX_fgetxattr, fd, "system.posix_acl_access", NULL, 0)) > 0) return ERROR_NOT_SUPPORTED;
	if ((e = list_mode(d, &st, &m))) return e;
	r = path ? lx(LX_chmod, path, m) : lx(LX_fchmod, fd, m);
	return r < 0 ? ERROR_ACCESS_DENIED : 0;
}
EXPORT DWORD WINAPI SetSecurityInfo(HANDLE h, SE_OBJECT_TYPE t, SECURITY_INFORMATION what, PSID o, PSID g, PACL d, PACL s)
{
	int fd;
	(void)s;
	if (t != SE_FILE_OBJECT && t != SE_KERNEL_OBJECT) return ERROR_NOT_SUPPORTED;
	NTSTATUS e = NtRtxHandleToFd(h, 1, &fd);
	return NT_SUCCESS(e) ? change(fd, NULL, what, o, g, d) : RtlNtStatusToDosError(e);
}
EXPORT DWORD WINAPI SetNamedSecurityInfoW(LPWSTR name, SE_OBJECT_TYPE t, SECURITY_INFORMATION what, PSID o, PSID g, PACL d, PACL s)
{
	char p[4096];
	(void)s;
	if (t != SE_FILE_OBJECT) return ERROR_NOT_SUPPORTED;
	NTSTATUS e = name ? RtxDosToUnix(name, p, sizeof p) : STATUS_INVALID_PARAMETER;
	return NT_SUCCESS(e) ? change(-1, p, what, o, g, d) : RtlNtStatusToDosError(e);
}
EXPORT DWORD WINAPI SetNamedSecurityInfoA(LPSTR name, SE_OBJECT_TYPE t, SECURITY_INFORMATION what, PSID o, PSID g, PACL d, PACL s) { WCHAR *w = wide(name); DWORD e = SetNamedSecurityInfoW(w, t, what, o, g, d, s); release(w); return e; }

/* ---- descriptors as text ---------------------------------------------------------------------------------------------- */

static const WCHAR *acl_parse(const WCHAR *p, ACL *a, WORD *ctl, BOOL sacl)
{
	static const struct { char n[3]; DWORD m; } names[] = { { "GA", GENERIC_ALL }, { "GR", GENERIC_READ }, { "GW", GENERIC_WRITE }, { "GX", GENERIC_EXECUTE }, { "RC", READ_CONTROL }, { "SD", DELETE }, { "WD", WRITE_DAC },
		{ "WO", WRITE_OWNER }, { "FA", FILE_ALL_ACCESS }, { "FR", FILE_GENERIC_READ }, { "FW", FILE_GENERIC_WRITE }, { "FX", FILE_GENERIC_EXECUTE }, { "KA", KEY_ALL_ACCESS }, { "KR", KEY_READ }, { "KW", KEY_WRITE }, { "KX", KEY_EXECUTE },
		{ "CC", 1 }, { "DC", 2 }, { "LC", 4 }, { "SW", 8 }, { "RP", 16 }, { "WP", 32 }, { "DT", 64 }, { "LO", 128 }, { "CR", 256 }, { "NW", 1 }, { "NR", 2 }, { "NX", 4 } };
	static const struct { char n[3]; BYTE f; } fl[] = { { "CI", CONTAINER_INHERIT_ACE }, { "OI", OBJECT_INHERIT_ACE }, { "NP", NO_PROPAGATE_INHERIT_ACE }, { "IO", INHERIT_ONLY_ACE }, { "ID", INHERITED_ACE }, { "SA", 0x40 }, { "FA", 0x80 } };
	for (; *p && *p != '('; )
		if (*p == 'P') { *ctl |= sacl ? SE_SACL_PROTECTED : SE_DACL_PROTECTED; p++; }
		else if (p[0] == 'A' && p[1] == 'I') { *ctl |= sacl ? SE_SACL_AUTO_INHERITED : SE_DACL_AUTO_INHERITED; p += 2; }
		else if (p[0] == 'A' && p[1] == 'R') { *ctl |= sacl ? SE_SACL_AUTO_INHERIT_REQ : SE_DACL_AUTO_INHERIT_REQ; p += 2; }
		else break;
	while (*p == '(') {
		BYTE type, flags = 0;
		DWORD m = 0;
		SIDBUF s;
		BOOL good = TRUE;
		if (p[1] == 'A' && p[2] == ';') { type = ACCESS_ALLOWED_ACE_TYPE; p += 3; }
		else if (p[1] == 'D' && p[2] == ';') { type = ACCESS_DENIED_ACE_TYPE; p += 3; }
		else if (p[1] == 'A' && p[2] == 'U' && p[3] == ';') { type = SYSTEM_AUDIT_ACE_TYPE; p += 4; }
		else if (p[1] == 'M' && p[2] == 'L' && p[3] == ';') { type = SYSTEM_MANDATORY_LABEL_ACE_TYPE; p += 4; }
		else return NULL;
		while (*p && *p != ';') {
			ULONG i = 0;
			while (i < COUNT(fl) && (p[0] != fl[i].n[0] || p[1] != fl[i].n[1])) i++;
			if (i == COUNT(fl)) return NULL;
			flags |= fl[i].f;
			p += 2;
		}
		if (*p++ != ';') return NULL;
		if (*p >= '0' && *p <= '9') { m = (DWORD)num(&p, &good); if (!good) return NULL; }
		else while (*p && *p != ';') {
			ULONG i = 0;
			while (i < COUNT(names) && (p[0] != names[i].n[0] || p[1] != names[i].n[1])) i++;
			if (i == COUNT(names)) return NULL;
			m |= names[i].m;
			p += 2;
		}
		/* no object types */
		if (p[0] != ';' || p[1] != ';' || p[2] != ';') return NULL;
		p += 3;
		if (!sid_parse(&p, &s) || *p++ != ')') return NULL;
		struct { ACE_HEADER h; DWORD m; SIDBUF s; } e = { { type, flags, (WORD)(8 + RtlLengthSid(&s.s)) }, m, s };
		if (!NT_SUCCESS(RtlAddAce(a, ACL_REVISION, MAXDWORD, &e, e.h.AceSize))) return NULL;
	}
	return p;
}
EXPORT WINBOOL WINAPI ConvertStringSecurityDescriptorToSecurityDescriptorW(LPCWSTR s, DWORD rev, PSECURITY_DESCRIPTOR *out, PULONG size)
{
	enum { ROOM = 8192 };
	SIDBUF o, g;
	BOOL have[4] = { 0 };
	ACL *acl[2] = { NULL, NULL };
	WORD ctl = SE_SELF_RELATIVE;
	const WCHAR *p = s;
	BOOL good = TRUE;
	if (!s || !out) return fail(ERROR_INVALID_PARAMETER);
	if (rev != SDDL_REVISION_1) return fail(ERROR_UNKNOWN_REVISION);
	while (good && p && *p) {
		WCHAR c = *p;
		if (p[1] != ':') { good = FALSE; break; }
		p += 2;
		if (c == 'O') good = have[0] = sid_parse(&p, &o);
		else if (c == 'G') good = have[1] = sid_parse(&p, &g);
		else if (c == 'D' || c == 'S') {
			int i = c == 'S';
			if (acl[i] || !(acl[i] = alloc(ROOM))) { good = FALSE; break; }
			RtlCreateAcl(acl[i], ROOM, ACL_REVISION);
			ctl |= i ? SE_SACL_PRESENT : SE_DACL_PRESENT;
			p = acl_parse(p, acl[i], &ctl, i);
			good = p != NULL;
		} else good = FALSE;
	}
	DWORD n = sizeof(SECURITY_DESCRIPTOR_RELATIVE), k[2] = { 0, 0 };
	for (int i = 0; good && i < 2; i++) if (acl[i]) { ACL_SIZE_INFORMATION z; RtlQueryInformationAcl(acl[i], &z, sizeof z, AclSizeInformation); k[i] = acl[i]->AclSize = (WORD)z.AclBytesInUse; }
	BYTE *b = good ? LocalAlloc(LPTR, n + 2 * sizeof(SIDBUF) + k[0] + k[1]) : NULL;
	if (b) {
		SECURITY_DESCRIPTOR_RELATIVE *r = (void *)b;
		r->Revision = 1;
		r->Control = ctl;
		if (have[0]) { r->Owner = n; memcpy(b + n, &o, RtlLengthSid(&o.s)); n += RtlLengthSid(&o.s); }
		if (have[1]) { r->Group = n; memcpy(b + n, &g, RtlLengthSid(&g.s)); n += RtlLengthSid(&g.s); }
		if (acl[1]) { r->Sacl = n; memcpy(b + n, acl[1], k[1]); n += k[1]; }
		if (acl[0]) { r->Dacl = n; memcpy(b + n, acl[0], k[0]); n += k[0]; }
		*out = b;
		if (size) *size = n;
	}
	release(acl[0]);
	release(acl[1]);
	return b ? TRUE : fail(good ? ERROR_NOT_ENOUGH_MEMORY : ERROR_INVALID_PARAMETER);
}
EXPORT WINBOOL WINAPI ConvertStringSecurityDescriptorToSecurityDescriptorA(LPCSTR s, DWORD rev, PSECURITY_DESCRIPTOR *out, PULONG size)
{
	WCHAR *w = wide(s);
	BOOL r = ConvertStringSecurityDescriptorToSecurityDescriptorW(w, rev, out, size);
	DWORD e = GetLastError();
	release(w);
	SetLastError(e);
	return r;
}

/* is it UTF-16? What was asked for is tested, and what is found is given back */
EXPORT WINBOOL WINAPI IsTextUnicode(const void *p, int n, int *ask)
{
	const BYTE *b = p;
	int want = ask ? *ask : 0xffff, r = 0, lo = 0, hi = 0, zlo = 0, zhi = 0, nl = 0, rnl = 0, bad = 0, k = n / 2;
	if (k > 256) k = 256;
	if (n < 2 || !b) { if (ask) *ask = 0; return FALSE; }
	for (int i = 0; i < k; i++) {
		BYTE l = b[2 * i], h = b[2 * i + 1];
		zlo += !l; zhi += !h;
		if (i) { lo += l > b[2 * i - 2] ? l - b[2 * i - 2] : b[2 * i - 2] - l; hi += h > b[2 * i - 1] ? h - b[2 * i - 1] : b[2 * i - 1] - h; }
		if (!h && (l == 9 || l == 10 || l == 13 || l == ' ')) nl++;
		if (!l && (h == 9 || h == 10 || h == 13 || h == ' ')) rnl++;
		if ((l == 0xff && h == 0xff) || (l == 0xfe && h == 0xff) || (!l && !h)) bad++;
	}
	if (b[0] == 0xff && b[1] == 0xfe) r |= IS_TEXT_UNICODE_SIGNATURE;
	if (b[0] == 0xfe && b[1] == 0xff) r |= IS_TEXT_UNICODE_REVERSE_SIGNATURE;
	if (zhi == k) r |= IS_TEXT_UNICODE_ASCII16;
	if (zlo == k) r |= IS_TEXT_UNICODE_REVERSE_ASCII16;
	/* the high bytes of one script change less than the low ones */
	if (k > 1 && hi * 3 < lo) r |= IS_TEXT_UNICODE_STATISTICS;
	if (k > 1 && lo * 3 < hi) r |= IS_TEXT_UNICODE_REVERSE_STATISTICS;
	if (nl) r |= IS_TEXT_UNICODE_CONTROLS;
	if (rnl) r |= IS_TEXT_UNICODE_REVERSE_CONTROLS;
	if (bad) r |= IS_TEXT_UNICODE_ILLEGAL_CHARS;
	if (n & 1) r |= IS_TEXT_UNICODE_ODD_LENGTH;
	if (zlo + zhi) r |= IS_TEXT_UNICODE_NULL_BYTES;
	r &= want;
	if (ask) *ask = r;
	if (r & (IS_TEXT_UNICODE_ILLEGAL_CHARS | IS_TEXT_UNICODE_ODD_LENGTH | IS_TEXT_UNICODE_REVERSE_MASK)) return FALSE;
	return (r & (IS_TEXT_UNICODE_SIGNATURE | IS_TEXT_UNICODE_ASCII16 | IS_TEXT_UNICODE_STATISTICS | IS_TEXT_UNICODE_CONTROLS)) != 0;
}

EXPORT void WINAPI BuildTrusteeWithSidW(PTRUSTEE_W t, PSID sid) { *t = (TRUSTEE_W){ .TrusteeForm = TRUSTEE_IS_SID, .ptstrName = (LPWSTR)sid }; }
EXPORT void WINAPI BuildTrusteeWithSidA(PTRUSTEE_A t, PSID sid) { *t = (TRUSTEE_A){ .TrusteeForm = TRUSTEE_IS_SID, .ptstrName = (LPSTR)sid }; }
/* no passwords are looked at: LogonUser */
EXPORT WINBOOL WINAPI CreateProcessWithLogonW(LPCWSTR u, LPCWSTR d, LPCWSTR p, DWORD how, LPCWSTR app, LPWSTR cmd, DWORD flags, LPVOID env, LPCWSTR dir, LPSTARTUPINFOW si, LPPROCESS_INFORMATION pi)
{
	(void)u; (void)d; (void)p; (void)how; (void)app; (void)cmd; (void)flags; (void)env; (void)dir; (void)si; (void)pi;
	return fail(ERROR_LOGON_FAILURE);
}
