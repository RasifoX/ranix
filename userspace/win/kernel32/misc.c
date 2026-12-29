/* SPDX-License-Identifier: EUPL-1.2 */
/* misc.c: errors and exceptions, version, computer, debugging, lstr*, power */
#include "k32.h"

/* ---- last error, error mode ------------------------------------------------------------ */

EXPORT DWORD WINAPI GetLastError(void) { return last_error(); }
EXPORT VOID WINAPI SetLastError(DWORD e) { set_error(e); }

static UINT error_mode;
EXPORT UINT WINAPI SetHandleCount(UINT n) { return n; }      /* of 16-bit days: there is no such limit */
EXPORT UINT WINAPI SetErrorMode(UINT m) { return InterlockedExchange((LONG *)&error_mode, m); }
EXPORT UINT WINAPI GetErrorMode(void) { return error_mode; }
EXPORT WINBOOL WINAPI SetThreadErrorMode(DWORD m, LPDWORD old) { return good(RtlSetThreadErrorMode(m, old)); }
EXPORT DWORD WINAPI GetThreadErrorMode(void) { return rx_teb()->HardErrorMode; }

/* ---- exceptions --------------------------------------------------------------------------- */

NTDLL VOID NTAPI RtlRaiseException(PEXCEPTION_RECORD);


EXPORT VOID WINAPI RaiseException(DWORD code, DWORD flags, DWORD n, const ULONG_PTR *args)
{
	EXCEPTION_RECORD r = { .ExceptionCode = code, .ExceptionFlags = flags & EXCEPTION_NONCONTINUABLE, .ExceptionAddress = (void *)RaiseException };
	if (args) {
		if (n > EXCEPTION_MAXIMUM_PARAMETERS) n = EXCEPTION_MAXIMUM_PARAMETERS;
		r.NumberParameters = n;
		memcpy(r.ExceptionInformation, args, n * 8);
	}
	RtlRaiseException(&r);
}

static PTOP_LEVEL_EXCEPTION_FILTER top_filter;
EXPORT LPTOP_LEVEL_EXCEPTION_FILTER WINAPI SetUnhandledExceptionFilter(LPTOP_LEVEL_EXCEPTION_FILTER f)
{
	return (LPTOP_LEVEL_EXCEPTION_FILTER)InterlockedExchangePointer((void **)&top_filter, (void *)f);
}

static const char *code_name(DWORD c)
{
	switch (c) {
	case EXCEPTION_ACCESS_VIOLATION: return "access violation";
	case EXCEPTION_STACK_OVERFLOW: return "stack overflow";
	case EXCEPTION_ILLEGAL_INSTRUCTION: return "illegal instruction";
	case EXCEPTION_PRIV_INSTRUCTION: return "privileged instruction";
	case EXCEPTION_INT_DIVIDE_BY_ZERO: return "integer division by zero";
	case EXCEPTION_BREAKPOINT: return "breakpoint";
	case (DWORD)STATUS_ENTRYPOINT_NOT_FOUND: return "call of a function that does not exist";
	case 0xe06d7363: return "C++ exception";
	case 0xe0434352: return ".NET exception";
	}
	return "exception";
}

/* what the helper of the linker's /DELAYLOAD raises, and the first of what it tells with it (delayimp.h) */
#define DELAY_NO_DLL 0xc06d007e
#define DELAY_NO_FUNCTION 0xc06d007f
struct delay_info { DWORD size; const void *desc; void **slot; LPCSTR dll; BOOL by_name; union { LPCSTR name; DWORD ordinal; } fn; };

static BOOL say_delayed(const EXCEPTION_RECORD *r)
{
	if ((r->ExceptionCode != DELAY_NO_DLL && r->ExceptionCode != DELAY_NO_FUNCTION) || !r->NumberParameters) return FALSE;
	const struct delay_info *d = (const void *)r->ExceptionInformation[0];
	if (!d || d->size < sizeof *d || !d->dll) return FALSE;
	if (!d->by_name) RtxLog("the program calls #%u in %s, which Ranix does not have%s", d->fn.ordinal, d->dll, r->ExceptionCode == DELAY_NO_DLL ? " (no such DLL)" : "");
	else RtxLog("the program calls %s in %s, which Ranix does not have%s", d->fn.name, d->dll, r->ExceptionCode == DELAY_NO_DLL ? " (no such DLL)" : "");
	return TRUE;
}

