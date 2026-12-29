/* SPDX-License-Identifier: EUPL-1.2 */
/* sync.c: events, mutexes, semaphores, timers, completion ports, waits, sleeping */
#include "k32.h"

/* "Global\x" and "Local\x" are the same namespace here: one session */
OBJECT_ATTRIBUTES *object_name(OBJECT_ATTRIBUTES *oa, UNICODE_STRING *u, WCHAR *buf, const WCHAR *name, const SECURITY_ATTRIBUTES *sa)
{
	ULONG flags = OBJ_OPENIF | (sa && sa->bInheritHandle ? OBJ_INHERIT : 0);
	if (name && *name) {
		if (!_wcsnicmp(name, L"Global\\", 7)) name += 7;
		else if (!_wcsnicmp(name, L"Local\\", 6)) name += 6;
		SIZE_T n = wcslen(name);
		if (n > MAX_PATH) n = MAX_PATH;
		wcscpy(buf, L"\\BaseNamedObjects\\");
		memcpy(buf + 18, name, n * 2);
		buf[18 + n] = 0;
		RtlInitUnicodeString(u, buf);
		InitializeObjectAttributes(oa, u, flags, NULL, sa ? sa->lpSecurityDescriptor : NULL);
	} else InitializeObjectAttributes(oa, NULL, flags, NULL, sa ? sa->lpSecurityDescriptor : NULL);
	return oa;
}
#define NAMED(name, sa) WCHAR nbuf[MAX_PATH + 20]; UNICODE_STRING nu; OBJECT_ATTRIBUTES oa; object_name(&oa, &nu, nbuf, name, sa)

/* h by its address: the call that fills it in is an argument as well, and which of the two comes first is open */
static HANDLE made(NTSTATUS st, const HANDLE *h)
{
	if (!NT_SUCCESS(st)) { set_error(st == STATUS_OBJECT_NAME_COLLISION || st == STATUS_OBJECT_TYPE_MISMATCH ? ERROR_INVALID_HANDLE : RtlNtStatusToDosError(st)); return NULL; }
	set_error(st == STATUS_OBJECT_NAME_EXISTS ? ERROR_ALREADY_EXISTS : 0);
	return *h;
}

static HANDLE opened(NTSTATUS st, const HANDLE *h) { return good(st) ? *h : NULL; }

/* ---- events ------------------------------------------------------------------------- */

EXPORT HANDLE WINAPI CreateEventExW(LPSECURITY_ATTRIBUTES sa, LPCWSTR name, DWORD flags, DWORD access)
{
	HANDLE h = NULL;
	NAMED(name, sa);
	return made(NtCreateEvent(&h, access, &oa, flags & CREATE_EVENT_MANUAL_RESET ? NotificationEvent : SynchronizationEvent, !!(flags & CREATE_EVENT_INITIAL_SET)), &h);
}
EXPORT HANDLE WINAPI CreateEventW(LPSECURITY_ATTRIBUTES sa, WINBOOL manual, WINBOOL set, LPCWSTR name)
{
	return CreateEventExW(sa, name, (manual ? CREATE_EVENT_MANUAL_RESET : 0) | (set ? CREATE_EVENT_INITIAL_SET : 0), EVENT_ALL_ACCESS);
}
EXPORT HANDLE WINAPI CreateEventExA(LPSECURITY_ATTRIBUTES sa, LPCSTR name, DWORD flags, DWORD access) { WTMP(w, name); return CreateEventExW(sa, w.s, flags, access); }
EXPORT HANDLE WINAPI CreateEventA(LPSECURITY_ATTRIBUTES sa, WINBOOL manual, WINBOOL set, LPCSTR name) { WTMP(w, name); return CreateEventW(sa, manual, set, w.s); }
EXPORT HANDLE WINAPI OpenEventW(DWORD access, WINBOOL inherit, LPCWSTR name) { HANDLE h = NULL; SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, inherit }; NAMED(name, &sa); return opened(NtOpenEvent(&h, access, &oa), &h); }
EXPORT HANDLE WINAPI OpenEventA(DWORD access, WINBOOL inherit, LPCSTR name) { WTMP(w, name); return OpenEventW(access, inherit, w.s); }
EXPORT WINBOOL WINAPI SetEvent(HANDLE h) { return good(NtSetEvent(h, NULL)); }
EXPORT WINBOOL WINAPI ResetEvent(HANDLE h) { return good(NtResetEvent(h, NULL)); }
EXPORT WINBOOL WINAPI PulseEvent(HANDLE h) { return good(NtPulseEvent(h, NULL)); }

