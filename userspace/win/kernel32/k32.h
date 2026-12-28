/* SPDX-License-Identifier: EUPL-1.2 */
/* k32.h: what the files of kernel32.dll share */
#ifndef RANIX_WIN_K32_H
#define RANIX_WIN_K32_H

#define _KERNEL32_
#define WINBASEAPI
#define WINADVAPI
#define _NORMALIZE_
#define _WIN32_WINNT 0x0A00
#define NTDDI_VERSION 0x0A000006
#define PSAPI_VERSION 2
#include "nt.h"
#include "rxabi.h"

#define EXPORT __declspec(dllexport)
#define COUNT(a) (sizeof(a) / sizeof *(a))
#define UP(x, a) (((x) + (a) - 1) & ~((ULONG_PTR)(a) - 1))
#define INFINITE_ 0xffffffffu

/* ---- from ntdll: C functions and our own exports ------------------------- */

#define NTDLL __declspec(dllimport)
NTDLL void *memcpy(void *, const void *, size_t);
NTDLL void *memmove(void *, const void *, size_t);
NTDLL void *memset(void *, int, size_t);
NTDLL int memcmp(const void *, const void *, size_t);
NTDLL size_t strlen(const char *);
NTDLL int strcmp(const char *, const char *);
NTDLL int strncmp(const char *, const char *, size_t);
NTDLL char *strcpy(char *, const char *);
NTDLL char *strcat(char *, const char *);
NTDLL char *strchr(const char *, int);
NTDLL char *strrchr(const char *, int);
NTDLL char *strstr(const char *, const char *);
NTDLL int _stricmp(const char *, const char *);
NTDLL int _strnicmp(const char *, const char *, size_t);
NTDLL size_t wcslen(const WCHAR *);
NTDLL int wcscmp(const WCHAR *, const WCHAR *);
NTDLL int wcsncmp(const WCHAR *, const WCHAR *, size_t);
NTDLL int _wcsicmp(const WCHAR *, const WCHAR *);
NTDLL int _wcsnicmp(const WCHAR *, const WCHAR *, size_t);
NTDLL WCHAR *wcscpy(WCHAR *, const WCHAR *);
NTDLL WCHAR *wcscat(WCHAR *, const WCHAR *);
NTDLL WCHAR *wcschr(const WCHAR *, WCHAR);
NTDLL WCHAR *wcsrchr(const WCHAR *, WCHAR);
NTDLL WCHAR *wcsstr(const WCHAR *, const WCHAR *);
NTDLL int _snprintf(char *, size_t, const char *, ...);
NTDLL void RtxLog(const char *, ...);
NTDLL ULONG NTAPI RtxTrace(void);
NTDLL ULONGLONG NTAPI RtxTickCount64(void);
NTDLL SIZE_T NTAPI RtxToWide(ULONG, const char *, SIZE_T, WCHAR *, SIZE_T, ULONG *);
NTDLL SIZE_T NTAPI RtxFromWide(ULONG, const WCHAR *, SIZE_T, char *, SIZE_T, const char *, BOOL, ULONG *);
NTDLL ULONG NTAPI RtxCodePageInfo(ULONG, ULONG *, BYTE *);
NTDLL ULONG NTAPI RtxCodePage(ULONG);
NTDLL VOID NTAPI RtxSetCodePage(ULONG, ULONG);
NTDLL ULONG NTAPI RtxUserLang(void);
NTDLL const char *NTAPI RtxUnixEnv(const char *);
NTDLL const char *NTAPI RtxSystemDir(void);
NTDLL NTSTATUS NTAPI RtxUnixToDos(const char *, WCHAR *, ULONG);
NTDLL NTSTATUS NTAPI RtxDosToUnix(const WCHAR *, char *, ULONG);
NTDLL PVOID NTAPI RtxUnixOpen(const char *);
NTDLL PVOID NTAPI RtxUnixSym(PVOID, const char *);
NTDLL NTSTATUS NTAPI RtxLoadDll(const WCHAR *, ULONG, HANDLE *);
NTDLL ULONG NTAPI RtxModules(PVOID *, ULONG);
NTDLL NTSTATUS NTAPI RtxCreateThread(HANDLE *, CLIENT_ID *, void *, void *, ULONG, SIZE_T, SIZE_T, BOOL);
NTDLL VOID NTAPI RtxZeroTlsSlot(ULONG);
NTDLL PVOID NTAPI RtxFlsNew(void);
NTDLL VOID NTAPI RtxFlsDelete(PVOID);
NTDLL VOID NTAPI RtxMemory(ULONG64 *);
NTDLL BOOLEAN NTAPI RtxRandom(PVOID, SIZE_T);
NTDLL LONG NTAPI RtxZoneOffset(LONG64, BOOL *, const char **, LONG64 *);
NTDLL BOOLEAN NTAPI RtlQueryPerformanceCounter(PLARGE_INTEGER);
NTDLL LARGE_INTEGER NTAPI RtlGetSystemTimePrecise(void);
NTDLL ULONG NTAPI RtlIsDosDeviceName_U(PCWSTR);
NTDLL NTSTATUS NTAPI RtlQueryEnvironmentVariable(PWSTR, const WCHAR *, SIZE_T, PWSTR, SIZE_T, SIZE_T *);
NTDLL NTSTATUS NTAPI RtlSetEnvironmentVar(PWSTR *, const WCHAR *, SIZE_T, const WCHAR *, SIZE_T);
NTDLL NTSTATUS NTAPI RtlExpandEnvironmentStrings(PWSTR, const WCHAR *, SIZE_T, WCHAR *, SIZE_T, SIZE_T *);
NTDLL VOID NTAPI RtlSetUnhandledExceptionFilter(PTOP_LEVEL_EXCEPTION_FILTER);
void exceptions_init(void);
NTDLL NTSTATUS NTAPI LdrSetDllDirectory(PCUNICODE_STRING);
NTDLL NTSTATUS NTAPI LdrGetDllDirectory(PUNICODE_STRING);
NTDLL NTSTATUS NTAPI LdrAddDllDirectory(PCUNICODE_STRING, PVOID *);
NTDLL NTSTATUS NTAPI LdrRemoveDllDirectory(PVOID);
NTDLL NTSTATUS NTAPI RtlCreateProcessParametersEx(PRTL_USER_PROCESS_PARAMETERS *, PCUNICODE_STRING, PCUNICODE_STRING, PCUNICODE_STRING,
	PCUNICODE_STRING, PWSTR, PCUNICODE_STRING, PCUNICODE_STRING, PCUNICODE_STRING, PCUNICODE_STRING, ULONG);
