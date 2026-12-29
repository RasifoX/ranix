/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * exec.c: ShellExecute. A program is started; a document goes to the program
 * the registry has for it, and when there is none to the desktop's own choice
 * (win_sys.so, xdg-open). So a link opens in the user's browser.
 */
#include "shell.h"
#include "rxgui.h"

/* ---- the desktop beside us ------------------------------------------------------------------------------------------------------------ */

static int (RX_SYSV *sys_open)(const char *), (RX_SYSV *sys_trash)(const char *);
static BOOL sys_ready(void)
{
	static LONG tried;
	if (!InterlockedExchange(&tried, 1)) { PVOID l = RtxUnixOpen("win_sys.so"); if (l) { UNIXSYM(l, sys_trash, "rx_trash"); UNIXSYM(l, sys_open, "rx_open"); } }
	return sys_open != NULL;
}
static BOOL unix_path(const WCHAR *p, char *u, ULONG n) { return RtxDosToUnix(p, u, n) >= 0; }
static BOOL desk_open(const WCHAR *what, BOOL url)
{
	char u[4096];
	if (!sys_ready()) return FALSE;
	if (url) { AUTOFREE char *a = ansi_of(CP_UTF8, what, -1); return a && !sys_open(a); }
	return unix_path(what, u, sizeof u) && !sys_open(u);
}
BOOL to_trash(const WCHAR *p) { char u[4096]; return sys_ready() && sys_trash && unix_path(p, u, sizeof u) && !sys_trash(u); }

/* ---- the registry: only when advapi32 is there --------------------------------------------------------------------------------------- */

static BOOL reg_text(HKEY root, const WCHAR *sub, const WCHAR *name, WCHAR *out, DWORD n)
{
	static LONG (WINAPI *o)(HKEY, LPCWSTR, DWORD, REGSAM, PHKEY), (WINAPI *v)(HKEY, LPCWSTR, LPDWORD, LPDWORD, LPBYTE, LPDWORD), (WINAPI *c)(HKEY);
	static LONG tried;
	WCHAR t[1024];
	HKEY k;
	DWORD type, b = sizeof t - 2;
	if (!InterlockedExchange(&tried, 1)) { HMODULE m = LoadLibraryW(L"advapi32.dll"); if (m) { *(FARPROC *)&v = GetProcAddress(m, "RegQueryValueExW"); *(FARPROC *)&c = GetProcAddress(m, "RegCloseKey"); *(FARPROC *)&o = GetProcAddress(m, "RegOpenKeyExW"); } }
	*out = 0;
	if (!o || !v || !c || o(root, sub, 0, KEY_READ, &k)) return FALSE;
	LONG r = v(k, name, NULL, &type, (BYTE *)t, &b);
	c(k);
	if (r || (type != REG_SZ && type != REG_EXPAND_SZ)) return FALSE;
	t[b / 2] = 0;
	if (type == REG_EXPAND_SZ) { DWORD x = ExpandEnvironmentStringsW(t, out, n); return x && x <= n && *out; }
	wcs_copy(out, t, n);
	return *out != 0;
}
/* the command a class has for a verb */
static BOOL class_command(const WCHAR *cls, const WCHAR *verb, WCHAR *out, DWORD n)
{
	WCHAR k[400];
	if (wcslen(cls) + (verb ? wcslen(verb) : 0) > 300) return FALSE;
	if (!verb || !*verb) { wfmt(k, COUNT(k), L"%s\\shell", cls); static const WCHAR open[] = L"open"; WCHAR d[100]; verb = reg_text(HKEY_CLASSES_ROOT, k, NULL, d, COUNT(d)) ? d : open; wfmt(k, COUNT(k), L"%s\\shell\\%s\\command", cls, verb); return reg_text(HKEY_CLASSES_ROOT, k, NULL, out, n); }
	wfmt(k, COUNT(k), L"%s\\shell\\%s\\command", cls, verb);
	return reg_text(HKEY_CLASSES_ROOT, k, NULL, out, n);
}
/* the command for a file by the end of its name */
static BOOL file_command(const WCHAR *file, const WCHAR *verb, WCHAR *out, DWORD n)
{
	const WCHAR *e = wcsrchr(file, '.');
	WCHAR cls[300];
	if (!e || wcschr(e, '\\') || wcslen(e) > 200) return FALSE;
	if (reg_text(HKEY_CLASSES_ROOT, e, NULL, cls, COUNT(cls)) && class_command(cls, verb, out, n)) return TRUE;
	return class_command(e, verb, out, n);
}
/* %1 or %L = the file, %* = all arguments, %2..%9 = one of them */
static WCHAR *fill_in(const WCHAR *c, const WCHAR *file, const WCHAR *args)
{
	SIZE_T fl = wcslen(file), al = args ? wcslen(args) : 0, n = 0, most = 1;
	BOOL named = FALSE;
	for (const WCHAR *s = c; *s; s++) most += *s == '%' ? fl + al + 4 : 1;
	WCHAR *o = mem_raw((most + fl + 4) * 2);
	if (!o) return NULL;
	for (const WCHAR *s = c; *s; s++) {
		if (*s != '%' || !s[1]) { o[n++] = *s; continue; }
		s++;
		if (*s == '1' || *s == 'l' || *s == 'L' || *s == 'V' || *s == 'v' || *s == 'd' || *s == 'D') { memcpy(o + n, file, fl * 2); n += fl; named = TRUE; }
		else if (*s == '*') { memcpy(o + n, args ? args : L"", al * 2); n += al; }
		else if (*s >= '2' && *s <= '9') {
			int k = 0;
			LPWSTR *v = NULL;
			AUTOFREE WCHAR *t = mem_raw((al + 4) * 2);
			if (t) { wcscpy(t, L"x "); wcscat(t, args ? args : L""); v = CommandLineToArgvW(t, &k); }
			int i = *s - '1';
			if (v && i < k) { SIZE_T l = wcslen(v[i]); memcpy(o + n, v[i], l * 2); n += l; }
			LocalFree(v);
		} else if (*s == '%') o[n++] = '%';
	}
	if (!named) { o[n++] = ' '; o[n++] = '"'; memcpy(o + n, file, fl * 2); n += fl; o[n++] = '"'; }
	o[n] = 0;
	return o;
}

