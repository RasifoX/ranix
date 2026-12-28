/* SPDX-License-Identifier: EUPL-1.2 */
/* process.c: starting and ending processes, command line, environment, lists of processes, jobs */
#include "k32.h"
#include <tlhelp32.h>
#include <psapi.h>

/* ---- ourselves ------------------------------------------------------------------------ */

EXPORT HANDLE WINAPI GetCurrentProcess(void) { return NtCurrentProcess(); }
EXPORT DWORD WINAPI GetCurrentProcessId(void) { return (DWORD)(ULONG_PTR)rx_teb()->ClientId.UniqueProcess; }
EXPORT VOID WINAPI ExitProcess(UINT code) { RtlExitUserProcess(code); }
EXPORT WINBOOL WINAPI TerminateProcess(HANDLE h, UINT code) { if (!h) return fail(ERROR_INVALID_HANDLE); return good(NtTerminateProcess(h, code)); }
EXPORT LPWSTR WINAPI GetCommandLineW(void) { return rx_peb()->ProcessParameters->CommandLine.Buffer; }

EXPORT LPSTR WINAPI GetCommandLineA(void)
{
	static char *line;
	if (line) return line;
	const UNICODE_STRING *u = &rx_peb()->ProcessParameters->CommandLine;
	SIZE_T n = RtxFromWide(0, u->Buffer, u->Length / 2, NULL, 0, NULL, FALSE, NULL);
	char *s = mem_get(n + 1);
	RtxFromWide(0, u->Buffer, u->Length / 2, s, n, NULL, FALSE, NULL);
	if (InterlockedCompareExchangePointer((void **)&line, s, NULL)) mem_put(s);
	return line;
}

EXPORT VOID WINAPI GetStartupInfoW(LPSTARTUPINFOW s)
{
	const RTL_USER_PROCESS_PARAMETERS *p = rx_peb()->ProcessParameters;
	*s = (STARTUPINFOW){ .cb = sizeof *s, .lpReserved = p->ShellInfo.Buffer, .lpDesktop = p->DesktopInfo.Buffer, .lpTitle = p->WindowTitle.Buffer, .dwX = p->StartingX, .dwY = p->StartingY,
		.dwXSize = p->CountX, .dwYSize = p->CountY, .dwXCountChars = p->CountCharsX, .dwYCountChars = p->CountCharsY, .dwFillAttribute = p->FillAttribute,
		.dwFlags = p->WindowFlags, .wShowWindow = p->ShowWindowFlags, .cbReserved2 = p->RuntimeData.Length, .lpReserved2 = p->RuntimeData.Length ? (BYTE *)p->RuntimeData.Buffer : NULL,
		.hStdInput = p->StandardInput, .hStdOutput = p->StandardOutput, .hStdError = p->StandardError };
}

EXPORT VOID WINAPI GetStartupInfoA(LPSTARTUPINFOA s)
{
	static char *desktop, *title;
	STARTUPINFOW w;
	GetStartupInfoW(&w);
	if (!title) { char *t = mem_get(1024), *d = mem_get(256); if (w.lpTitle) to_ansi(w.lpTitle, wcslen(w.lpTitle), t, 1024); if (w.lpDesktop) to_ansi(w.lpDesktop, wcslen(w.lpDesktop), d, 256); desktop = d; title = t; }
	memcpy(s, &w, sizeof *s);
	s->lpReserved = NULL;
	s->lpDesktop = desktop;
	s->lpTitle = title;
}

EXPORT HANDLE WINAPI GetStdHandle(DWORD n)
{
	const RTL_USER_PROCESS_PARAMETERS *p = rx_peb()->ProcessParameters;
	switch (n) {
	case STD_INPUT_HANDLE: return p->StandardInput;
	case STD_OUTPUT_HANDLE: return p->StandardOutput;
	case STD_ERROR_HANDLE: return p->StandardError;
	}
	set_error(ERROR_INVALID_HANDLE);
	return INVALID_HANDLE_VALUE;
}
EXPORT WINBOOL WINAPI SetStdHandle(DWORD n, HANDLE h)
{
	RTL_USER_PROCESS_PARAMETERS *p = rx_peb()->ProcessParameters;
	switch (n) {
	case STD_INPUT_HANDLE: p->StandardInput = h; return TRUE;
	case STD_OUTPUT_HANDLE: p->StandardOutput = h; return TRUE;
	case STD_ERROR_HANDLE: p->StandardError = h; return TRUE;
	}
	return fail(ERROR_INVALID_HANDLE);
}

/* ---- environment -------------------------------------------------------------------------- */