NTDLL NTSTATUS NTAPI RtlDestroyProcessParameters(PRTL_USER_PROCESS_PARAMETERS);
NTDLL NTSTATUS NTAPI RtlSleepConditionVariableCS(RTL_CONDITION_VARIABLE *, RTL_CRITICAL_SECTION *, const LARGE_INTEGER *);
NTDLL NTSTATUS NTAPI RtlSleepConditionVariableSRW(RTL_CONDITION_VARIABLE *, RTL_SRWLOCK *, const LARGE_INTEGER *, ULONG);
NTDLL NTSTATUS NTAPI RtlSetThreadErrorMode(ULONG, PULONG);
NTDLL NTSTATUS NTAPI NtRtxFdToHandle(int, ACCESS_MASK, ULONG, HANDLE *);
NTDLL NTSTATUS NTAPI NtRtxHandleToFd(HANDLE, ULONG, int *);
NTDLL NTSTATUS NTAPI NtRtxSignal(ULONG, ULONG, volatile LONG *);
NTDLL NTSTATUS NTAPI NtRtxCreateProcess(RTX_SPAWN *, RTX_SPAWNED *);

/* forwarders of this DLL: its own code calls them where they are */
NTDLL NTSTATUS NTAPI RtlInitializeCriticalSection(RTL_CRITICAL_SECTION *);
NTDLL NTSTATUS NTAPI RtlEnterCriticalSection(RTL_CRITICAL_SECTION *);
NTDLL NTSTATUS NTAPI RtlLeaveCriticalSection(RTL_CRITICAL_SECTION *);
NTDLL NTSTATUS NTAPI RtlDeleteCriticalSection(RTL_CRITICAL_SECTION *);
NTDLL VOID NTAPI RtlAcquireSRWLockExclusive(RTL_SRWLOCK *);
NTDLL VOID NTAPI RtlReleaseSRWLockExclusive(RTL_SRWLOCK *);
NTDLL ULONG NTAPI RtlGetCurrentProcessorNumber(void);
#define InitializeCriticalSection RtlInitializeCriticalSection
#define EnterCriticalSection RtlEnterCriticalSection
#define LeaveCriticalSection RtlLeaveCriticalSection
#define DeleteCriticalSection RtlDeleteCriticalSection
#define AcquireSRWLockExclusive RtlAcquireSRWLockExclusive
#define ReleaseSRWLockExclusive RtlReleaseSRWLockExclusive
#define GetCurrentProcessorNumber RtlGetCurrentProcessorNumber
#define ExitThread RtlExitUserThread