/* ---- finding the program ------------------------------------------------------------------------------------------------------------- */

static BOOL exists(const WCHAR *p) { DWORD a = GetFileAttributesW(p); return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY); }
static BOOL ends(const WCHAR *s, const WCHAR *e) { SIZE_T n = wcslen(s), m = wcslen(e); return n > m && !_wcsicmp(s + n - m, e); }
static BOOL is_program(const WCHAR *p) { return ends(p, L".exe") || ends(p, L".com") || ends(p, L".bat") || ends(p, L".cmd") || ends(p, L".scr") || ends(p, L".pif"); }
/* where a name without a directory is: the given one, the usual ones, "App Paths" */
static BOOL find_file(const WCHAR *name, const WCHAR *dir, WCHAR *out)
{
	static const WCHAR *const ext[] = { NULL, L".exe", L".com", L".bat", L".cmd", L".lnk" };
	WCHAR t[MAX_PATH], *part;
	if (wcschr(name, '\\') || wcschr(name, '/') || (name[0] && name[1] == ':')) {
		for (int i = 0; i < COUNT(ext); i++) {
			if (dir && *dir && name[0] != '\\' && name[0] != '/' && name[1] != ':') wfmt(t, MAX_PATH, L"%s\\%s%s", dir, name, ext[i] ? ext[i] : L"");
			else wfmt(t, MAX_PATH, L"%s%s", name, ext[i] ? ext[i] : L"");
			t[MAX_PATH - 1] = 0;
			if (GetFileAttributesW(t) != INVALID_FILE_ATTRIBUTES && GetFullPathNameW(t, MAX_PATH, out, NULL)) return TRUE;
		}
		return FALSE;
	}
	if (!_wcsicmp(name, L".") || !_wcsicmp(name, L"..")) return GetFullPathNameW(name, MAX_PATH, out, NULL) != 0;
	for (int i = 0; i < COUNT(ext); i++) {
		if (dir && *dir && SearchPathW(dir, name, ext[i], MAX_PATH, out, &part)) return TRUE;
		if (SearchPathW(NULL, name, ext[i], MAX_PATH, out, &part)) return TRUE;
	}
	if (GetFullPathNameW(name, MAX_PATH, t, NULL) && GetFileAttributesW(t) != INVALID_FILE_ATTRIBUTES) { wcscpy(out, t); return TRUE; }
	WCHAR k[400];
	wfmt(k, COUNT(k), L"Software\\Microsoft\\Windows\\CurrentVersion\\App Paths\\%s%s", wcslen(name) < 200 ? name : L"", ends(name, L".exe") ? L"" : L".exe");
	WCHAR v[MAX_PATH];
	if (!reg_text(HKEY_CURRENT_USER, k, NULL, v, MAX_PATH) && !reg_text(HKEY_LOCAL_MACHINE, k, NULL, v, MAX_PATH)) return FALSE;
	SIZE_T n = wcslen(v);
	if (*v == '"' && n > 1) { memmove(v, v + 1, n * 2); v[n - 2] = 0; }
	wcscpy(out, v);
	return exists(out);
}
/* "http:", "mailto:" and the like; a drive has one letter */
static int scheme_len(const WCHAR *s)
{
	int n = 0;
	while ((s[n] >= 'a' && s[n] <= 'z') || (s[n] >= 'A' && s[n] <= 'Z') || (n && ((s[n] >= '0' && s[n] <= '9') || s[n] == '+' || s[n] == '-' || s[n] == '.'))) n++;
	return n > 1 && s[n] == ':' ? n : 0;
}

