/* SPDX-License-Identifier: EUPL-1.2 */
/* thread.c: the data of one thread, errno, threads, locks */
#include "crt.h"

RTL_CRITICAL_SECTION g_lock[LOCKS];

struct ptd *ptd_new(void)
{
	DWORD err = GetLastError();
	struct ptd *p = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof *p);
	if (!p) TerminateProcess(GetCurrentProcess(), STATUS_NO_MEMORY);        /* not even errno has a place */
	p->seed = 1;
	rx_teb()->RxTls[SLOT] = p;
	SetLastError(err);
	return p;
}

void locale_drop(struct lcdata *);

static void ptd_free(void)
{
	struct ptd *p = rx_teb()->RxTls[SLOT];
	if (!p) return;
	rx_teb()->RxTls[SLOT] = NULL;
	if (p->lc) locale_drop(p->lc);
	HeapFree(GetProcessHeap(), 0, p);
}

EXPORT int *__cdecl _errno(void) { return &ptd()->err; }
EXPORT ULONG *__cdecl __doserrno(void) { return &ptd()->doserr; }
EXPORT int __cdecl _get_errno(int *e) { NEED(e, EINVAL); *e = errno; return 0; }
EXPORT int __cdecl _set_errno(int e) { errno = e; return 0; }
EXPORT int __cdecl _get_doserrno(ULONG *e) { NEED(e, EINVAL); *e = ptd()->doserr; return 0; }
EXPORT int __cdecl _set_doserrno(ULONG e) { ptd()->doserr = e; return 0; }

/* Win32 errors and errno: the table of the documentation of _dosmaperr's users */
static const struct { USHORT dos; BYTE err; } errs[] = {
	{ ERROR_INVALID_FUNCTION, EINVAL }, { ERROR_FILE_NOT_FOUND, ENOENT }, { ERROR_PATH_NOT_FOUND, ENOENT }, { ERROR_TOO_MANY_OPEN_FILES, EMFILE },
	{ ERROR_ACCESS_DENIED, EACCES }, { ERROR_INVALID_HANDLE, EBADF }, { ERROR_ARENA_TRASHED, ENOMEM }, { ERROR_NOT_ENOUGH_MEMORY, ENOMEM },
	{ ERROR_INVALID_BLOCK, ENOMEM }, { ERROR_BAD_ENVIRONMENT, E2BIG }, { ERROR_BAD_FORMAT, ENOEXEC }, { ERROR_INVALID_ACCESS, EINVAL },
	{ ERROR_INVALID_DATA, EINVAL }, { ERROR_OUTOFMEMORY, ENOMEM }, { ERROR_INVALID_DRIVE, ENOENT }, { ERROR_CURRENT_DIRECTORY, EACCES },
	{ ERROR_NOT_SAME_DEVICE, EXDEV }, { ERROR_NO_MORE_FILES, ENOENT }, { ERROR_BAD_NETPATH, ENOENT }, { ERROR_NETWORK_ACCESS_DENIED, EACCES },
	{ ERROR_BAD_NET_NAME, ENOENT }, { ERROR_FILE_EXISTS, EEXIST }, { ERROR_CANNOT_MAKE, EACCES }, { ERROR_FAIL_I24, EACCES },
	{ ERROR_INVALID_PARAMETER, EINVAL }, { ERROR_NO_PROC_SLOTS, EAGAIN }, { ERROR_DRIVE_LOCKED, EACCES }, { ERROR_BROKEN_PIPE, EPIPE },
	{ ERROR_DISK_FULL, ENOSPC }, { ERROR_INVALID_TARGET_HANDLE, EBADF }, { ERROR_INVALID_NAME, ENOENT }, { ERROR_WAIT_NO_CHILDREN, ECHILD },
	{ ERROR_CHILD_NOT_COMPLETE, ECHILD }, { ERROR_DIRECT_ACCESS_HANDLE, EBADF }, { ERROR_NEGATIVE_SEEK, EINVAL }, { ERROR_SEEK_ON_DEVICE, EACCES },
	{ ERROR_DIR_NOT_EMPTY, ENOTEMPTY }, { ERROR_NOT_LOCKED, EACCES }, { ERROR_BAD_PATHNAME, ENOENT }, { ERROR_MAX_THRDS_REACHED, EAGAIN },
	{ ERROR_LOCK_FAILED, EACCES }, { ERROR_ALREADY_EXISTS, EEXIST }, { ERROR_FILENAME_EXCED_RANGE, ENOENT }, { ERROR_NESTING_NOT_ALLOWED, EAGAIN },
	{ ERROR_NOT_ENOUGH_QUOTA, ENOMEM }, { ERROR_NO_UNICODE_TRANSLATION, EILSEQ },
};

