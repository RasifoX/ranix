/* SPDX-License-Identifier: EUPL-1.2 */
/* startup.c: arguments, environment, the way out, signals, bad parameters */
#include "crt.h"

int g_fmode = O_TEXT_, g_commode, g_app;
int g_argc;
char **g_argv, **g_env;
WCHAR **g_wargv, **g_wenv;
char *g_cmdln, *g_pgm;
WCHAR *g_wcmdln, *g_wpgm;
char **g_env0;                  /* as it was at the start, for main() */
WCHAR **g_wenv0;

static BOOL is_gap(WCHAR c) { return c == ' ' || c == '\t'; }

/* ---- the command line: the rules of the documentation ("Parsing C command-line arguments") ---- */

/* one argument to out (or only counted); *star: a wildcard outside of quotes */
static const WCHAR *one_arg(const WCHAR *s, BOOL program, WCHAR *out, SIZE_T *n, BOOL *star)
{
	BOOL quoted = FALSE;
	*n = 0;
	*star = FALSE;
	for (; *s && (quoted || !is_gap(*s)); s++) {
		if (program) {                  /* a file name: quotes only group */
			if (*s == '"') quoted = !quoted;
			else { if (out) out[*n] = *s; ++*n; }
			continue;
		}
		SIZE_T back = 0;
		while (s[back] == '\\') back++;
		if (s[back] == '"') {
			for (SIZE_T i = 0; i < back / 2; i++) { if (out) out[*n] = '\\'; ++*n; }
			s += back;
			if (!(back & 1)) {
				if (!quoted || s[1] != '"') { quoted = !quoted; continue; }
				s++;            /* "" inside quotes is one quote */
			}
		} else if (back) {
			for (SIZE_T i = 0; i < back; i++) { if (out) out[*n] = '\\'; ++*n; }
			s += back - 1;
			continue;
		}
		if ((*s == '*' || *s == '?') && !quoted) *star = TRUE;
		if (out) out[*n] = *s;
		++*n;
	}
	if (out) out[*n] = 0;
	return s;
}

struct args { WCHAR **v; int n, room; };
static BOOL arg_add(struct args *a, WCHAR *s)
{
	if (a->n + 1 >= a->room) {
		WCHAR **v = realloc(a->v, (a->room = a->room * 2 + 16) * sizeof *v);
		if (!v) return FALSE;
		a->v = v;
	}
	a->v[a->n++] = s;
	a->v[a->n] = NULL;
	return s != NULL;
}

/* a pattern becomes the names it fits, or stays as it is when there are none */
static void arg_expand(struct args *a, WCHAR *pat)
{
	WIN32_FIND_DATAW d;
	WCHAR *name = pat;
	int before = a->n;
	for (WCHAR *p = pat; *p; p++) if (*p == '\\' || *p == '/' || *p == ':') name = p + 1;
	HANDLE h = FindFirstFileW(pat, &d);
	if (h != INVALID_HANDLE_VALUE) {
		SIZE_T dir = name - pat;
		do {
			if (!wcscmp(d.cFileName, L".") || !wcscmp(d.cFileName, L"..")) continue;
			WCHAR *s = malloc((dir + wcslen(d.cFileName) + 1) * sizeof(WCHAR));
			if (!s) break;
			memcpy(s, pat, dir * sizeof(WCHAR));
			wcscpy(s + dir, d.cFileName);
			arg_add(a, s);
		} while (FindNextFileW(h, &d));
		FindClose(h);
	}
	if (a->n == before) arg_add(a, pat);
	else free(pat);
}

static void args_make(int mode)
{
	const WCHAR *s = GetCommandLineW();
	struct args a = { NULL, 0, 0 };
	if (g_wargv) return;
	for (BOOL program = TRUE; program || *s; program = FALSE) {
		SIZE_T n;
		BOOL star;
		const WCHAR *end = one_arg(s, program, NULL, &n, &star);
		WCHAR *out = malloc((n + 1) * sizeof(WCHAR));
		if (!out) return;
		one_arg(s, program, out, &n, &star);
		if (star && mode == 2) arg_expand(&a, out);
		else arg_add(&a, out);
		for (s = end; is_gap(*s); s++) ;
	}
	g_wargv = a.v;
	g_argc = a.n;
}

