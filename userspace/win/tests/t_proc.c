/* SPDX-License-Identifier: EUPL-1.2 */
/* t_proc.c: a parent and its child: inherited handles, handles duplicated into it, events, mutexes, semaphores, sections, sockets, exit codes */
#define _WIN32_WINNT 0x0A00
#include <winsock2.h>
#include <windows.h>
#include <stdlib.h>
#include "check.h"

struct note { HANDLE ready, go, mutex, sem, map, done; WSAPROTOCOL_INFOW listener; };
struct mem { volatile LONG a, b, order; };

static HANDLE start(const char *how, HANDLE in, DWORD *pid, BOOL inherit)
{
	char me[MAX_PATH], cmd[2 * MAX_PATH];
	STARTUPINFOA si = { .cb = sizeof si, .dwFlags = STARTF_USESTDHANDLES, .hStdInput = in, .hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE), .hStdError = GetStdHandle(STD_ERROR_HANDLE) };
	PROCESS_INFORMATION pi;
	GetModuleFileNameA(NULL, me, sizeof me);
	snprintf(cmd, sizeof cmd, "\"%s\" %s", me, how);
	IS(CreateProcessA(me, cmd, NULL, NULL, inherit, 0, NULL, NULL, &si, &pi));
	CloseHandle(pi.hThread);
	if (pid) *pid = pi.dwProcessId;
	return pi.hProcess;
}
static DWORD ended(HANDLE p) { DWORD c = 99; IS(WaitForSingleObject(p, 20000) == WAIT_OBJECT_0 && GetExitCodeProcess(p, &c)); return c; }

/* ---- the child --------------------------------------------------------------------- */

static int child_notes(void)
{
	struct note n;
	DWORD got;
	WSADATA d;
	char c = 0;
	IS(ReadFile(GetStdHandle(STD_INPUT_HANDLE), &n, sizeof n, &got, NULL) && got == sizeof n);
	struct mem *m = MapViewOfFile(n.map, FILE_MAP_ALL_ACCESS, 0, 0, 0);
	IS(m && m->a == 41);
	if (!m) return 1;
	m->a++;
	IS(SetEvent(n.ready));
	IS(WaitForSingleObject(n.go, 10000) == WAIT_OBJECT_0);
	IS(WaitForSingleObject(n.go, 0) == WAIT_TIMEOUT);                    /* resets itself, here too */
	/* both processes count under the mutex */
	for (int i = 0; i < 2000; i++) { if (WaitForSingleObject(n.mutex, 10000)) { IS(0); break; } LONG v = m->b; if (!(i & 63)) Sleep(0); m->b = v + 1; ReleaseMutex(n.mutex); }
	IS(WaitForSingleObject(n.sem, 10000) == WAIT_OBJECT_0 && WaitForSingleObject(n.sem, 10000) == WAIT_OBJECT_0 && WaitForSingleObject(n.sem, 0) == WAIT_TIMEOUT);
	LONG prev = -1;
	IS(ReleaseSemaphore(n.sem, 3, &prev) && prev == 0);
	NOT(ReleaseSemaphore(n.sem, 1, NULL), ERROR_TOO_MANY_POSTS);
	/* the parent's listening socket */
	WSAStartup(0x202, &d);
	SOCKET l = WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &n.listener, 0, WSA_FLAG_OVERLAPPED), s;
	IS(l != INVALID_SOCKET);
	SetEvent(n.ready);
	s = accept(l, NULL, NULL);
	IS(s != INVALID_SOCKET && recv(s, &c, 1, 0) == 1 && c == 'q' && send(s, "a", 1, 0) == 1);
	closesocket(s);
	IS(WaitForSingleObject(n.mutex, 10000) == WAIT_OBJECT_0);            /* and it ends with it */
	SetEvent(n.done);
	return bad ? 1 : 42;
}