EXPORT DWORD WINAPI GetEnvironmentVariableW(LPCWSTR name, LPWSTR out, DWORD max)
{
	SIZE_T n;
	NTSTATUS st = RtlQueryEnvironmentVariable(NULL, name, wcslen(name), out, max, &n);
	if (st == STATUS_BUFFER_TOO_SMALL) return n;
	if (!good(st)) return 0;
	if (n == max) return n + 1;             /* no room for the 0 */
	set_error(0);
	return n;
}
EXPORT DWORD WINAPI GetEnvironmentVariableA(LPCSTR name, LPSTR out, DWORD max)
{
	WTMP(n, name);
	DWORD k = GetEnvironmentVariableW(n.s, NULL, 0);
	if (!k) return 0;
	WCHAR *v = mem_get(k * 2);
	k = GetEnvironmentVariableW(n.s, v, k);
	k = to_ansi(v, k, out, max);
	mem_put(v);
	return k;
}
EXPORT WINBOOL WINAPI SetEnvironmentVariableW(LPCWSTR name, LPCWSTR v)
{
	if (!name || !*name) return fail(ERROR_INVALID_PARAMETER);
	NTSTATUS st = RtlSetEnvironmentVar(NULL, name, wcslen(name), v, v ? wcslen(v) : 0);
	return st == STATUS_VARIABLE_NOT_FOUND ? TRUE : good(st);
}
EXPORT WINBOOL WINAPI SetEnvironmentVariableA(LPCSTR name, LPCSTR v) { WTMP(n, name); WTMP(w, v); return SetEnvironmentVariableW(n.s, w.s); }

static SIZE_T env_len(const WCHAR *e) { SIZE_T n = 0; while (e[n]) n += wcslen(e + n) + 1; return n + 1; }
EXPORT LPWCH WINAPI GetEnvironmentStringsW(void)
{
	RtlAcquirePebLock();
	const WCHAR *e = rx_peb()->ProcessParameters->Environment;
	SIZE_T n = env_len(e);
	WCHAR *r = mem_get(n * 2);
	memcpy(r, e, n * 2);
	RtlReleasePebLock();
	return r;
}
EXPORT WINBOOL WINAPI FreeEnvironmentStringsW(LPWCH e) { mem_put(e); return TRUE; }
EXPORT LPCH WINAPI GetEnvironmentStringsA(void)
{
	WCHAR *w = GetEnvironmentStringsW();
	SIZE_T n = env_len(w), k = RtxFromWide(0, w, n, NULL, 0, NULL, FALSE, NULL);
	char *s = mem_get(k + 1);
	RtxFromWide(0, w, n, s, k, NULL, FALSE, NULL);
	mem_put(w);
	return s;
}

EXPORT WINBOOL WINAPI FreeEnvironmentStringsA(LPCH e) { mem_put(e); return TRUE; }

EXPORT DWORD WINAPI ExpandEnvironmentStringsW(LPCWSTR s, LPWSTR out, DWORD max) { SIZE_T n; RtlExpandEnvironmentStrings(NULL, s, wcslen(s), out, max, &n); return n; }
EXPORT DWORD WINAPI ExpandEnvironmentStringsA(LPCSTR s, LPSTR out, DWORD max)
{
	WTMP(w, s);
	DWORD n = ExpandEnvironmentStringsW(w.s, NULL, 0);
	WCHAR *v = mem_get(n * 2);
	ExpandEnvironmentStringsW(w.s, v, n);
	DWORD k = to_ansi(v, n - 1, out, max);
	mem_put(v);
	return k < max ? k + 1 : k;
}

/* ---- other processes -------------------------------------------------------------------------- */

EXPORT HANDLE WINAPI OpenProcess(DWORD access, WINBOOL inherit, DWORD pid)
{
	CLIENT_ID id = { (HANDLE)(ULONG_PTR)pid, NULL };
	OBJECT_ATTRIBUTES oa;
	HANDLE h;
	if (!pid) { set_error(ERROR_INVALID_PARAMETER); return NULL; }
	InitializeObjectAttributes(&oa, NULL, inherit ? OBJ_INHERIT : 0, NULL, NULL);
	return good(NtOpenProcess(&h, access, &oa, &id)) ? h : NULL;
}

static BOOL basic(HANDLE h, PROCESS_BASIC_INFORMATION *i) { return good(NtQueryInformationProcess(h, ProcessBasicInformation, i, sizeof *i, NULL)); }
EXPORT WINBOOL WINAPI GetExitCodeProcess(HANDLE h, LPDWORD code) { PROCESS_BASIC_INFORMATION i; if (!basic(h, &i)) return FALSE; *code = i.ExitStatus; return TRUE; }
EXPORT DWORD WINAPI GetProcessId(HANDLE h) { PROCESS_BASIC_INFORMATION i; if (h == NtCurrentProcess()) return GetCurrentProcessId(); return basic(h, &i) ? (DWORD)(ULONG_PTR)i.UniqueProcessId : 0; }

EXPORT WINBOOL WINAPI GetProcessTimes(HANDLE h, LPFILETIME c, LPFILETIME e, LPFILETIME k, LPFILETIME u)
{
	KERNEL_USER_TIMES t;
	if (!good(NtQueryInformationProcess(h, ProcessTimes, &t, sizeof t, NULL))) return FALSE;
	memcpy(c, &t.CreateTime, 8); memcpy(e, &t.ExitTime, 8); memcpy(k, &t.KernelTime, 8); memcpy(u, &t.UserTime, 8);
	return TRUE;
}
EXPORT WINBOOL WINAPI QueryProcessCycleTime(HANDLE h, PULONG64 c) { KERNEL_USER_TIMES t; if (!good(NtQueryInformationProcess(h, ProcessTimes, &t, sizeof t, NULL))) return FALSE; *c = (t.KernelTime.QuadPart + t.UserTime.QuadPart) * 240; return TRUE; }
EXPORT WINBOOL WINAPI GetProcessIoCounters(HANDLE h, PIO_COUNTERS c) { memset(c, 0, sizeof *c); return good(NtQueryInformationProcess(h, ProcessIoCounters, c, sizeof *c, NULL)); }
EXPORT WINBOOL WINAPI GetProcessHandleCount(HANDLE h, PDWORD n) { ULONG v = 0; BOOL r = good(NtQueryInformationProcess(h, ProcessHandleCount, &v, sizeof v, NULL)); *n = v; return r; }