static void args_narrow(void)
{
	if (g_argv || !g_wargv) return;
	char **v = calloc(g_argc + 1, sizeof *v);
	for (int i = 0; v && i < g_argc; i++) v[i] = narrow(g_wargv[i]);
	g_argv = v;
}

/* mode: 0 none, 1 as they are, 2 with wildcards expanded */
EXPORT int __cdecl _configure_wide_argv(int mode) { if (mode) args_make(mode); return 0; }
EXPORT int __cdecl _configure_narrow_argv(int mode) { if (mode) { args_make(mode); args_narrow(); } return 0; }
EXPORT int *__cdecl __p___argc(void) { return &g_argc; }
EXPORT char ***__cdecl __p___argv(void) { return &g_argv; }
EXPORT WCHAR ***__cdecl __p___wargv(void) { return &g_wargv; }
EXPORT char **__cdecl __p__acmdln(void) { return &g_cmdln; }
EXPORT WCHAR **__cdecl __p__wcmdln(void) { return &g_wcmdln; }
EXPORT char **__cdecl __p__pgmptr(void) { return &g_pgm; }
EXPORT WCHAR **__cdecl __p__wpgmptr(void) { return &g_wpgm; }
EXPORT int __cdecl _get_pgmptr(char **p) { NEED(p, EINVAL); *p = g_pgm; return 0; }
EXPORT int __cdecl _get_wpgmptr(WCHAR **p) { NEED(p, EINVAL); *p = g_wpgm; return 0; }

/* what WinMain gets: the command line behind the program's name */
EXPORT WCHAR *__cdecl _get_wide_winmain_command_line(void)
{
	SIZE_T n;
	BOOL star;
	const WCHAR *s = one_arg(g_wcmdln, TRUE, NULL, &n, &star);
	while (is_gap(*s)) s++;
	return (WCHAR *)s;
}
EXPORT char *__cdecl _get_narrow_winmain_command_line(void)
{
	const char *s = g_cmdln;
	for (BOOL q = FALSE; *s && (q || (*s != ' ' && *s != '\t')); s++) if (*s == '"') q = !q;
	while (*s == ' ' || *s == '\t') s++;
	return (char *)s;
}

/* ---- environment: a table in each width, made when it is asked for, and the process's own block ---- */

static int env_count(void *const *v) { int n = 0; while (v && v[n]) n++; return n; }

static void env_make(BOOL wide)
{
	if (wide ? (void *)g_wenv : (void *)g_env) return;
	WCHAR *block = GetEnvironmentStringsW(), *p;
	int n = 0;
	for (p = block; *p; p += wcslen(p) + 1) n++;
	void **v = calloc(n + 1, sizeof *v);
	if (!v) return;
	n = 0;
	/* "=C:=C:\dir" and the like are not for programs */
	for (p = block; *p; p += wcslen(p) + 1) if (*p != '=') v[n++] = wide ? (void *)wdup(p) : (void *)narrow(p);
	FreeEnvironmentStringsW(block);
	if (wide) g_wenv = g_wenv0 = (WCHAR **)v; else g_env = g_env0 = (char **)v;
}

/* the entry NAME=..., -1 when there is none */
INLINE int env_at(void *const *v, const void *name, SIZE_T n, BOOL w)
{
	for (int i = 0; v && v[i]; i++)
		if ((w ? _wcsnicmp(v[i], name, n) : _strnicmp(v[i], name, n)) == 0 && chr_at(v[i], n, w) == '=') return i;
	return -1;
}

static int env_change(void ***table, const void *name, SIZE_T n, void *entry, BOOL w)
{
	void **v = *table;
	int i = w ? env_at(v, name, n, TRUE) : env_at(v, name, n, FALSE), count = env_count(v);
	if (i >= 0 && entry) { v[i] = entry; return 0; }        /* the old text stays: getenv may have given it out */
	if (i >= 0) { for (; v[i]; i++) v[i] = v[i + 1]; return 0; }
	if (!entry) return 0;
	void **m = calloc(count + 2, sizeof *m);
	if (!m) return ENOMEM;
	memcpy(m, v, count * sizeof *m);
	m[count] = entry;
	*table = m;
	return 0;
}