static int child_inherit(int argc, char **argv)
{
	HANDLE ev = (HANDLE)(ULONG_PTR)strtoul(argv[2], NULL, 0), file = (HANDLE)(ULONG_PTR)strtoul(argv[3], NULL, 0), hidden = (HANDLE)(ULONG_PTR)strtoul(argv[4], NULL, 0);
	DWORD n, f;
	(void)argc;
	SetEvent(hidden);                       /* not the parent's, whatever has this number here */
	IS(WriteFile(file, "child", 5, &n, NULL) && n == 5);
	IS(GetHandleInformation(ev, &f) && f == HANDLE_FLAG_INHERIT);
	IS(SetEvent(ev));
	HANDLE fresh = CreateEventA(NULL, FALSE, FALSE, NULL);
	IS(fresh && fresh != ev && fresh != file);
	return bad ? 1 : 7;
}

/* reads and looks at none of its handles */
static int child_deaf(void) { char c; DWORD n; while (ReadFile(GetStdHandle(STD_INPUT_HANDLE), &c, 1, &n, NULL) && n) ; return 5; }

static HANDLE into(HANDLE p, HANDLE h) { HANDLE r = NULL; IS(DuplicateHandle(GetCurrentProcess(), h, p, &r, 0, FALSE, DUPLICATE_SAME_ACCESS) && r); return r; }

/* takes an event, tells, and gives it back when asked */
static int child_borrow(void)
{
	HANDLE h[3];
	DWORD n;
	IS(ReadFile(GetStdHandle(STD_INPUT_HANDLE), h, sizeof h, &n, NULL) && n == sizeof h);
	IS(WaitForSingleObject(h[0], 5000) == WAIT_OBJECT_0 && SetEvent(h[1]) && WaitForSingleObject(h[2], 10000) == WAIT_OBJECT_0 && SetEvent(h[0]));
	return bad ? 1 : 6;
}

/* two handles: one that came through the process between, one of that process */
static int child_leaf(void)
{
	HANDLE h[2];
	DWORD n;
	IS(ReadFile(GetStdHandle(STD_INPUT_HANDLE), h, sizeof h, &n, NULL) && n == sizeof h);
	IS(h[0] != h[1] && SetEvent(h[0]) && WaitForSingleObject(h[1], 0) == WAIT_TIMEOUT && SetEvent(h[1]));
	return bad ? 1 : 9;
}
static int child_middle(void)
{
	SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
	HANDLE h[2], r, w, p, mine = CreateEventA(NULL, TRUE, FALSE, NULL);
	DWORD n;
	IS(ReadFile(GetStdHandle(STD_INPUT_HANDLE), h, sizeof h[0], &n, NULL) && n == sizeof h[0]);
	IS(WaitForSingleObject(h[0], 0) == WAIT_TIMEOUT);
	IS(CreatePipe(&r, &w, &sa, 0) && SetHandleInformation(w, HANDLE_FLAG_INHERIT, 0));
	p = start("leaf", r, NULL, TRUE);
	h[1] = into(p, mine);
	IS(WriteFile(w, h, sizeof h, &n, NULL));
	IS(ended(p) == 9 && WaitForSingleObject(mine, 0) == WAIT_OBJECT_0);
	return bad ? 1 : 8;
}

/* ---- the parent ----------------------------------------------------------------------- */

static DWORD WINAPI waiter(void *e) { return WaitForSingleObject(e, 10000); }