/* the last filter of every thread: the program's, then a line on stderr and the end */
EXPORT LONG WINAPI UnhandledExceptionFilter(PEXCEPTION_POINTERS p)
{
	EXCEPTION_RECORD *r = p->ExceptionRecord;
	if (top_filter) {
		LONG v = top_filter(p);
		if (v == EXCEPTION_CONTINUE_EXECUTION || v == EXCEPTION_EXECUTE_HANDLER) return v;
	}
	WCHAR mod[MAX_PATH] = L"?";
	HMODULE m = NULL;
	say_delayed(r);
	if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, r->ExceptionAddress, &m) && m) GetModuleFileNameW(m, mod, COUNT(mod));
	const WCHAR *b = wcsrchr(mod, '\\');
	if (r->ExceptionCode == (DWORD)EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2)
		RtxLog("unhandled access violation at %ws+0x%llx: %s of %p", b ? b + 1 : mod, (ULONG64)((char *)r->ExceptionAddress - (char *)m),
			r->ExceptionInformation[0] == 8 ? "execution" : r->ExceptionInformation[0] ? "write" : "read", (void *)r->ExceptionInformation[1]);
	else RtxLog("unhandled %s 0x%08x at %ws+0x%llx", code_name(r->ExceptionCode), r->ExceptionCode, b ? b + 1 : mod, (ULONG64)((char *)r->ExceptionAddress - (char *)m));
	return EXCEPTION_EXECUTE_HANDLER;
}
void exceptions_init(void) { RtlSetUnhandledExceptionFilter(UnhandledExceptionFilter); }

EXPORT VOID WINAPI RaiseFailFastException(PEXCEPTION_RECORD r, PCONTEXT c, DWORD flags)
{
	(void)c; (void)flags;
	RtxLog("fail fast 0x%08x at %p", r ? r->ExceptionCode : 0xc0000602, r ? r->ExceptionAddress : __builtin_return_address(0));
	NtTerminateProcess(NtCurrentProcess(), r ? (NTSTATUS)r->ExceptionCode : (NTSTATUS)0xc0000602);
	for (;;) ;
}
EXPORT VOID WINAPI FatalExit(int code) { ExitProcess(code); }
EXPORT VOID WINAPI FatalAppExitW(UINT a, LPCWSTR s) { (void)a; RtxLog("fatal: %ws", s); ExitProcess(3); }
EXPORT VOID WINAPI FatalAppExitA(UINT a, LPCSTR s) { (void)a; RtxLog("fatal: %s", s); ExitProcess(3); }
/* ---- debugging ------------------------------------------------------------------------------- */

EXPORT WINBOOL WINAPI IsDebuggerPresent(void) { return rx_peb()->BeingDebugged; }
EXPORT WINBOOL WINAPI CheckRemoteDebuggerPresent(HANDLE p, PBOOL out) { (void)p; *out = FALSE; return TRUE; }
EXPORT VOID WINAPI DebugBreak(void) { __asm__ volatile("int3"); }
EXPORT WINBOOL WINAPI DebugBreakProcess(HANDLE p) { (void)p; return fail(ERROR_ACCESS_DENIED); }
EXPORT WINBOOL WINAPI DebugActiveProcess(DWORD pid) { (void)pid; return fail(ERROR_ACCESS_DENIED); }
EXPORT WINBOOL WINAPI DebugActiveProcessStop(DWORD pid) { (void)pid; return fail(ERROR_ACCESS_DENIED); }
EXPORT WINBOOL WINAPI DebugSetProcessKillOnExit(WINBOOL v) { (void)v; return TRUE; }
EXPORT WINBOOL WINAPI WaitForDebugEvent(LPDEBUG_EVENT e, DWORD ms) { (void)e; if (ms != INFINITE) Sleep(ms); return fail(ERROR_SEM_TIMEOUT); }
EXPORT WINBOOL WINAPI WaitForDebugEventEx(LPDEBUG_EVENT e, DWORD ms) { return WaitForDebugEvent(e, ms); }
EXPORT WINBOOL WINAPI ContinueDebugEvent(DWORD p, DWORD t, DWORD c) { (void)p; (void)t; (void)c; return fail(ERROR_INVALID_PARAMETER); }