/* ---- mutexes, semaphores ---------------------------------------------------------------- */

EXPORT HANDLE WINAPI CreateMutexExW(LPSECURITY_ATTRIBUTES sa, LPCWSTR name, DWORD flags, DWORD access)
{
	HANDLE h = NULL;
	NAMED(name, sa);
	return made(NtCreateMutant(&h, access, &oa, !!(flags & CREATE_MUTEX_INITIAL_OWNER)), &h);
}
EXPORT HANDLE WINAPI CreateMutexW(LPSECURITY_ATTRIBUTES sa, WINBOOL own, LPCWSTR name) { return CreateMutexExW(sa, name, own ? CREATE_MUTEX_INITIAL_OWNER : 0, MUTEX_ALL_ACCESS); }
EXPORT HANDLE WINAPI CreateMutexA(LPSECURITY_ATTRIBUTES sa, WINBOOL own, LPCSTR name) { WTMP(w, name); return CreateMutexW(sa, own, w.s); }
EXPORT HANDLE WINAPI CreateMutexExA(LPSECURITY_ATTRIBUTES sa, LPCSTR name, DWORD flags, DWORD access) { WTMP(w, name); return CreateMutexExW(sa, w.s, flags, access); }
EXPORT HANDLE WINAPI OpenMutexW(DWORD access, WINBOOL inherit, LPCWSTR name) { HANDLE h = NULL; SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, inherit }; NAMED(name, &sa); return opened(NtOpenMutant(&h, access, &oa), &h); }
EXPORT HANDLE WINAPI OpenMutexA(DWORD access, WINBOOL inherit, LPCSTR name) { WTMP(w, name); return OpenMutexW(access, inherit, w.s); }
EXPORT WINBOOL WINAPI ReleaseMutex(HANDLE h) { return good(NtReleaseMutant(h, NULL)); }

EXPORT HANDLE WINAPI CreateSemaphoreExW(LPSECURITY_ATTRIBUTES sa, LONG n, LONG max, LPCWSTR name, DWORD flags, DWORD access)
{
	HANDLE h = NULL;
	NAMED(name, sa);
	(void)flags;
	return made(NtCreateSemaphore(&h, access, &oa, n, max), &h);
}
EXPORT HANDLE WINAPI CreateSemaphoreW(LPSECURITY_ATTRIBUTES sa, LONG n, LONG max, LPCWSTR name) { return CreateSemaphoreExW(sa, n, max, name, 0, SEMAPHORE_ALL_ACCESS); }
EXPORT HANDLE WINAPI CreateSemaphoreA(LPSECURITY_ATTRIBUTES sa, LONG n, LONG max, LPCSTR name) { WTMP(w, name); return CreateSemaphoreW(sa, n, max, w.s); }
EXPORT HANDLE WINAPI CreateSemaphoreExA(LPSECURITY_ATTRIBUTES sa, LONG n, LONG max, LPCSTR name, DWORD flags, DWORD access) { WTMP(w, name); return CreateSemaphoreExW(sa, n, max, w.s, flags, access); }
EXPORT HANDLE WINAPI OpenSemaphoreW(DWORD access, WINBOOL inherit, LPCWSTR name) { HANDLE h = NULL; SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, inherit }; NAMED(name, &sa); return opened(NtOpenSemaphore(&h, access, &oa), &h); }
EXPORT HANDLE WINAPI OpenSemaphoreA(DWORD access, WINBOOL inherit, LPCSTR name) { WTMP(w, name); return OpenSemaphoreW(access, inherit, w.s); }
EXPORT WINBOOL WINAPI ReleaseSemaphore(HANDLE h, LONG n, LPLONG prev) { return good(NtReleaseSemaphore(h, n, prev)); }

