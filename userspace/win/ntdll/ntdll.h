/* SPDX-License-Identifier: EUPL-1.2 */
/* ntdll.h: what the files of ntdll.dll share */
#ifndef RANIX_WIN_NTDLL_H
#define RANIX_WIN_NTDLL_H

#define RX_NTDLL
#define _NTSYSTEM_
#define WINBASEAPI
#include "nt.h"
#include "rxabi.h"
#include "rxlx.h"

#define UP(x, a) (((x) + (a) - 1) & ~((ULONG_PTR)(a) - 1))
#define DOWN(x, a) ((x) & ~((ULONG_PTR)(a) - 1))
#define COUNT(a) (sizeof(a) / sizeof *(a))
#define hidden                  /* shared by the files of this DLL, not exported */
/* what a DLL gives to others: every other function stays inside */
#define EXPORT __declspec(dllexport)

/* ---- our own calls (not in nt.h: nobody else uses them) ------------------- */

NTSTATUS NTAPI NtRtxFdToHandle(int, ACCESS_MASK, ULONG, HANDLE *);
NTSTATUS NTAPI NtRtxHandleToFd(HANDLE, ULONG, int *);
NTSTATUS NTAPI NtRtxSetDrive(ULONG, const char *);
NTSTATUS NTAPI NtRtxUnixPath(OBJECT_ATTRIBUTES *, char *, ULONG *);
NTSTATUS NTAPI NtRtxCreateProcess(RTX_SPAWN *, RTX_SPAWNED *);
NTSTATUS NTAPI NtRtxAttachThread(RTX_ATTACH *);
NTSTATUS NTAPI NtRtxDetachThread(NTSTATUS);
NTSTATUS NTAPI NtRtxSetUnixTls(HANDLE, ULONG64);
NTSTATUS NTAPI RtxCreateThreadRaw(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, HANDLE, PVOID, PVOID, ULONG, SIZE_T, SIZE_T, SIZE_T, PVOID);

/* ---- modules ----------------------------------------------------------------- */

struct module {
	LDR_DATA_TABLE_ENTRY e;         /* first: programs walk the PEB lists */
	struct module *hash;            /* next with the same base name hash */
	IMAGE_NT_HEADERS *nt;
	struct module **deps;
	ULONG ndeps, capdeps;
	LONG refs;                      /* -1 = pinned */
	BOOLEAN builtin, bound, inited, isdll, nothread, failed;
	/* export table */
	IMAGE_EXPORT_DIRECTORY *exp;
	ULONG explen;
	/* static TLS */
	const IMAGE_TLS_DIRECTORY *tls;
	ULONG tlsindex;
	/* exception table */
#ifdef _WIN64
	RUNTIME_FUNCTION *pdata;
	ULONG npdata;
#else
	const ULONG *handlers;          /* /SAFESEH: the only exception handlers in it, sorted RVAs; 0 = any */
	ULONG nhandlers;
#endif
};

extern hidden RTX_START *g_start;
extern hidden const rx_unix_t *g_unix;
extern hidden struct module *g_exe, *g_ntdll;
extern hidden ULONG g_trace;
#define TRACE_LOAD  1u
#define TRACE_CALLS 2u
#define TRACE_STUBS 4u
#define TRACE_EXC   8u
#define TRACE_MISC  16u

/* debug.c */
hidden int rx_vsnprintf(char *, SIZE_T, const char *, __builtin_ms_va_list);
hidden int rx_snprintf(char *, SIZE_T, const char *, ...);
EXPORT void RtxLog(const char *, ...);
hidden void fatal(const char *, ...) __attribute__((noreturn));
hidden void dump_stack(CONTEXT *);

