/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * params.c: the process parameters: command line, directory, and the
 * environment, made from what execve gave us; and the environment functions.
 */
#include "ntdll.h"

const char *unix_env(const char *name)
{
	SIZE_T n = strlen(name);
	for (char **e = g_start ? g_start->envp : NULL; e && *e; e++) if (!strncmp(*e, name, n) && (*e)[n] == '=') return *e + n + 1;
	return NULL;
}

EXPORT const char *NTAPI RtxUnixEnv(const char *name) { return unix_env(name); }
/* Is the program one that an administrator started? root's are, and one that the user let
 * run so when it asked (winopen sets RXWIN_ADMIN): what C: holds is the user's own, so it
 * may change all of that as an administrator could. The kernel gives it nothing more. */
EXPORT BOOLEAN NTAPI RtxElevated(void)
{
	const char *s = unix_env("RXWIN_ADMIN");
	return !lx(LX_geteuid) || (s && s[0] == '1' && !s[1]);
}

/*
 * Unix variables a Windows program must not see (HOME, LD_LIBRARY_PATH...) are
 * still wanted by the ELF code of the programs it starts. They stay in the
 * Windows environment under names that begin with '=', which Windows programs
 * leave alone (it is how the shell keeps the directories of drives).
 */
#define HIDDEN L"=RX:"

/* a Windows environment block as a Unix one */
char **unix_environment(const WCHAR *w)
{
	ULONG n = 0, k = 0;
	for (const WCHAR *s = w; *s; s += wlen(s) + 1) n++;
	char **v = rx_alloc((n + 1) * sizeof *v);
	for (const WCHAR *s = w; *s; s += wlen(s) + 1) {
		const WCHAR *t = !wnicmp(s, HIDDEN, 4) ? s + 4 : s;
		if (*t == '=') continue;
		SIZE_T len = wlen(t) + 1;
		v[k] = rx_alloc(len * 3);
		utf16_to_8(t, len, v[k++], len * 3);
	}
	return v;
}

/* ---- growing string --------------------------------------------------------------------- */

struct text { WCHAR *s; SIZE_T n, max; };

static void room(struct text *t, SIZE_T more)
{
	if (t->n + more < t->max) return;
	SIZE_T max = (t->n + more) * 2 + 256;
	WCHAR *s = rx_alloc(max * 2);
	memcpy(s, t->s, t->n * 2);
	rx_free(t->s);
	t->s = s;
	t->max = max;
}

static void add(struct text *t, WCHAR c) { room(t, 1); t->s[t->n++] = c; }
static void add_utf8(struct text *t, const char *s) { SIZE_T n = strlen(s); room(t, n + 1); t->n += utf8_to_16(s, n, t->s + t->n, n + 1); }
static void add_wide(struct text *t, const WCHAR *s) { SIZE_T n = wlen(s); room(t, n); memcpy(t->s + t->n, s, n * 2); t->n += n; }

/* one argument, quoted so that CommandLineToArgvW and the C runtimes read it back unchanged */
static void add_arg(struct text *t, const char *a)
{
	WCHAR *w = rx_alloc((strlen(a) + 1) * 2);
	utf8_to_16(a, strlen(a) + 1, w, strlen(a) + 1);
	if (t->n) add(t, ' ');
	if (*w && !wcschr(w, ' ') && !wcschr(w, '\t') && !wcschr(w, '"') && !wcschr(w, '\n')) { add_wide(t, w); rx_free(w); return; }
	add(t, '"');
	ULONG slashes = 0;
	for (const WCHAR *p = w; *p; p++) {
		if (*p == '\\') slashes++;
		else { if (*p == '"') for (slashes++; slashes; slashes--) add(t, '\\'); slashes = 0; }
		add(t, *p);
	}
	while (slashes--) add(t, '\\');
	add(t, '"');
	rx_free(w);
}

/* ---- the first environment ------------------------------------------------------------------ */

