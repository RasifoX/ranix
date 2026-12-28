/* SPDX-License-Identifier: EUPL-1.2 */
/* process.c: starting programs: spawn, exec, system, popen */
#include "crt.h"

enum { P_WAIT, P_NOWAIT, P_OVERLAY, P_NOWAITO, P_DETACH };
int __cdecl _pipe(int *, unsigned, int);

/* "NAME=value" one after the other, with a second 0 at the end */
static WCHAR *env_block(WCHAR *const *env)
{
	SIZE_T n = 2, at = 0;
	BOOL root = FALSE;
	const WCHAR *sys = _wgetenv(L"SystemRoot");
	for (int i = 0; env[i]; i++) { n += wcslen(env[i]) + 1; root |= !_wcsnicmp(env[i], L"SystemRoot=", 11); }
	if (!root && sys) n += wcslen(sys) + 12;        /* without it hardly any program starts */
	WCHAR *b = malloc(n * 2);
	if (!b) return NULL;
	for (int i = 0; env[i]; i++) { SIZE_T l = wcslen(env[i]) + 1; memcpy(b + at, env[i], l * 2); at += l; }
	if (!root && sys) { wcscpy(b + at, L"SystemRoot="); wcscpy(b + at + 11, sys); at += wcslen(sys) + 12; }
	if (!at) b[at++] = 0;
	b[at] = 0;
	return b;
}

/* the arguments with a space between them and nothing else: quoting is the caller's work, as documented */
static WCHAR *cmd_line(WCHAR *const *argv)
{
	SIZE_T n = 1, at = 0;
	for (int i = 0; argv[i]; i++) n += wcslen(argv[i]) + 1;
	WCHAR *b = malloc(n * 2);
	if (!b) return NULL;
	*b = 0;
	for (int i = 0; argv[i]; i++) {
		SIZE_T l = wcslen(argv[i]);
		if (i) b[at++] = ' ';
		memcpy(b + at, argv[i], l * 2);
		at += l;
	}
	b[at] = 0;
	return b;
}

static intptr_t start(int mode, const WCHAR *file, WCHAR *line, WCHAR *env)
{
	STARTUPINFOW si = { .cb = sizeof si };
	PROCESS_INFORMATION pi;
	BYTE *fds;
	USHORT size;
	if (fd_dup_child(&fds, &size)) return fail(ENOMEM);
	si.lpReserved2 = fds;
	si.cbReserved2 = size;
	BOOL ok = CreateProcessW(file, line, NULL, NULL, TRUE, CREATE_UNICODE_ENVIRONMENT | (mode == P_DETACH ? DETACHED_PROCESS : 0), env, NULL, &si, &pi);
	if (!ok) dos_error(GetLastError());
	free(fds);
	if (!ok) return -1;
	CloseHandle(pi.hThread);
	DWORD code = 0;
	switch (mode) {
	case P_OVERLAY:
		/* the program that takes our place: whoever waits for us sees its exit code */
		WaitForSingleObject(pi.hProcess, INFINITE);
		GetExitCodeProcess(pi.hProcess, &code);
		ExitProcess(code);
	case P_WAIT:
		WaitForSingleObject(pi.hProcess, INFINITE);
		GetExitCodeProcess(pi.hProcess, &code);
		CloseHandle(pi.hProcess);
		return (int)code;
	case P_DETACH: CloseHandle(pi.hProcess); return 0;
	}
	return (intptr_t)pi.hProcess;
}