EXPORT VOID WINAPI OutputDebugStringA(LPCSTR s)
{
	ULONG_PTR a[2] = { s ? strlen(s) + 1 : 0, (ULONG_PTR)s };
	if (!s) return;
	if (rx_peb()->BeingDebugged) RaiseException(DBG_PRINTEXCEPTION_C, 0, 2, a);
	if (RtxTrace() & 16) RtxLog("debug: %s", s);
}
EXPORT VOID WINAPI OutputDebugStringW(LPCWSTR s) { if (s && RtxTrace() & 16) RtxLog("debug: %ws", s); }

/* ---- version ------------------------------------------------------------------------------------ */

/* what an undeclared program sees too: there is no older Windows to pretend */
EXPORT DWORD WINAPI GetVersion(void) { return 19045u << 16 | 0 << 8 | 10; }
EXPORT WINBOOL WINAPI GetVersionExW(LPOSVERSIONINFOW v) { return good(RtlGetVersion((void *)v)); }
EXPORT WINBOOL WINAPI GetVersionExA(LPOSVERSIONINFOA v)
{
	OSVERSIONINFOEXW w = { .dwOSVersionInfoSize = sizeof w };
	OSVERSIONINFOEXA *a = (void *)v;
	if (v->dwOSVersionInfoSize != sizeof(OSVERSIONINFOA) && v->dwOSVersionInfoSize != sizeof(OSVERSIONINFOEXA)) return fail(ERROR_INSUFFICIENT_BUFFER);
	if (!good(RtlGetVersion((void *)&w))) return FALSE;
	v->dwMajorVersion = w.dwMajorVersion; v->dwMinorVersion = w.dwMinorVersion; v->dwBuildNumber = w.dwBuildNumber; v->dwPlatformId = w.dwPlatformId;
	v->szCSDVersion[0] = 0;
	if (v->dwOSVersionInfoSize == sizeof *a) { a->wServicePackMajor = w.wServicePackMajor; a->wServicePackMinor = w.wServicePackMinor; a->wSuiteMask = w.wSuiteMask; a->wProductType = w.wProductType; a->wReserved = 0; }
	return TRUE;
}

NTDLL NTSTATUS NTAPI RtlVerifyVersionInfo(OSVERSIONINFOEXW *, ULONG, ULONGLONG);
EXPORT WINBOOL WINAPI VerifyVersionInfoW(LPOSVERSIONINFOEXW v, DWORD what, DWORDLONG how) { NTSTATUS st = RtlVerifyVersionInfo(v, what, how); return st == STATUS_REVISION_MISMATCH ? fail(ERROR_OLD_WIN_VERSION) : good(st); }
EXPORT WINBOOL WINAPI VerifyVersionInfoA(LPOSVERSIONINFOEXA v, DWORD what, DWORDLONG how)
{
	OSVERSIONINFOEXW w = { .dwOSVersionInfoSize = sizeof w, .dwMajorVersion = v->dwMajorVersion, .dwMinorVersion = v->dwMinorVersion, .dwBuildNumber = v->dwBuildNumber,
		.dwPlatformId = v->dwPlatformId, .wServicePackMajor = v->wServicePackMajor, .wServicePackMinor = v->wServicePackMinor, .wSuiteMask = v->wSuiteMask, .wProductType = v->wProductType };
	return VerifyVersionInfoW(&w, what, how);
}
EXPORT WINBOOL WINAPI GetProductInfo(DWORD a, DWORD b, DWORD c, DWORD d, PDWORD type) { (void)a; (void)b; (void)c; (void)d; *type = PRODUCT_PROFESSIONAL; return TRUE; }

/* ---- the computer ----------------------------------------------------------------------------------- */