static void duplicates(void)
{
	struct note n;
	SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
	HANDLE r, w, ready = CreateEventA(NULL, FALSE, FALSE, NULL), go = CreateEventA(NULL, FALSE, FALSE, NULL), over = CreateEventA(NULL, TRUE, FALSE, NULL);
	HANDLE mutex = CreateMutexA(NULL, FALSE, NULL), sem = CreateSemaphoreA(NULL, 0, 3, NULL);
	HANDLE map = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 100000, NULL);
	struct mem *m = MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0);
	struct sockaddr_in a = { .sin_family = AF_INET };
	int k = sizeof a;
	DWORD pid, got;
	WSADATA d;
	char c = 0;
	m->a = 41;
	/* a thread that waits already when the event goes to another process */
	HANDLE t = CreateThread(NULL, 0, waiter, over, 0, NULL);
	Sleep(30);
	IS(CreatePipe(&r, &w, &sa, 0) && SetHandleInformation(w, HANDLE_FLAG_INHERIT, 0));
	HANDLE p = start("notes", r, &pid, TRUE);
	CloseHandle(r);
	WSAStartup(0x202, &d);
	SOCKET l = socket(AF_INET, SOCK_STREAM, 0), s;
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	IS(!bind(l, (void *)&a, sizeof a) && !listen(l, 5) && !getsockname(l, (void *)&a, &k));
	memset(&n, 0, sizeof n);
	n.ready = into(p, ready); n.go = into(p, go); n.mutex = into(p, mutex); n.sem = into(p, sem); n.map = into(p, map); n.done = into(p, over);
	IS(!WSADuplicateSocketW(l, pid, &n.listener));
	IS(WriteFile(w, &n, sizeof n, &got, NULL));
	HANDLE both[2] = { p, ready };
	IS(WaitForMultipleObjects(2, both, FALSE, 10000) == WAIT_OBJECT_0 + 1 && m->a == 42);
	SetEvent(go);
	for (int i = 0; i < 2000; i++) { if (WaitForSingleObject(mutex, 10000)) { IS(0); break; } LONG v = m->b; if (!(i & 63)) Sleep(0); m->b = v + 1; ReleaseMutex(mutex); }
	IS(ReleaseSemaphore(sem, 2, NULL));
	IS(WaitForSingleObject(ready, 10000) == WAIT_OBJECT_0);
	IS(m->b == 4000);
	s = socket(AF_INET, SOCK_STREAM, 0);
	IS(!connect(s, (void *)&a, sizeof a) && send(s, "q", 1, 0) == 1 && recv(s, &c, 1, 0) == 1 && c == 'a');
	closesocket(s);
	closesocket(l);
	IS(WaitForSingleObject(t, 10000) == WAIT_OBJECT_0 && GetExitCodeThread(t, &got) && got == WAIT_OBJECT_0);
	IS(ended(p) == 42);
	/* one is there, the other is not: a wait for both sleeps, and takes nothing */
	HANDLE two[2] = { mutex, go };
	FILETIME f0, f1, no;
	GetProcessTimes(GetCurrentProcess(), &no, &no, &no, &f0);
	IS(WaitForMultipleObjects(2, two, TRUE, 300) == WAIT_TIMEOUT);
	GetProcessTimes(GetCurrentProcess(), &no, &no, &no, &f1);
	IS(f1.dwLowDateTime - f0.dwLowDateTime < 500000);
	IS(WaitForSingleObject(mutex, 1000) == WAIT_ABANDONED);
	IS(ReleaseMutex(mutex) && WaitForSingleObject(mutex, 0) == WAIT_OBJECT_0);
	IS(WaitForSingleObject(sem, 0) == WAIT_OBJECT_0);
	/* all of several */
	HANDLE all[2] = { sem, over };
	IS(WaitForMultipleObjects(2, all, TRUE, 1000) == WAIT_OBJECT_0 && ResetEvent(over) && WaitForMultipleObjects(2, all, TRUE, 20) == WAIT_TIMEOUT && WaitForSingleObject(sem, 0) == WAIT_OBJECT_0);
	NOT(DuplicateHandle(GetCurrentProcess(), ready, p, &r, 0, FALSE, DUPLICATE_SAME_ACCESS), ERROR_ACCESS_DENIED);         /* it ended */
	CloseHandle(p);
}