EXPORT WINBOOL WINAPI GetProcessAffinityMask(HANDLE h, PDWORD_PTR p, PDWORD_PTR s)
{
	PROCESS_BASIC_INFORMATION i;
	SYSTEM_INFO si;
	if (!basic(h, &i)) return FALSE;
	GetSystemInfo(&si);
	*s = si.dwActiveProcessorMask;
	*p = i.AffinityMask ? i.AffinityMask & *s : *s;
	return TRUE;
}
EXPORT WINBOOL WINAPI SetProcessAffinityMask(HANDLE h, DWORD_PTR m) { return good(NtSetInformationProcess(h, ProcessAffinityMask, &m, sizeof m)); }
EXPORT WINBOOL WINAPI GetProcessGroupAffinity(HANDLE h, PUSHORT n, PUSHORT g) { (void)h; if (*n < 1) { *n = 1; return fail(ERROR_INSUFFICIENT_BUFFER); } *n = 1; g[0] = 0; return TRUE; }

static const struct { DWORD cls; BYTE nt; } classes[] = { { IDLE_PRIORITY_CLASS, 1 }, { NORMAL_PRIORITY_CLASS, 2 }, { HIGH_PRIORITY_CLASS, 3 }, { REALTIME_PRIORITY_CLASS, 4 }, { BELOW_NORMAL_PRIORITY_CLASS, 5 }, { ABOVE_NORMAL_PRIORITY_CLASS, 6 } };
static DWORD own_class = NORMAL_PRIORITY_CLASS;
EXPORT DWORD WINAPI GetPriorityClass(HANDLE h)
{
	struct { BYTE fg, cls; } p = { 0, 0 };
	if (h == NtCurrentProcess()) return own_class;
	if (!good(NtQueryInformationProcess(h, ProcessPriorityClass, &p, sizeof p, NULL))) return 0;
	for (ULONG i = 0; i < COUNT(classes); i++) if (classes[i].nt == p.cls) return classes[i].cls;
	return NORMAL_PRIORITY_CLASS;
}
EXPORT WINBOOL WINAPI SetPriorityClass(HANDLE h, DWORD c)
{
	struct { BYTE fg, cls; } p = { 0, 0 };
	if (c == PROCESS_MODE_BACKGROUND_BEGIN || c == PROCESS_MODE_BACKGROUND_END) return TRUE;
	for (ULONG i = 0; i < COUNT(classes); i++) if (classes[i].cls == c) p.cls = classes[i].nt;
	if (!p.cls) return fail(ERROR_INVALID_PARAMETER);
	NtSetInformationProcess(h, ProcessPriorityClass, &p, sizeof p);         /* raising it can be refused: not an error for the program */
	if (h == NtCurrentProcess()) own_class = c;
	return TRUE;
}
EXPORT WINBOOL WINAPI SetProcessPriorityBoost(HANDLE h, WINBOOL off) { (void)h; (void)off; return TRUE; }
EXPORT WINBOOL WINAPI GetProcessPriorityBoost(HANDLE h, PBOOL off) { (void)h; *off = FALSE; return TRUE; }
EXPORT WINBOOL WINAPI SetProcessInformation(HANDLE h, PROCESS_INFORMATION_CLASS c, LPVOID p, DWORD n) { (void)h; (void)c; (void)p; (void)n; return TRUE; }
EXPORT WINBOOL WINAPI SetProcessMitigationPolicy(PROCESS_MITIGATION_POLICY p, PVOID b, SIZE_T n) { (void)p; (void)b; (void)n; return TRUE; }
EXPORT WINBOOL WINAPI GetProcessMitigationPolicy(HANDLE h, PROCESS_MITIGATION_POLICY p, PVOID b, SIZE_T n) { (void)h; (void)p; memset(b, 0, n); return TRUE; }
EXPORT DWORD WINAPI GetProcessVersion(DWORD pid) { (void)pid; return 0x000a0000; }
EXPORT WINBOOL WINAPI IsWow64Process(HANDLE h, PBOOL w) { (void)h; *w = OUR_MACHINE == IMAGE_FILE_MACHINE_I386; return TRUE; }
EXPORT WINBOOL WINAPI IsWow64Process2(HANDLE h, USHORT *p, USHORT *n) { (void)h; *p = OUR_MACHINE == IMAGE_FILE_MACHINE_I386 ? OUR_MACHINE : IMAGE_FILE_MACHINE_UNKNOWN; if (n) *n = IMAGE_FILE_MACHINE_AMD64; return TRUE; }
EXPORT WINBOOL WINAPI Wow64DisableWow64FsRedirection(PVOID *old) { *old = NULL; return TRUE; }
EXPORT WINBOOL WINAPI Wow64RevertWow64FsRedirection(PVOID old) { (void)old; return TRUE; }
EXPORT UINT WINAPI GetSystemWow64DirectoryW(LPWSTR b, UINT n) { static const WCHAR d[] = L"C:\\windows\\syswow64"; if (n < COUNT(d)) return COUNT(d); memcpy(b, d, sizeof d); return COUNT(d) - 1; }
EXPORT UINT WINAPI GetSystemWow64DirectoryA(LPSTR b, UINT n) { static const char d[] = "C:\\windows\\syswow64"; if (n < sizeof d) return sizeof d; memcpy(b, d, sizeof d); return sizeof d - 1; }
EXPORT WINBOOL WINAPI ProcessIdToSessionId(DWORD pid, DWORD *s) { (void)pid; *s = 1; return TRUE; }
EXPORT DWORD WINAPI WTSGetActiveConsoleSessionId(void) { return 1; }
EXPORT WINBOOL WINAPI SetProcessShutdownParameters(DWORD a, DWORD b) { (void)a; (void)b; return TRUE; }
EXPORT WINBOOL WINAPI IsProcessCritical(HANDLE h, PBOOL c) { (void)h; *c = FALSE; return TRUE; }
EXPORT WINBOOL WINAPI SetProcessDEPPolicy(DWORD f) { (void)f; return fail(ERROR_NOT_SUPPORTED); }
EXPORT DEP_SYSTEM_POLICY_TYPE WINAPI GetSystemDEPPolicy(void) { return 1; }
EXPORT LONG WINAPI GetCurrentPackageFullName(UINT32 *n, PWSTR s) { (void)n; (void)s; return APPMODEL_ERROR_NO_PACKAGE; }
EXPORT LONG WINAPI GetCurrentPackageId(UINT32 *n, BYTE *s) { (void)n; (void)s; return APPMODEL_ERROR_NO_PACKAGE; }

