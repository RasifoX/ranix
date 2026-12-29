/* SPDX-License-Identifier: EUPL-1.2 */
/* module.c: DLLs, resources, message texts */
#include "k32.h"
#include "messages.h"

/* ---- loading ------------------------------------------------------------------------- */

/* a file mapped flat, for its resources only: the handle has the low bit set */
static HMODULE load_data(const WCHAR *name, DWORD flags)
{
	WCHAR full[MAX_PATH * 4];
	HMODULE have;
	/* one that is loaded serves as well; FreeLibrary will give it back */
	if (GetModuleHandleExW(0, name, &have)) return have;
	const WCHAR *b = wcsrchr(name, '\\');
	const WCHAR *ext = wcschr(b ? b : name, '.') ? NULL : L".dll";
	if (!SearchPathW(NULL, name, ext, COUNT(full), full, NULL)) { set_error(ERROR_MOD_NOT_FOUND); return NULL; }
	HANDLE f = CreateFileW(full, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE | (flags & LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE ? 0 : FILE_SHARE_WRITE), NULL, OPEN_EXISTING, 0, NULL);
	if (f == INVALID_HANDLE_VALUE) return NULL;
	HANDLE m = CreateFileMappingW(f, NULL, PAGE_READONLY, 0, 0, NULL);
	CloseHandle(f);
	if (!m) return NULL;
	void *p = MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0);
	CloseHandle(m);
	if (!p) return NULL;
	if (!RtlImageNtHeader(p)) { UnmapViewOfFile(p); set_error(ERROR_BAD_EXE_FORMAT); return NULL; }
	return (HMODULE)((ULONG_PTR)p | 1);
}

EXPORT HMODULE WINAPI LoadLibraryExW(LPCWSTR name, HANDLE file, DWORD flags)
{
	HANDLE h;
	WCHAR t[MAX_PATH * 4];
	if (file || !name) { set_error(ERROR_INVALID_PARAMETER); return NULL; }
	SIZE_T n = wcslen(name);
	while (n && name[n - 1] == ' ') n--;
	if (!n || n >= COUNT(t)) { set_error(n ? ERROR_FILENAME_EXCED_RANGE : ERROR_INVALID_PARAMETER); return NULL; }
	memcpy(t, name, n * 2);
	t[n] = 0;
	if (flags & (LOAD_LIBRARY_AS_DATAFILE | LOAD_LIBRARY_AS_DATAFILE_EXCLUSIVE | LOAD_LIBRARY_AS_IMAGE_RESOURCE)) return load_data(t, flags);
	NTSTATUS st = RtxLoadDll(t, flags, &h);
	if (NT_SUCCESS(st)) return h;
	set_error(st == STATUS_DLL_NOT_FOUND ? ERROR_MOD_NOT_FOUND : RtlNtStatusToDosError(st));
	return NULL;
}
EXPORT HMODULE WINAPI LoadLibraryW(LPCWSTR name) { return LoadLibraryExW(name, NULL, 0); }
EXPORT HMODULE WINAPI LoadLibraryA(LPCSTR name) { WTMP(w, name); return LoadLibraryExW(w.s, NULL, 0); }
EXPORT HMODULE WINAPI LoadLibraryExA(LPCSTR name, HANDLE file, DWORD flags) { WTMP(w, name); return LoadLibraryExW(w.s, file, flags); }
EXPORT HMODULE WINAPI LoadPackagedLibrary(LPCWSTR name, DWORD r) { (void)name; (void)r; set_error(APPMODEL_ERROR_NO_PACKAGE); return NULL; }

EXPORT WINBOOL WINAPI FreeLibrary(HMODULE h)
{
	if ((ULONG_PTR)h & 3) return UnmapViewOfFile((void *)((ULONG_PTR)h & ~3ull));
	NTSTATUS st = LdrUnloadDll(h);
	return st == STATUS_DLL_NOT_FOUND ? fail(ERROR_MOD_NOT_FOUND) : good(st);
}
EXPORT VOID WINAPI FreeLibraryAndExitThread(HMODULE h, DWORD code) { FreeLibrary(h); ExitThread(code); }
EXPORT WINBOOL WINAPI DisableThreadLibraryCalls(HMODULE h) { return good(LdrDisableThreadCalloutsForDll(h)); }