static DWORD WINAPI both(void *two) { return WaitForMultipleObjects(2, two, TRUE, 5000); }
static void borrowed(void)
{
	SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
	HANDLE r, w, h[3], p, t, s = CreateEventA(NULL, FALSE, TRUE, NULL), e = CreateEventA(NULL, FALSE, FALSE, NULL), told = CreateEventA(NULL, FALSE, FALSE, NULL), go = CreateEventA(NULL, FALSE, FALSE, NULL), two[2] = { s, e }, same[2] = { s, s };
	DWORD n;
	IS(CreatePipe(&r, &w, &sa, 0) && SetHandleInformation(w, HANDLE_FLAG_INHERIT, 0));
	p = start("borrow", r, NULL, TRUE);
	CloseHandle(r);
	h[0] = into(p, s); h[1] = into(p, told); h[2] = into(p, go);
	NOT(WaitForMultipleObjects(2, same, TRUE, 0) != WAIT_FAILED, ERROR_INVALID_PARAMETER);
	t = CreateThread(NULL, 0, both, two, 0, NULL);
	Sleep(50);                              /* it waits for e only, s is there */
	IS(WriteFile(w, h, sizeof h, &n, NULL) && WaitForSingleObject(told, 10000) == WAIT_OBJECT_0);
	SetEvent(e);                            /* now s is missing */
	IS(WaitForSingleObject(t, 100) == WAIT_TIMEOUT);
	SetEvent(go);
	IS(WaitForSingleObject(t, 10000) == WAIT_OBJECT_0 && GetExitCodeThread(t, &n) && n == WAIT_OBJECT_0);
	IS(WaitForSingleObject(s, 0) == WAIT_TIMEOUT && WaitForSingleObject(e, 0) == WAIT_TIMEOUT);
	IS(ended(p) == 6);
	CloseHandle(p); CloseHandle(t); CloseHandle(w); CloseHandle(s); CloseHandle(e); CloseHandle(told); CloseHandle(go);
}

static void generations(void)
{
	SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
	HANDLE r, w, h = NULL, p, ev = CreateEventA(NULL, TRUE, FALSE, NULL);
	DWORD n;
	IS(CreatePipe(&r, &w, &sa, 0) && SetHandleInformation(w, HANDLE_FLAG_INHERIT, 0));
	p = start("middle", r, NULL, TRUE);
	IS(DuplicateHandle(GetCurrentProcess(), ev, p, &h, 0, TRUE, DUPLICATE_SAME_ACCESS) && WriteFile(w, &h, sizeof h, &n, NULL));
	IS(ended(p) == 8 && WaitForSingleObject(ev, 0) == WAIT_OBJECT_0);
	CloseHandle(p);
	/* more than the child takes: refused, not waited for */
	p = start("deaf", r, NULL, TRUE);
	CloseHandle(r);
	for (n = 0; n < 100000 && DuplicateHandle(GetCurrentProcess(), ev, p, &h, 0, FALSE, DUPLICATE_SAME_ACCESS); n++) ;
	IS(n > 50 && n < 100000 && GetLastError() == ERROR_NO_SYSTEM_RESOURCES);
	CloseHandle(w);
	IS(ended(p) == 5);
	CloseHandle(p);
	CloseHandle(ev);
}

static void inherits(void)
{
	SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
	char arg[100], b[8] = "";
	DWORD n;
	HANDLE ev = CreateEventA(&sa, TRUE, FALSE, NULL), hidden = CreateEventA(NULL, TRUE, FALSE, NULL);
	HANDLE file = CreateFileA("inherit.tmp", GENERIC_READ | GENERIC_WRITE, 7, &sa, CREATE_ALWAYS, 0, NULL);
	snprintf(arg, sizeof arg, "inherit %#lx %#lx %#lx", (DWORD)(ULONG_PTR)ev, (DWORD)(ULONG_PTR)file, (DWORD)(ULONG_PTR)hidden);
	HANDLE p = start(arg, GetStdHandle(STD_INPUT_HANDLE), NULL, TRUE);
	IS(ended(p) == 7);
	IS(WaitForSingleObject(ev, 0) == WAIT_OBJECT_0 && WaitForSingleObject(hidden, 0) == WAIT_TIMEOUT);
	SetFilePointer(file, 0, NULL, FILE_BEGIN);
	IS(ReadFile(file, b, 5, &n, NULL) && !memcmp(b, "child", 5));
	CloseHandle(file);
	CloseHandle(p);
	DeleteFileA("inherit.tmp");
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc > 1) return !strcmp(argv[1], "notes") ? child_notes() : !strcmp(argv[1], "borrow") ? child_borrow() : !strcmp(argv[1], "leaf") ? child_leaf() : !strcmp(argv[1], "middle") ? child_middle() : !strcmp(argv[1], "deaf") ? child_deaf() : child_inherit(argc, argv);
	inherits();
	generations();
	borrowed();
	duplicates();
	return END("t_proc");
}