/* ---- timers ------------------------------------------------------------------------------- */

EXPORT HANDLE WINAPI CreateWaitableTimerExW(LPSECURITY_ATTRIBUTES sa, LPCWSTR name, DWORD flags, DWORD access)
{
	HANDLE h = NULL;
	NAMED(name, sa);
	return made(NtCreateTimer(&h, access, &oa, flags & CREATE_WAITABLE_TIMER_MANUAL_RESET ? NotificationTimer : SynchronizationTimer), &h);
}
EXPORT HANDLE WINAPI CreateWaitableTimerW(LPSECURITY_ATTRIBUTES sa, WINBOOL manual, LPCWSTR name) { return CreateWaitableTimerExW(sa, name, manual ? CREATE_WAITABLE_TIMER_MANUAL_RESET : 0, TIMER_ALL_ACCESS); }
EXPORT HANDLE WINAPI CreateWaitableTimerA(LPSECURITY_ATTRIBUTES sa, WINBOOL manual, LPCSTR name) { WTMP(w, name); return CreateWaitableTimerW(sa, manual, w.s); }
EXPORT HANDLE WINAPI CreateWaitableTimerExA(LPSECURITY_ATTRIBUTES sa, LPCSTR name, DWORD flags, DWORD access) { WTMP(w, name); return CreateWaitableTimerExW(sa, w.s, flags, access); }
EXPORT HANDLE WINAPI OpenWaitableTimerW(DWORD access, WINBOOL inherit, LPCWSTR name) { HANDLE h = NULL; SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, inherit }; NAMED(name, &sa); return opened(NtOpenTimer(&h, access, &oa), &h); }
EXPORT WINBOOL WINAPI SetWaitableTimer(HANDLE h, const LARGE_INTEGER *due, LONG period, PTIMERAPCROUTINE fn, LPVOID arg, WINBOOL resume)
{
	LARGE_INTEGER d = *due;
	NTSTATUS st = NtSetTimer(h, &d, (void *)fn, arg, resume, period, NULL);
	if (st == STATUS_TIMER_RESUME_IGNORED) { set_error(ERROR_NOT_SUPPORTED); return TRUE; }
	return good(st);
}
EXPORT WINBOOL WINAPI SetWaitableTimerEx(HANDLE h, const LARGE_INTEGER *due, LONG period, PTIMERAPCROUTINE fn, LPVOID arg, PREASON_CONTEXT why, ULONG late) { (void)why; (void)late; return SetWaitableTimer(h, due, period, fn, arg, FALSE); }
EXPORT WINBOOL WINAPI CancelWaitableTimer(HANDLE h) { return good(NtCancelTimer(h, NULL)); }

/* ---- waiting --------------------------------------------------------------------------------- */

/* the numbers of the standard handles can be waited on like the handles */
static HANDLE real_handle(HANDLE h)
{
	const RTL_USER_PROCESS_PARAMETERS *p = rx_peb()->ProcessParameters;
	switch ((DWORD)(ULONG_PTR)h) {
	case STD_INPUT_HANDLE: return p->StandardInput;
	case STD_OUTPUT_HANDLE: return p->StandardOutput;
	case STD_ERROR_HANDLE: return p->StandardError;
	}
	return h;
}

EXPORT DWORD WINAPI WaitForSingleObjectEx(HANDLE h, DWORD ms, WINBOOL alertable)
{
	LARGE_INTEGER t, *pt = timeout_of(ms, &t);
	NTSTATUS st;
	h = real_handle(h);
	if (is_console(h) && console_ready(h)) return WAIT_OBJECT_0;
	do st = NtWaitForSingleObject(h, alertable, pt); while (st == STATUS_ALERTED && alertable);
	if (NT_SUCCESS(st)) return st;
	good(st);
	return WAIT_FAILED;
}
EXPORT DWORD WINAPI WaitForSingleObject(HANDLE h, DWORD ms) { return WaitForSingleObjectEx(h, ms, FALSE); }