/* ---- starting ---------------------------------------------------------------------------------------------------------------------------- */

static DWORD run(WCHAR *cmd, const WCHAR *app, const WCHAR *dir, int show, HANDLE *proc, BOOL console)
{
	STARTUPINFOW s = { .cb = sizeof s, .dwFlags = STARTF_USESHOWWINDOW, .wShowWindow = (WORD)show };
	PROCESS_INFORMATION p;
	if (!CreateProcessW(app, cmd, NULL, NULL, FALSE, console ? 0 : CREATE_NEW_CONSOLE, NULL, dir && *dir ? dir : NULL, &s, &p)) return GetLastError();
	CloseHandle(p.hThread);
	if (proc) *proc = p.hProcess; else CloseHandle(p.hProcess);
	return 0;
}
static int se_error(DWORD e)
{
	switch (e) {
	case ERROR_FILE_NOT_FOUND: return SE_ERR_FNF;
	case ERROR_PATH_NOT_FOUND: case ERROR_BAD_PATHNAME: case ERROR_INVALID_NAME: return SE_ERR_PNF;
	case ERROR_ACCESS_DENIED: case 740: /* needs more rights */ return SE_ERR_ACCESSDENIED;
	case ERROR_NOT_ENOUGH_MEMORY: case ERROR_OUTOFMEMORY: return SE_ERR_OOM;
	case ERROR_BAD_EXE_FORMAT: case ERROR_BAD_FORMAT: return ERROR_BAD_FORMAT;
	case ERROR_SHARING_VIOLATION: return SE_ERR_SHARE;
	case ERROR_DLL_NOT_FOUND: return SE_ERR_DLLNOTFOUND;
	}
	return SE_ERR_NOASSOC;
}