static DWORD host(char *b, BOOL full)
{
	struct { char sys[65], node[65], rel[65], ver[65], mach[65], dom[65]; } u;
	SIZE_T n = 0;
	if (lx(63 /* uname */, (LONG_PTR)&u, 0, 0, 0, 0, 0) < 0) strcpy(u.node, "ranix");
	while (u.node[n] && (full || u.node[n] != '.')) { b[n] = u.node[n]; n++; }
	b[n] = 0;
	return n;
}
EXPORT WINBOOL WINAPI GetComputerNameExW(COMPUTER_NAME_FORMAT f, LPWSTR out, LPDWORD n)
{
	char b[70];
	WCHAR w[70];
	DWORD k = f == ComputerNameDnsDomain || f == ComputerNamePhysicalDnsDomain ? 0 : host(b, f == ComputerNameDnsFullyQualified || f == ComputerNamePhysicalDnsFullyQualified);
	BOOL netbios = f == ComputerNameNetBIOS || f == ComputerNamePhysicalNetBIOS;
	if (netbios && k > MAX_COMPUTERNAME_LENGTH) k = MAX_COMPUTERNAME_LENGTH;
	for (DWORD i = 0; i < k; i++) w[i] = netbios && b[i] >= 'a' && b[i] <= 'z' ? b[i] - 32 : b[i];
	w[k] = 0;
	if (*n < k + 1 || !out) { *n = k + 1; return fail(ERROR_MORE_DATA); }
	wcscpy(out, w);
	*n = k;
	return TRUE;
}
EXPORT WINBOOL WINAPI GetComputerNameExA(COMPUTER_NAME_FORMAT f, LPSTR out, LPDWORD n)
{
	WCHAR w[70];
	DWORD k = COUNT(w);
	if (!GetComputerNameExW(f, w, &k)) return FALSE;
	if (*n < k + 1 || !out) { *n = k + 1; return fail(ERROR_MORE_DATA); }
	for (DWORD i = 0; i <= k; i++) out[i] = w[i];
	*n = k;
	return TRUE;
}
EXPORT WINBOOL WINAPI GetComputerNameW(LPWSTR out, LPDWORD n) { return GetComputerNameExW(ComputerNameNetBIOS, out, n) || (last_error() == ERROR_MORE_DATA && fail(ERROR_BUFFER_OVERFLOW)); }
EXPORT WINBOOL WINAPI GetComputerNameA(LPSTR out, LPDWORD n) { return GetComputerNameExA(ComputerNameNetBIOS, out, n) || (last_error() == ERROR_MORE_DATA && fail(ERROR_BUFFER_OVERFLOW)); }
EXPORT WINBOOL WINAPI SetComputerNameW(LPCWSTR s) { (void)s; return fail(ERROR_ACCESS_DENIED); }

/* battery and mains from /sys */
static LONG sys_number(const char *dir, const char *file, char *text, SIZE_T max)
{
	char p[160];
	_snprintf(p, sizeof p, "/sys/class/power_supply/%s/%s", dir, file);
	LONG_PTR fd = lx(2, (LONG_PTR)p, 0, 0, 0, 0, 0), n;
	if (fd < 0) return -1;
	n = lx(0, fd, (LONG_PTR)text, max - 1, 0, 0, 0);
	lx(3, fd, 0, 0, 0, 0, 0);
	if (n <= 0) return -1;
	text[n] = 0;
	LONG v = 0;
	for (char *c = text; *c >= '0' && *c <= '9'; c++) v = v * 10 + *c - '0';
	return v;
}
EXPORT WINBOOL WINAPI GetSystemPowerStatus(LPSYSTEM_POWER_STATUS s)
{
	static const char *const bats[] = { "BAT0", "BAT1" }, *const mains[] = { "AC", "AC0", "ACAD", "ADP1" };
	char t[32];
	*s = (SYSTEM_POWER_STATUS){ .ACLineStatus = 1, .BatteryFlag = 128, .BatteryLifePercent = 255, .BatteryLifeTime = ~0u, .BatteryFullLifeTime = ~0u };
	for (int i = 0; i < 4; i++) { LONG v = sys_number(mains[i], "online", t, sizeof t); if (v >= 0) { s->ACLineStatus = v != 0; break; } }
	for (int i = 0; i < 2; i++) {
		LONG v = sys_number(bats[i], "capacity", t, sizeof t);
		if (v < 0) continue;
		s->BatteryLifePercent = v > 100 ? 100 : v;
		s->BatteryFlag = v > 66 ? 1 : v < 5 ? 4 : v < 33 ? 2 : 0;
		if (sys_number(bats[i], "status", t, sizeof t) >= 0 && t[0] == 'C') s->BatteryFlag |= 8;
		break;
	}
	return TRUE;
}
EXPORT EXECUTION_STATE WINAPI SetThreadExecutionState(EXECUTION_STATE s) { static LONG old = ES_CONTINUOUS; return s & ES_CONTINUOUS ? (EXECUTION_STATE)InterlockedExchange(&old, s) : (EXECUTION_STATE)old; }
EXPORT WINBOOL WINAPI SetSystemPowerState(WINBOOL a, WINBOOL b) { (void)a; (void)b; return fail(ERROR_PRIVILEGE_NOT_HELD); }
EXPORT HANDLE WINAPI PowerCreateRequest(PREASON_CONTEXT c) { (void)c; return CreateEventW(NULL, TRUE, FALSE, NULL); }
EXPORT WINBOOL WINAPI PowerSetRequest(HANDLE h, POWER_REQUEST_TYPE t) { (void)h; (void)t; return TRUE; }
EXPORT WINBOOL WINAPI PowerClearRequest(HANDLE h, POWER_REQUEST_TYPE t) { (void)h; (void)t; return TRUE; }
EXPORT WINBOOL WINAPI IsSystemResumeAutomatic(void) { return FALSE; }
EXPORT WINBOOL WINAPI GetDevicePowerState(HANDLE h, WINBOOL *on) { (void)h; *on = TRUE; return TRUE; }
EXPORT WINBOOL WINAPI Beep(DWORD hz, DWORD ms) { (void)hz; lx(1, 2, (LONG_PTR)"\a", 1, 0, 0, 0); Sleep(ms); return TRUE; }