EXPORT DWORD WINAPI WaitForMultipleObjectsEx(DWORD n, const HANDLE *h, WINBOOL all, DWORD ms, WINBOOL alertable)
{
	LARGE_INTEGER t, *pt = timeout_of(ms, &t);
	HANDLE copy[MAXIMUM_WAIT_OBJECTS];
	NTSTATUS st;
	if (!n || n > MAXIMUM_WAIT_OBJECTS) { set_error(ERROR_INVALID_PARAMETER); return WAIT_FAILED; }
	for (DWORD i = 0; i < n; i++) {
		copy[i] = real_handle(h[i]);
		if (is_console(copy[i]) && console_ready(copy[i]) && !all) return WAIT_OBJECT_0 + i;
	}
	do st = NtWaitForMultipleObjects(n, copy, all ? WaitAll : WaitAny, alertable, pt); while (st == STATUS_ALERTED && alertable);
	if (NT_SUCCESS(st)) return st;
	good(st);
	return WAIT_FAILED;
}
EXPORT DWORD WINAPI WaitForMultipleObjects(DWORD n, const HANDLE *h, WINBOOL all, DWORD ms) { return WaitForMultipleObjectsEx(n, h, all, ms, FALSE); }

EXPORT DWORD WINAPI SignalObjectAndWait(HANDLE sig, HANDLE h, DWORD ms, WINBOOL alertable)
{
	LARGE_INTEGER t;
	NTSTATUS st = NtSignalAndWaitForSingleObject(sig, h, alertable, timeout_of(ms, &t));
	if (NT_SUCCESS(st)) return st;
	good(st);
	return WAIT_FAILED;
}

EXPORT DWORD WINAPI SleepEx(DWORD ms, WINBOOL alertable)
{
	LARGE_INTEGER t, *pt = timeout_of(ms, &t), forever = { .QuadPart = LLONG_MIN };
	if (!ms && !alertable) { NtYieldExecution(); return 0; }
	return NtDelayExecution(alertable, pt ? pt : &forever) == STATUS_USER_APC ? WAIT_IO_COMPLETION : 0;
}
EXPORT VOID WINAPI Sleep(DWORD ms) { SleepEx(ms, FALSE); }
EXPORT WINBOOL WINAPI SwitchToThread(void) { return NtYieldExecution() != STATUS_NO_YIELD_PERFORMED; }

/* ---- critical sections, condition variables ----------------------------------------------------- */

NTDLL NTSTATUS NTAPI RtlInitializeCriticalSectionEx(RTL_CRITICAL_SECTION *, ULONG, ULONG);
EXPORT WINBOOL WINAPI InitializeCriticalSectionEx(LPCRITICAL_SECTION s, DWORD spin, DWORD flags) { return good(RtlInitializeCriticalSectionEx(s, spin, flags)); }
EXPORT WINBOOL WINAPI InitializeCriticalSectionAndSpinCount(LPCRITICAL_SECTION s, DWORD spin) { return good(RtlInitializeCriticalSectionEx(s, spin, 0)); }

static BOOL slept(NTSTATUS st) { if (st == STATUS_TIMEOUT) return fail(ERROR_TIMEOUT); return good(st); }
EXPORT WINBOOL WINAPI SleepConditionVariableCS(PCONDITION_VARIABLE c, PCRITICAL_SECTION s, DWORD ms) { LARGE_INTEGER t; return slept(RtlSleepConditionVariableCS(c, s, timeout_of(ms, &t))); }
EXPORT WINBOOL WINAPI SleepConditionVariableSRW(PCONDITION_VARIABLE c, PSRWLOCK l, DWORD ms, ULONG flags) { LARGE_INTEGER t; return slept(RtlSleepConditionVariableSRW(c, l, timeout_of(ms, &t), flags)); }
EXPORT WINBOOL WINAPI WaitOnAddress(volatile VOID *a, PVOID cmp, SIZE_T n, DWORD ms) { LARGE_INTEGER t; return slept(RtlWaitOnAddress(a, cmp, n, timeout_of(ms, &t))); }