EXPORT WINBOOL WINAPI QueryFullProcessImageNameW(HANDLE h, DWORD flags, LPWSTR out, PDWORD n)
{
	BYTE b[4200];
	const UNICODE_STRING *u = (void *)b;
	if (GetProcessId(h) == GetCurrentProcessId()) u = &rx_peb()->ProcessParameters->ImagePathName;
	else if (!good(NtQueryInformationProcess(h, flags & PROCESS_NAME_NATIVE ? ProcessImageFileName : ProcessImageFileNameWin32, b, sizeof b - 2, NULL))) return FALSE;
	DWORD k = u->Length / 2;
	if (k + 1 > *n) return fail(ERROR_INSUFFICIENT_BUFFER);
	memcpy(out, u->Buffer, k * 2);
	out[k] = 0;
	*n = k;
	return TRUE;
}
EXPORT WINBOOL WINAPI QueryFullProcessImageNameA(HANDLE h, DWORD flags, LPSTR out, PDWORD n)
{
	WCHAR w[2048];
	DWORD k = COUNT(w);
	if (!QueryFullProcessImageNameW(h, flags, w, &k)) return FALSE;
	DWORD r = to_ansi(w, k, out, *n);
	if (r >= *n) return fail(ERROR_INSUFFICIENT_BUFFER);
	*n = r;
	return TRUE;
}
EXPORT DWORD WINAPI K32GetProcessImageFileNameW(HANDLE h, LPWSTR out, DWORD n) { return QueryFullProcessImageNameW(h, 0, out, &n) ? n : 0; }
EXPORT DWORD WINAPI K32GetProcessImageFileNameA(HANDLE h, LPSTR out, DWORD n) { return QueryFullProcessImageNameA(h, 0, out, &n) ? n : 0; }

/* ---- lists: a snapshot is a section, so CloseHandle works on it ---------------------------------------- */

typedef struct {
	ULONG NextEntryOffset, NumberOfThreads;
	LARGE_INTEGER Reserved[3], CreateTime, UserTime, KernelTime;
	UNICODE_STRING ImageName;
	LONG BasePriority;
	HANDLE UniqueProcessId, InheritedFromUniqueProcessId;
	BYTE rest[0x100 - 0x60];
} PROC_INFO;
typedef struct { LARGE_INTEGER KernelTime, UserTime, CreateTime; ULONG WaitTime; PVOID StartAddress; CLIENT_ID ClientId; LONG Priority, BasePriority; ULONG ContextSwitches, ThreadState, WaitReason; } THREAD_INFO;

static BYTE *process_list(ULONG *size)
{
	ULONG n = 1 << 18;
	for (;;) {
		BYTE *b = mem_get(n);
		NTSTATUS st = NtQuerySystemInformation(5, b, n, size);
		if (NT_SUCCESS(st)) return b;
		mem_put(b);
		if (st != STATUS_INFO_LENGTH_MISMATCH) { good(st); return NULL; }
		n = *size + 65536;
	}
}

struct snap { ULONG at[3], n[3], next[3]; };    /* offsets, counts and positions of processes, threads, modules */
enum { S_PROC, S_THREAD, S_MODULE };

