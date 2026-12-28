/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * svc.c: services and the event log. There is no service manager: every call
 * that needs one says so with the error documented for a machine that cannot be
 * reached, and a program started from a command line hears from
 * StartServiceCtrlDispatcher that it is no service, as on Windows.
 * Events go to the system log.
 */
#include "adv.h"

#define NOSERVER RPC_S_SERVER_UNAVAILABLE

EXPORT SC_HANDLE WINAPI OpenSCManagerW(LPCWSTR m, LPCWSTR d, DWORD a) { (void)m; (void)d; (void)a; SetLastError(NOSERVER); return NULL; }
EXPORT SC_HANDLE WINAPI OpenSCManagerA(LPCSTR m, LPCSTR d, DWORD a) { (void)m; (void)d; (void)a; SetLastError(NOSERVER); return NULL; }
/* nobody has a handle, so the ones that come here are none */
#define NOHANDLE { return fail(ERROR_INVALID_HANDLE); }
EXPORT SC_HANDLE WINAPI OpenServiceW(SC_HANDLE m, LPCWSTR n, DWORD a) { (void)m; (void)n; (void)a; SetLastError(ERROR_INVALID_HANDLE); return NULL; }
EXPORT SC_HANDLE WINAPI OpenServiceA(SC_HANDLE m, LPCSTR n, DWORD a) { (void)m; (void)n; (void)a; SetLastError(ERROR_INVALID_HANDLE); return NULL; }
#define MAKE(A, STR) EXPORT SC_HANDLE WINAPI A(SC_HANDLE m, STR n, STR d, DWORD a, DWORD t, DWORD s, DWORD e, STR p, STR g, LPDWORD tag, STR dep, STR u, STR pw) \
	{ (void)m; (void)n; (void)d; (void)a; (void)t; (void)s; (void)e; (void)p; (void)g; (void)tag; (void)dep; (void)u; (void)pw; SetLastError(ERROR_INVALID_HANDLE); return NULL; }
MAKE(CreateServiceW, LPCWSTR)
MAKE(CreateServiceA, LPCSTR)
EXPORT WINBOOL WINAPI CloseServiceHandle(SC_HANDLE h) { (void)h; NOHANDLE }
EXPORT WINBOOL WINAPI DeleteService(SC_HANDLE h) { (void)h; NOHANDLE }
EXPORT WINBOOL WINAPI ControlService(SC_HANDLE h, DWORD c, LPSERVICE_STATUS s) { (void)h; (void)c; (void)s; NOHANDLE }
EXPORT WINBOOL WINAPI StartServiceW(SC_HANDLE h, DWORD n, LPCWSTR *v) { (void)h; (void)n; (void)v; NOHANDLE }
EXPORT WINBOOL WINAPI StartServiceA(SC_HANDLE h, DWORD n, LPCSTR *v) { (void)h; (void)n; (void)v; NOHANDLE }
EXPORT WINBOOL WINAPI QueryServiceStatus(SC_HANDLE h, LPSERVICE_STATUS s) { (void)h; (void)s; NOHANDLE }
EXPORT WINBOOL WINAPI QueryServiceStatusEx(SC_HANDLE h, SC_STATUS_TYPE t, LPBYTE b, DWORD n, LPDWORD need) { (void)h; (void)t; (void)b; (void)n; (void)need; NOHANDLE }
EXPORT WINBOOL WINAPI QueryServiceConfigW(SC_HANDLE h, LPQUERY_SERVICE_CONFIGW c, DWORD n, LPDWORD need) { (void)h; (void)c; (void)n; (void)need; NOHANDLE }
EXPORT WINBOOL WINAPI QueryServiceConfigA(SC_HANDLE h, LPQUERY_SERVICE_CONFIGA c, DWORD n, LPDWORD need) { (void)h; (void)c; (void)n; (void)need; NOHANDLE }
EXPORT WINBOOL WINAPI ChangeServiceConfig2W(SC_HANDLE h, DWORD l, LPVOID i) { (void)h; (void)l; (void)i; NOHANDLE }
EXPORT WINBOOL WINAPI ChangeServiceConfig2A(SC_HANDLE h, DWORD l, LPVOID i) { (void)h; (void)l; (void)i; NOHANDLE }
#define CHANGE(A, STR) EXPORT WINBOOL WINAPI A(SC_HANDLE h, DWORD t, DWORD s, DWORD e, STR p, STR g, LPDWORD tag, STR dep, STR u, STR pw, STR d) \
	{ (void)h; (void)t; (void)s; (void)e; (void)p; (void)g; (void)tag; (void)dep; (void)u; (void)pw; (void)d; NOHANDLE }