/* value NULL or empty: the variable goes */
int env_put(const WCHAR *name, SIZE_T n, const WCHAR *value)
{
	WCHAR *full = malloc((n + 2 + (value ? wcslen(value) : 0)) * sizeof(WCHAR));
	int e = 0;
	if (!full) return ENOMEM;
	if (value && !*value) value = NULL;
	memcpy(full, name, n * sizeof(WCHAR));
	full[n] = 0;
	lock(LOCK_ENV);
	SetEnvironmentVariableW(full, value);
	env_make(FALSE);
	full[n] = '=';
	wcscpy(full + n + 1, value ? value : L"");
	char *text = narrow(full);
	char *eq = text ? strchr(text + 1, '=') : NULL;
	if (eq) e = env_change((void ***)&g_env, text, eq - text, value ? text : NULL, FALSE);
	if (!value) free(text);
	if (!e && g_wenv) e = env_change((void ***)&g_wenv, name, n, value ? full : NULL, TRUE);
	if (!value || !g_wenv) free(full);
	unlock(LOCK_ENV);
	return e;
}

EXPORT char *__cdecl getenv(const char *name)
{
	NEED(name, NULL);
	lock(LOCK_ENV);
	env_make(FALSE);
	SIZE_T n = strlen(name);
	int i = env_at((void **)g_env, name, n, FALSE);
	char *r = i < 0 ? NULL : g_env[i] + n + 1;
	unlock(LOCK_ENV);
	return r;
}
EXPORT WCHAR *__cdecl _wgetenv(const WCHAR *name)
{
	NEED(name, NULL);
	lock(LOCK_ENV);
	env_make(TRUE);
	SIZE_T n = wcslen(name);
	int i = env_at((void **)g_wenv, name, n, TRUE);
	WCHAR *r = i < 0 ? NULL : g_wenv[i] + n + 1;
	unlock(LOCK_ENV);
	return r;
}
EXPORT int __cdecl getenv_s(SIZE_T *need, char *out, SIZE_T max, const char *name)
{
	NEED(need && (out || !max), EINVAL);
	const char *v = getenv(name);
	*need = v ? strlen(v) + 1 : 0;
	if (max) *out = 0;
	if (!v || !max) return 0;
	if (*need > max) return ERANGE;
	strcpy(out, v);
	return 0;
}
EXPORT int __cdecl _wgetenv_s(SIZE_T *need, WCHAR *out, SIZE_T max, const WCHAR *name)
{
	NEED(need && (out || !max), EINVAL);
	const WCHAR *v = _wgetenv(name);
	*need = v ? wcslen(v) + 1 : 0;
	if (max) *out = 0;
	if (!v || !max) return 0;
	if (*need > max) return ERANGE;
	wcscpy(out, v);
	return 0;
}
EXPORT int __cdecl _dupenv_s(char **out, SIZE_T *n, const char *name)
{
	NEED(out, EINVAL);
	const char *v = getenv(name);
	*out = v ? cdup(v) : NULL;
	if (n) *n = *out ? strlen(*out) + 1 : 0;
	return v && !*out ? ENOMEM : 0;
}
EXPORT int __cdecl _wdupenv_s(WCHAR **out, SIZE_T *n, const WCHAR *name)
{
	NEED(out, EINVAL);
	const WCHAR *v = _wgetenv(name);
	*out = v ? wdup(v) : NULL;
	if (n) *n = *out ? wcslen(*out) + 1 : 0;
	return v && !*out ? ENOMEM : 0;
}
EXPORT int __cdecl _wputenv(const WCHAR *s)
{
	NEED(s, -1);
	const WCHAR *eq = wcschr(s, '=');
	if (!eq || eq == s) return fail(EINVAL);
	int e = env_put(s, eq - s, eq + 1);
	return e ? fail(e) : 0;
}
EXPORT int __cdecl _putenv(const char *s) { NEED(s, -1); WTMP(w, s); return _wputenv(w.s); }
EXPORT int __cdecl _wputenv_s(const WCHAR *name, const WCHAR *v) { NEED(name && v && *name && !wcschr(name, '='), EINVAL); return env_put(name, wcslen(name), v); }
EXPORT int __cdecl _putenv_s(const char *name, const char *v) { NEED(name && v, EINVAL); WTMP(a, name); WTMP(b, v); return _wputenv_s(a.s, b.s); }