EXPORT HANDLE WINAPI CreateToolhelp32Snapshot(DWORD flags, DWORD pid)
{
	ULONG size = 0, np = 0, nt = 0, nm = 0;
	BYTE *list = flags & (TH32CS_SNAPPROCESS | TH32CS_SNAPTHREAD) ? process_list(&size) : NULL;
	void *mods[1024];
	if (list) for (ULONG o = 0; ; ) { PROC_INFO *p = (void *)(list + o); np++; nt += p->NumberOfThreads; if (!p->NextEntryOffset) break; o += p->NextEntryOffset; }
	if ((flags & (TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32)) && (!pid || pid == GetCurrentProcessId())) nm = RtxModules(mods, COUNT(mods));
	if (nm > COUNT(mods)) nm = COUNT(mods);
	SIZE_T all = sizeof(struct snap) + np * sizeof(PROCESSENTRY32W) + nt * sizeof(THREADENTRY32) + nm * sizeof(MODULEENTRY32W);
	SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, !!(flags & TH32CS_INHERIT) };
	HANDLE h = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, 0, all, NULL);
	struct snap *s = h ? MapViewOfFile(h, FILE_MAP_WRITE, 0, 0, 0) : NULL;
	if (!s) { mem_put(list); if (h) CloseHandle(h); return INVALID_HANDLE_VALUE; }
	s->at[S_PROC] = sizeof *s;
	s->at[S_THREAD] = s->at[S_PROC] + np * sizeof(PROCESSENTRY32W);
	s->at[S_MODULE] = s->at[S_THREAD] + nt * sizeof(THREADENTRY32);
	s->n[S_PROC] = np; s->n[S_THREAD] = nt; s->n[S_MODULE] = nm;
	PROCESSENTRY32W *pe = (void *)((BYTE *)s + s->at[S_PROC]);
	THREADENTRY32 *te = (void *)((BYTE *)s + s->at[S_THREAD]);
	MODULEENTRY32W *me = (void *)((BYTE *)s + s->at[S_MODULE]);
	if (list) for (ULONG o = 0; ; ) {
		PROC_INFO *p = (void *)(list + o);
		*pe = (PROCESSENTRY32W){ .dwSize = sizeof *pe, .th32ProcessID = (DWORD)(ULONG_PTR)p->UniqueProcessId, .cntThreads = p->NumberOfThreads, .th32ParentProcessID = (DWORD)(ULONG_PTR)p->InheritedFromUniqueProcessId, .pcPriClassBase = p->BasePriority };
		ULONG l = p->ImageName.Length / 2;
		memcpy(pe->szExeFile, p->ImageName.Buffer, (l < MAX_PATH ? l : MAX_PATH - 1) * 2);
		pe++;
		const THREAD_INFO *t = (void *)((BYTE *)p + 0x100);
		for (ULONG i = 0; i < p->NumberOfThreads; i++) *te++ = (THREADENTRY32){ .dwSize = sizeof *te, .th32ThreadID = (DWORD)(ULONG_PTR)t[i].ClientId.UniqueThread, .th32OwnerProcessID = (DWORD)(ULONG_PTR)p->UniqueProcessId, .tpBasePri = t[i].BasePriority };
		if (!p->NextEntryOffset) break;
		o += p->NextEntryOffset;
	}
	for (ULONG i = 0; i < nm; i++, me++) {
		LDR_DATA_TABLE_ENTRY *e;
		*me = (MODULEENTRY32W){ .dwSize = sizeof *me, .th32ModuleID = 1, .th32ProcessID = GetCurrentProcessId(), .GlblcntUsage = 1, .ProccntUsage = 1, .modBaseAddr = mods[i], .hModule = mods[i] };
		if (!NT_SUCCESS(LdrFindEntryForAddress(mods[i], &e))) continue;
		me->modBaseSize = e->SizeOfImage;
		ULONG l = e->BaseDllName.Length / 2, f = e->FullDllName.Length / 2;
		memcpy(me->szModule, e->BaseDllName.Buffer, (l < MAX_MODULE_NAME32 ? l : MAX_MODULE_NAME32) * 2);
		memcpy(me->szExePath, e->FullDllName.Buffer, (f < MAX_PATH ? f : MAX_PATH - 1) * 2);
	}
	UnmapViewOfFile(s);
	mem_put(list);
	return h;
}