static const char *const defaults[][2] = {
	{ "ALLUSERSPROFILE", "C:\\ProgramData" }, { "APPDATA", "C:\\users\\%s\\AppData\\Roaming" }, { "CommonProgramFiles", "C:\\Program Files\\Common Files" },
	{ "CommonProgramFiles(x86)", "C:\\Program Files (x86)\\Common Files" }, { "CommonProgramW6432", "C:\\Program Files\\Common Files" },
	{ "ComSpec", "C:\\windows\\system32\\cmd.exe" }, { "DriverData", "C:\\windows\\System32\\Drivers\\DriverData" }, { "HOMEDRIVE", "C:" }, { "HOMEPATH", "\\users\\%s" },
	{ "LOCALAPPDATA", "C:\\users\\%s\\AppData\\Local" }, { "OS", "Windows_NT" }, { "PATHEXT", ".COM;.EXE;.BAT;.CMD" },
	{ "PROCESSOR_ARCHITECTURE", OUR_MACHINE == IMAGE_FILE_MACHINE_I386 ? "x86" : "AMD64" }, { "PROCESSOR_LEVEL", "6" }, { "PROCESSOR_REVISION", "0001" }, { "ProgramData", "C:\\ProgramData" }, { "ProgramFiles", "C:\\Program Files" },
	{ "ProgramFiles(x86)", "C:\\Program Files (x86)" }, { "ProgramW6432", "C:\\Program Files" }, { "PUBLIC", "C:\\users\\Public" },
	{ "SystemDrive", "C:" }, { "SystemRoot", "C:\\windows" }, { "TEMP", "C:\\users\\%s\\AppData\\Local\\Temp" }, { "TMP", "C:\\users\\%s\\AppData\\Local\\Temp" },
	{ "USERNAME", "%s" }, { "USERPROFILE", "C:\\users\\%s" }, { "windir", "C:\\windows" },
};

/* variables with Unix paths or Unix meaning, which would mislead a Windows program */
static BOOL unix_only(const char *v)
{
	static const char *const names[] = { "PATH", "HOME", "SHELL", "PWD", "OLDPWD", "_", "TMPDIR", "TEMP", "TMP", "MANPATH", "INFOPATH", "MAIL", "SHLVL", "IFS",
		"USER", "LOGNAME", "PYTHONPATH", "PYTHONHOME", "PERL5LIB", "CLASSPATH", "JAVA_HOME", "PKG_CONFIG_PATH", "LUA_PATH", "LUA_CPATH", "NODE_PATH", "EDITOR", "PAGER" };
	const char *eq = strchr(v, '=');
	if (!eq || eq == v || !strncmp(v, "LD_", 3) || !strncmp(v, "BASH_FUNC_", 10)) return TRUE;
	for (ULONG i = 0; i < COUNT(names); i++) if (strlen(names[i]) == (SIZE_T)(eq - v) && !strncmp(names[i], v, eq - v)) return TRUE;
	for (ULONG i = 0; i < COUNT(defaults); i++) {
		SIZE_T n = strlen(defaults[i][0]);
		if (n != (SIZE_T)(eq - v)) continue;
		SIZE_T k = 0;
		while (k < n && toupper(v[k]) == toupper(defaults[i][0][k])) k++;
		if (k == n) return TRUE;
	}
	return FALSE;
}

static int env_cmp(const WCHAR *a, const WCHAR *b)
{
	if (*a == '=' || *b == '=') {           /* a name may begin with it; those come first */
		if (*a != *b) return *a == '=' ? -1 : 1;
		a++, b++;
	}
	for (;; a++, b++) {
		WCHAR x = *a == '=' ? 0 : upc(*a), y = *b == '=' ? 0 : upc(*b);
		if (x != y) return x - y;
		if (!x) return 0;
	}
}