EXPORT int __cdecl _initialize_narrow_environment(void) { lock(LOCK_ENV); env_make(FALSE); unlock(LOCK_ENV); return 0; }
EXPORT int __cdecl _initialize_wide_environment(void) { lock(LOCK_ENV); env_make(TRUE); unlock(LOCK_ENV); return 0; }
EXPORT char **__cdecl _get_initial_narrow_environment(void) { _initialize_narrow_environment(); return g_env0; }
EXPORT WCHAR **__cdecl _get_initial_wide_environment(void) { _initialize_wide_environment(); return g_wenv0; }
EXPORT char ***__cdecl __p__environ(void) { _initialize_narrow_environment(); return &g_env; }
EXPORT WCHAR ***__cdecl __p__wenviron(void) { _initialize_wide_environment(); return &g_wenv; }
EXPORT int __cdecl _get_environ(char ***e) { NEED(e, EINVAL); *e = *__p__environ(); return 0; }
EXPORT int __cdecl _get_wenviron(WCHAR ***e) { NEED(e, EINVAL); *e = *__p__wenviron(); return 0; }

/* the start of msvcrt programs asks for all of it in one call */
EXPORT int __cdecl __getmainargs(int *argc, char ***argv, char ***envp, int expand, int *newmode)
{
	args_make(expand ? 2 : 1);
	args_narrow();
	if (newmode) _set_new_mode(*newmode);
	*argc = g_argc;
	*argv = g_argv;
	*envp = _get_initial_narrow_environment();
	return 0;
}
EXPORT int __cdecl __wgetmainargs(int *argc, WCHAR ***argv, WCHAR ***envp, int expand, int *newmode)
{
	args_make(expand ? 2 : 1);
	if (newmode) _set_new_mode(*newmode);
	*argc = g_argc;
	*argv = g_wargv;
	*envp = _get_initial_wide_environment();
	return 0;
}

/* ---- the way in and out ----------------------------------------------------------------------------- */

EXPORT void __cdecl _initterm(vfn *p, vfn *end) { for (; p < end; p++) if (*p) (*p)(); }
EXPORT int __cdecl _initterm_e(ifn *p, ifn *end)
{
	for (; p < end; p++) if (*p) { int r = (*p)(); if (r) return r; }
	return 0;
}

/* a list of functions to call, last one first. DLLs and programs own such tables too */
struct onexit { vfn *first, *last, *end; };
static struct onexit g_atexit, g_atquick;
static void (NTAPI *g_tls_exit)(void *, DWORD, void *);

EXPORT int __cdecl _initialize_onexit_table(struct onexit *t) { if (!t) return -1; if (t->first == t->end) t->first = t->last = t->end = NULL; return 0; }
EXPORT int __cdecl _register_onexit_function(struct onexit *t, ifn f)
{
	int r = 0;
	if (!t) return -1;
	lock(LOCK_EXIT);
	if (t->last == t->end) {
		SIZE_T n = t->end - t->first, more = n < 32 ? 32 : n;
		vfn *v = realloc(t->first, (n + more) * sizeof *v);
		if (v) { t->first = v; t->last = v + n; t->end = v + n + more; } else r = -1;
	}
	if (!r) *t->last++ = (vfn)f;
	unlock(LOCK_EXIT);
	return r;
}
EXPORT int __cdecl _execute_onexit_table(struct onexit *t)
{
	if (!t) return -1;
	/* one at a time: a function may add others, or call exit itself */
	for (;;) {
		vfn f = NULL;
		lock(LOCK_EXIT);
		BOOL more = t->last > t->first;
		if (more) f = *--t->last;
		else { free(t->first); t->first = t->last = t->end = NULL; }
		unlock(LOCK_EXIT);
		if (!more) return 0;
		if (f) f();
	}
}
EXPORT int __cdecl _crt_atexit(ifn f) { return _register_onexit_function(&g_atexit, f); }
EXPORT int __cdecl _crt_at_quick_exit(ifn f) { return _register_onexit_function(&g_atquick, f); }
EXPORT ifn __cdecl _onexit(ifn f) { return _crt_atexit(f) ? NULL : f; }
EXPORT int __cdecl atexit(vfn f) { return _crt_atexit((ifn)f); }
EXPORT ifn __cdecl __dllonexit(ifn f, vfn **first, vfn **last)
{
	/* this form knows no end of the room: it is always filled up to a power of two */
	SIZE_T n = *last - *first;
	lock(LOCK_EXIT);
	if (!n || !(n & (n - 1))) {
		vfn *v = realloc(*first, (n ? n * 2 : 1) * sizeof *v);
		if (!v) { unlock(LOCK_EXIT); return NULL; }
		*first = v;
	}
	(*first)[n] = (vfn)f;
	*last = *first + n + 1;
	unlock(LOCK_EXIT);
	return f;
}
EXPORT void __cdecl _register_thread_local_exe_atexit_callback(void *f) { g_tls_exit = f; }