static BOOL next_entry(HANDLE h, int kind, BOOL first, void *out, SIZE_T size)
{
	struct snap *s = MapViewOfFile(h, FILE_MAP_WRITE, 0, 0, 0);
	if (!s) return FALSE;
	if (first) s->next[kind] = 0;
	BOOL r = s->next[kind] < s->n[kind];
	if (r) memcpy(out, (BYTE *)s + s->at[kind] + s->next[kind]++ * size, size);
	UnmapViewOfFile(s);
	return r ? TRUE : fail(ERROR_NO_MORE_FILES);
}
EXPORT WINBOOL WINAPI Process32FirstW(HANDLE h, LPPROCESSENTRY32W e) { return next_entry(h, S_PROC, TRUE, e, sizeof *e); }
EXPORT WINBOOL WINAPI Process32NextW(HANDLE h, LPPROCESSENTRY32W e) { return next_entry(h, S_PROC, FALSE, e, sizeof *e); }
EXPORT WINBOOL WINAPI Thread32First(HANDLE h, LPTHREADENTRY32 e) { return next_entry(h, S_THREAD, TRUE, e, sizeof *e); }
EXPORT WINBOOL WINAPI Thread32Next(HANDLE h, LPTHREADENTRY32 e) { return next_entry(h, S_THREAD, FALSE, e, sizeof *e); }
EXPORT WINBOOL WINAPI Module32FirstW(HANDLE h, LPMODULEENTRY32W e) { return next_entry(h, S_MODULE, TRUE, e, sizeof *e); }
EXPORT WINBOOL WINAPI Module32NextW(HANDLE h, LPMODULEENTRY32W e) { return next_entry(h, S_MODULE, FALSE, e, sizeof *e); }
static BOOL proc_ansi(HANDLE h, PROCESSENTRY32 *a, BOOL first)
{
	PROCESSENTRY32W w;
	if (!next_entry(h, S_PROC, first, &w, sizeof w)) return FALSE;
	memcpy(a, &w, offsetof(PROCESSENTRY32, szExeFile));
	a->dwSize = sizeof *a;
	to_ansi(w.szExeFile, wcslen(w.szExeFile), a->szExeFile, sizeof a->szExeFile);
	return TRUE;
}
#undef Process32First
#undef Process32Next
#undef Module32First
#undef Module32Next
EXPORT WINBOOL WINAPI Process32First(HANDLE h, LPPROCESSENTRY32 e) { return proc_ansi(h, e, TRUE); }
EXPORT WINBOOL WINAPI Process32Next(HANDLE h, LPPROCESSENTRY32 e) { return proc_ansi(h, e, FALSE); }
static BOOL mod_ansi(HANDLE h, MODULEENTRY32 *a, BOOL first)
{
	MODULEENTRY32W w;
	if (!next_entry(h, S_MODULE, first, &w, sizeof w)) return FALSE;
	memcpy(a, &w, offsetof(MODULEENTRY32, szModule));
	a->dwSize = sizeof *a;
	to_ansi(w.szModule, wcslen(w.szModule), a->szModule, sizeof a->szModule);
	to_ansi(w.szExePath, wcslen(w.szExePath), a->szExePath, sizeof a->szExePath);
	return TRUE;
}
EXPORT WINBOOL WINAPI Module32First(HANDLE h, LPMODULEENTRY32 e) { return mod_ansi(h, e, TRUE); }
EXPORT WINBOOL WINAPI Module32Next(HANDLE h, LPMODULEENTRY32 e) { return mod_ansi(h, e, FALSE); }
EXPORT WINBOOL WINAPI Heap32ListFirst(HANDLE h, LPHEAPLIST32 l) { (void)h; (void)l; return fail(ERROR_NO_MORE_FILES); }
EXPORT WINBOOL WINAPI Heap32ListNext(HANDLE h, LPHEAPLIST32 l) { (void)h; (void)l; return fail(ERROR_NO_MORE_FILES); }

EXPORT WINBOOL WINAPI K32EnumProcesses(DWORD *ids, DWORD bytes, LPDWORD need)
{
	ULONG size, n = 0;
	BYTE *b = process_list(&size);
	if (!b) return FALSE;
	for (ULONG o = 0; ; ) { PROC_INFO *p = (void *)(b + o); if (n < bytes / 4) ids[n++] = (DWORD)(ULONG_PTR)p->UniqueProcessId; if (!p->NextEntryOffset) break; o += p->NextEntryOffset; }
	mem_put(b);
	*need = n * 4;
	return TRUE;
}

/* ---- starting a program ---------------------------------------------------------------------------------------- */

struct attrs { DWORD max, n; struct { DWORD_PTR id; void *p; SIZE_T size; } a[]; };
EXPORT WINBOOL WINAPI InitializeProcThreadAttributeList(LPPROC_THREAD_ATTRIBUTE_LIST l, DWORD n, DWORD flags, PSIZE_T size)
{
	SIZE_T need = sizeof(struct attrs) + n * 24;
	(void)flags;
	if (!l || *size < need) { *size = need; return fail(ERROR_INSUFFICIENT_BUFFER); }
	*size = need;
	*(struct attrs *)l = (struct attrs){ n, 0 };
	return TRUE;
}
EXPORT WINBOOL WINAPI UpdateProcThreadAttribute(LPPROC_THREAD_ATTRIBUTE_LIST l, DWORD flags, DWORD_PTR id, PVOID p, SIZE_T size, PVOID old, PSIZE_T ret)
{
	struct attrs *a = (void *)l;
	(void)flags; (void)old; (void)ret;
	if (a->n >= a->max) return fail(ERROR_GEN_FAILURE);
	a->a[a->n].id = id; a->a[a->n].p = p; a->a[a->n++].size = size;
	return TRUE;
}
EXPORT VOID WINAPI DeleteProcThreadAttributeList(LPPROC_THREAD_ATTRIBUTE_LIST l) { (void)l; }

static BOOL is_file(const WCHAR *p) { DWORD a = GetFileAttributesW(p); return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY); }

/* finds the program for a name of n characters; .exe is added when it has no extension */
static BOOL find_program(const WCHAR *name, SIZE_T n, WCHAR *full, DWORD max)
{
	WCHAR t[MAX_PATH * 2];
	if (!n || n >= COUNT(t) - 5) return FALSE;
	memcpy(t, name, n * 2);
	t[n] = 0;
	const WCHAR *b = wcsrchr(t, '\\'), *s = wcsrchr(t, '/');
	if (s > b) b = s;
	BOOL ext = wcschr(b ? b : t, '.') != NULL;
	if (b || (t[0] && t[1] == ':')) {
		if (!GetFullPathNameW(t, max, full, NULL)) return FALSE;
		if (is_file(full)) return TRUE;
		if (ext && !_wcsicmp(t + n - 4, L".exe")) return FALSE;
		wcscat(full, L".exe");
		return is_file(full);
	}
	return SearchPathW(NULL, t, L".exe", max, full, NULL) && is_file(full);
}