CHANGE(ChangeServiceConfigW, LPCWSTR)
CHANGE(ChangeServiceConfigA, LPCSTR)
EXPORT WINBOOL WINAPI SetServiceStatus(SERVICE_STATUS_HANDLE h, LPSERVICE_STATUS s) { (void)h; (void)s; NOHANDLE }
EXPORT WINBOOL WINAPI StartServiceCtrlDispatcherW(CONST SERVICE_TABLE_ENTRYW *t) { (void)t; return fail(ERROR_FAILED_SERVICE_CONTROLLER_CONNECT); }
EXPORT WINBOOL WINAPI StartServiceCtrlDispatcherA(CONST SERVICE_TABLE_ENTRYA *t) { (void)t; return fail(ERROR_FAILED_SERVICE_CONTROLLER_CONNECT); }
EXPORT SERVICE_STATUS_HANDLE WINAPI RegisterServiceCtrlHandlerW(LPCWSTR n, LPHANDLER_FUNCTION f) { (void)n; (void)f; SetLastError(ERROR_SERVICE_NOT_IN_EXE); return NULL; }
EXPORT SERVICE_STATUS_HANDLE WINAPI RegisterServiceCtrlHandlerA(LPCSTR n, LPHANDLER_FUNCTION f) { (void)n; (void)f; SetLastError(ERROR_SERVICE_NOT_IN_EXE); return NULL; }
EXPORT SERVICE_STATUS_HANDLE WINAPI RegisterServiceCtrlHandlerExW(LPCWSTR n, LPHANDLER_FUNCTION_EX f, LPVOID c) { (void)n; (void)f; (void)c; SetLastError(ERROR_SERVICE_NOT_IN_EXE); return NULL; }
EXPORT SERVICE_STATUS_HANDLE WINAPI RegisterServiceCtrlHandlerExA(LPCSTR n, LPHANDLER_FUNCTION_EX f, LPVOID c) { (void)n; (void)f; (void)c; SetLastError(ERROR_SERVICE_NOT_IN_EXE); return NULL; }

/* ---- events: a datagram to /dev/log, as syslog does ------------------------------------------------------- */

#define SOURCE 0x43525345u
struct source { DWORD magic; char name[128]; };

EXPORT HANDLE WINAPI RegisterEventSourceW(LPCWSTR m, LPCWSTR n)
{
	struct source *s;
	if (m && *m) { SetLastError(NOSERVER); return NULL; }
	if (!n || !*n) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
	if (!(s = alloc(sizeof *s))) return NULL;
	s->magic = SOURCE;
	WideCharToMultiByte(CP_UTF8, 0, n, -1, s->name, sizeof s->name - 1, NULL, NULL);
	return s;
}
EXPORT HANDLE WINAPI RegisterEventSourceA(LPCSTR m, LPCSTR n) { WCHAR *w = wide(n); HANDLE h = RegisterEventSourceW(m && *m ? L"?" : NULL, w); release(w); return h; }
EXPORT WINBOOL WINAPI DeregisterEventSource(HANDLE h) { struct source *s = h; if (!s || (LONG_PTR)s & 7 || s->magic != SOURCE) return fail(ERROR_INVALID_HANDLE); s->magic = 0; release(s); return TRUE; }

static BOOL report(HANDLE h, WORD type, DWORD id, WORD n, const void *v, BOOL w)
{
	struct source *s = h;
	struct { USHORT family; char path[108]; } to = { 1, "/dev/log" };
	char b[4096];
	if (!s || (LONG_PTR)s & 7 || s->magic != SOURCE) return fail(ERROR_INVALID_HANDLE);
	/* facility daemon; error, warning or information */
	int k = _snprintf(b, sizeof b, "<%d>%s[%u]: event %u:", 24 + (type == EVENTLOG_ERROR_TYPE ? 3 : type == EVENTLOG_WARNING_TYPE ? 4 : 6), s->name, GetCurrentProcessId(), id & 0xffff);
	for (WORD i = 0; i < n && k < (int)sizeof b - 8; i++) {
		b[k++] = ' ';
		if (w && ((LPCWSTR *)v)[i]) { int m = WideCharToMultiByte(CP_UTF8, 0, ((LPCWSTR *)v)[i], -1, b + k, (int)sizeof b - k, NULL, NULL); k += m ? m - 1 : 0; }
		else if (!w && ((LPCSTR *)v)[i]) { lstrcpynA(b + k, ((LPCSTR *)v)[i], (int)sizeof b - k); k += (int)strlen(b + k); }
	}
	int fd = (int)lx(LX_socket, 1, 2 | 0x80000, 0);
	if (fd < 0) return fail(ERROR_NO_SYSTEM_RESOURCES);
	LONG_PTR r = lx(LX_connect, fd, &to, sizeof to);
	if (r >= 0) r = lx(LX_write, fd, b, k);
	lx(LX_close, fd);
	return r < 0 ? fail(NOSERVER) : TRUE;
}
EXPORT WINBOOL WINAPI ReportEventW(HANDLE h, WORD type, WORD cat, DWORD id, PSID sid, WORD n, DWORD nd, LPCWSTR *v, LPVOID d) { (void)cat; (void)sid; (void)nd; (void)d; return report(h, type, id, v ? n : 0, v, TRUE); }
EXPORT WINBOOL WINAPI ReportEventA(HANDLE h, WORD type, WORD cat, DWORD id, PSID sid, WORD n, DWORD nd, LPCSTR *v, LPVOID d) { (void)cat; (void)sid; (void)nd; (void)d; return report(h, type, id, v ? n : 0, v, FALSE); }