/* one place: with the name as it is, or with the four endings */
static intptr_t try(int mode, const WCHAR *file, WCHAR *line, WCHAR *env)
{
	const WCHAR *base = file, *dot;
	for (const WCHAR *p = file; *p; p++) if (*p == '\\' || *p == '/' || *p == ':') base = p + 1;
	dot = wcsrchr(base, '.');
	if (dot) return start(mode, file, line, env);
	static const WCHAR ends[4][5] = { L".com", L".exe", L".bat", L".cmd" };
	SIZE_T n = wcslen(file);
	WCHAR *t = malloc((n + 5) * 2);
	if (!t) return fail(ENOMEM);
	memcpy(t, file, n * 2);
	intptr_t r = fail(ENOENT);
	for (int i = 0; i < 4; i++) {
		memcpy(t + n, ends[i], 10);
		if (GetFileAttributesW(t) != INVALID_FILE_ATTRIBUTES) { r = start(mode, t, line, env); break; }
	}
	free(t);
	return r;
}

static intptr_t spawn(int mode, const WCHAR *file, WCHAR *const *argv, WCHAR *const *envp, BOOL path)
{
	NEED(file && *file && argv && argv[0] && *argv[0] && (unsigned)mode <= P_DETACH, -1);
	WCHAR *line = cmd_line(argv), *env = envp ? env_block(envp) : NULL;
	if (!line || (envp && !env)) { free(line); free(env); return fail(ENOMEM); }
	intptr_t r = try(mode, file, line, env);
	if (r == -1 && errno == ENOENT && path && !wcschr(file, '\\') && !wcschr(file, '/') && !(file[1] == ':')) {
		const WCHAR *p = _wgetenv(L"PATH");
		WCHAR *list = p ? wdup(p) : NULL;       /* the environment may change under us */
		SIZE_T nf = wcslen(file);
		for (WCHAR *s = list; s && r == -1 && errno == ENOENT; ) {
			WCHAR *end = wcschr(s, ';');
			SIZE_T n = end ? (SIZE_T)(end - s) : wcslen(s);
			if (n) {
				WCHAR *t = malloc((n + nf + 2) * 2);
				if (!t) break;
				memcpy(t, s, n * 2);
				if (t[n - 1] != '\\' && t[n - 1] != '/') t[n++] = '\\';
				memcpy(t + n, file, (nf + 1) * 2);
				r = try(mode, t, line, env);
				free(t);
			}
			s = end ? end + 1 : NULL;
		}
		free(list);
	}
	free(line);
	free(env);
	return r;
}

/* narrow vectors as UTF-16, in one block of memory */
static WCHAR **widen(const char *const *v)
{
	UINT cp = file_cp();
	SIZE_T n = 0, chars = 0;
	for (; v[n]; n++) chars += strlen(v[n]) + 1;
	WCHAR **w = malloc((n + 1) * sizeof *w + chars * 2);
	if (!w) return NULL;
	WCHAR *t = (WCHAR *)(w + n + 1);
	for (SIZE_T i = 0; i < n; i++) {
		w[i] = t;
		int room = (int)strlen(v[i]) + 1, k = MultiByteToWideChar(cp, 0, v[i], room, t, room);
		if (k <= 0) { *t = 0; k = 1; }
		t += k;
	}
	w[n] = NULL;
	return w;
}
static intptr_t spawn_narrow(int mode, const char *file, const char *const *argv, const char *const *envp, BOOL path)
{
	NEED(file && *file && argv && argv[0] && *argv[0], -1);
	WTMP(f, file);
	WCHAR **a = widen(argv), **e = envp ? widen(envp) : NULL;
	intptr_t r = a && (e || !envp) ? spawn(mode, f.s, a, e, path) : fail(ENOMEM);
	free(a);
	free(e);
	return r;
}

/* every spawn has its exec, every one exists with a vector and with a list, and for both widths */
#define VECTORS(C, W, run, suffix, env_param, env_arg, path) \
	EXPORT intptr_t __cdecl _##W##spawnv##suffix(int mode, const C *file, C *const *argv env_param) { return run(mode, file, (void *)argv, env_arg, path); } \
	EXPORT intptr_t __cdecl _##W##execv##suffix(const C *file, C *const *argv env_param) { return run(P_OVERLAY, file, (void *)argv, env_arg, path); }