static DWORD execute(LPSHELLEXECUTEINFOW e)
{
	WCHAR file[2100], dir[MAX_PATH] = { 0 }, full[MAX_PATH], cmd[1024];
	const WCHAR *verb = e->lpVerb && *e->lpVerb ? e->lpVerb : NULL, *args = e->lpParameters;
	HANDLE *proc = e->fMask & SEE_MASK_NOCLOSEPROCESS ? &e->hProcess : NULL;
	BOOL con = (e->fMask & SEE_MASK_NO_CONSOLE) != 0;
	e->hProcess = NULL;
	*file = 0;
	if ((e->fMask & (SEE_MASK_IDLIST | SEE_MASK_INVOKEIDLIST)) && e->lpIDList && (!e->lpFile || !*e->lpFile)) { if (!idl_path(e->lpIDList, file, MAX_PATH)) return ERROR_FILE_NOT_FOUND; }
	else if (e->lpFile) { if (e->fMask & SEE_MASK_DOENVSUBST) { DWORD n = ExpandEnvironmentStringsW(e->lpFile, file, COUNT(file)); if (!n || n > COUNT(file)) return ERROR_BUFFER_OVERFLOW; } else wcs_copy(file, e->lpFile, COUNT(file)); }
	if (e->lpDirectory) { if (e->fMask & SEE_MASK_DOENVSUBST) ExpandEnvironmentStringsW(e->lpDirectory, dir, MAX_PATH); else wcs_copy(dir, e->lpDirectory, MAX_PATH); }
	SIZE_T n = wcslen(file);
	if (*file == '"' && n > 1 && file[n - 1] == '"') { memmove(file, file + 1, n * 2); file[n - 2] = 0; }
	if (!*file) { if (verb && !_wcsicmp(verb, L"explore")) return desk_open(*dir ? dir : L".", FALSE) ? 0 : ERROR_NO_ASSOCIATION; if (!*dir) return ERROR_FILE_NOT_FOUND; wcscpy(file, dir); }

	int k = scheme_len(file);
	if (k == 4 && !_wcsnicmp(file, L"file", 4)) {
		/* file:///C:/x%20y is a path */
		WCHAR *o = file, *s = file + 5;
		int sl = 0;
		while (*s == '/' || *s == '\\') { s++; sl++; }
		if (sl == 2) { *o++ = '\\'; *o++ = '\\'; }
		for (; *s; s++) {
			WCHAR h = s[1], l = h ? s[2] : 0;
			#define HEX(c) ((c) >= '0' && (c) <= '9' ? (c) - '0' : (c) >= 'a' && (c) <= 'f' ? (c) - 'a' + 10 : (c) >= 'A' && (c) <= 'F' ? (c) - 'A' + 10 : -1)
			if (*s == '%' && HEX(h) >= 0 && HEX(l) >= 0) { *o++ = (WCHAR)(HEX(h) * 16 + HEX(l)); s += 2; } else *o++ = *s == '/' ? '\\' : *s;
		}
		*o = 0;
		k = 0;
	} else if (k && !exists(file)) {
		WCHAR s[64];
		if (k >= COUNT(s)) return ERROR_NO_ASSOCIATION;
		memcpy(s, file, (SIZE_T)k * 2);
		s[k] = 0;
		if (class_command(s, verb, cmd, COUNT(cmd))) { AUTOFREE WCHAR *c = fill_in(cmd, file, args); return c ? run(c, NULL, dir, e->nShow, proc, con) : ERROR_NOT_ENOUGH_MEMORY; }
		return desk_open(file, TRUE) ? 0 : ERROR_NO_ASSOCIATION;
	}

	if (!find_file(file, dir, full)) {
		if (!wcsncmp(file, L"www.", 4)) { WCHAR u[2110] = L"http://"; wcscat(u, file); return desk_open(u, TRUE) ? 0 : ERROR_NO_ASSOCIATION; }
		return ERROR_FILE_NOT_FOUND;
	}
	DWORD a = GetFileAttributesW(full);
	if (a != INVALID_FILE_ATTRIBUTES && a & FILE_ATTRIBUTE_DIRECTORY) return desk_open(full, FALSE) ? 0 : ERROR_NO_ASSOCIATION;
	if (ends(full, L".lnk")) {
		/* what it points to, with its own arguments */
		IShellLinkW *l;
		IPersistFile *f;
		WCHAR to[MAX_PATH] = { 0 }, la[1024] = { 0 }, ld[MAX_PATH] = { 0 };
		HRESULT r = link_new(&IID_IShellLinkW, (void **)&l);
		if (FAILED(r)) return ERROR_NOT_ENOUGH_MEMORY;
		if (SUCCEEDED(IShellLinkW_QueryInterface(l, &IID_IPersistFile, (void **)&f))) { r = IPersistFile_Load(f, full, STGM_READ); IPersistFile_Release(f); }
		if (SUCCEEDED(r)) { IShellLinkW_GetPath(l, to, MAX_PATH, NULL, 0); IShellLinkW_GetArguments(l, la, COUNT(la)); IShellLinkW_GetWorkingDirectory(l, ld, MAX_PATH); }
		IShellLinkW_Release(l);
		if (FAILED(r) || !*to || ends(to, L".lnk")) return ERROR_FILE_NOT_FOUND;
		if (args && *args && wcslen(la) + wcslen(args) + 2 < COUNT(la)) { if (*la) wcscat(la, L" "); wcscat(la, args); }
		SHELLEXECUTEINFOW x = *e;
		x.lpFile = to; x.lpParameters = la; x.lpDirectory = *ld ? ld : *dir ? dir : NULL;
		x.fMask &= ~(DWORD)(SEE_MASK_IDLIST | SEE_MASK_INVOKEIDLIST | SEE_MASK_DOENVSUBST);
		DWORD err = execute(&x);
		e->hProcess = x.hProcess;
		return err;
	}
	if (is_program(full) && (!verb || !_wcsicmp(verb, L"open") || !_wcsicmp(verb, L"runas"))) {
		SIZE_T l = wcslen(full) + (args ? wcslen(args) : 0) + 16;
		AUTOFREE WCHAR *c = mem_raw(l * 2);
		if (!c) return ERROR_NOT_ENOUGH_MEMORY;
		wfmt(c, l, args && *args ? L"\"%s\" %s" : L"\"%s\"", full, args);
		if (!verb || _wcsicmp(verb, L"runas") || RtxElevated()) return run(c, NULL, dir, e->nShow, proc, con);
		/* the question of winopen, asked here for a program that wants another as an administrator */
		WCHAR q[600];
		const WCHAR *name = wcsrchr(full, '\\');
		wfmt(q, COUNT(q), L"%.200s wants to run as an administrator. It may then change everything in your Windows folder, other programs there too, but nothing of the system.\n\nRun it?", name ? name + 1 : full);
		if (MessageBoxW(e->hwnd, q, name ? name + 1 : full, MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return ERROR_CANCELLED;
		SetEnvironmentVariableW(L"RXWIN_ADMIN", L"1");
		DWORD err = run(c, NULL, dir, e->nShow, proc, con);
		SetEnvironmentVariableW(L"RXWIN_ADMIN", NULL);
		return err;
	}
	if (e->fMask & SEE_MASK_CLASSNAME && e->lpClass ? class_command(e->lpClass, verb, cmd, COUNT(cmd)) : file_command(full, verb, cmd, COUNT(cmd))) { AUTOFREE WCHAR *c = fill_in(cmd, full, args); return c ? run(c, NULL, dir, e->nShow, proc, con) : ERROR_NOT_ENOUGH_MEMORY; }
	if (verb && _wcsicmp(verb, L"open") && _wcsicmp(verb, L"edit") && _wcsicmp(verb, L"explore")) return ERROR_NO_ASSOCIATION;
	return desk_open(full, FALSE) ? 0 : ERROR_NO_ASSOCIATION;
}

EXPORT WINBOOL WINAPI ShellExecuteExW(LPSHELLEXECUTEINFOW e)
{
	if (!e || e->cbSize < 60) { SetLastError(ERROR_ACCESS_DENIED); return FALSE; }
	DWORD r = execute(e);
	e->hInstApp = (HINSTANCE)(ULONG_PTR)(r ? se_error(r) : 42);
	if (!r) return TRUE;
	if (!(e->fMask & SEE_MASK_FLAG_NO_UI)) {
		WCHAR m[500], t[700];
		if (!FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, r, 0, m, COUNT(m), NULL)) wcscpy(m, r == ERROR_NO_ASSOCIATION ? L"No program is set up for this file." : L"This file could not be opened.");
		wfmt(t, COUNT(t), L"%.180s\n\n%s", e->lpFile ? e->lpFile : L"", m);
		t[COUNT(t) - 1] = 0;
		MessageBoxW(e->hwnd, t, e->lpFile ? e->lpFile : L"", MB_OK | MB_ICONERROR);
	}
	SetLastError(r);
	return FALSE;
}
EXPORT WINBOOL WINAPI ShellExecuteExA(LPSHELLEXECUTEINFOA a)
{
	SHELLEXECUTEINFOW e;
	if (!a) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
	memcpy(&e, a, min(sizeof e, a->cbSize));
	AUTOFREE WCHAR *v = a->lpVerb ? wide_of(CP_ACP, a->lpVerb, -1) : NULL, *f = a->lpFile ? wide_of(CP_ACP, a->lpFile, -1) : NULL, *p = a->lpParameters ? wide_of(CP_ACP, a->lpParameters, -1) : NULL,
		*d = a->lpDirectory ? wide_of(CP_ACP, a->lpDirectory, -1) : NULL, *c = a->fMask & SEE_MASK_CLASSNAME && a->lpClass ? wide_of(CP_ACP, a->lpClass, -1) : NULL;
	e.cbSize = sizeof e;
	e.lpVerb = v; e.lpFile = f; e.lpParameters = p; e.lpDirectory = d;
	if (a->fMask & SEE_MASK_CLASSNAME) e.lpClass = c;
	BOOL r = ShellExecuteExW(&e);
	a->hInstApp = e.hInstApp;
	a->hProcess = e.hProcess;
	return r;
}
EXPORT HINSTANCE WINAPI ShellExecuteW(HWND w, LPCWSTR verb, LPCWSTR file, LPCWSTR args, LPCWSTR dir, INT show)
{
	SHELLEXECUTEINFOW e = { .cbSize = sizeof e, .fMask = SEE_MASK_FLAG_NO_UI, .hwnd = w, .lpVerb = verb, .lpFile = file, .lpParameters = args, .lpDirectory = dir, .nShow = show };
	ShellExecuteExW(&e);
	return e.hInstApp;
}
EXPORT HINSTANCE WINAPI ShellExecuteA(HWND w, LPCSTR verb, LPCSTR file, LPCSTR args, LPCSTR dir, INT show)
{
	SHELLEXECUTEINFOA e = { .cbSize = sizeof e, .fMask = SEE_MASK_FLAG_NO_UI, .hwnd = w, .lpVerb = verb, .lpFile = file, .lpParameters = args, .lpDirectory = dir, .nShow = show };
	ShellExecuteExA(&e);
	return e.hInstApp;
}
EXPORT HINSTANCE WINAPI RealShellExecuteW(HWND w, LPCWSTR verb, LPCWSTR file, LPCWSTR args, LPCWSTR dir, LPSTR r, LPCWSTR t, LPSTR s, WORD show, LPHANDLE p) { UNUSED(r); UNUSED(t); UNUSED(s); UNUSED(p); return ShellExecuteW(w, verb, file, args, dir, show); }

/* the program that opens a document */
EXPORT HINSTANCE WINAPI FindExecutableW(LPCWSTR file, LPCWSTR dir, LPWSTR out)
{
	WCHAR full[MAX_PATH], cmd[1024];
	if (out) *out = 0;
	if (!file || !out || !find_file(file, dir, full)) return (HINSTANCE)SE_ERR_FNF;
	if (is_program(full)) { wcscpy(out, full); return (HINSTANCE)33; }
	if (!file_command(full, NULL, cmd, COUNT(cmd))) return (HINSTANCE)SE_ERR_NOASSOC;
	int n;
	LPWSTR *v = CommandLineToArgvW(cmd, &n);
	if (!v) return (HINSTANCE)SE_ERR_OOM;
	wcs_copy(out, v[0], MAX_PATH);
	LocalFree(v);
	return (HINSTANCE)33;
}
EXPORT HINSTANCE WINAPI FindExecutableA(LPCSTR file, LPCSTR dir, LPSTR out)
{
	WCHAR w[MAX_PATH] = { 0 };
	AUTOFREE WCHAR *f = file ? wide_of(CP_ACP, file, -1) : NULL, *d = dir ? wide_of(CP_ACP, dir, -1) : NULL;
	HINSTANCE r = FindExecutableW(f, d, w);
	if (out) to_ansi(w, out, MAX_PATH);
	return r;
}
/* the kind of a file, for "Type" columns */
BOOL type_name(const WCHAR *file, WCHAR *out, int n)
{
	const WCHAR *e = wcsrchr(file, '.');
	WCHAR c[300];
	if (!e || wcschr(e, '\\') || wcslen(e) > 200) return FALSE;
	return reg_text(HKEY_CLASSES_ROOT, e, NULL, c, COUNT(c)) && reg_text(HKEY_CLASSES_ROOT, c, NULL, out, (DWORD)n);
}
/* "file,number" the registry has for the icon of a class of files */
BOOL type_icon(const WCHAR *file, WCHAR *out, int *index)
{
	const WCHAR *e = wcsrchr(file, '.');
	WCHAR c[320];
	*index = 0;
	if (!e || wcschr(e, '\\') || wcslen(e) > 200) return FALSE;
	if (!reg_text(HKEY_CLASSES_ROOT, e, NULL, c, 280)) wcs_copy(c, e, 280);
	wcscat(c, L"\\DefaultIcon");
	WCHAR v[MAX_PATH + 16];
	if (!reg_text(HKEY_CLASSES_ROOT, c, NULL, v, COUNT(v)) || *v == '%') return FALSE;
	WCHAR *k = wcsrchr(v, ',');
	if (k) { int s = 1, i = 0; *k++ = 0; while (*k == ' ') k++; if (*k == '-') { s = -1; k++; } while (*k >= '0' && *k <= '9') i = i * 10 + *k++ - '0'; *index = s * i; }
	SIZE_T l = wcslen(v);
	if (*v == '"' && l > 1) { memmove(v, v + 1, l * 2); v[l - 2] = 0; }
	wcs_copy(out, v, MAX_PATH);
	return TRUE;
}