/* the command line without an application name: the first token, or with spaces the shortest prefix that is a program */
static BOOL program_of(const WCHAR *cmd, WCHAR *full, DWORD max)
{
	while (*cmd == ' ' || *cmd == '\t') cmd++;
	if (*cmd == '"') { const WCHAR *e = wcschr(cmd + 1, '"'); return find_program(cmd + 1, e ? (SIZE_T)(e - cmd - 1) : wcslen(cmd + 1), full, max); }
	for (const WCHAR *e = cmd; ; e++) {
		if (*e && *e != ' ' && *e != '\t') continue;
		if (find_program(cmd, e - cmd, full, max)) return TRUE;
		if (!*e) return FALSE;
	}
}

EXPORT WINBOOL WINAPI CreateProcessW(LPCWSTR app, LPWSTR cmd, LPSECURITY_ATTRIBUTES psa, LPSECURITY_ATTRIBUTES tsa, WINBOOL inherit, DWORD flags, LPVOID env, LPCWSTR dir, LPSTARTUPINFOW si, LPPROCESS_INFORMATION pi)
{
	WCHAR full[MAX_PATH * 4], *line = NULL, *wenv = NULL, dirbuf[MAX_PATH * 4];
	RTL_USER_PROCESS_PARAMETERS *p, *me = rx_peb()->ProcessParameters;
	UNICODE_STRING image, uimage, ucmd, udir, utitle, udesk, urun;
	(void)psa; (void)tsa;
	memset(pi, 0, sizeof *pi);
	if (app) { if (!GetFullPathNameW(app, COUNT(full) - 4, full, NULL)) return FALSE; if (!is_file(full)) return fail(GetFileAttributesW(full) == INVALID_FILE_ATTRIBUTES ? ERROR_FILE_NOT_FOUND : ERROR_ACCESS_DENIED); }
	else if (!cmd || !program_of(cmd, full, COUNT(full) - 4)) return fail(ERROR_FILE_NOT_FOUND);
	if (!cmd || !*cmd) cmd = full;
	SIZE_T n = wcslen(full);
	if (n > 4 && (!_wcsicmp(full + n - 4, L".bat") || !_wcsicmp(full + n - 4, L".cmd"))) {
		/* a batch file is run by the command interpreter */
		line = mem_get((wcslen(cmd) + 300) * 2);
		wcscpy(line, L"cmd.exe /c \"");
		wcscat(line, cmd);
		wcscat(line, L"\"");
		cmd = line;
		if (!GetEnvironmentVariableW(L"ComSpec", full, COUNT(full)) || !is_file(full)) { mem_put(line); return fail(ERROR_FILE_NOT_FOUND); }
	}
	if (dir) {
		if (!GetFullPathNameW(dir, COUNT(dirbuf), dirbuf, NULL) || !(GetFileAttributesW(dirbuf) & FILE_ATTRIBUTE_DIRECTORY) || GetFileAttributesW(dirbuf) == INVALID_FILE_ATTRIBUTES) { mem_put(line); return fail(ERROR_DIRECTORY); }
		RtlInitUnicodeString(&udir, dirbuf);
	}
	if (env && !(flags & CREATE_UNICODE_ENVIRONMENT)) {
		const char *e = env;
		SIZE_T k = 0;
		while (e[k]) k += strlen(e + k) + 1;
		wenv = mem_get((k + 2) * 2);
		RtxToWide(0, e, k + 1, wenv, k + 1, NULL);
		env = wenv;
	}
	RtlInitUnicodeString(&uimage, full);
	RtlInitUnicodeString(&ucmd, cmd);
	RtlInitUnicodeString(&utitle, si->lpTitle ? si->lpTitle : full);
	RtlInitUnicodeString(&udesk, si->lpDesktop);
	urun = (UNICODE_STRING){ si->cbReserved2, si->cbReserved2, (WCHAR *)si->lpReserved2 };
	NTSTATUS st = RtlCreateProcessParametersEx(&p, &uimage, NULL, dir ? &udir : NULL, &ucmd, env, &utitle, si->lpDesktop ? &udesk : NULL, NULL, si->cbReserved2 && si->lpReserved2 ? &urun : NULL, 1);
	if (NT_SUCCESS(st)) {
		p->StartingX = si->dwX; p->StartingY = si->dwY; p->CountX = si->dwXSize; p->CountY = si->dwYSize; p->CountCharsX = si->dwXCountChars; p->CountCharsY = si->dwYCountChars;
		p->FillAttribute = si->dwFillAttribute; p->WindowFlags = si->dwFlags; p->ShowWindowFlags = si->dwFlags & STARTF_USESHOWWINDOW ? si->wShowWindow : SW_SHOWNORMAL;
		RTX_SPAWNED out;
		RTX_SPAWN in = { .size = sizeof in, .flags = (flags & CREATE_SUSPENDED ? RTX_SPAWN_SUSPENDED : 0) | (inherit ? RTX_SPAWN_INHERIT : 0), .image = &image, .params = p, .params_size = p->Length, .unix_fd = { -1, -1, -1 } };
		if (si->dwFlags & STARTF_USESTDHANDLES) { in.std_handle[0] = si->hStdInput; in.std_handle[1] = si->hStdOutput; in.std_handle[2] = si->hStdError; }
		else if (!(flags & (DETACHED_PROCESS | CREATE_NO_WINDOW))) { in.std_handle[0] = me->StandardInput; in.std_handle[1] = me->StandardOutput; in.std_handle[2] = me->StandardError; }
		for (int i = 0; i < 3; i++) if (in.std_handle[i] == INVALID_HANDLE_VALUE) in.std_handle[i] = NULL;
		if (file_nt_name(full, &image)) {
			if (!(flags & (DETACHED_PROCESS | CREATE_NEW_CONSOLE | CREATE_NO_WINDOW))) console_yield();
			st = NtRtxCreateProcess(&in, &out);
			RtlFreeUnicodeString(&image);
			if (NT_SUCCESS(st)) { pi->hProcess = out.process; pi->hThread = out.thread; pi->dwProcessId = (DWORD)(ULONG_PTR)out.pid; pi->dwThreadId = (DWORD)(ULONG_PTR)out.tid; }
		} else st = STATUS_OBJECT_NAME_INVALID;
		RtlDestroyProcessParameters(p);
	}
	mem_put(line);
	mem_put(wenv);
	return good(st);
}