#define COMMA ,
#define EACH(C, W, run) \
	VECTORS(C, W, run, , , NULL, FALSE) \
	VECTORS(C, W, run, p, , NULL, TRUE) \
	VECTORS(C, W, run, e, COMMA C *const *env, (void *)env, FALSE) \
	VECTORS(C, W, run, pe, COMMA C *const *env, (void *)env, TRUE) \
	EXPORT intptr_t __cdecl _##W##spawnl(int mode, const C *file, const C *arg, ...) { return run(mode, file, LIST(arg), NULL, FALSE); } \
	EXPORT intptr_t __cdecl _##W##spawnlp(int mode, const C *file, const C *arg, ...) { return run(mode, file, LIST(arg), NULL, TRUE); } \
	EXPORT intptr_t __cdecl _##W##spawnle(int mode, const C *file, const C *arg, ...) { void *v = LIST(arg); return run(mode, file, v, behind(v), FALSE); } \
	EXPORT intptr_t __cdecl _##W##spawnlpe(int mode, const C *file, const C *arg, ...) { void *v = LIST(arg); return run(mode, file, v, behind(v), TRUE); } \
	EXPORT intptr_t __cdecl _##W##execl(const C *file, const C *arg, ...) { return run(P_OVERLAY, file, LIST(arg), NULL, FALSE); } \
	EXPORT intptr_t __cdecl _##W##execlp(const C *file, const C *arg, ...) { return run(P_OVERLAY, file, LIST(arg), NULL, TRUE); } \
	EXPORT intptr_t __cdecl _##W##execle(const C *file, const C *arg, ...) { void *v = LIST(arg); return run(P_OVERLAY, file, v, behind(v), FALSE); } \
	EXPORT intptr_t __cdecl _##W##execlpe(const C *file, const C *arg, ...) { void *v = LIST(arg); return run(P_OVERLAY, file, v, behind(v), TRUE); }
/* the arguments of a list lie in memory like a vector; the place of the last named one is right in front, but maybe not filled in */
#define LIST(arg) ({ va_list ap_; va_start(ap_, arg); void **v_ = (void **)ap_ - 1; *v_ = (void *)arg; (void *)v_; })
static void *behind(void **p)            /* the environment comes after the 0 at the end of the arguments */
{
	while (*p) p++;
	return p[1];
}
EACH(char, , spawn_narrow)
EACH(WCHAR, w, spawn)

EXPORT int __cdecl _getpid(void) { return (int)GetCurrentProcessId(); }
EXPORT intptr_t __cdecl _cwait(int *status, intptr_t h, int action)
{
	DWORD code = (DWORD)-1;
	(void)action;
	if (h == -1 || h == -2) { errno = ECHILD; return -1; }
	if (WaitForSingleObject((HANDLE)h, INFINITE) != WAIT_OBJECT_0 || !GetExitCodeProcess((HANDLE)h, &code)) {
		DWORD e = GetLastError();
		dos_error(e);
		if (e == ERROR_INVALID_HANDLE) errno = ECHILD;
		if (status) *status = -1;
		return -1;
	}
	if (status) *status = (int)code;
	CloseHandle((HANDLE)h);
	return h;
}

/* ---- the command interpreter ------------------------------------------------------------------------------ */

static intptr_t shell(int mode, const WCHAR *cmd)
{
	const WCHAR *spec = _wgetenv(L"COMSPEC");
	WCHAR *argv[4] = { (WCHAR *)L"cmd.exe", (WCHAR *)L"/c", (WCHAR *)cmd, NULL };
	if (spec) {
		WCHAR *own = wdup(spec);
		intptr_t r = own ? spawn(mode, own, argv, NULL, FALSE) : fail(ENOMEM);
		free(own);
		if (r != -1 || (errno != ENOENT && errno != EACCES)) return r;
	}
	return spawn(mode, L"cmd.exe", argv, NULL, TRUE);
}
EXPORT int __cdecl _wsystem(const WCHAR *cmd)
{
	if (cmd) return (int)shell(P_WAIT, cmd);
	const WCHAR *spec = _wgetenv(L"COMSPEC");
	if (spec && GetFileAttributesW(spec) != INVALID_FILE_ATTRIBUTES) return 1;
	errno = ENOENT;
	return 0;
}
EXPORT int __cdecl system(const char *cmd) { if (!cmd) return _wsystem(NULL); WTMP(w, cmd); return _wsystem(w.s); }