/* ---- small arithmetic, lstr* ----------------------------------------------------------------------------- */

EXPORT int WINAPI MulDiv(int a, int b, int c)
{
	if (!c) return -1;
	LONG64 v = (LONG64)a * b;
	BOOL neg = (v < 0) != (c < 0);
	ULONG64 m = v < 0 ? -v : v, d = c < 0 ? -(LONG64)c : c, r = (m + d / 2) / d;
	return r > 0x7fffffff ? -1 : neg ? -(int)r : (int)r;
}

EXPORT int WINAPI lstrlenA(LPCSTR s) { return s ? (int)strlen(s) : 0; }
EXPORT int WINAPI lstrlenW(LPCWSTR s) { return s ? (int)wcslen(s) : 0; }
EXPORT LPSTR WINAPI lstrcpyA(LPSTR d, LPCSTR s) { return strcpy(d, s); }
EXPORT LPWSTR WINAPI lstrcpyW(LPWSTR d, LPCWSTR s) { return wcscpy(d, s); }
EXPORT LPSTR WINAPI lstrcatA(LPSTR d, LPCSTR s) { return strcat(d, s); }
EXPORT LPWSTR WINAPI lstrcatW(LPWSTR d, LPCWSTR s) { return wcscat(d, s); }
EXPORT LPSTR WINAPI lstrcpynA(LPSTR d, LPCSTR s, int n) { int i = 0; if (n <= 0) return d; for (; i < n - 1 && s[i]; i++) d[i] = s[i]; d[i] = 0; return d; }
EXPORT LPWSTR WINAPI lstrcpynW(LPWSTR d, LPCWSTR s, int n) { int i = 0; if (n <= 0) return d; for (; i < n - 1 && s[i]; i++) d[i] = s[i]; d[i] = 0; return d; }
static int cmp(DWORD flags, const WCHAR *a, const WCHAR *b)
{
	if (!a || !b) return a ? 1 : b ? -1 : 0;
	return CompareStringW(LOCALE_USER_DEFAULT, flags, a, -1, b, -1) - CSTR_EQUAL;
}
EXPORT int WINAPI lstrcmpW(LPCWSTR a, LPCWSTR b) { return cmp(0, a, b); }
EXPORT int WINAPI lstrcmpiW(LPCWSTR a, LPCWSTR b) { return cmp(NORM_IGNORECASE, a, b); }
EXPORT int WINAPI lstrcmpA(LPCSTR a, LPCSTR b) { WTMP(x, a); WTMP(y, b); return cmp(0, x.s, y.s); }
EXPORT int WINAPI lstrcmpiA(LPCSTR a, LPCSTR b) { WTMP(x, a); WTMP(y, b); return cmp(NORM_IGNORECASE, x.s, y.s); }

/* ---- extended processor state ------------------------------------------------------------------------------- */