static WCHAR *env_make(SIZE_T *bytes)
{
	struct text t = { 0 };
	char b[600];
	ULONG_PTR at[1024];
	ULONG n = 0;
	const char *user = unix_env("USER"), *path = unix_env("RXWIN_PATH");
	if (!user || !*user) user = "user";
	for (ULONG i = 0; i < COUNT(defaults); i++) {
		int k = rx_snprintf(b, sizeof b, "%s=", defaults[i][0]);
		rx_snprintf(b + k, sizeof b - k, defaults[i][1], user);
		at[n++] = t.n; add_utf8(&t, b); add(&t, 0);
	}
	at[n++] = t.n; add_utf8(&t, "Path="); if (path) { add_utf8(&t, path); add(&t, ';'); } add_utf8(&t, "C:\\windows\\system32;C:\\windows;C:\\windows\\System32\\Wbem"); add(&t, 0);
	rx_snprintf(b, sizeof b, "NUMBER_OF_PROCESSORS=%u", rx_peb()->NumberOfProcessors);
	at[n++] = t.n; add_utf8(&t, b); add(&t, 0);
	struct { char sys[65], node[65], rel[65], ver[65], mach[65], dom[65]; } un;
	char host[17] = "RANIX";
	if (!lx(LX_uname, &un)) { ULONG i = 0; for (; i < 15 && un.node[i] && un.node[i] != '.'; i++) host[i] = toupper(un.node[i]); if (i) host[i] = 0; }
	static const char *const hostvars[] = { "COMPUTERNAME", "USERDOMAIN", "USERDOMAIN_ROAMINGPROFILE" };
	for (ULONG i = 0; i < COUNT(hostvars); i++) { rx_snprintf(b, sizeof b, "%s=%s", hostvars[i], host); at[n++] = t.n; add_utf8(&t, b); add(&t, 0); }
	for (char **e = g_start->envp; e && *e && n < COUNT(at); e++) {
		const char *eq = strchr(*e, '=');
		if (!eq || eq == *e) continue;
		at[n++] = t.n;
		if (unix_only(*e)) add_utf8(&t, "=RX:");
		add_utf8(&t, *e); add(&t, 0);
	}
	/* sorted, as Windows keeps it */
	for (ULONG i = 1; i < n; i++) {
		ULONG_PTR v = at[i];
		ULONG k = i;
		for (; k && env_cmp(t.s + at[k - 1], t.s + v) > 0; k--) at[k] = at[k - 1];
		at[k] = v;
	}
	WCHAR *out = rx_alloc((t.n + 2) * 2), *p = out;
	for (ULONG i = 0; i < n; i++) { const WCHAR *s = t.s + at[i]; if (i && !env_cmp(s, t.s + at[i - 1])) continue; SIZE_T l = wlen(s) + 1; memcpy(p, s, l * 2); p += l; }
	*p++ = 0;
	*bytes = (p - out) * 2;
	rx_free(t.s);
	return out;
}

/* ---- parameters ---------------------------------------------------------------------------------- */

static void set(UNICODE_STRING *u, const WCHAR *s) { RtlInitUnicodeString(u, s); }

/* a child gets the block of its parent as one piece; only the environment moves, because it can grow */
static void adopt(RTL_USER_PROCESS_PARAMETERS *p)
{
	const WCHAR *e = p->Environment;
	if (!e) return;
	SIZE_T n = 0;
	while (e[n]) n += wlen(e + n) + 1;
	p->Environment = wdup(e, n + 1);
	p->EnvironmentSize = (n + 1) * 2;
}

/* the numbers of this process, not those a parent wrote into the block */
static void std_handles(RTL_USER_PROCESS_PARAMETERS *p)
{
	p->StandardInput = g_start->std_handle[0];
	p->StandardOutput = g_start->std_handle[1];
	p->StandardError = g_start->std_handle[2];
}