EXPORT WINBOOL WINAPI CreateProcessA(LPCSTR app, LPSTR cmd, LPSECURITY_ATTRIBUTES psa, LPSECURITY_ATTRIBUTES tsa, WINBOOL inherit, DWORD flags, LPVOID env, LPCSTR dir, LPSTARTUPINFOA si, LPPROCESS_INFORMATION pi)
{
	STARTUPINFOEXW w;
	WTMP(a, app); WTMP(c, cmd); WTMP(d, dir); WTMP(t, si->lpTitle); WTMP(k, si->lpDesktop);
	memset(&w, 0, sizeof w);
	memcpy(&w, si, flags & EXTENDED_STARTUPINFO_PRESENT ? sizeof w : sizeof w.StartupInfo);
	w.StartupInfo.lpTitle = t.s;
	w.StartupInfo.lpDesktop = k.s;
	return CreateProcessW(a.s, c.s, psa, tsa, inherit, flags, env, d.s, &w.StartupInfo, pi);
}

EXPORT WINBOOL WINAPI CreateProcessInternalW(HANDLE t, LPCWSTR app, LPWSTR cmd, LPSECURITY_ATTRIBUTES psa, LPSECURITY_ATTRIBUTES tsa, WINBOOL inherit, DWORD flags, LPVOID env, LPCWSTR dir, LPSTARTUPINFOW si, LPPROCESS_INFORMATION pi, PHANDLE nt)
{
	(void)t; (void)nt;
	return CreateProcessW(app, cmd, psa, tsa, inherit, flags, env, dir, si, pi);
}

EXPORT UINT WINAPI WinExec(LPCSTR cmd, UINT show)
{
	STARTUPINFOA si = { .cb = sizeof si, .dwFlags = STARTF_USESHOWWINDOW, .wShowWindow = show };
	PROCESS_INFORMATION pi;
	SIZE_T n = strlen(cmd) + 1;
	char *c = memcpy(mem_get(n), cmd, n);
	BOOL r = CreateProcessA(NULL, c, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
	mem_put(c);
	if (!r) return last_error() == ERROR_FILE_NOT_FOUND ? ERROR_FILE_NOT_FOUND : ERROR_BAD_FORMAT;
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	return 33;
}

/* ---- jobs: a named event stands for one; limits are not enforced ------------------------------------------------------ */

EXPORT HANDLE WINAPI CreateJobObjectW(LPSECURITY_ATTRIBUTES sa, LPCWSTR name) { return CreateEventW(sa, TRUE, FALSE, name); }
EXPORT HANDLE WINAPI CreateJobObjectA(LPSECURITY_ATTRIBUTES sa, LPCSTR name) { return CreateEventA(sa, TRUE, FALSE, name); }
EXPORT WINBOOL WINAPI AssignProcessToJobObject(HANDLE j, HANDLE p) { (void)j; (void)p; return TRUE; }
EXPORT WINBOOL WINAPI SetInformationJobObject(HANDLE j, JOBOBJECTINFOCLASS c, LPVOID p, DWORD n) { (void)j; (void)c; (void)p; (void)n; return TRUE; }
EXPORT WINBOOL WINAPI QueryInformationJobObject(HANDLE j, JOBOBJECTINFOCLASS c, LPVOID p, DWORD n, LPDWORD got) { (void)j; (void)c; memset(p, 0, n); if (got) *got = n; return TRUE; }
EXPORT WINBOOL WINAPI TerminateJobObject(HANDLE j, UINT code) { (void)j; (void)code; return TRUE; }
EXPORT WINBOOL WINAPI IsProcessInJob(HANDLE p, HANDLE j, PBOOL r) { (void)p; (void)j; *r = FALSE; return TRUE; }

/* a snapshot of a process for crash tools: not here */
EXPORT DWORD WINAPI PssCaptureSnapshot(HANDLE p, DWORD f, DWORD c, HANDLE *s) { (void)p; (void)f; (void)c; *s = NULL; return ERROR_NOT_SUPPORTED; }
EXPORT DWORD WINAPI PssFreeSnapshot(HANDLE p, HANDLE s) { (void)p; (void)s; return ERROR_SUCCESS; }
EXPORT DWORD WINAPI PssQuerySnapshot(HANDLE s, int c, void *b, DWORD n) { (void)s; (void)c; (void)b; (void)n; return ERROR_NOT_SUPPORTED; }