/* string helpers that every file uses */
SIZE_T wlen(const WCHAR *);
hidden int wicmp(const WCHAR *, const WCHAR *);
hidden int wnicmp(const WCHAR *, const WCHAR *, SIZE_T);
hidden WCHAR *wdup(const WCHAR *, SIZE_T);
hidden int aicmp(const char *, const char *);
hidden WCHAR upc(WCHAR);
hidden WCHAR lowc(WCHAR);
hidden SIZE_T utf8_to_16(const char *, SIZE_T, WCHAR *, SIZE_T);
hidden SIZE_T utf16_to_8(const WCHAR *, SIZE_T, char *, SIZE_T);
int strcmp(const char *, const char *);
int strncmp(const char *, const char *, size_t);
size_t strlen(const char *);
void *memcpy(void *, const void *, size_t);
void *memmove(void *, const void *, size_t);
void *memset(void *, int, size_t);
int memcmp(const void *, const void *, size_t);

/* heap.c */
hidden void heap_init(void);
hidden void heap_thread_exit(void);
static inline void *rx_alloc(SIZE_T n) { return RtlAllocateHeap(rx_peb()->ProcessHeap, HEAP_ZERO_MEMORY, n); }
static inline void rx_free(void *p) { if (p) RtlFreeHeap(rx_peb()->ProcessHeap, 0, p); }

/* loader.c */
hidden void loader_init(void);
hidden struct module *module_of(const void *);
hidden NTSTATUS module_load(const WCHAR *, const WCHAR *, ULONG, struct module **);
hidden void *module_export(struct module *, const char *, ULONG);
hidden void loader_lock(void);
hidden void loader_unlock(void);
hidden BOOL process_ending(void);
hidden void loader_thread_start(void);
hidden void loader_thread_end(void);
hidden void tls_thread_init(void);
hidden void tls_thread_free(void);
hidden void tls_each_thread(void (*)(PTEB));

/* dispatch.c, unwind.c */
VOID NTAPI RtlRaiseException(EXCEPTION_RECORD *);
hidden void functable_add_module(struct module *);
hidden void functable_del_module(struct module *);

/* params.c, path.c, unixside.c, sync.c, thread.c */
hidden void params_init(void);
hidden void locks_init(void);
hidden void drives_init(void);
hidden WCHAR *unix_to_dos(const char *);
EXPORT NTSTATUS NTAPI RtxUnixToDos(const char *, WCHAR *, ULONG);
EXPORT NTSTATUS NTAPI RtxDosToUnix(const WCHAR *, char *, ULONG);
hidden const char *unix_env(const char *);
hidden ULONG user_lang(void);           /* LANGID from LANG */
hidden BOOL unixside_start(void);
hidden void unixside_thread(void);
hidden void unixside_thread_end(void);
extern hidden BOOL g_unixwant;
const char *NTAPI RtxSystemDir(void);
PVOID NTAPI RtxUnixOpen(const char *);
hidden char **unix_environment(const WCHAR *);
hidden void fls_thread_exit(void);
hidden void futex_wait(volatile LONG *, LONG, const struct lx_timespec *);
hidden void futex_wake(volatile LONG *, LONG);
hidden LONG64 mono_100ns(void);
hidden LONG64 real_100ns(void);
hidden void time_init(void);
NTSTATUS NTAPI RtxCreateThread(HANDLE *, CLIENT_ID *, void *start, void *arg, ULONG suspended, SIZE_T reserve, SIZE_T commit, BOOL inherit);
NTSTATUS NTAPI RtlEnterCriticalSection(RTL_CRITICAL_SECTION *);
NTSTATUS NTAPI RtlLeaveCriticalSection(RTL_CRITICAL_SECTION *);
BOOLEAN NTAPI RtlTryEnterCriticalSection(RTL_CRITICAL_SECTION *);
DWORD NTAPI RtlRunOnceBeginInitialize(PRTL_RUN_ONCE, DWORD, PVOID *);
DWORD NTAPI RtlRunOnceComplete(PRTL_RUN_ONCE, DWORD, PVOID);
NTSTATUS NTAPI RtlInitializeCriticalSection(RTL_CRITICAL_SECTION *);
VOID NTAPI RtlAcquireSRWLockExclusive(RTL_SRWLOCK *);
VOID NTAPI RtlReleaseSRWLockExclusive(RTL_SRWLOCK *);
VOID NTAPI RtlAcquireSRWLockShared(RTL_SRWLOCK *);
VOID NTAPI RtlReleaseSRWLockShared(RTL_SRWLOCK *);

#endif