void params_init(void)
{
	PEB *peb = rx_peb();
	RTL_USER_PROCESS_PARAMETERS *p = peb->ProcessParameters;
	if (p) { adopt(p); std_handles(p); return; }
	p = rx_alloc(sizeof *p);
	p->MaximumLength = p->Length = sizeof *p;
	p->Flags = 1;                                   /* normalized: pointers, not offsets */
	peb->ProcessParameters = p;
	WCHAR *exe = unix_to_dos(g_start->exe_path);
	set(&p->ImagePathName, exe);
	set(&p->WindowTitle, exe);
	set(&p->DesktopInfo, L"WinSta0\\Default");
	set(&p->DllPath, L"");
	set(&p->ShellInfo, L"");
	struct text t = { 0 };
	/* argv[0]: programs that look at it expect a Windows path */
	char *exe8 = rx_alloc(wlen(exe) * 3 + 1);
	utf16_to_8(exe, wlen(exe), exe8, wlen(exe) * 3 + 1);
	add_arg(&t, exe8);
	rx_free(exe8);
	for (ULONG64 i = 1; i < g_start->argc; i++) add_arg(&t, g_start->argv[i]);
	add(&t, 0);
	set(&p->CommandLine, t.s);
	static char cwd[1024];
	if (lx(LX_getcwd, cwd, sizeof cwd) <= 0 || *cwd != '/') { cwd[0] = '/'; cwd[1] = 0; }
	WCHAR *w = unix_to_dos(cwd), *d = rx_alloc(2200);
	SIZE_T n = wlen(w);
	if (n > 1090) n = 1090;
	memcpy(d, w, n * 2);
	if (d[n - 1] != '\\') d[n++] = '\\';
	p->CurrentDirectory.DosPath = (UNICODE_STRING){ n * 2, 2200, d };
	rx_free(w);
	p->Environment = env_make(&p->EnvironmentSize);
	std_handles(p);
	p->ShowWindowFlags = SW_SHOWNORMAL;
}

/* ---- environment ------------------------------------------------------------------------------------- */

/* the entry "NAME=value" for name, or where it would be inserted */
static WCHAR *env_find(WCHAR *env, const WCHAR *name, SIZE_T n, BOOL *hit)
{
	*hit = FALSE;
	for (WCHAR *e = env; ; e += wlen(e) + 1) {
		if (!*e) return e;
		if (!wnicmp(e, name, n) && e[n] == '=') { *hit = TRUE; return e; }
	}
}

EXPORT NTSTATUS NTAPI RtlQueryEnvironmentVariable(PWSTR env, const WCHAR *name, SIZE_T n, PWSTR out, SIZE_T max, SIZE_T *len)
{
	BOOL hit, own = !env;
	NTSTATUS st = STATUS_VARIABLE_NOT_FOUND;
	if (own) { RtlAcquirePebLock(); env = rx_peb()->ProcessParameters->Environment; }
	WCHAR *e = env ? env_find(env, name, n, &hit) : NULL;
	*len = 0;
	if (e && hit) {
		e += n + 1;
		SIZE_T l = wlen(e);
		if (l < max || (l == max && out)) { memcpy(out, e, l * 2); if (l < max) out[l] = 0; *len = l; st = STATUS_SUCCESS; }
		else { *len = l + 1; st = STATUS_BUFFER_TOO_SMALL; }
	}
	if (own) RtlReleasePebLock();
	return st;
}

EXPORT NTSTATUS NTAPI RtlQueryEnvironmentVariable_U(PWSTR env, PCUNICODE_STRING name, PUNICODE_STRING v)
{
	SIZE_T n;
	NTSTATUS st = RtlQueryEnvironmentVariable(env, name->Buffer, name->Length / 2, v->Buffer, v->MaximumLength / 2, &n);
	v->Length = (st == STATUS_BUFFER_TOO_SMALL ? n - 1 : n) * 2;
	return st;
}