void exit_flush(void) { stdio_end(); }

EXPORT void __cdecl _cexit(void)
{
	void (NTAPI *f)(void *, DWORD, void *) = InterlockedExchangePointer((void **)&g_tls_exit, NULL);
	if (f) f(NULL, DLL_PROCESS_DETACH, NULL);       /* destructors of the thread_local objects of this thread */
	_execute_onexit_table(&g_atexit);
	_flushall();
}
EXPORT void __cdecl _c_exit(void) { _flushall(); }
EXPORT void __cdecl exit(int code) { _cexit(); ExitProcess(code); }
EXPORT void __cdecl _exit(int code) { ExitProcess(code); }
EXPORT void __cdecl quick_exit(int code) { _execute_onexit_table(&g_atquick); ExitProcess(code); }

/* ---- reports --------------------------------------------------------------------------------------------- */

static int g_err_mode;          /* _set_error_mode: 0 by the kind of program, 1 stderr, 2 a window */

EXPORT int __cdecl _set_error_mode(int m) { int o = g_err_mode; if (m == 3) return o; NEED(m >= 0 && m <= 2, -1); g_err_mode = m; return o; }

static void report(const WCHAR *text)
{
	if (g_err_mode == 2 || (!g_err_mode && g_app == 2)) {
		HMODULE u = LoadLibraryW(L"user32.dll");
		int (WINAPI *box)(HWND, LPCWSTR, LPCWSTR, UINT) = u ? (void *)GetProcAddress(u, "MessageBoxW") : NULL;
		if (box && box(NULL, text, g_wpgm, 0x12010 /* error, system modal, in front */)) return;
	}
	char *s = narrow(text);
	FILE_ *f = std_stream(2);
	stream_lock(f);
	if (s) put_bytes(s, strlen(s), f);
	stream_flush(f);
	stream_unlock(f);
	free(s);
}

void err_text(const char *fmt, ...)
{
	char b[1024];
	va_list a;
	va_start(a, fmt);
	format_narrow(b, sizeof b, NULL, PF_STANDARD | PF_DEFAULT, fmt, &g_c_locale, a);
	va_end(a);
	b[sizeof b - 1] = 0;
	WTMP(w, b);
	if (w.s) report(w.s);
}

/* the end without a way back: no handler is asked, exit code 0xC0000409 */
DECLSPEC_NORETURN static void fast_fail(unsigned code)
{
	__asm__ volatile("int $0x29" : : "c"(code));
	for (;;) TerminateProcess(GetCurrentProcess(), STATUS_STACK_BUFFER_OVERRUN);
}

static unsigned g_abort_flags = UCRT_ ? 2 : 1;          /* 1 message, 2 crash report */
EXPORT unsigned __cdecl _set_abort_behavior(unsigned f, unsigned mask) { unsigned o = g_abort_flags; g_abort_flags = (o & ~mask) | (f & mask); return o; }

static sigfn g_act[4];                                  /* SIGINT, SIGBREAK, SIGTERM, SIGABRT */
enum { A_INT, A_BREAK, A_TERM, A_ABRT };