EXPORT FARPROC WINAPI GetProcAddress(HMODULE h, LPCSTR name)
{
	void *p = NULL;
	NTSTATUS st;
	if (!h) h = rx_peb()->ImageBaseAddress;
	if ((ULONG_PTR)name >> 16) {
		SIZE_T n = strlen(name);
		ANSI_STRING s = { n, n + 1, (char *)name };
		st = LdrGetProcedureAddress(h, &s, 0, &p);
	} else st = LdrGetProcedureAddress(h, NULL, (ULONG)(ULONG_PTR)name, &p);
	if (NT_SUCCESS(st)) return (FARPROC)p;
	set_error(st == STATUS_DLL_NOT_FOUND ? ERROR_MOD_NOT_FOUND : ERROR_PROC_NOT_FOUND);
	return NULL;
}

EXPORT WINBOOL WINAPI GetModuleHandleExW(DWORD flags, LPCWSTR name, HMODULE *out)
{
	*out = NULL;
	if (!name) { *out = rx_peb()->ImageBaseAddress; return TRUE; }
	if (flags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS) {
		LDR_DATA_TABLE_ENTRY *e;
		if (!NT_SUCCESS(LdrFindEntryForAddress((void *)name, &e))) return fail(ERROR_MOD_NOT_FOUND);
		*out = e->DllBase;
		if (flags & GET_MODULE_HANDLE_EX_FLAG_PIN) LdrAddRefDll(1, *out);
		else if (!(flags & GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT)) LdrAddRefDll(0, *out);
		return TRUE;
	}
	UNICODE_STRING u;
	RtlInitUnicodeString(&u, name);
	NTSTATUS st = LdrGetDllHandleEx(flags & GET_MODULE_HANDLE_EX_FLAG_PIN ? 2 : flags & GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT ? 1 : 0, NULL, NULL, &u, (HANDLE *)out);
	return NT_SUCCESS(st) ? TRUE : fail(ERROR_MOD_NOT_FOUND);
}
EXPORT WINBOOL WINAPI GetModuleHandleExA(DWORD flags, LPCSTR name, HMODULE *out)
{
	if (!name || (flags & GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS)) return GetModuleHandleExW(flags, (LPCWSTR)name, out);
	WTMP(w, name);
	return GetModuleHandleExW(flags, w.s, out);
}
EXPORT HMODULE WINAPI GetModuleHandleW(LPCWSTR name) { HMODULE h; return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, name, &h) ? h : NULL; }
EXPORT HMODULE WINAPI GetModuleHandleA(LPCSTR name) { HMODULE h; return GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, name, &h) ? h : NULL; }

EXPORT DWORD WINAPI GetModuleFileNameW(HMODULE h, LPWSTR out, DWORD max)
{
	LDR_DATA_TABLE_ENTRY *e;
	if (!h) h = rx_peb()->ImageBaseAddress;
	if (!NT_SUCCESS(LdrFindEntryForAddress(h, &e)) || e->DllBase != h) { set_error(ERROR_MOD_NOT_FOUND); return 0; }
	DWORD n = e->FullDllName.Length / 2;
	set_error(0);
	if (!max) { set_error(ERROR_INSUFFICIENT_BUFFER); return 0; }
	if (n >= max) { memcpy(out, e->FullDllName.Buffer, max * 2); out[max - 1] = 0; set_error(ERROR_INSUFFICIENT_BUFFER); return max; }
	memcpy(out, e->FullDllName.Buffer, n * 2 + 2);
	return n;
}
EXPORT DWORD WINAPI GetModuleFileNameA(HMODULE h, LPSTR out, DWORD max)
{
	WCHAR w[2048];
	DWORD n = GetModuleFileNameW(h, w, COUNT(w));
	if (!n || !max) return 0;
	SIZE_T k = RtxFromWide(0, w, n, NULL, 0, NULL, FALSE, NULL);
	if (k >= max) { char *t = mem_get(k + 1); RtxFromWide(0, w, n, t, k, NULL, FALSE, NULL); memcpy(out, t, max - 1); out[max - 1] = 0; mem_put(t); set_error(ERROR_INSUFFICIENT_BUFFER); return max; }
	RtxFromWide(0, w, n, out, k, NULL, FALSE, NULL);
	out[k] = 0;
	return k;
}

/* ---- where DLLs are looked for ------------------------------------------------------------ */