EXPORT NTSTATUS NTAPI RtlSetEnvironmentVar(PWSTR *penv, const WCHAR *name, SIZE_T n, const WCHAR *v, SIZE_T vn)
{
	BOOL hit;
	/* '=' may only be the first character ("=C:") */
	for (SIZE_T i = 1; i < n; i++) if (name[i] == '=') return STATUS_INVALID_PARAMETER;
	if (!n) return STATUS_INVALID_PARAMETER;
	RtlAcquirePebLock();
	WCHAR **env = penv ? penv : &rx_peb()->ProcessParameters->Environment;
	SIZE_T total = 0;
	while (*env && (*env)[total]) total += wlen(*env + total) + 1;
	total++;
	static WCHAR nothing[2];
	WCHAR *e = env_find(*env ? *env : nothing, name, n, &hit);
	SIZE_T at = *env ? e - *env : 0, old = hit ? wlen(e) + 1 : 0, more = v ? n + 1 + vn + 1 : 0;
	if (!hit && v && *env) {
		/* sorted place */
		at = 0;
		while ((*env)[at]) { WCHAR *k = *env + at; if (env_cmp(k, name) > 0 && *k != '=') break; at += wlen(k) + 1; }
	}
	if (!hit && !v) { RtlReleasePebLock(); return STATUS_VARIABLE_NOT_FOUND; }
	WCHAR *new = rx_alloc((total + more + 1) * 2);
	if (!new) { RtlReleasePebLock(); return STATUS_NO_MEMORY; }
	if (*env) memcpy(new, *env, at * 2);
	if (v) { memcpy(new + at, name, n * 2); new[at + n] = '='; memcpy(new + at + n + 1, v, vn * 2); new[at + more - 1] = 0; }
	if (*env) memcpy(new + at + more, *env + at + old, (total - at - old) * 2);
	/* somebody may still hold a pointer into the old block (GetEnvironmentStrings copies, main's envp does not) */
	WCHAR *gone = *env;
	*env = new;
	if (!penv) rx_peb()->ProcessParameters->EnvironmentSize = (total + more - old) * 2;
	RtlReleasePebLock();
	rx_free(gone);
	return STATUS_SUCCESS;
}

EXPORT NTSTATUS NTAPI RtlSetEnvironmentVariable(PWSTR *env, PCUNICODE_STRING name, PCUNICODE_STRING v)
{
	return RtlSetEnvironmentVar(env, name->Buffer, name->Length / 2, v ? v->Buffer : NULL, v ? v->Length / 2 : 0);
}

EXPORT NTSTATUS NTAPI RtlExpandEnvironmentStrings(PWSTR env, const WCHAR *s, SIZE_T n, WCHAR *out, SIZE_T max, SIZE_T *need)
{
	SIZE_T o = 0;
	BOOL own = !env;
	if (own) { RtlAcquirePebLock(); env = rx_peb()->ProcessParameters->Environment; }
#define EMIT(c) do { if (o < max) out[o] = (c); o++; } while (0)
	for (SIZE_T i = 0; i < n; ) {
		if (s[i] == '%') {
			SIZE_T e = i + 1;
			while (e < n && s[e] != '%') e++;
			if (e < n && e > i + 1) {
				BOOL hit;
				const WCHAR *v = env_find(env, s + i + 1, e - i - 1, &hit);
				if (hit) { for (v += e - i; *v; v++) EMIT(*v); i = e + 1; continue; }
			}
			/* unknown: stays as it is, up to the next % */
			EMIT(s[i]);
			for (i++; i < n && s[i] != '%'; i++) EMIT(s[i]);
			continue;
		}
		EMIT(s[i]);
		i++;
	}
	if (own) RtlReleasePebLock();
	if (o < max) out[o] = 0;
	if (need) *need = o + 1;
	return o < max ? STATUS_SUCCESS : STATUS_BUFFER_TOO_SMALL;
#undef EMIT
}

EXPORT NTSTATUS NTAPI RtlExpandEnvironmentStrings_U(PWSTR env, PCUNICODE_STRING in, PUNICODE_STRING out, PULONG need)
{
	SIZE_T n;
	NTSTATUS st = RtlExpandEnvironmentStrings(env, in->Buffer, in->Length / 2, out->Buffer, out->MaximumLength / 2, &n);
	if (NT_SUCCESS(st)) out->Length = (n - 1) * 2;
	if (need) *need = n * 2;
	return st;
}

EXPORT NTSTATUS NTAPI RtlCreateEnvironment(BOOLEAN inherit, PWSTR *out)
{
	RtlAcquirePebLock();
	const WCHAR *e = rx_peb()->ProcessParameters->Environment;
	SIZE_T n = 0;
	if (inherit) while (e[n]) n += wlen(e + n) + 1;
	*out = wdup(e, n + 1);
	(*out)[n] = 0;
	RtlReleasePebLock();
	return *out ? STATUS_SUCCESS : STATUS_NO_MEMORY;
}