NTDLL DWORD NTAPI RtlRunOnceBeginInitialize(PRTL_RUN_ONCE, DWORD, PVOID *);
NTDLL DWORD NTAPI RtlRunOnceComplete(PRTL_RUN_ONCE, DWORD, PVOID);
EXPORT WINBOOL WINAPI InitOnceBeginInitialize(LPINIT_ONCE o, DWORD flags, PBOOL pending, LPVOID *ctx)
{
	NTSTATUS st = RtlRunOnceBeginInitialize(o, flags, ctx);
	*pending = st == STATUS_PENDING;
	return good(st);
}
EXPORT WINBOOL WINAPI InitOnceComplete(LPINIT_ONCE o, DWORD flags, LPVOID ctx) { return good(RtlRunOnceComplete(o, flags, ctx)); }
EXPORT WINBOOL WINAPI InitOnceExecuteOnce(PINIT_ONCE o, PINIT_ONCE_FN fn, PVOID arg, LPVOID *ctx)
{
	void *c = NULL;
	NTSTATUS st = RtlRunOnceBeginInitialize(o, 0, ctx);
	if (st != STATUS_PENDING) return good(st);
	if (!fn(o, arg, &c)) { DWORD e = last_error(); RtlRunOnceComplete(o, INIT_ONCE_INIT_FAILED, NULL); return fail(e); }
	RtlRunOnceComplete(o, 0, c);
	if (ctx) *ctx = c;
	return TRUE;
}

/* ---- completion ports ------------------------------------------------------------------------------ */

EXPORT HANDLE WINAPI CreateIoCompletionPort(HANDLE file, HANDLE port, ULONG_PTR key, DWORD threads)
{
	HANDLE h = port;
	if (!port && !good(NtCreateIoCompletion(&h, IO_COMPLETION_ALL_ACCESS, NULL, threads))) return NULL;
	if (file == INVALID_HANDLE_VALUE) { if (port) { set_error(ERROR_INVALID_PARAMETER); return NULL; } return h; }
	FILE_COMPLETION_INFORMATION c = { h, (void *)key };
	IO_STATUS_BLOCK io;
	if (good(NtSetInformationFile(file, &io, &c, sizeof c, FileCompletionInformation))) return h;
	if (!port) NtClose(h);
	return NULL;
}

EXPORT WINBOOL WINAPI PostQueuedCompletionStatus(HANDLE port, DWORD n, ULONG_PTR key, LPOVERLAPPED ov) { return good(NtSetIoCompletion(port, (void *)key, ov, STATUS_SUCCESS, n)); }

EXPORT WINBOOL WINAPI GetQueuedCompletionStatus(HANDLE port, LPDWORD n, PULONG_PTR key, LPOVERLAPPED *ov, DWORD ms)
{
	LARGE_INTEGER t;
	IO_STATUS_BLOCK io;
	void *k, *v;
	NTSTATUS st = NtRemoveIoCompletion(port, &k, &v, &io, timeout_of(ms, &t));
	*ov = NULL;
	if (st == STATUS_TIMEOUT) return fail(WAIT_TIMEOUT);
	if (!NT_SUCCESS(st)) { good(st); if (st == STATUS_ABANDONED_WAIT_0) set_error(ERROR_ABANDONED_WAIT_0); return FALSE; }
	*n = io.Information;
	*key = (ULONG_PTR)k;
	*ov = v;
	return good(io.Status);
}

EXPORT WINBOOL WINAPI GetQueuedCompletionStatusEx(HANDLE port, LPOVERLAPPED_ENTRY e, ULONG max, PULONG n, DWORD ms, WINBOOL alertable)
{
	LARGE_INTEGER t;
	NTSTATUS st = NtRemoveIoCompletionEx(port, (void *)e, max, n, timeout_of(ms, &t), alertable);
	if (st == STATUS_TIMEOUT) return fail(WAIT_TIMEOUT);
	if (st == STATUS_USER_APC) return fail(WAIT_IO_COMPLETION);
	return good(st);
}