/* contexts carry x87 and SSE; the AVX halves are not offered */
EXPORT WINBOOL WINAPI InitializeContext2(PVOID buf, DWORD flags, PCONTEXT *out, PDWORD len, ULONG64 mask)
{
	DWORD need = sizeof(CONTEXT) + 15;
	(void)mask;
	if (!buf || *len < need) { *len = need; return fail(ERROR_INSUFFICIENT_BUFFER); }
	CONTEXT *c = (void *)UP((ULONG_PTR)buf, 16);
	c->ContextFlags = flags;
	*out = c;
	return TRUE;
}
EXPORT WINBOOL WINAPI InitializeContext(PVOID buf, DWORD flags, PCONTEXT *out, PDWORD len) { return InitializeContext2(buf, flags & ~0x40u, out, len, 0); }
EXPORT WINBOOL WINAPI CopyContext(PCONTEXT d, DWORD flags, PCONTEXT s)
{
#ifdef _WIN64
	if (flags & 1) { d->Rip = s->Rip; d->Rsp = s->Rsp; d->SegCs = s->SegCs; d->SegSs = s->SegSs; d->EFlags = s->EFlags; }
	if (flags & 2) memcpy(&d->Rax, &s->Rax, offsetof(CONTEXT, Rip) - offsetof(CONTEXT, Rax));
	if (flags & 8) { d->MxCsr = s->MxCsr; memcpy(&d->FltSave, &s->FltSave, sizeof d->FltSave); }
#else
	if (flags & 1) { d->Eip = s->Eip; d->Esp = s->Esp; d->Ebp = s->Ebp; d->SegCs = s->SegCs; d->SegSs = s->SegSs; d->EFlags = s->EFlags; }
	if (flags & 2) memcpy(&d->Edi, &s->Edi, offsetof(CONTEXT, Ebp) - offsetof(CONTEXT, Edi));
	if (flags & 8) memcpy(&d->FloatSave, &s->FloatSave, sizeof d->FloatSave);
	if (flags & 0x20) memcpy(d->ExtendedRegisters, s->ExtendedRegisters, sizeof d->ExtendedRegisters);
#endif
	return TRUE;
}
EXPORT WINBOOL WINAPI SetXStateFeaturesMask(PCONTEXT c, DWORD64 m) { (void)c; return m & ~3ull ? fail(ERROR_INVALID_PARAMETER) : TRUE; }
EXPORT WINBOOL WINAPI GetXStateFeaturesMask(PCONTEXT c, PDWORD64 m) { *m = c->ContextFlags & 8 ? 3 : 0; return TRUE; }
EXPORT PVOID WINAPI LocateXStateFeature(PCONTEXT c, DWORD f, PDWORD len)
{
#ifdef _WIN64
	if (f == 0) { if (len) *len = 512; return &c->FltSave; }
	if (f == 1) { if (len) *len = 256; return &c->Xmm0; }
#else
	if (f == 0) { if (len) *len = 512; return c->ExtendedRegisters; }
	if (f == 1) { if (len) *len = 128; return c->ExtendedRegisters + 160; }
#endif
	return NULL;
}

/* no error reports are sent, so no file can be added to one */
EXPORT HRESULT WINAPI WerRegisterFile(PCWSTR f, int t, DWORD fl) { (void)f; (void)t; (void)fl; return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED); }
EXPORT HRESULT WINAPI WerRegisterRuntimeExceptionModule(PCWSTR f, PVOID c) { (void)f; (void)c; return HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED); }
EXPORT HRESULT WINAPI WerUnregisterFile(PCWSTR f) { (void)f; return HRESULT_FROM_WIN32(ERROR_NOT_FOUND); }

/* a program may ask to be started again after a crash or an update; nobody does it here, but it can read what it asked for */
static WCHAR again_line[RESTART_MAX_CMD_LINE + 1];
static DWORD again_flags;
static BOOL again_set;
EXPORT HRESULT WINAPI RegisterApplicationRestart(PCWSTR l, DWORD f) { int n = 0; while (l && l[n]) if (++n > RESTART_MAX_CMD_LINE) return E_INVALIDARG; for (int i = 0; i <= n; i++) again_line[i] = l ? l[i] : 0; again_flags = f; again_set = TRUE; return S_OK; }
EXPORT HRESULT WINAPI UnregisterApplicationRestart(void) { again_set = FALSE; return S_OK; }
EXPORT HRESULT WINAPI GetApplicationRestartSettings(HANDLE p, PWSTR o, PDWORD n, PDWORD f)
{
	(void)p;
	if (!n) return E_INVALIDARG;
	if (!again_set) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
	DWORD k = 0;
	while (again_line[k]) k++;
	if (f) *f = again_flags;
	if (!o || *n <= k) { *n = k + 1; return o ? HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER) : S_OK; }
	for (DWORD i = 0; i <= k; i++) o[i] = again_line[i];
	*n = k + 1;
	return S_OK;
}