EXPORT NTSTATUS NTAPI RtlDestroyEnvironment(PWSTR e) { rx_free(e); return STATUS_SUCCESS; }

EXPORT VOID NTAPI RtlSetCurrentEnvironment(PWSTR e, PWSTR *old)
{
	RtlAcquirePebLock();
	WCHAR *o = rx_peb()->ProcessParameters->Environment;
	rx_peb()->ProcessParameters->Environment = e;
	RtlReleasePebLock();
	if (old) *old = o; else rx_free(o);
}

/* ---- the block for a child process ---------------------------------------------------------------------- */

/* everything in one piece, pointers valid here; the kernel moves them for the child */
EXPORT NTSTATUS NTAPI RtlCreateProcessParametersEx(PRTL_USER_PROCESS_PARAMETERS *out, PCUNICODE_STRING image, PCUNICODE_STRING dllpath, PCUNICODE_STRING dir,
	PCUNICODE_STRING cmd, PWSTR env, PCUNICODE_STRING title, PCUNICODE_STRING desktop, PCUNICODE_STRING shell, PCUNICODE_STRING runtime, ULONG flags)
{
	static const UNICODE_STRING none = { 0, 2, (WCHAR *)L"" };
	RTL_USER_PROCESS_PARAMETERS *me = rx_peb()->ProcessParameters, *p;
	const UNICODE_STRING *in[] = { dllpath ? dllpath : &me->DllPath, image, cmd ? cmd : image, title ? title : &none, desktop ? desktop : &me->DesktopInfo, shell ? shell : &none, runtime ? runtime : &none };
	(void)flags;
	RtlAcquirePebLock();
	if (!dir) dir = &me->CurrentDirectory.DosPath;
	if (!env) env = me->Environment;
	SIZE_T e = 0, n = sizeof *p + 2200;
	while (env[e]) e += wlen(env + e) + 1;
	e++;
	for (ULONG i = 0; i < COUNT(in); i++) n += UP(in[i]->Length + 2, 8);
	n += e * 2;
	p = rx_alloc(n);
	if (p) {
		BYTE *at = (BYTE *)(p + 1);
		p->MaximumLength = p->Length = n;
		p->Flags = 1;
		p->ShowWindowFlags = SW_SHOWNORMAL;
		SIZE_T l = dir->Length < 2190 ? dir->Length : 2190;
		p->CurrentDirectory.DosPath = (UNICODE_STRING){ l, 2200, (WCHAR *)at };
		memcpy(at, dir->Buffer, l);
		if (l && *(WCHAR *)(at + l - 2) != '\\') { *(WCHAR *)(at + l) = '\\'; p->CurrentDirectory.DosPath.Length += 2; }
		at += 2200;
		UNICODE_STRING *to[] = { &p->DllPath, &p->ImagePathName, &p->CommandLine, &p->WindowTitle, &p->DesktopInfo, &p->ShellInfo, &p->RuntimeData };
		for (ULONG i = 0; i < COUNT(in); i++) {
			*to[i] = (UNICODE_STRING){ in[i]->Length, in[i]->Length + 2, (WCHAR *)at };
			memcpy(at, in[i]->Buffer, in[i]->Length);
			at += UP(in[i]->Length + 2, 8);
		}
		memcpy(at, env, e * 2);
		p->Environment = (WCHAR *)at;
		p->EnvironmentSize = e * 2;
	}
	RtlReleasePebLock();
	*out = p;
	return p ? STATUS_SUCCESS : STATUS_NO_MEMORY;
}

EXPORT NTSTATUS NTAPI RtlDestroyProcessParameters(PRTL_USER_PROCESS_PARAMETERS p) { rx_free(p); return STATUS_SUCCESS; }
EXPORT PRTL_USER_PROCESS_PARAMETERS NTAPI RtlNormalizeProcessParams(PRTL_USER_PROCESS_PARAMETERS p) { return p; }