EXPORT void __cdecl abort(void)
{
	sigfn f = g_act[A_ABRT];
	if (f && f != SIG_IGN) f(22);
	if (!UCRT_ && (g_abort_flags & 1)) err_text("\nThis application has requested the Runtime to terminate it in an unusual way.\nPlease contact the application's support team for more information.\n");
	if (g_abort_flags & 2) fast_fail(7);
	_exit(3);
}

EXPORT void __cdecl _wassert(const WCHAR *what, const WCHAR *file, unsigned line)
{
	WCHAR n[12], *p = n + 11, *t;
	*p = 0;
	do *--p = '0' + line % 10; while (line /= 10);
	if ((t = malloc((wcslen(what) + wcslen(file) + 64) * sizeof(WCHAR)))) {
		wcscpy(t, L"Assertion failed: ");
		wcscat(t, what);
		wcscat(t, L", file ");
		wcscat(t, file);
		wcscat(t, L", line ");
		wcscat(t, p);
		wcscat(t, L"\n");
		report(t);
	}
	abort();
}
EXPORT void __cdecl _assert(const char *what, const char *file, unsigned line) { WTMP(a, what); WTMP(b, file); _wassert(a.s, b.s, line); }

static const char *const rt_errors[] = {
	[8] = "not enough space for arguments", [9] = "not enough space for environment", [10] = "abort() has been called",
	[16] = "not enough space for thread data", [17] = "unexpected multithread lock error", [18] = "unexpected heap error",
	[19] = "unable to open console device", [24] = "not enough space for _onexit/atexit table", [25] = "pure virtual function call",
	[26] = "not enough space for stdio initialization", [27] = "not enough space for lowio initialization",
};
#ifdef MSVCRT
void (__cdecl *g_amsg_exit)(int) = _exit;       /* _aexit_rtn */
#endif
EXPORT void __cdecl _amsg_exit(int n)
{
	err_text("runtime error R60%02d\n- %s\n", n, (unsigned)n < COUNT(rt_errors) && rt_errors[n] ? rt_errors[n] : "unknown");
	_exit(255);
}

static vfn g_purecall;
EXPORT vfn __cdecl _set_purecall_handler(vfn f) { return InterlockedExchangePointer((void **)&g_purecall, f); }
EXPORT vfn __cdecl _get_purecall_handler(void) { return g_purecall; }
EXPORT int __cdecl _purecall(void) { if (g_purecall) g_purecall(); if (!UCRT_) _amsg_exit(25); abort(); }

/* ---- parameters nobody may pass --------------------------------------------------------------------------- */

static badparam g_bad;
EXPORT badparam __cdecl _set_invalid_parameter_handler(badparam f) { return InterlockedExchangePointer((void **)&g_bad, f); }
EXPORT badparam __cdecl _get_invalid_parameter_handler(void) { return g_bad; }
EXPORT badparam __cdecl _set_thread_local_invalid_parameter_handler(badparam f) { badparam o = ptd()->bad; ptd()->bad = f; return o; }
EXPORT badparam __cdecl _get_thread_local_invalid_parameter_handler(void) { return ptd()->bad; }
EXPORT DECLSPEC_NORETURN void __cdecl _invoke_watson(const WCHAR *a, const WCHAR *b, const WCHAR *c, unsigned d, uintptr_t e)
{
	(void)a; (void)b; (void)c; (void)d; (void)e;
	fast_fail(5);
}
EXPORT void __cdecl _invalid_parameter(const WCHAR *what, const WCHAR *fn, const WCHAR *file, unsigned line, uintptr_t r)
{
	badparam f = ptd()->bad ? ptd()->bad : g_bad;
	if (RtxTrace() & TRACE_CALLS) {
		void *at[4] = { NULL };
		RtlCaptureStackBackTrace(1, 4, at, NULL);
		RtxLog("bad parameter to a C function: %p %p %p %p", at[0], at[1], at[2], at[3]);
	}
	if (f) f(what, fn, file, line, r);
	else if (UCRT_) _invoke_watson(what, fn, file, line, r);        /* the old runtime only sets errno */
}
EXPORT void __cdecl _invalid_parameter_noinfo(void) { _invalid_parameter(NULL, NULL, NULL, 0, 0); }
EXPORT void __cdecl _invalid_parameter_noinfo_noreturn(void) { _invalid_parameter(NULL, NULL, NULL, 0, 0); _invoke_watson(NULL, NULL, NULL, 0, 0); }
void bad_param(void) { _invalid_parameter(NULL, NULL, NULL, 0, 0); }