static struct { FILE_ *f; HANDLE process; } g_pipes[64];

EXPORT FILE_ *__cdecl _wpopen(const WCHAR *cmd, const WCHAR *mode)
{
	NEED(cmd && mode, NULL);
	while (*mode == ' ') mode++;
	BOOL reads = *mode == 'r', binary = wcschr(mode, 'b') != NULL, text = wcschr(mode, 't') != NULL;
	NEED(reads || *mode == 'w', NULL);
	int fd[2], slot = -1, theirs = reads ? 1 : 0;
	/* neither end is inherited by accident; theirs goes to the child as its standard handle */
	if (_pipe(fd, 4096, O_NOINHERIT_ | (binary ? O_BINARY_ : text ? O_TEXT_ : g_fmode == O_BINARY_ ? O_BINARY_ : O_TEXT_))) return NULL;
	FILE_ *f = stream_new(fd[!theirs], reads ? S_READ : S_WRITE);
	if (f) stream_unlock(f);
	const WCHAR *spec = _wgetenv(L"COMSPEC");
	SIZE_T n = wcslen(cmd) + 16;
	WCHAR *line = malloc(n * 2), *file = spec ? wdup(spec) : NULL;
	if (f && line) {
		STARTUPINFOW si = { .cb = sizeof si, .dwFlags = STARTF_USESTDHANDLES };
		PROCESS_INFORMATION pi;
		HANDLE end = NULL, me = GetCurrentProcess();
		DuplicateHandle(me, (HANDLE)_get_osfhandle(fd[theirs]), me, &end, 0, TRUE, DUPLICATE_SAME_ACCESS);
		si.hStdInput = reads ? GetStdHandle(STD_INPUT_HANDLE) : end;
		si.hStdOutput = reads ? end : GetStdHandle(STD_OUTPUT_HANDLE);
		si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
		wcscpy(line, L"cmd.exe /c ");
		wcscpy(line + 11, cmd);
		BOOL ok = CreateProcessW(file, line, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
		if (!ok) dos_error(GetLastError());
		CloseHandle(end);
		if (ok) {
			CloseHandle(pi.hThread);
			lock(LOCK_POPEN);
			for (int i = 0; i < (int)COUNT(g_pipes) && slot < 0; i++) if (!g_pipes[i].f) { slot = i; g_pipes[i].f = f; g_pipes[i].process = pi.hProcess; }
			unlock(LOCK_POPEN);
			if (slot < 0) { CloseHandle(pi.hProcess); errno = EMFILE; }
		}
	}
	free(line);
	free(file);
	int e = errno;
	_close(fd[theirs]);
	if (slot < 0) { if (f) fclose(f); else _close(fd[!theirs]); errno = e; return NULL; }
	return f;
}
EXPORT FILE_ *__cdecl _popen(const char *cmd, const char *mode) { NEED(cmd && mode, NULL); WTMP(c, cmd); WTMP(m, mode); return _wpopen(c.s, m.s); }
EXPORT int __cdecl _pclose(FILE_ *f)
{
	HANDLE p = NULL;
	NEED(f, -1);
	lock(LOCK_POPEN);
	for (int i = 0; i < (int)COUNT(g_pipes); i++) if (g_pipes[i].f == f) { p = g_pipes[i].process; g_pipes[i].f = NULL; break; }
	unlock(LOCK_POPEN);
	if (!p) return fail(EBADF);
	fclose(f);
	int status, e = errno;
	if (_cwait(&status, (intptr_t)p, 0) == -1) return -1;
	errno = e;
	return status;
}
