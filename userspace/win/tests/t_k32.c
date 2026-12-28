/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * t_k32.c: what programs expect of kernel32: objects and waits, files,
 * directories, mapped files, pipes, memory, environment, modules, thread pool,
 * fibers. An ordinary mingw program. The expected values are those Microsoft
 * documents.
 */
#define _WIN32_WINNT 0x0A00
#define WINVER 0x0A00
#include <windows.h>
#include <process.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

static volatile LONG bad, done;
#define IS(ok) do { InterlockedIncrement(&done); DWORD e_ = GetLastError(); if (!(ok)) { InterlockedIncrement(&bad); printf("%s:%d: %s (error %lu)\n", __FILE__, __LINE__, #ok, e_); } } while (0)
/* fails, and with this error */
#define NOT(call, err) do { InterlockedIncrement(&done); SetLastError(0xdead); int r_ = !!(call); DWORD e_ = GetLastError(); \
	if (r_ || e_ != (err)) { InterlockedIncrement(&bad); printf("%s:%d: %s: %s with %lu, not %lu\n", __FILE__, __LINE__, #call, r_ ? "worked" : "failed", e_, (DWORD)(err)); } } while (0)
#define NOFILE(call, err) NOT((call) != INVALID_HANDLE_VALUE, err)

/* ---- objects and waits ---------------------------------------------------------------- */

static HANDLE ev[4], mutex;
static volatile LONG count;
static DWORD WINAPI owner(void *p) { WaitForSingleObject(mutex, INFINITE); if (p) ReleaseMutex(mutex); return 5; }         /* without p it ends as the owner */
static DWORD WINAPI setter(void *p) { Sleep(30); SetEvent(p); return 0; }
static VOID CALLBACK apc(ULONG_PTR n) { InterlockedExchangeAdd(&count, (LONG)n); }

static void objects(void)
{
	DWORD t0;
	for (int i = 0; i < 4; i++) ev[i] = CreateEventW(NULL, i & 1, FALSE, NULL);
	IS(ev[0] && ev[1] && ev[2] && ev[3]);
	IS(WaitForSingleObject(ev[0], 0) == WAIT_TIMEOUT);
	SetEvent(ev[0]);
	IS(WaitForSingleObject(ev[0], 0) == WAIT_OBJECT_0 && WaitForSingleObject(ev[0], 0) == WAIT_TIMEOUT);           /* resets itself */
	SetEvent(ev[1]);
	IS(WaitForSingleObject(ev[1], 0) == WAIT_OBJECT_0 && WaitForSingleObject(ev[1], 0) == WAIT_OBJECT_0);
	ResetEvent(ev[1]);
	IS(WaitForSingleObject(ev[1], 0) == WAIT_TIMEOUT);
	SetEvent(ev[2]);
	IS(WaitForMultipleObjects(4, ev, FALSE, 0) == WAIT_OBJECT_0 + 2);
	SetEvent(ev[0]); SetEvent(ev[1]);
	IS(WaitForMultipleObjects(2, ev, TRUE, 0) == WAIT_OBJECT_0);
	IS(WaitForSingleObject(ev[0], 0) == WAIT_TIMEOUT);
	SetEvent(ev[0]);
	IS(WaitForMultipleObjects(4, ev, TRUE, 20) == WAIT_TIMEOUT && WaitForSingleObject(ev[0], 0) == WAIT_OBJECT_0);          /* nothing taken in part */
	t0 = GetTickCount();
	IS(WaitForSingleObject(ev[0], 60) == WAIT_TIMEOUT && GetTickCount() - t0 >= 45 && GetTickCount() - t0 < 2000);
	NOT(WaitForSingleObject((HANDLE)0x7ffc, 0) != WAIT_FAILED, ERROR_INVALID_HANDLE);
	NOT(WaitForMultipleObjects(0, ev, FALSE, 0) != WAIT_FAILED, ERROR_INVALID_PARAMETER);
	NOT(CloseHandle((HANDLE)0x7ffc), ERROR_INVALID_HANDLE);

	/* names */
	HANDLE a = CreateEventA(NULL, FALSE, FALSE, "rx test event");
	IS(a && GetLastError() == 0);
	HANDLE b = CreateEventW(NULL, FALSE, FALSE, L"rx test event");
	IS(b && GetLastError() == ERROR_ALREADY_EXISTS);
	HANDLE c = OpenEventA(EVENT_ALL_ACCESS, FALSE, "Local\\rx test event");
	IS(c != NULL);
	SetEvent(c);
	IS(WaitForSingleObject(a, 0) == WAIT_OBJECT_0);
	NOT(CreateMutexA(NULL, FALSE, "rx test event"), ERROR_INVALID_HANDLE);
	NOT(OpenEventA(EVENT_ALL_ACCESS, FALSE, "rx no such event"), ERROR_FILE_NOT_FOUND);
	CloseHandle(a); CloseHandle(b); CloseHandle(c);
	NOT(OpenEventA(EVENT_ALL_ACCESS, FALSE, "rx test event"), ERROR_FILE_NOT_FOUND);

	/* mutex: owner, depth, abandoned */
	HANDLE t;
	DWORD code;
	mutex = CreateMutexA(NULL, TRUE, NULL);
	IS(WaitForSingleObject(mutex, 0) == WAIT_OBJECT_0);
	t = CreateThread(NULL, 0, owner, (void *)1, 0, NULL);
	IS(WaitForSingleObject(t, 30) == WAIT_TIMEOUT);
	NOT(GetExitCodeThread(NULL, &code), ERROR_INVALID_HANDLE);
	IS(GetExitCodeThread(t, &code) && code == STILL_ACTIVE);
	IS(ReleaseMutex(mutex) && ReleaseMutex(mutex));
	NOT(ReleaseMutex(mutex), ERROR_NOT_OWNER);
	IS(WaitForSingleObject(t, 5000) == WAIT_OBJECT_0 && GetExitCodeThread(t, &code) && code == 5);
	CloseHandle(t);
	t = CreateThread(NULL, 0, owner, NULL, 0, NULL);
	IS(WaitForSingleObject(t, 5000) == WAIT_OBJECT_0);
	CloseHandle(t);
	IS(WaitForSingleObject(mutex, 1000) == WAIT_ABANDONED);
	IS(ReleaseMutex(mutex) && WaitForSingleObject(mutex, 0) == WAIT_OBJECT_0);
	CloseHandle(mutex);

	/* semaphore */
	LONG prev = -1;
	HANDLE s = CreateSemaphoreW(NULL, 1, 3, NULL);
	IS(ReleaseSemaphore(s, 2, &prev) && prev == 1);
	NOT(ReleaseSemaphore(s, 1, &prev), ERROR_TOO_MANY_POSTS);
	for (int i = 0; i < 3; i++) IS(WaitForSingleObject(s, 0) == WAIT_OBJECT_0);
	IS(WaitForSingleObject(s, 0) == WAIT_TIMEOUT);
	CloseHandle(s);
	NOT(CreateSemaphoreW(NULL, 4, 3, NULL), ERROR_INVALID_PARAMETER);

	/* timers */
	LARGE_INTEGER due = { .QuadPart = -400000 };            /* 40 ms */
	HANDLE w = CreateWaitableTimerA(NULL, FALSE, NULL);
	t0 = GetTickCount();
	IS(SetWaitableTimer(w, &due, 20, NULL, NULL, FALSE));
	IS(WaitForSingleObject(w, 5000) == WAIT_OBJECT_0 && GetTickCount() - t0 >= 25);
	IS(WaitForSingleObject(w, 5000) == WAIT_OBJECT_0 && WaitForSingleObject(w, 5000) == WAIT_OBJECT_0);
	IS(CancelWaitableTimer(w) && WaitForSingleObject(w, 60) == WAIT_TIMEOUT);
	CloseHandle(w);

	/* alertable waits */
	IS(QueueUserAPC(apc, GetCurrentThread(), 3) && QueueUserAPC(apc, GetCurrentThread(), 4));
	Sleep(1);
	IS(count == 0);
	IS(SleepEx(1000, TRUE) == WAIT_IO_COMPLETION && count == 7);
	QueueUserAPC(apc, GetCurrentThread(), 1);
	IS(WaitForSingleObjectEx(ev[0], 1000, TRUE) == WAIT_IO_COMPLETION && count == 8);

	/* signal one, wait for the other */
	t = CreateThread(NULL, 0, setter, ev[2], 0, NULL);
	IS(SignalObjectAndWait(ev[3], ev[2], 5000, FALSE) == WAIT_OBJECT_0 && WaitForSingleObject(ev[3], 0) == WAIT_OBJECT_0);
	WaitForSingleObject(t, INFINITE);
	CloseHandle(t);

	/* a second handle to the same object */
	HANDLE d;
	IS(DuplicateHandle(GetCurrentProcess(), ev[0], GetCurrentProcess(), &d, 0, FALSE, DUPLICATE_SAME_ACCESS) && d != ev[0]);
	SetEvent(d);
	IS(CloseHandle(d) && WaitForSingleObject(ev[0], 0) == WAIT_OBJECT_0);
	DWORD fl;
	IS(GetHandleInformation(ev[0], &fl) && fl == 0 && SetHandleInformation(ev[0], HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT) && GetHandleInformation(ev[0], &fl) && fl == HANDLE_FLAG_INHERIT);
	for (int i = 0; i < 4; i++) IS(CloseHandle(ev[i]));
}

/* ---- locks -------------------------------------------------------------------------------- */

static CRITICAL_SECTION cs;
static SRWLOCK srw = SRWLOCK_INIT;
static CONDITION_VARIABLE cv = CONDITION_VARIABLE_INIT, cv2 = CONDITION_VARIABLE_INIT;
static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
static int plain, plain2, queued, taken;
static volatile LONG word, onces;
static BOOL CALLBACK init_once(PINIT_ONCE o, PVOID p, PVOID *ctx) { (void)o; (void)p; InterlockedIncrement(&onces); Sleep(10); *ctx = (void *)0x1230; return TRUE; }

static unsigned __stdcall worker(void *p)
{
	void *ctx = NULL;
	(void)p;
	InitOnceExecuteOnce(&once, init_once, NULL, &ctx);
	if (ctx != (void *)0x1230) InterlockedIncrement(&bad);
	for (int i = 0; i < 20000; i++) { EnterCriticalSection(&cs); plain++; LeaveCriticalSection(&cs); }
	for (int i = 0; i < 20000; i++) { AcquireSRWLockExclusive(&srw); plain2++; ReleaseSRWLockExclusive(&srw); }
	for (int i = 0; i < 300; i++) {
		EnterCriticalSection(&cs);
		while (!queued) SleepConditionVariableCS(&cv, &cs, INFINITE);
		queued--; taken++;
		LeaveCriticalSection(&cs);
		WakeConditionVariable(&cv2);
	}
	LONG zero = 0;
	while (!word) WaitOnAddress(&word, &zero, sizeof word, INFINITE);
	return 0;
}
static void locks(void)
{
	HANDLE t[4];
	InitializeCriticalSectionAndSpinCount(&cs, 100);
	for (int i = 0; i < 4; i++) t[i] = (HANDLE)_beginthreadex(NULL, 0, worker, NULL, 0, NULL);
	for (int i = 0; i < 1200; i++) {
		EnterCriticalSection(&cs);
		while (queued >= 5) SleepConditionVariableCS(&cv2, &cs, INFINITE);
		queued++;
		LeaveCriticalSection(&cs);
		WakeConditionVariable(&cv);
	}
	Sleep(20);
	word = 1;
	WakeByAddressAll((void *)&word);
	IS(WaitForMultipleObjects(4, t, TRUE, 20000) == WAIT_OBJECT_0);
	for (int i = 0; i < 4; i++) CloseHandle(t[i]);
	IS(plain == 80000 && plain2 == 80000);
	IS(taken == 1200 && queued == 0 && onces == 1);
	EnterCriticalSection(&cs);
	IS(TryEnterCriticalSection(&cs));
	LeaveCriticalSection(&cs); LeaveCriticalSection(&cs);
	NOT(SleepConditionVariableSRW(&cv, (AcquireSRWLockShared(&srw), &srw), 10, CONDITION_VARIABLE_LOCKMODE_SHARED), ERROR_TIMEOUT);
	IS(!TryAcquireSRWLockExclusive(&srw) && TryAcquireSRWLockShared(&srw));
	ReleaseSRWLockShared(&srw); ReleaseSRWLockShared(&srw);
	IS(TryAcquireSRWLockExclusive(&srw));
	ReleaseSRWLockExclusive(&srw);
	LONG one = 1;
	NOT(WaitOnAddress(&word, &one, sizeof word, 10), ERROR_TIMEOUT);
	DeleteCriticalSection(&cs);
}

/* ---- files ------------------------------------------------------------------------------------ */

static void put(const char *name, const char *text)
{
	DWORD n;
	HANDLE f = CreateFileA(name, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	WriteFile(f, text, (DWORD)strlen(text), &n, NULL);
	CloseHandle(f);
}
static const char *get(const char *name)
{
	static char b[200];
	DWORD n = 0;
	HANDLE f = CreateFileA(name, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	if (f == INVALID_HANDLE_VALUE) return "(none)";
	ReadFile(f, b, sizeof b - 1, &n, NULL);
	CloseHandle(f);
	b[n] = 0;
	return b;
}
static int listed(const char *pattern, char *all)
{
	WIN32_FIND_DATAA d;
	int n = 0;
	HANDLE h = FindFirstFileA(pattern, &d);
	all[0] = 0;
	if (h == INVALID_HANDLE_VALUE) return -(int)GetLastError();
	do { n++; strcat(all, d.cFileName); strcat(all, d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY ? "/ " : " "); } while (FindNextFileA(h, &d));
	IS(GetLastError() == ERROR_NO_MORE_FILES);
	FindClose(h);
	return n;
}

static void files(void)
{
	char b[300], full[MAX_PATH], *part;
	DWORD n;
	HANDLE f, g;
	CreateDirectoryA("t_k32.dir", NULL);
	SetCurrentDirectoryA("t_k32.dir");
	const char *old[] = { "a.txt", "b.txt", "c.dat", "Long Name.text", "moved.txt", "sub\\in.txt" };
	for (unsigned i = 0; i < sizeof old / sizeof *old; i++) { SetFileAttributesA(old[i], FILE_ATTRIBUTE_NORMAL); DeleteFileA(old[i]); }
	RemoveDirectoryA("sub");

	NOFILE(CreateFileA("a.txt", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL), ERROR_FILE_NOT_FOUND);
	NOFILE(CreateFileA("none\\a.txt", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL), ERROR_PATH_NOT_FOUND);
	NOFILE(CreateFileA("none\\a.txt", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL), ERROR_PATH_NOT_FOUND);
	NOFILE(CreateFileA("a.txt", GENERIC_WRITE, 0, NULL, TRUNCATE_EXISTING, 0, NULL), ERROR_FILE_NOT_FOUND);
	NOFILE(CreateFileA("", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL), ERROR_PATH_NOT_FOUND);
	NOFILE(CreateFileA("a*.txt", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL), ERROR_INVALID_NAME);
	NOFILE(CreateFileA(".", GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL), ERROR_ACCESS_DENIED);

	SetLastError(77);
	f = CreateFileA("a.txt", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_NEW, 0, NULL);
	IS(f != INVALID_HANDLE_VALUE && GetLastError() == 0);
	IS(WriteFile(f, "0123456789", 10, &n, NULL) && n == 10 && SetFilePointer(f, 0, NULL, FILE_CURRENT) == 10);
	NOFILE(CreateFileA("a.txt", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL), ERROR_SHARING_VIOLATION);
	NOFILE(CreateFileA("a.txt", GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL), ERROR_SHARING_VIOLATION);
	g = CreateFileA("a.txt", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
	IS(g != INVALID_HANDLE_VALUE && ReadFile(g, b, 4, &n, NULL) && n == 4 && !memcmp(b, "0123", 4));
	NOT(WriteFile(g, "x", 1, &n, NULL), ERROR_ACCESS_DENIED);
	NOT(DeleteFileA("a.txt"), ERROR_SHARING_VIOLATION);
	CloseHandle(g);
	NOFILE(CreateFileA("a.txt", GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL), ERROR_FILE_EXISTS);
	IS(SetFilePointer(f, -3, NULL, FILE_END) == 7 && ReadFile(f, b, 10, &n, NULL) && n == 3 && !memcmp(b, "789", 3));
	IS(ReadFile(f, b, 10, &n, NULL) && n == 0);                             /* the end is no error */
	NOT(SetFilePointer(f, -1, NULL, FILE_BEGIN) != INVALID_SET_FILE_POINTER, ERROR_NEGATIVE_SEEK);
	OVERLAPPED o = { .Offset = 2 };
	IS(ReadFile(f, b, 3, &n, &o) && n == 3 && !memcmp(b, "234", 3) && SetFilePointer(f, 0, NULL, FILE_CURRENT) == 5);
	o = (OVERLAPPED){ .Offset = 50 };
	NOT(ReadFile(f, b, 3, &n, &o), ERROR_HANDLE_EOF);
	SetFilePointer(f, 4, NULL, FILE_BEGIN);
	LARGE_INTEGER size;
	IS(SetEndOfFile(f) && GetFileSizeEx(f, &size) && size.QuadPart == 4 && GetFileSize(f, NULL) == 4);
	SetFilePointer(f, 6, NULL, FILE_BEGIN);
	IS(WriteFile(f, "z", 1, &n, NULL) && GetFileSize(f, NULL) == 7);
	IS(FlushFileBuffers(f) && GetFileType(f) == FILE_TYPE_DISK);
	BY_HANDLE_FILE_INFORMATION info;
	IS(GetFileInformationByHandle(f, &info) && info.nFileSizeLow == 7 && info.nNumberOfLinks == 1 && !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY));
	FILETIME ft = { 0x12345680, 0x01c00000 }, got;
	IS(SetFileTime(f, NULL, NULL, &ft) && GetFileTime(f, NULL, NULL, &got) && CompareFileTime(&ft, &got) == 0);
	IS(LockFile(f, 0, 0, 5, 0) && UnlockFile(f, 0, 0, 5, 0));
	NOT(UnlockFile(f, 0, 0, 5, 0), ERROR_NOT_LOCKED);
	n = GetFinalPathNameByHandleA(f, full, sizeof full, 0);
	IS(n > 10 && !strncmp(full, "\\\\?\\", 4) && !strcmp(full + n - 16, "\\t_k32.dir\\a.txt"));
	CloseHandle(f);
	IS(!memcmp(get("a.txt"), "0123\0\0z", 7));
	SetLastError(0);
	f = CreateFileA("A.TXT", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	IS(f != INVALID_HANDLE_VALUE && GetLastError() == ERROR_ALREADY_EXISTS && GetFileSize(f, NULL) == 0);         /* names without case */
	CloseHandle(f);

	/* attributes, names, moving */
	put("b.txt", "bee");
	put("Long Name.text", "long");
	put("c.dat", "sea");
	IS(GetFileAttributesA("b.txt") == FILE_ATTRIBUTE_ARCHIVE || GetFileAttributesA("b.txt") == FILE_ATTRIBUTE_NORMAL);
	NOT(GetFileAttributesA("none.txt") != INVALID_FILE_ATTRIBUTES, ERROR_FILE_NOT_FOUND);
	IS(SetFileAttributesA("b.txt", FILE_ATTRIBUTE_READONLY) && (GetFileAttributesA("b.txt") & FILE_ATTRIBUTE_READONLY));
	NOFILE(CreateFileA("b.txt", GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL), ERROR_ACCESS_DENIED);
	NOT(DeleteFileA("b.txt"), ERROR_ACCESS_DENIED);
	IS(SetFileAttributesA("b.txt", FILE_ATTRIBUTE_NORMAL));
	NOT(CopyFileA("b.txt", "c.dat", TRUE), ERROR_FILE_EXISTS);
	IS(CopyFileA("b.txt", "c.dat", FALSE) && !strcmp(get("c.dat"), "bee"));
	NOT(MoveFileA("b.txt", "c.dat"), ERROR_ALREADY_EXISTS);
	IS(MoveFileA("b.txt", "moved.txt") && !strcmp(get("moved.txt"), "bee") && !strcmp(get("b.txt"), "(none)"));
	IS(MoveFileExA("moved.txt", "a.txt", MOVEFILE_REPLACE_EXISTING) && !strcmp(get("a.txt"), "bee"));
	NOT(MoveFileA("none.txt", "x.txt"), ERROR_FILE_NOT_FOUND);
	NOT(DeleteFileA("none.txt"), ERROR_FILE_NOT_FOUND);

	/* directories */
	IS(CreateDirectoryA("sub", NULL));
	NOT(CreateDirectoryA("sub", NULL), ERROR_ALREADY_EXISTS);
	NOT(CreateDirectoryA("none\\sub", NULL), ERROR_PATH_NOT_FOUND);
	put("sub\\in.txt", "in");
	NOT(RemoveDirectoryA("sub"), ERROR_DIR_NOT_EMPTY);
	NOT(DeleteFileA("sub"), ERROR_ACCESS_DENIED);
	NOT(RemoveDirectoryA("a.txt"), ERROR_DIRECTORY);
	NOT(RemoveDirectoryA("none"), ERROR_FILE_NOT_FOUND);
	IS(GetFileAttributesA("sub") & FILE_ATTRIBUTE_DIRECTORY);
	IS(listed("*", b) == 6 && !strncmp(b, "./ ../ ", 7));
	IS(listed("*.*", b) == 6);
	IS(listed("*.txt", b) == 1 && !strcmp(b, "a.txt "));
	IS(listed("?.*", b) >= 2 && strstr(b, "a.txt") && strstr(b, "c.dat") && !strstr(b, "Long"));
	IS(listed("LONG*", b) == 1 && !strcmp(b, "Long Name.text "));
	IS(listed("sub\\*.txt", b) == 1 && listed("sub", b) == 1 && !strcmp(b, "sub/ "));
	IS(listed("*.none", b) == -ERROR_FILE_NOT_FOUND && listed("none\\*", b) == -ERROR_PATH_NOT_FOUND);
	DeleteFileA("sub\\in.txt");
	IS(RemoveDirectoryA("sub"));

	/* paths */
	n = GetFullPathNameA("sub\\..\\.\\x.txt", sizeof full, full, &part);
	IS(n == strlen(full) && !strcmp(part, "x.txt") && !strcmp(full + n - 16, "\\t_k32.dir\\x.txt") && full[1] == ':');
	IS(GetFullPathNameA("C:\\a\\..\\b\\", sizeof full, full, &part) && !strcmp(full, "C:\\b\\") && !part);
	IS(GetFullPathNameA("C:/a/b. ", sizeof full, full, &part) && !strcmp(full, "C:\\a\\b"));
	IS(GetFullPathNameA("C:\\..\\..\\q", sizeof full, full, &part) && !strcmp(full, "C:\\q"));
	IS(GetFullPathNameA("con", sizeof full, full, &part) && !strcmp(full, "\\\\.\\con"));
	IS(GetFullPathNameA("C:\\long", 5, full, &part) == 8);
	IS(GetTempPathA(sizeof full, full) && full[strlen(full) - 1] == '\\' && (GetFileAttributesA(full) & FILE_ATTRIBUTE_DIRECTORY));
	IS(GetTempFileNameA(".", "rx", 0, full) && GetFileAttributesA(full) != INVALID_FILE_ATTRIBUTES && DeleteFileA(full));
	n = GetLongPathNameA("LONG NAME.TEXT", full, sizeof full);
	IS(n == 14 && !_stricmp(full, "Long Name.text"));
	ULARGE_INTEGER avail, total;
	IS(GetDiskFreeSpaceExA("C:\\", &avail, &total, NULL) && total.QuadPart >= avail.QuadPart && total.QuadPart > 0);
	IS(GetDriveTypeA("C:\\") == DRIVE_FIXED && GetDriveTypeA("Q:\\") == DRIVE_NO_ROOT_DIR && (GetLogicalDrives() & 4));

	/* deleted when the last handle goes */
	f = CreateFileA("moved.txt", GENERIC_WRITE | DELETE, FILE_SHARE_DELETE | FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, NULL);
	IS(f != INVALID_HANDLE_VALUE && GetFileAttributesA("moved.txt") != INVALID_FILE_ATTRIBUTES && CloseHandle(f));
	IS(GetFileAttributesA("moved.txt") == INVALID_FILE_ATTRIBUTES);
	put("moved.txt", "x");
	f = CreateFileA("moved.txt", GENERIC_READ, FILE_SHARE_DELETE | FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	IS(DeleteFileA("moved.txt") && ReadFile(f, b, 1, &n, NULL) && n == 1 && b[0] == 'x' && CloseHandle(f));
	IS(GetFileAttributesA("moved.txt") == INVALID_FILE_ATTRIBUTES);
}

/* ---- asynchronous, mapped, pipes ----------------------------------------------------------------- */

static DWORD WINAPI client(void *p)
{
	char b[64];
	DWORD n, mode = PIPE_READMODE_MESSAGE;
	(void)p;
	IS(WaitNamedPipeA("\\\\.\\pipe\\rx test pipe", 5000));
	HANDLE c = CreateFileA("\\\\.\\pipe\\rx test pipe", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
	IS(c != INVALID_HANDLE_VALUE);
	IS(SetNamedPipeHandleState(c, &mode, NULL, NULL));
	IS(WriteFile(c, "question", 8, &n, NULL) && n == 8);
	NOT(ReadFile(c, b, 3, &n, NULL), ERROR_MORE_DATA);
	IS(n == 3 && ReadFile(c, b, sizeof b, &n, NULL) && n == 3 && !memcmp(b, "wer", 3));
	IS(ReadFile(c, b, sizeof b, &n, NULL) && n == 6 && !memcmp(b, "second", 6));
	CloseHandle(c);
	return 0;
}

static void streams(void)
{
	char b[300], *v, *v2;
	DWORD n, key;
	ULONG_PTR k;
	OVERLAPPED *po, o = { .Offset = 3, .hEvent = CreateEventA(NULL, TRUE, FALSE, NULL) };
	put("c.dat", "0123456789");
	HANDLE f = CreateFileA("c.dat", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
	BOOL ok = ReadFile(f, b, 4, NULL, &o);
	IS(ok || GetLastError() == ERROR_IO_PENDING);
	IS(GetOverlappedResult(f, &o, &n, TRUE) && n == 4 && !memcmp(b, "3456", 4) && WaitForSingleObject(o.hEvent, 0) == WAIT_OBJECT_0);
	HANDLE port = CreateIoCompletionPort(f, NULL, 99, 0);
	IS(port != NULL);
	o.Offset = 8;
	ReadFile(f, b, 10, NULL, &o);
	IS(GetQueuedCompletionStatus(port, &n, &k, &po, 5000) && n == 2 && k == 99 && po == &o);
	IS(PostQueuedCompletionStatus(port, 12, 34, NULL) && GetQueuedCompletionStatus(port, &n, &k, &po, 0) && n == 12 && k == 34 && !po);
	NOT(GetQueuedCompletionStatus(port, &n, &k, &po, 10), WAIT_TIMEOUT);
	OVERLAPPED_ENTRY e[4];
	for (int i = 0; i < 3; i++) PostQueuedCompletionStatus(port, i, i, NULL);
	IS(GetQueuedCompletionStatusEx(port, e, 4, &key, 0, FALSE) && key == 3 && e[2].lpCompletionKey == 2);
	CloseHandle(port);

	/* a mapped file, two views, a named section */
	HANDLE m = CreateFileMappingA(f, NULL, PAGE_READWRITE, 0, 5000, "rx test section");
	IS(m && GetLastError() == 0 && GetFileSize(f, NULL) == 5000);
	v = MapViewOfFile(m, FILE_MAP_WRITE, 0, 0, 0);
	HANDLE m2 = OpenFileMappingA(FILE_MAP_READ, FALSE, "rx test section");
	v2 = MapViewOfFile(m2, FILE_MAP_READ, 0, 0, 100);
	IS(v && v2 && v != v2 && !memcmp(v2, "0123", 4));
	memcpy(v + 1, "map", 3);
	IS(!memcmp(v2, "0map4", 5) && FlushViewOfFile(v, 0));
	o.Offset = 0;
	ReadFile(f, b, 5, NULL, &o);
	IS(GetOverlappedResult(f, &o, &n, TRUE) && !memcmp(b, "0map4", 5));
	char *c = MapViewOfFile(m, FILE_MAP_COPY, 0, 0, 0);
	c[0] = 'X';
	IS(v[0] == '0');
	NOT(MapViewOfFile(m, FILE_MAP_READ, 0, 4096, 0), ERROR_MAPPED_ALIGNMENT);
	IS(UnmapViewOfFile(v) && UnmapViewOfFile(v2) && UnmapViewOfFile(c) && !UnmapViewOfFile(b));
	CloseHandle(m); CloseHandle(m2); CloseHandle(f); CloseHandle(o.hEvent);
	m = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 65536, NULL);
	v = MapViewOfFile(m, FILE_MAP_ALL_ACCESS, 0, 0, 0);
	IS(v && !v[0] && !v[65535]);
	UnmapViewOfFile(v);
	CloseHandle(m);

	/* anonymous pipe */
	HANDLE r, w;
	IS(CreatePipe(&r, &w, NULL, 0) && GetFileType(r) == FILE_TYPE_PIPE);
	IS(PeekNamedPipe(r, NULL, 0, NULL, &n, NULL) && n == 0);
	WriteFile(w, "through", 7, &n, NULL);
	IS(PeekNamedPipe(r, b, 3, &key, &n, NULL) && n == 7 && key == 3 && !memcmp(b, "thr", 3));
	IS(ReadFile(r, b, 100, &n, NULL) && n == 7 && !memcmp(b, "through", 7));
	CloseHandle(w);
	NOT(ReadFile(r, b, 1, &n, NULL), ERROR_BROKEN_PIPE);
	CloseHandle(r);
	CreatePipe(&r, &w, NULL, 0);
	CloseHandle(r);
	NOT(WriteFile(w, "x", 1, &n, NULL), ERROR_NO_DATA);
	CloseHandle(w);

	/* named pipe with messages */
	NOFILE(CreateFileA("\\\\.\\pipe\\rx none", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL), ERROR_FILE_NOT_FOUND);
	HANDLE s = CreateNamedPipeA("\\\\.\\pipe\\rx test pipe", PIPE_ACCESS_DUPLEX, PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT, 1, 512, 512, 0, NULL);
	IS(s != INVALID_HANDLE_VALUE);
	NOFILE(CreateNamedPipeA("\\\\.\\pipe\\rx test pipe", PIPE_ACCESS_DUPLEX, PIPE_TYPE_MESSAGE, 1, 512, 512, 0, NULL), ERROR_PIPE_BUSY);
	HANDLE t = CreateThread(NULL, 0, client, NULL, 0, NULL);
	SetLastError(0);
	IS(ConnectNamedPipe(s, NULL) || GetLastError() == ERROR_PIPE_CONNECTED);
	IS(ReadFile(s, b, sizeof b, &n, NULL) && n == 8 && !memcmp(b, "question", 8));
	IS(WriteFile(s, "answer", 6, &n, NULL) && WriteFile(s, "second", 6, &n, NULL));
	IS(WaitForSingleObject(t, 10000) == WAIT_OBJECT_0);
	NOT(ReadFile(s, b, 1, &n, NULL), ERROR_BROKEN_PIPE);
	IS(DisconnectNamedPipe(s));
	CloseHandle(t); CloseHandle(s);
}

/* ---- memory ----------------------------------------------------------------------------------------- */

static void memory(void)
{
	MEMORY_BASIC_INFORMATION i;
	SYSTEM_INFO si;
	DWORD old;
	GetSystemInfo(&si);
	IS(si.dwPageSize == 4096 && si.dwAllocationGranularity == 65536 && si.dwNumberOfProcessors >= 1 && si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64);
	char *p = VirtualAlloc(NULL, 0x30000, MEM_RESERVE, PAGE_NOACCESS);
	IS(p && !((ULONG_PTR)p & 0xffff) && VirtualQuery(p, &i, sizeof i) == sizeof i && i.State == MEM_RESERVE && i.RegionSize == 0x30000 && i.AllocationBase == p);
	IS(VirtualAlloc(p + 0x5000, 0x1800, MEM_COMMIT, PAGE_READWRITE) == p + 0x5000);
	IS(VirtualQuery(p + 0x5123, &i, sizeof i) && i.BaseAddress == p + 0x5000 && i.RegionSize == 0x2000 && i.State == MEM_COMMIT && i.Protect == PAGE_READWRITE && i.Type == MEM_PRIVATE);
	p[0x5000] = 1;
	IS(VirtualProtect(p + 0x5000, 1, PAGE_READONLY, &old) && old == PAGE_READWRITE && VirtualQuery(p + 0x5000, &i, sizeof i) && i.RegionSize == 0x1000 && i.Protect == PAGE_READONLY);
	IS(IsBadWritePtr(p + 0x5000, 1) && !IsBadReadPtr(p + 0x5000, 1) && IsBadReadPtr(p, 1));
	NOT(VirtualProtect(p, 1, PAGE_READONLY, &old), ERROR_INVALID_ADDRESS);
	NOT(VirtualFree(p, 0x30000, MEM_RELEASE), ERROR_INVALID_PARAMETER);
	IS(VirtualFree(p + 0x5000, 0x1000, MEM_DECOMMIT) && VirtualQuery(p + 0x5000, &i, sizeof i) && i.State == MEM_RESERVE);
	IS(VirtualFree(p, 0, MEM_RELEASE) && VirtualQuery(p, &i, sizeof i) && i.State == MEM_FREE);
	NOT(VirtualFree(p, 0, MEM_RELEASE), ERROR_INVALID_ADDRESS);
	NOT(VirtualAlloc(NULL, 0, MEM_COMMIT, PAGE_READWRITE), ERROR_INVALID_PARAMETER);

	HANDLE h = HeapCreate(0, 0, 0);
	char *a[300];
	int good = 1;
	for (int k = 0; k < 300; k++) { a[k] = HeapAlloc(h, HEAP_ZERO_MEMORY, k * 37); good &= a[k] && HeapSize(h, 0, a[k]) == (SIZE_T)k * 37; for (int x = 0; x < k * 37; x++) good &= !a[k][x]; memset(a[k], k, k * 37); }
	for (int k = 0; k < 300; k += 2) good &= HeapFree(h, 0, a[k]);
	for (int k = 1; k < 300; k += 2) { a[k] = HeapReAlloc(h, HEAP_ZERO_MEMORY, a[k], k * 91 + 10); for (int x = 0; x < k * 91 + 10; x++) good &= a[k][x] == (x < k * 37 ? (char)k : 0); }
	IS(good && HeapValidate(h, 0, NULL) && HeapDestroy(h));
	HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, 100);
	char *l = GlobalLock(g);
	IS(l && !l[99] && GlobalSize(g) >= 100 && GlobalHandle(l) == g && (GlobalFlags(g) & 0xff) == 1);
	SetLastError(0);
	IS(!GlobalUnlock(g) && GetLastError() == 0 && !GlobalFree(g));
	IS((l = LocalAlloc(LPTR, 10)) && !l[9] && LocalSize(l) >= 10 && !LocalFree(l));
	MEMORYSTATUSEX ms = { .dwLength = sizeof ms };
	IS(GlobalMemoryStatusEx(&ms) && ms.ullTotalPhys > 1 << 20 && ms.ullAvailPhys <= ms.ullTotalPhys && ms.ullTotalVirtual > 1ull << 40);
}

/* ---- text, environment, time --------------------------------------------------------------------------- */

static void texts(void)
{
	WCHAR w[100];
	char b[200];
	IS(MultiByteToWideChar(CP_UTF8, 0, "\xc4\xb1\xf0\x9f\x98\x80z", -1, w, 100) == 5 && w[0] == 0x131 && w[1] == 0xd83d && w[2] == 0xde00 && w[3] == 'z' && !w[4]);
	IS(MultiByteToWideChar(CP_UTF8, 0, "abc", 3, NULL, 0) == 3);
	NOT(MultiByteToWideChar(CP_UTF8, 0, "abc", 3, w, 2), ERROR_INSUFFICIENT_BUFFER);
	NOT(MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, "a\xff", 2, w, 100), ERROR_NO_UNICODE_TRANSLATION);
	IS(MultiByteToWideChar(CP_UTF8, 0, "a\xff", 2, w, 100) == 2 && w[1] == 0xfffd);
	IS(WideCharToMultiByte(CP_UTF8, 0, L"\x20ac", -1, b, sizeof b, NULL, NULL) == 4 && !strcmp(b, "\xe2\x82\xac"));
	BOOL used = FALSE;
	IS(WideCharToMultiByte(1252, 0, L"\x20ac\x4e00", 2, b, sizeof b, "!", &used) == 2 && (BYTE)b[0] == 0x80 && b[1] == '!' && used);
	IS(MultiByteToWideChar(1254, 0, "\xfd\xf0", 2, w, 100) == 2 && w[0] == 0x131 && w[1] == 0x11f);
	IS(MultiByteToWideChar(932, 0, "\x82\xa0", 2, w, 100) == 1 && w[0] == 0x3042);
	NOT(MultiByteToWideChar(12345, 0, "a", 1, w, 100), ERROR_INVALID_PARAMETER);
	IS(lstrcmpiW(L"ABC", L"abd") < 0 && lstrcmpiW(L"abc", L"ABC") == 0 && lstrcmpW(L"a", L"B") < 0 && lstrcmpA("co-op", "coop") > 0);
	IS(CompareStringOrdinal(L"a", 1, L"B", 1, FALSE) == CSTR_GREATER_THAN && CompareStringOrdinal(L"a", 1, L"B", 1, TRUE) == CSTR_LESS_THAN);
	IS(CompareStringW(LOCALE_INVARIANT, NORM_IGNORECASE, L"Stra\xdf" L"e", -1, L"STRASSE", -1) == CSTR_EQUAL);
	IS(LCMapStringW(MAKELCID(MAKELANGID(LANG_TURKISH, SUBLANG_DEFAULT), 0), LCMAP_UPPERCASE | LCMAP_LINGUISTIC_CASING, L"i\x131", 2, w, 100) == 2 && w[0] == 0x130 && w[1] == 'I');
	IS(LCMapStringEx(L"en-US", LCMAP_UPPERCASE, L"i\xe9", 2, w, 100, NULL, NULL, 0) == 2 && w[0] == 'I' && w[1] == 0xc9);
	IS(GetLocaleInfoEx(L"de-DE", LOCALE_SDECIMAL, w, 100) == 2 && w[0] == ',' && GetLocaleInfoEx(L"en-US", LOCALE_SENGLISHLANGUAGENAME, w, 100) && !wcscmp(w, L"English"));
	SYSTEMTIME st = { 2026, 12, 0, 22, 5, 7, 9, 0 };
	IS(GetDateFormatEx(L"en-US", 0, &st, L"dddd, d MMM yyyy", w, 100, NULL) && !wcscmp(w, L"Tuesday, 22 Dec 2026"));
	IS(GetTimeFormatEx(L"en-US", 0, &st, L"hh:mm:ss tt", w, 100) && !wcscmp(w, L"05:07:09 AM"));
	IS(GetNumberFormatEx(L"en-US", 0, L"-1234567.891", NULL, w, 100) && !wcscmp(w, L"-1,234,567.89"));
	IS(FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, 2, 0x409, b, sizeof b, NULL) && !strcmp(b, "The system cannot find the file specified.\r\n"));
	DWORD_PTR args[] = { (DWORD_PTR)"one", 42 };
	IS(FormatMessageA(FORMAT_MESSAGE_FROM_STRING | FORMAT_MESSAGE_ARGUMENT_ARRAY, "%2!05d! %1 100%%%n", 0, 0, b, sizeof b, (va_list *)args) && !strcmp(b, "00042 one 100%\r\n"));
	IS(MulDiv(1000000, 1000000, 3) == -1 && MulDiv(7, 3, 2) == 11 && MulDiv(-7, 3, 2) == -11);

	SetEnvironmentVariableA("rx_test", "va%lue");
	IS(GetEnvironmentVariableA("RX_TEST", b, sizeof b) == 6 && !strcmp(b, "va%lue") && GetEnvironmentVariableA("rx_test", b, 3) == 7);
	IS(ExpandEnvironmentStringsA("<%Rx_Test%|%nope%>", b, sizeof b) == 16 && !strcmp(b, "<va%lue|%nope%>"));
	SetEnvironmentVariableA("rx_test", NULL);
	NOT(GetEnvironmentVariableA("rx_test", b, sizeof b), ERROR_ENVVAR_NOT_FOUND);

	FILETIME ft;
	SYSTEMTIME back;
	IS(SystemTimeToFileTime(&st, &ft) && ((ULONGLONG)ft.dwHighDateTime << 32 | ft.dwLowDateTime) == 134423896290000000ull);
	IS(FileTimeToSystemTime(&ft, &back) && back.wDayOfWeek == 2 && back.wHour == 5 && back.wSecond == 9);
	st.wMonth = 13;
	NOT(SystemTimeToFileTime(&st, &ft), ERROR_INVALID_PARAMETER);
	LARGE_INTEGER q0, q1, fr;
	ULONGLONG t0 = GetTickCount64();
	QueryPerformanceFrequency(&fr);
	QueryPerformanceCounter(&q0);
	Sleep(50);
	QueryPerformanceCounter(&q1);
	double ms = (q1.QuadPart - q0.QuadPart) * 1000.0 / fr.QuadPart, tick = (double)(GetTickCount64() - t0);
	IS(ms >= 45 && ms < 3000 && tick >= 30 && tick - ms < 40 && ms - tick < 40);
}

/* ---- modules, threads, fibers, pool ------------------------------------------------------------------------ */

static void *fiber_main;
static int steps;
static VOID CALLBACK fiber(void *p) { for (;;) { steps += (int)(ULONG_PTR)p; SwitchToFiber(fiber_main); } }
static volatile LONG freed, worked, ticks;
static VOID WINAPI fls_gone(void *p) { InterlockedExchangeAdd(&freed, (LONG)(ULONG_PTR)p); }
static DWORD WINAPI fls_user(void *p) { FlsSetValue((DWORD)(ULONG_PTR)p, (void *)5); return 0; }
static DWORD WINAPI counter(void *p) { (void)p; for (;;) { InterlockedIncrement(&ticks); Sleep(0); } return 0; }
static VOID CALLBACK work(PTP_CALLBACK_INSTANCE i, void *p, PTP_WORK w) { (void)i; (void)w; InterlockedExchangeAdd(&worked, (LONG)(ULONG_PTR)p); }
static VOID CALLBACK pool_timer(PTP_CALLBACK_INSTANCE i, void *p, PTP_TIMER t) { (void)i; (void)t; SetEvent(p); }
static VOID CALLBACK pool_wait(PTP_CALLBACK_INSTANCE i, void *p, PTP_WAIT w, TP_WAIT_RESULT r) { (void)i; (void)w; if (r == WAIT_OBJECT_0) SetEvent(p); }
static VOID CALLBACK queue_timer(void *p, BOOLEAN fired) { (void)fired; InterlockedIncrement((LONG *)p); }

static void modules(void)
{
	char b[MAX_PATH];
	HMODULE k = GetModuleHandleA("KERNEL32"), m;
	IS(k && GetModuleHandleA("kernel32.dll") == k && GetProcAddress(k, "CreateFileW") && !GetProcAddress(k, "NoSuchFunction") && GetLastError() == ERROR_PROC_NOT_FOUND);
	NOT(GetModuleHandleA("nosuch.dll"), ERROR_MOD_NOT_FOUND);
	NOT(LoadLibraryA("nosuch.dll"), ERROR_MOD_NOT_FOUND);
	IS(GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (void *)modules, &m) && m == GetModuleHandleA(NULL));
	IS(GetModuleFileNameA(NULL, b, sizeof b) > 4 && !_stricmp(b + strlen(b) - 10, "\\t_k32.exe"));
	SetLastError(0);
	IS(GetModuleFileNameA(NULL, b, 5) == 5 && GetLastError() == ERROR_INSUFFICIENT_BUFFER);
	IS((m = LoadLibraryA("userenv.dll")) && FreeLibrary(m) && !GetModuleHandleA("userenv.dll"));

	/* threads: made stopped, stopped again, ended from outside */
	DWORD id, code;
	HANDLE t = CreateThread(NULL, 0, counter, NULL, CREATE_SUSPENDED, &id);
	Sleep(20);
	IS(t && id == GetThreadId(t) && ticks == 0 && ResumeThread(t) == 1);
	Sleep(30);
	IS(ticks > 0 && SuspendThread(t) == 0);
	CONTEXT c = { .ContextFlags = CONTEXT_FULL };
	IS(GetThreadContext(t, &c) && c.Rip && c.Rsp);
	LONG at = ticks;
	Sleep(20);
	IS(ticks == at && ResumeThread(t) == 1);
	Sleep(20);
	IS(ticks > at && TerminateThread(t, 9) && WaitForSingleObject(t, 5000) == WAIT_OBJECT_0 && GetExitCodeThread(t, &code) && code == 9);
	CloseHandle(t);
	IS(SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL) && GetThreadPriority(GetCurrentThread()) == THREAD_PRIORITY_ABOVE_NORMAL && SetThreadPriority(GetCurrentThread(), 0));

	/* slots per thread and per fiber */
	DWORD tls = TlsAlloc(), fls = FlsAlloc(fls_gone);
	IS(tls != TLS_OUT_OF_INDEXES && !TlsGetValue(tls) && TlsSetValue(tls, &tls) && TlsGetValue(tls) == &tls && TlsFree(tls));
	NOT(TlsFree(tls), ERROR_INVALID_PARAMETER);
	t = CreateThread(NULL, 0, fls_user, (void *)(ULONG_PTR)fls, 0, NULL);
	WaitForSingleObject(t, 5000);
	CloseHandle(t);
	IS(freed == 5);                                         /* called when the thread ended */
	FlsSetValue(fls, (void *)20);
	fiber_main = ConvertThreadToFiber(NULL);
	void *f = CreateFiber(0, fiber, (void *)7);
	IS(fiber_main && f && GetCurrentFiber() == fiber_main && IsThreadAFiber());
	SwitchToFiber(f); SwitchToFiber(f);
	IS(steps == 14 && FlsGetValue(fls) == (void *)20);
	DeleteFiber(f);
	IS(ConvertFiberToThread() && !IsThreadAFiber());
	IS(FlsFree(fls) && freed == 25);

	/* thread pool */
	HANDLE e = CreateEventA(NULL, FALSE, FALSE, NULL), e2 = CreateEventA(NULL, FALSE, FALSE, NULL);
	PTP_WORK w = CreateThreadpoolWork(work, (void *)3, NULL);
	for (int i = 0; i < 500; i++) SubmitThreadpoolWork(w);
	WaitForThreadpoolWorkCallbacks(w, FALSE);
	IS(worked == 1500);
	CloseThreadpoolWork(w);
	PTP_TIMER tm = CreateThreadpoolTimer(pool_timer, e, NULL);
	LARGE_INTEGER due = { .QuadPart = -200000 };
	SetThreadpoolTimer(tm, (FILETIME *)&due, 0, 0);
	IS(WaitForSingleObject(e, 5000) == WAIT_OBJECT_0);
	CloseThreadpoolTimer(tm);
	PTP_WAIT pw = CreateThreadpoolWait(pool_wait, e, NULL);
	SetThreadpoolWait(pw, e2, NULL);
	SetEvent(e2);
	IS(WaitForSingleObject(e, 5000) == WAIT_OBJECT_0);
	CloseThreadpoolWait(pw);
	HANDLE q;
	static volatile LONG fired;
	IS(CreateTimerQueueTimer(&q, NULL, queue_timer, (void *)&fired, 5, 5, 0));
	for (int i = 0; i < 200 && fired < 3; i++) Sleep(10);
	IS(fired >= 3 && DeleteTimerQueueTimer(NULL, q, INVALID_HANDLE_VALUE));
	LONG last = fired;
	Sleep(30);
	IS(fired == last);
	CloseHandle(e); CloseHandle(e2);
	FILETIME a1, a2, a3, a4;
	IS(GetProcessTimes(GetCurrentProcess(), &a1, &a2, &a3, &a4) && a1.dwHighDateTime && (a4.dwLowDateTime | a4.dwHighDateTime));
	HANDLE p = OpenProcess(PROCESS_QUERY_INFORMATION, FALSE, GetCurrentProcessId());
	IS(p && GetProcessId(p) == GetCurrentProcessId() && GetExitCodeProcess(p, &code) && code == STILL_ACTIVE && CloseHandle(p));
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	objects();
	locks();
	files();
	streams();
	memory();
	texts();
	modules();
	printf("t_k32: %d checks, %d wrong\n", (int)done, (int)bad);
	return bad != 0;
}