typedef void (__cdecl *fpefn)(int, int);        /* a handler of SIGFPE gets the kind, too */

/* ---- signals ---------------------------------------------------------------------------------------------------- */

static const struct { ULONG code; BYTE sig, act; int fpe; } sigs[] = {
	{ STATUS_ACCESS_VIOLATION, 11, 2, 0 }, { STATUS_ILLEGAL_INSTRUCTION, 4, 1, 0 }, { STATUS_PRIVILEGED_INSTRUCTION, 4, 1, 0 },
	{ STATUS_FLOAT_DENORMAL_OPERAND, 8, 0, 0x82 }, { STATUS_FLOAT_DIVIDE_BY_ZERO, 8, 0, 0x83 }, { STATUS_FLOAT_INEXACT_RESULT, 8, 0, 0x86 },
	{ STATUS_FLOAT_INVALID_OPERATION, 8, 0, 0x81 }, { STATUS_FLOAT_OVERFLOW, 8, 0, 0x84 }, { STATUS_FLOAT_STACK_CHECK, 8, 0, 0x8a },
	{ STATUS_FLOAT_UNDERFLOW, 8, 0, 0x85 }, { STATUS_FLOAT_MULTIPLE_FAULTS, 8, 0, 0x8d }, { STATUS_FLOAT_MULTIPLE_TRAPS, 8, 0, 0x8e },
};

/* -1 go on where it happened, 0 not ours, 1 end the program */
int run_filter(ULONG code, EXCEPTION_POINTERS *info)
{
	struct ptd *p = ptd();
	for (ULONG i = 0; i < COUNT(sigs); i++) {
		if (sigs[i].code != code) continue;
		sigfn f = p->act[sigs[i].act];
		if (f == SIG_DFL) return EXCEPTION_CONTINUE_SEARCH;
		if (f == SIG_IGN) return EXCEPTION_CONTINUE_EXECUTION;
		if (f == (sigfn)5) { p->act[sigs[i].act] = SIG_DFL; return EXCEPTION_EXECUTE_HANDLER; }         /* SIG_DIE */
		EXCEPTION_POINTERS *old = p->info;
		int fpe = p->fpecode;
		p->info = info;
		p->act[sigs[i].act] = SIG_DFL;
		if (sigs[i].sig == 8) { p->fpecode = sigs[i].fpe; ((fpefn)(void *)f)(8, sigs[i].fpe); }
		else f(sigs[i].sig);
		p->info = old;
		p->fpecode = fpe;
		return EXCEPTION_CONTINUE_EXECUTION;
	}
	return EXCEPTION_CONTINUE_SEARCH;
}
EXPORT int __cdecl _XcptFilter(ULONG code, EXCEPTION_POINTERS *p) { return run_filter(code, p); }
EXPORT int __cdecl _seh_filter_exe(ULONG code, EXCEPTION_POINTERS *p) { return run_filter(code, p); }
/* a DLL leaves everything but C++ exceptions to the program around it */
EXPORT int __cdecl _seh_filter_dll(ULONG code, EXCEPTION_POINTERS *p) { return code == 0xe06d7363 ? run_filter(code, p) : EXCEPTION_CONTINUE_SEARCH; }
EXPORT void **__cdecl __pxcptinfoptrs(void) { return (void **)&ptd()->info; }
EXPORT int *__cdecl __fpecode(void) { return &ptd()->fpecode; }

static BOOL WINAPI on_ctrl(DWORD type)
{
	int a = type == CTRL_C_EVENT ? A_INT : A_BREAK;
	sigfn f = g_act[a];
	if (f == SIG_DFL) return FALSE;
	if (f == SIG_IGN) return TRUE;
	g_act[a] = SIG_DFL;
	f(a == A_INT ? 2 : 21);
	return TRUE;
}