EXPORT WINBOOL WINAPI SetDllDirectoryW(LPCWSTR s) { UNICODE_STRING u; RtlInitUnicodeString(&u, s); return good(LdrSetDllDirectory(s ? &u : NULL)); }
EXPORT WINBOOL WINAPI SetDllDirectoryA(LPCSTR s) { WTMP(w, s); return SetDllDirectoryW(w.s); }
EXPORT DWORD WINAPI GetDllDirectoryW(DWORD max, LPWSTR out)
{
	UNICODE_STRING u = { 0, max > 32767 ? 65534 : max * 2, out };
	NTSTATUS st = LdrGetDllDirectory(&u);
	return u.Length / 2 + (NT_SUCCESS(st) ? 0 : 0);
}
EXPORT DLL_DIRECTORY_COOKIE WINAPI AddDllDirectory(PCWSTR s) { UNICODE_STRING u; void *c; RtlInitUnicodeString(&u, s); return good(LdrAddDllDirectory(&u, &c)) ? c : NULL; }
EXPORT WINBOOL WINAPI RemoveDllDirectory(DLL_DIRECTORY_COOKIE c) { return good(LdrRemoveDllDirectory(c)); }
EXPORT WINBOOL WINAPI SetDefaultDllDirectories(DWORD flags) { (void)flags; return TRUE; }
EXPORT WINBOOL WINAPI SetSearchPathMode(DWORD flags) { (void)flags; return TRUE; }

/* ---- psapi: the modules of this process ------------------------------------------------------- */

EXPORT WINBOOL WINAPI K32EnumProcessModules(HANDLE p, HMODULE *h, DWORD bytes, LPDWORD need)
{
	if (GetProcessId(p) != GetCurrentProcessId()) return fail(ERROR_PARTIAL_COPY);
	*need = RtxModules((void **)h, bytes / sizeof *h) * sizeof *h;
	return TRUE;
}
EXPORT WINBOOL WINAPI K32EnumProcessModulesEx(HANDLE p, HMODULE *h, DWORD bytes, LPDWORD need, DWORD filter) { (void)filter; return K32EnumProcessModules(p, h, bytes, need); }
EXPORT DWORD WINAPI K32GetModuleFileNameExW(HANDLE p, HMODULE h, LPWSTR out, DWORD max)
{
	if (GetProcessId(p) != GetCurrentProcessId()) { DWORD n = max; return QueryFullProcessImageNameW(p, 0, out, &n) ? n : 0; }
	return GetModuleFileNameW(h, out, max);
}
EXPORT DWORD WINAPI K32GetModuleFileNameExA(HANDLE p, HMODULE h, LPSTR out, DWORD max) { WCHAR w[2048]; DWORD n = K32GetModuleFileNameExW(p, h, w, COUNT(w)); return n ? to_ansi(w, n, out, max) : 0; }
/* The file behind an address, by the name of its volume: a program puts the drive's letter there with QueryDosDevice */
EXPORT DWORD WINAPI K32GetMappedFileNameW(HANDLE p, LPVOID at, LPWSTR out, DWORD max)
{
	MEMORY_BASIC_INFORMATION m;
	BYTE buf[2200 * 2];
	WCHAR *s = (WCHAR *)buf, dev[64];
	DWORD n = 0;
	if (GetProcessId(p) != GetCurrentProcessId()) { set_error(ERROR_NOT_SUPPORTED); return 0; }
	if (!VirtualQuery(at, &m, sizeof m) || m.State == MEM_FREE) { set_error(ERROR_UNEXP_NET_ERR); return 0; }
	if (m.Type == MEM_IMAGE) {
		n = GetModuleFileNameW(m.AllocationBase, s + 40, COUNT(buf) / 2 - 41);
		WCHAR drive[] = { s[40], ':', 0 };
		if (!n || n < 3 || s[41] != ':' || !QueryDosDeviceW(drive, dev, COUNT(dev))) { set_error(ERROR_FILE_INVALID); return 0; }
		DWORD d = (DWORD)wcslen(dev);
		memmove(s + d, s + 42, (n - 2) * 2);
		memcpy(s, dev, d * 2);
		n += d - 2;
	}
#ifdef _WIN64
	else if (m.Type == MEM_MAPPED) {
		SIZE_T need;
		if (!good(NtQueryVirtualMemory(p, at, MemoryMappedFilenameInformation, buf, sizeof buf, &need))) return 0;
		s = ((UNICODE_STRING *)buf)->Buffer;
		n = ((UNICODE_STRING *)buf)->Length / 2;
	}
#endif
	if (!n) { set_error(ERROR_FILE_INVALID); return 0; }
	if (!max) { set_error(ERROR_INSUFFICIENT_BUFFER); return 0; }
	if (n >= max) { n = max - 1; set_error(ERROR_INSUFFICIENT_BUFFER); }
	memcpy(out, s, n * 2);
	out[n] = 0;
	return n;
}
EXPORT DWORD WINAPI K32GetMappedFileNameA(HANDLE p, LPVOID at, LPSTR out, DWORD max) { WCHAR w[2200]; DWORD n = K32GetMappedFileNameW(p, at, w, COUNT(w)); return n ? to_ansi(w, n, out, max) : 0; }
EXPORT DWORD WINAPI K32GetModuleBaseNameW(HANDLE p, HMODULE h, LPWSTR out, DWORD max)
{
	WCHAR w[2048], *b;
	if (!K32GetModuleFileNameExW(p, h, w, COUNT(w)) || !max) return 0;
	b = wcsrchr(w, '\\');
	b = b ? b + 1 : w;
	DWORD n = wcslen(b);
	if (n >= max) n = max - 1;
	memcpy(out, b, n * 2);
	out[n] = 0;
	return n;
}
EXPORT DWORD WINAPI K32GetModuleBaseNameA(HANDLE p, HMODULE h, LPSTR out, DWORD max) { WCHAR w[1024]; DWORD n = K32GetModuleBaseNameW(p, h, w, COUNT(w)); return n ? to_ansi(w, n, out, max) : 0; }
typedef struct { LPVOID base; DWORD size; LPVOID entry; } MODINFO;
EXPORT WINBOOL WINAPI K32GetModuleInformation(HANDLE p, HMODULE h, MODINFO *i, DWORD n)
{
	LDR_DATA_TABLE_ENTRY *e;
	(void)p;
	if (n < sizeof *i) return fail(ERROR_INSUFFICIENT_BUFFER);
	if (!h) h = rx_peb()->ImageBaseAddress;
	if (!NT_SUCCESS(LdrFindEntryForAddress(h, &e))) return fail(ERROR_INVALID_HANDLE);
	*i = (MODINFO){ e->DllBase, e->SizeOfImage, e->EntryPoint };
	return TRUE;
}