void dos_error(DWORD e)
{
	struct ptd *p = ptd();
	p->doserr = e;
	p->err = e >= ERROR_WRITE_PROTECT && e <= ERROR_SHARING_BUFFER_EXCEEDED ? EACCES
		: e >= ERROR_INVALID_STARTING_CODESEG && e <= ERROR_INFLOOP_IN_RELOC_CHAIN ? ENOEXEC : EINVAL;
	for (ULONG i = 0; i < COUNT(errs); i++) if (errs[i].dos == e) { p->err = errs[i].err; return; }
}

#ifdef MSVCRT
EXPORT void __cdecl _lock(int n) { lock(n); }
EXPORT void __cdecl _unlock(int n) { unlock(n); }
#endif

/* ---- threads -------------------------------------------------------------------- */

/* glue.S: fn(arg) inside a frame whose handler is thread_handler below */
unsigned thread_call(void *fn, void *arg);

struct start { void *fn, *arg; HANDLE self; HMODULE module; };

EXCEPTION_DISPOSITION __cdecl thread_handler(EXCEPTION_RECORD *rec, void *frame, CONTEXT *ctx, void *d)
{
	(void)frame; (void)d;
	if (rec->ExceptionFlags & (EXCEPTION_UNWINDING | EXCEPTION_EXIT_UNWIND)) return ExceptionContinueSearch;
	EXCEPTION_POINTERS p = { rec, ctx };
	int r = run_filter(rec->ExceptionCode, &p);
	if (r > 0) _exit(rec->ExceptionCode);
	return r ? ExceptionContinueExecution : ExceptionContinueSearch;
}

static DWORD WINAPI thread_main(LPVOID arg)
{
	struct start s = *(struct start *)arg;
	struct ptd *p = ptd();
	free(arg);
	p->close = s.self;
	p->module = s.module;
	_endthreadex(thread_call(s.fn, s.arg));
}

static HANDLE begin(void *sec, unsigned stack, void *fn, void *arg, unsigned flags, unsigned *id, BOOL close)
{
	struct start *s = calloc(1, sizeof *s);
	DWORD tid;
	if (!s) return NULL;
	s->fn = fn;
	s->arg = arg;
	/* the DLL with the code stays loaded until the thread ends */
	GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, fn, &s->module);
	HANDLE h = CreateThread(sec, stack, thread_main, s, flags | (close ? CREATE_SUSPENDED : 0), &tid);
	if (!h) {
		dos_error(GetLastError());
		if (s->module) FreeLibrary(s->module);
		free(s);
		return NULL;
	}
	if (id) *id = tid;
	if (close) { s->self = h; ResumeThread(h); }
	return h;
}

EXPORT uintptr_t __cdecl _beginthreadex(void *sec, unsigned stack, unsigned (__stdcall *fn)(void *), void *arg, unsigned flags, unsigned *id)
{
	NEED(fn, 0);
	return (uintptr_t)begin(sec, stack, fn, arg, flags, id, FALSE);
}

EXPORT uintptr_t __cdecl _beginthread(void (__cdecl *fn)(void *), unsigned stack, void *arg)
{
	NEED(fn, (uintptr_t)-1);
	HANDLE h = begin(NULL, stack, fn, arg, 0, NULL, TRUE);
	return h ? (uintptr_t)h : (uintptr_t)-1;
}

EXPORT void __cdecl _endthreadex(unsigned code)
{
	struct ptd *p = rx_teb()->RxTls[SLOT];
	HMODULE m = p ? p->module : NULL;
	if (p && p->close) CloseHandle(p->close);
	if (m) FreeLibraryAndExitThread(m, code);
	ExitThread(code);
}
EXPORT void __cdecl _endthread(void) { _endthreadex(0); }
EXPORT uintptr_t __cdecl __threadhandle(void) { return (uintptr_t)GetCurrentThread(); }
EXPORT ULONG __cdecl __threadid(void) { return GetCurrentThreadId(); }

/* ---- the DLL ------------------------------------------------------------------------- */

void startup_init(void);
void locale_init(void);
void exit_flush(void);

BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID end)
{
	(void)h;
	switch (why) {
	case DLL_PROCESS_ATTACH:
		for (int i = 0; i < LOCKS; i++) InitializeCriticalSection(&g_lock[i]);
		locale_init();
		lowio_init();
		stdio_init();
		startup_init();
		time_init();
		eh_init();
		mbs_init();
		math_init();
		errlist_init();
		break;
	case DLL_THREAD_DETACH: ptd_free(); break;
	/* the process ends, however it came to it: what is still in the buffers goes out */
	case DLL_PROCESS_DETACH: if (end) exit_flush(); break;
	}
	return TRUE;
}