static sigfn *action(int sig)
{
	switch (sig) {
	case 2: return &g_act[A_INT];
	case 21: return &g_act[A_BREAK];
	case 15: return &g_act[A_TERM];
	case 22: case 6: return &g_act[A_ABRT];
	case 8: return &ptd()->act[0];
	case 4: return &ptd()->act[1];
	case 11: return &ptd()->act[2];
	default: return NULL;
	}
}

EXPORT sigfn __cdecl signal(int sig, sigfn f)
{
	static BOOL on;
	sigfn *a = action(sig);
	if (!a || f == (sigfn)3 || f == (sigfn)4) { errno = EINVAL; return SIG_ERR; }
	if (f == (sigfn)2) return *a;                   /* SIG_GET */
	lock(LOCK_SIGNAL);
	if ((sig == 2 || sig == 21) && !on) on = SetConsoleCtrlHandler(on_ctrl, TRUE);
	sigfn old = *a;
	*a = f;
	unlock(LOCK_SIGNAL);
	return old;
}

EXPORT int __cdecl raise(int sig)
{
	sigfn *a = action(sig);
	NEED(a, -1);
	sigfn f = *a;
	if (f == SIG_IGN) return 0;
	if (f == SIG_DFL) { if (sig == 22 || sig == 6) abort(); _exit(3); }
	if (sig != 22 && sig != 6) *a = SIG_DFL;
	if (sig == 8) {
		int old = ptd()->fpecode;
		ptd()->fpecode = 0x8c;                  /* _FPE_EXPLICITGEN */
		((fpefn)(void *)f)(8, 0x8c);
		ptd()->fpecode = old;
	} else f(sig);
	return 0;
}

/* ---- small switches of the start-up code ------------------------------------------------------------------------- */

EXPORT void __cdecl _set_app_type(int t) { g_app = t; }
EXPORT void __cdecl __set_app_type(int t) { g_app = t; }
EXPORT int __cdecl _query_app_type(void) { return g_app; }
EXPORT int __cdecl _get_app_type(void) { return g_app; }
EXPORT int *__cdecl __p__fmode(void) { return &g_fmode; }
EXPORT int *__cdecl __p__commode(void) { return &g_commode; }
EXPORT int __cdecl _set_fmode(int m) { NEED(m == O_TEXT_ || m == O_BINARY_ || m == O_WTEXT_, EINVAL); g_fmode = m; return 0; }
EXPORT int __cdecl _get_fmode(int *m) { NEED(m, EINVAL); *m = g_fmode; return 0; }
EXPORT int __cdecl __lconv_init(void) { return 0; }
EXPORT void __cdecl _sleep(ULONG ms) { Sleep(ms ? ms : 1); }
EXPORT void __cdecl _beep(unsigned hz, unsigned ms) { Beep(hz, ms); }
EXPORT void __cdecl _seterrormode(int m) { SetErrorMode(m); }
EXPORT void __cdecl _crt_debugger_hook(int n) { (void)n; }
EXPORT int __cdecl _resetstkoflw(void)
{
	/* the guard page back where the stack is now: the kernel takes it from there */
	ULONG_PTR sp = (ULONG_PTR)__builtin_frame_address(0) & ~0xfffull;
	ULONG n = 0;
	MEMORY_BASIC_INFORMATION m;
	DWORD old;
	if (!VirtualQuery((void *)sp, &m, sizeof m)) return 0;
	SetThreadStackGuarantee(&n);
	char *guard = (char *)m.BaseAddress;
	if ((ULONG_PTR)guard + 0x3000 > sp) return 0;
	return VirtualProtect(guard + 0x1000, 0x1000 + ((n + 0xfff) & ~0xfffu), PAGE_READWRITE | PAGE_GUARD, &old);
}

void startup_init(void)
{
	static WCHAR name[MAX_PATH * 2];
	g_wcmdln = GetCommandLineW();
	g_cmdln = GetCommandLineA();
	GetModuleFileNameW(NULL, name, COUNT(name));
	g_wpgm = name;
	g_pgm = narrow(name);
}