/* ---- resources --------------------------------------------------------------------------------- */

static void *mod(HMODULE h) { return h ? (void *)h : rx_peb()->ImageBaseAddress; }

/* "#123" is number 123 */
static ULONG_PTR res_id(LPCWSTR s)
{
	if (!((ULONG_PTR)s >> 16) || *s != '#') return (ULONG_PTR)s;
	ULONG n = 0;
	for (s++; *s >= '0' && *s <= '9'; s++) n = n * 10 + *s - '0';
	return n;
}

EXPORT HRSRC WINAPI FindResourceExW(HMODULE h, LPCWSTR type, LPCWSTR name, WORD lang)
{
	ULONG_PTR id[3] = { res_id(type), res_id(name), lang };
	IMAGE_RESOURCE_DATA_ENTRY *e;
	return good(LdrFindResource_U(mod(h), id, 3, &e)) ? (HRSRC)e : NULL;
}
EXPORT HRSRC WINAPI FindResourceW(HMODULE h, LPCWSTR name, LPCWSTR type) { return FindResourceExW(h, type, name, 0); }
EXPORT HRSRC WINAPI FindResourceExA(HMODULE h, LPCSTR type, LPCSTR name, WORD lang)
{
	WTMP(t, (ULONG_PTR)type >> 16 ? type : NULL);
	WTMP(n, (ULONG_PTR)name >> 16 ? name : NULL);
	return FindResourceExW(h, t.s ? t.s : (LPCWSTR)type, n.s ? n.s : (LPCWSTR)name, lang);
}
EXPORT HRSRC WINAPI FindResourceA(HMODULE h, LPCSTR name, LPCSTR type) { return FindResourceExA(h, type, name, 0); }

EXPORT HGLOBAL WINAPI LoadResource(HMODULE h, HRSRC r) { void *p; if (!r) return NULL; return good(LdrAccessResource(mod(h), (void *)r, &p, NULL)) ? p : NULL; }
EXPORT LPVOID WINAPI LockResource(HGLOBAL r) { return r; }
EXPORT DWORD WINAPI SizeofResource(HMODULE h, HRSRC r) { (void)h; return r ? ((IMAGE_RESOURCE_DATA_ENTRY *)r)->Size : 0; }
EXPORT WINBOOL WINAPI FreeResource(HGLOBAL r) { (void)r; return FALSE; }