typedef struct { SHORT Year, Month, Day, Hour, Minute, Second, Milliseconds, Weekday; } TIME_FIELDS;
NTDLL VOID NTAPI RtlTimeToTimeFields(const LARGE_INTEGER *, TIME_FIELDS *);
NTDLL BOOLEAN NTAPI RtlTimeFieldsToTime(const TIME_FIELDS *, PLARGE_INTEGER);
NTDLL NTSTATUS NTAPI RtlSystemTimeToLocalTime(const LARGE_INTEGER *, PLARGE_INTEGER);
NTDLL NTSTATUS NTAPI RtlLocalTimeToSystemTime(const LARGE_INTEGER *, PLARGE_INTEGER);

/* ---- Linux calls ------------------------------------------------------------- */

#include "rxlx.h"

/* ---- errors --------------------------------------------------------------------- */

static inline void set_error(DWORD e) { rx_teb()->LastErrorValue = e; }
static inline DWORD last_error(void) { return rx_teb()->LastErrorValue; }
static inline BOOL fail(DWORD e) { set_error(e); return FALSE; }
/* TRUE on success, otherwise the error of the status is set */
static inline BOOL good(NTSTATUS st) { if (NT_SUCCESS(st)) return TRUE; set_error(RtlNtStatusToDosError(st)); return FALSE; }

/* ---- memory, strings --------------------------------------------------------------- */

static inline void *mem_get(size_t n) { return RtlAllocateHeap(rx_peb()->ProcessHeap, HEAP_ZERO_MEMORY, n); }
static inline void mem_put(void *p) { if (p) RtlFreeHeap(rx_peb()->ProcessHeap, 0, p); }

/* an ANSI argument as UTF-16, freed at the end of the block: WTMP(w, a); use w.s */
struct wtmp { WCHAR *s; WCHAR b[280]; };
void wtmp_set(struct wtmp *, const char *);
static inline void wtmp_free(struct wtmp *t) { if (t->s != t->b) mem_put(t->s); }
#define WTMP(name, ansi) struct wtmp name __attribute__((cleanup(wtmp_free))); wtmp_set(&name, ansi)

/* UTF-16 result into an ANSI buffer, with the usual return value: length, or the size needed (with the 0) */
DWORD to_ansi(const WCHAR *, SIZE_T n, char *, DWORD max);

/* milliseconds as an NT timeout */
static inline LARGE_INTEGER *timeout_of(DWORD ms, LARGE_INTEGER *t) { if (ms == INFINITE_) return NULL; t->QuadPart = (LONG64)ms * -10000; return t; }

/* objects by name */
OBJECT_ATTRIBUTES *object_name(OBJECT_ATTRIBUTES *, UNICODE_STRING *, WCHAR *buf, const WCHAR *name, const SECURITY_ATTRIBUTES *);

/* file.c, console.c */
BOOL file_nt_name(const WCHAR *, UNICODE_STRING *);
BOOL is_console(HANDLE);
BOOL console_read(HANDLE, void *, DWORD, DWORD *);
BOOL console_write(HANDLE, const void *, DWORD, DWORD *);
HANDLE console_open(const WCHAR *, DWORD access, const SECURITY_ATTRIBUTES *);
void console_init(void);
void console_end(void);                 /* the terminal as it was */
void console_yield(void);               /* before a child uses it */
void console_close(HANDLE);
void console_dup(HANDLE from, HANDLE to);
BOOL console_ready(HANDLE);             /* before a wait: input that was read from the terminal already */

/* locale.c */
LCID lcid_fix(LCID);

#endif