EXPORT WINBOOL WINAPI SetFileCompletionNotificationModes(HANDLE h, UCHAR flags)
{
	FILE_IO_COMPLETION_NOTIFICATION_INFORMATION i = { flags };
	IO_STATUS_BLOCK io;
	return good(NtSetInformationFile(h, &io, &i, sizeof i, FileIoCompletionNotificationInformation));
}

EXPORT WINBOOL WINAPI GetOverlappedResultEx(HANDLE file, LPOVERLAPPED ov, LPDWORD n, DWORD ms, WINBOOL alertable)
{
	NTSTATUS st = *(volatile LONG *)&ov->Internal;
	if (st == STATUS_PENDING) {
		if (!ms) return fail(ERROR_IO_INCOMPLETE);
		HANDLE ev = (HANDLE)((ULONG_PTR)ov->hEvent & ~1ull);
		DWORD r = WaitForSingleObjectEx(ev ? ev : file, ms, alertable);
		if (r == WAIT_FAILED) return FALSE;
		if (r != WAIT_OBJECT_0) return fail(r);
		st = *(volatile LONG *)&ov->Internal;
		if (st == STATUS_PENDING) return fail(ERROR_IO_INCOMPLETE);
	}
	*n = ov->InternalHigh;
	return good(st);
}
EXPORT WINBOOL WINAPI GetOverlappedResult(HANDLE file, LPOVERLAPPED ov, LPDWORD n, WINBOOL wait) { return GetOverlappedResultEx(file, ov, n, wait ? INFINITE : 0, FALSE); }

/* ---- handles ------------------------------------------------------------------------------------------ */

EXPORT WINBOOL WINAPI CloseHandle(HANDLE h)
{
	h = real_handle(h);
	console_close(h);
	return good(NtClose(h));
}
EXPORT WINBOOL WINAPI DuplicateHandle(HANDLE sp, HANDLE h, HANDLE tp, LPHANDLE out, DWORD access, WINBOOL inherit, DWORD opt)
{
	h = real_handle(h);
	if (!good(NtDuplicateObject(sp, h, tp, out, access, inherit ? OBJ_INHERIT : 0, opt))) return FALSE;
	if (sp == NtCurrentProcess() && out && sp == tp) console_dup(h, *out);
	return TRUE;
}
EXPORT WINBOOL WINAPI CompareObjectHandles(HANDLE a, HANDLE b) { if (a == b) return TRUE; return fail(1656 /* ERROR_NOT_SAME_OBJECT */); }
EXPORT WINBOOL WINAPI GetHandleInformation(HANDLE h, LPDWORD flags)
{
	OBJECT_HANDLE_FLAG_INFORMATION i;
	if (!good(NtQueryObject(h, ObjectHandleFlagInformation, &i, sizeof i, NULL))) return FALSE;
	*flags = (i.Inherit ? HANDLE_FLAG_INHERIT : 0) | (i.ProtectFromClose ? HANDLE_FLAG_PROTECT_FROM_CLOSE : 0);
	return TRUE;
}
EXPORT WINBOOL WINAPI SetHandleInformation(HANDLE h, DWORD mask, DWORD flags)
{
	OBJECT_HANDLE_FLAG_INFORMATION i;
	if (!good(NtQueryObject(h, ObjectHandleFlagInformation, &i, sizeof i, NULL))) return FALSE;
	if (mask & HANDLE_FLAG_INHERIT) i.Inherit = !!(flags & HANDLE_FLAG_INHERIT);
	if (mask & HANDLE_FLAG_PROTECT_FROM_CLOSE) i.ProtectFromClose = !!(flags & HANDLE_FLAG_PROTECT_FROM_CLOSE);
	return good(NtSetInformationObject(h, ObjectHandleFlagInformation, &i, sizeof i));
}
EXPORT HANDLE WINAPI CreateMemoryResourceNotification(MEMORY_RESOURCE_NOTIFICATION_TYPE t) { return CreateEventW(NULL, TRUE, t == HighMemoryResourceNotification, NULL); }
EXPORT WINBOOL WINAPI QueryMemoryResourceNotification(HANDLE h, PBOOL state) { *state = WaitForSingleObject(h, 0) == WAIT_OBJECT_0; return TRUE; }