/* one level of the tree: calls fn with each id (a number, or a copy of the name) */
static BOOL each_id(HMODULE h, const ULONG_PTR *path, ULONG level, BOOL (*fn)(void *, LPWSTR), void *arg)
{
	IMAGE_RESOURCE_DIRECTORY *d;
	ULONG size;
	if (!good(LdrFindResourceDirectory_U(mod(h), path, level, (void **)&d))) return FALSE;
	const BYTE *root = RtlImageDirectoryEntryToData(mod(h), !((ULONG_PTR)h & 1), IMAGE_DIRECTORY_ENTRY_RESOURCE, &size);
	const IMAGE_RESOURCE_DIRECTORY_ENTRY *e = (void *)(d + 1);
	for (ULONG i = 0; i < (ULONG)d->NumberOfNamedEntries + d->NumberOfIdEntries; i++) {
		WCHAR name[260], *n = (WCHAR *)(ULONG_PTR)e[i].Id;
		if (e[i].NameIsString) {
			const IMAGE_RESOURCE_DIR_STRING_U *s = (void *)(root + e[i].NameOffset);
			ULONG l = s->Length < 259 ? s->Length : 259;
			memcpy(name, s->NameString, l * 2);
			name[l] = 0;
			n = name;
		}
		if (!fn(arg, n)) return FALSE;
	}
	return TRUE;
}

struct enumarg { HMODULE h; void *fn; LONG_PTR arg; const void *type, *name; BOOL ansi; };

static BOOL enum_names(void *p, LPWSTR n)
{
	struct enumarg *a = p;
	if (!a->ansi) return ((ENUMRESNAMEPROCW)a->fn)(a->h, a->type, n, a->arg);
	char t[512];
	if ((ULONG_PTR)n >> 16) { to_ansi(n, wcslen(n), t, sizeof t); n = (LPWSTR)t; }
	return ((ENUMRESNAMEPROCA)a->fn)(a->h, a->type, (LPSTR)n, a->arg);
}
EXPORT WINBOOL WINAPI EnumResourceNamesW(HMODULE h, LPCWSTR type, ENUMRESNAMEPROCW fn, LONG_PTR arg)
{
	ULONG_PTR path = res_id(type);
	struct enumarg a = { h, (void *)fn, arg, type, NULL, FALSE };
	return each_id(h, &path, 1, enum_names, &a);
}
EXPORT WINBOOL WINAPI EnumResourceNamesA(HMODULE h, LPCSTR type, ENUMRESNAMEPROCA fn, LONG_PTR arg)
{
	WTMP(t, (ULONG_PTR)type >> 16 ? type : NULL);
	ULONG_PTR path = t.s ? res_id(t.s) : (ULONG_PTR)type;
	struct enumarg a = { h, (void *)fn, arg, type, NULL, TRUE };
	return each_id(h, &path, 1, enum_names, &a);
}
EXPORT WINBOOL WINAPI EnumResourceNamesExW(HMODULE h, LPCWSTR type, ENUMRESNAMEPROCW fn, LONG_PTR arg, DWORD flags, LANGID lang) { (void)flags; (void)lang; return EnumResourceNamesW(h, type, fn, arg); }
static BOOL enum_types(void *p, LPWSTR n) { struct enumarg *a = p; return ((ENUMRESTYPEPROCW)a->fn)(a->h, n, a->arg); }
EXPORT WINBOOL WINAPI EnumResourceTypesW(HMODULE h, ENUMRESTYPEPROCW fn, LONG_PTR arg) { struct enumarg a = { h, (void *)fn, arg, NULL, NULL, FALSE }; return each_id(h, NULL, 0, enum_types, &a); }
static BOOL enum_langs(void *p, LPWSTR n) { struct enumarg *a = p; return ((ENUMRESLANGPROCW)a->fn)(a->h, a->type, a->name, (WORD)(ULONG_PTR)n, a->arg); }
EXPORT WINBOOL WINAPI EnumResourceLanguagesW(HMODULE h, LPCWSTR type, LPCWSTR name, ENUMRESLANGPROCW fn, LONG_PTR arg)
{
	ULONG_PTR path[2] = { res_id(type), res_id(name) };
	struct enumarg a = { h, (void *)fn, arg, type, name, FALSE };
	return each_id(h, path, 2, enum_langs, &a);
}
EXPORT WINBOOL WINAPI EnumResourceLanguagesA(HMODULE h, LPCSTR type, LPCSTR name, ENUMRESLANGPROCA fn, LONG_PTR arg)
{
	WTMP(t, (ULONG_PTR)type >> 16 ? type : NULL);
	WTMP(n, (ULONG_PTR)name >> 16 ? name : NULL);
	ULONG_PTR path[2] = { t.s ? res_id(t.s) : (ULONG_PTR)type, n.s ? res_id(n.s) : (ULONG_PTR)name };
	struct enumarg a = { h, (void *)fn, arg, type, name, TRUE };
	return each_id(h, path, 2, enum_langs, &a);
}

/* ---- FormatMessage --------------------------------------------------------------------------------- */

struct text { WCHAR *s; SIZE_T n, max; };
static void put(struct text *t, WCHAR c)
{
	if (t->n + 2 > t->max) { SIZE_T m = t->max * 2 + 256; WCHAR *s = mem_get(m * 2); memcpy(s, t->s, t->n * 2); mem_put(t->s); t->s = s; t->max = m; }
	t->s[t->n++] = c;
	t->s[t->n] = 0;
}

static const char *system_text(DWORD id)
{
	if ((id >> 16) == 0x8007) id &= 0xffff;
	for (ULONG i = 0; i < COUNT(messages); i++) if (messages[i].id == id) return messages[i].text;
	return NULL;
}

/* one insert: %1 .. %99 with an optional !printf format! */
static const WCHAR *insert(struct text *t, const WCHAR *p, DWORD flags, va_list *args, ULONG_PTR *seen, ULONG *nseen, BOOL ansi)
{
	ULONG n = 0;
	char spec[32] = "s", out[600], fmt[40];
	while (*p >= '0' && *p <= '9' && n < 10) n = n * 10 + *p++ - '0';
	if (*p == '!') { ULONG k = 0; for (p++; *p && *p != '!'; p++) if (k < 30) spec[k++] = *p; spec[k] = 0; if (*p) p++; }
	ULONG_PTR v;
	if (flags & FORMAT_MESSAGE_ARGUMENT_ARRAY) v = args ? ((ULONG_PTR *)args)[n - 1] : 0;
	else { while (*nseen < n && *nseen < 99) seen[(*nseen)++] = args ? va_arg(*args, ULONG_PTR) : 0; v = seen[n - 1]; }
	char last = spec[strlen(spec) - 1];
	if (last == 's' || last == 'S') {
		BOOL narrow = strchr(spec, 'h') ? TRUE : strchr(spec, 'l') || strchr(spec, 'w') ? FALSE : last == 'S' ? !ansi : ansi;
		if (!v) v = narrow ? (ULONG_PTR)"(null)" : (ULONG_PTR)L"(null)";
		if (narrow) { WTMP(w, (const char *)v); for (const WCHAR *q = w.s; *q; q++) put(t, *q); }
		else for (const WCHAR *q = (const WCHAR *)v; *q; q++) put(t, *q);
	} else {
		_snprintf(fmt, sizeof fmt, "%%%s", spec);
		_snprintf(out, sizeof out, fmt, v);
		for (const char *q = out; *q; q++) put(t, *q);
	}
	return p;
}

static WCHAR *format(DWORD flags, LPCVOID src, DWORD id, DWORD lang, va_list *args, SIZE_T *len, BOOL ansi)
{
	WCHAR *in = NULL;
	struct text t = { 0 };
	ULONG_PTR seen[100];
	ULONG nseen = 0, col = 0, width = flags & FORMAT_MESSAGE_MAX_WIDTH_MASK;
	*len = 0;
	if (flags & FORMAT_MESSAGE_FROM_STRING) {
		if (ansi) { WTMP(w, src); in = mem_get(wcslen(w.s) * 2 + 2); wcscpy(in, w.s); }
		else { in = mem_get(wcslen(src) * 2 + 2); wcscpy(in, src); }
	}
	if (!in && (flags & FORMAT_MESSAGE_FROM_HMODULE)) {
		const MESSAGE_RESOURCE_ENTRY *e;
		if (NT_SUCCESS(RtlFindMessage(mod((HMODULE)src), 11, lang, id, &e))) {
			ULONG n = e->Length - 4;
			in = mem_get(n * 2 + 2);
			if (e->Flags & 1) memcpy(in, e->Text, n); else RtxToWide(0, (const char *)e->Text, strlen((const char *)e->Text), in, n, NULL);
		}
	}
	if (!in && (flags & FORMAT_MESSAGE_FROM_SYSTEM)) {
		const char *s = system_text(id);
		if (s) { SIZE_T n = strlen(s); in = mem_get((n + 4) * 2); for (SIZE_T i = 0; i < n; i++) in[i] = (BYTE)s[i]; wcscpy(in + n, L"\r\n"); }
	}
	if (!in) { set_error(ERROR_MR_MID_NOT_FOUND); return NULL; }
	for (const WCHAR *p = in; *p; ) {
		if (*p == '%') {
			p++;
			if (*p == '0') break;                                   /* ends without a line break */
			if (*p >= '1' && *p <= '9') {
				if (flags & FORMAT_MESSAGE_IGNORE_INSERTS) { put(&t, '%'); continue; }
				p = insert(&t, p, flags, args, seen, &nseen, ansi);
				continue;
			}
			switch (*p) {
			case 0: break;
			case 'n': put(&t, '\r'); put(&t, '\n'); col = 0; p++; break;
			case 'r': put(&t, '\r'); p++; break;
			case 't': put(&t, '\t'); p++; break;
			case 'b': put(&t, ' '); p++; break;
			default: put(&t, *p++);
			}
			continue;
		}
		if (width && (*p == '\r' || *p == '\n')) { if (*p == '\r' && p[1] == '\n') p++; p++; put(&t, ' '); continue; }
		if (width && width != FORMAT_MESSAGE_MAX_WIDTH_MASK && *p == ' ' && ++col >= width) { put(&t, '\r'); put(&t, '\n'); col = 0; p++; continue; }
		if (*p == '\n' && (p == in || p[-1] != '\r')) put(&t, '\r');
		put(&t, *p++);
		col++;
	}
	mem_put(in);
	if (!t.s) t.s = mem_get(2);
	*len = t.n;
	return t.s;
}

EXPORT DWORD WINAPI FormatMessageW(DWORD flags, LPCVOID src, DWORD id, DWORD lang, LPWSTR out, DWORD max, va_list *args)
{
	SIZE_T n;
	WCHAR *s = format(flags, src, id, lang, args, &n, FALSE);
	if (!s) { if (flags & FORMAT_MESSAGE_ALLOCATE_BUFFER) *(WCHAR **)out = NULL; return 0; }
	if (flags & FORMAT_MESSAGE_ALLOCATE_BUFFER) {
		SIZE_T k = n + 1 > max ? n + 1 : max;
		WCHAR *b = LocalAlloc(LMEM_ZEROINIT, k * 2);
		memcpy(b, s, n * 2);
		*(WCHAR **)out = b;
	} else {
		if (n + 1 > max) { mem_put(s); set_error(ERROR_INSUFFICIENT_BUFFER); return 0; }
		memcpy(out, s, n * 2 + 2);
		out[n] = 0;
	}
	mem_put(s);
	return n;
}

EXPORT DWORD WINAPI FormatMessageA(DWORD flags, LPCVOID src, DWORD id, DWORD lang, LPSTR out, DWORD max, va_list *args)
{
	SIZE_T n;
	WCHAR *s = format(flags, src, id, lang, args, &n, TRUE);
	if (!s) { if (flags & FORMAT_MESSAGE_ALLOCATE_BUFFER) *(char **)out = NULL; return 0; }
	SIZE_T k = RtxFromWide(0, s, n, NULL, 0, NULL, FALSE, NULL);
	if (flags & FORMAT_MESSAGE_ALLOCATE_BUFFER) *(char **)out = LocalAlloc(LMEM_ZEROINIT, k + 1 > max ? k + 1 : max);
	else if (k + 1 > max) { mem_put(s); set_error(ERROR_INSUFFICIENT_BUFFER); return 0; }
	char *to = flags & FORMAT_MESSAGE_ALLOCATE_BUFFER ? *(char **)out : out;
	RtxFromWide(0, s, n, to, k, NULL, FALSE, NULL);
	to[k] = 0;
	mem_put(s);
	return k;
}
