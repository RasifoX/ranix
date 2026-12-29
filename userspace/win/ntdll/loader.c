/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * loader.c: DLLs. Finds them, maps them (the kernel relocates), binds imports,
 * runs DllMain in dependency order, unloads. The PEB lists are kept as programs
 * expect them. Everything here runs under the loader lock.
 */
#include "ntdll.h"
#include "loader.h"

struct module *g_exe, *g_ntdll;

WCHAR g_missing[128];                   /* the last library asked for that does not exist */
static struct module *hashtab[64];
static RTL_CRITICAL_SECTION llock;
static PEB_LDR_DATA ldr;
static WCHAR *appdir;                   /* directory of the program, with the last backslash */
static const WCHAR sysdir[] = L"C:\\windows\\system32\\";
static BOOLEAN started, ending;
static LONG ncallouts;                  /* modules that want to hear of threads */

/* every image by address, for exceptions: read without the loader lock */
static struct { ULONG64 start, end; struct module *m; } *byaddr;
static ULONG nbyaddr, capbyaddr;
static RTL_SRWLOCK alock;

#define LDRP_IMAGE_DLL          0x00000004
#define LDRP_ENTRY_PROCESSED    0x00004000
#define LDRP_DONT_CALL_THREADS  0x00040000
#define LDRP_ATTACH_CALLED      0x00080000

void loader_lock(void) { RtlEnterCriticalSection(&llock); }
void loader_unlock(void) { RtlLeaveCriticalSection(&llock); }
BOOL process_ending(void) { return ending; }

/* ---- lists -------------------------------------------------------------------------- */

static void link_tail(LIST_ENTRY *h, LIST_ENTRY *e) { e->Flink = h; e->Blink = h->Blink; h->Blink->Flink = e; h->Blink = e; }
static void unlink(LIST_ENTRY *e) { if (!e->Flink) return; e->Flink->Blink = e->Blink; e->Blink->Flink = e->Flink; e->Flink = NULL; }

static ULONG name_hash(const WCHAR *s) { ULONG h = 0; while (*s) h = h * 31 + upc(*s++); return h; }

#define EACH(m) (struct module *m = (void *)ldr.InLoadOrderModuleList.Flink; (LIST_ENTRY *)m != &ldr.InLoadOrderModuleList; m = (void *)m->e.InLoadOrderLinks.Flink)

static void addr_add(struct module *m)
{
	ULONG64 b = (ULONG64)m->e.DllBase;
	RtlAcquireSRWLockExclusive(&alock);
	if (nbyaddr == capbyaddr) {
		void *n = rx_alloc((capbyaddr * 2 + 32) * sizeof *byaddr);
		memcpy(n, byaddr, nbyaddr * sizeof *byaddr);
		rx_free(byaddr);
		byaddr = n;
		capbyaddr = capbyaddr * 2 + 32;
	}
	ULONG i = nbyaddr++;
	for (; i && byaddr[i - 1].start > b; i--) byaddr[i] = byaddr[i - 1];
	byaddr[i].start = b;
	byaddr[i].end = b + m->e.SizeOfImage;
	byaddr[i].m = m;
	RtlReleaseSRWLockExclusive(&alock);
}

static void addr_del(struct module *m)
{
	RtlAcquireSRWLockExclusive(&alock);
	for (ULONG i = 0; i < nbyaddr; i++) if (byaddr[i].m == m) { memmove(byaddr + i, byaddr + i + 1, (nbyaddr - i - 1) * sizeof *byaddr); nbyaddr--; break; }
	RtlReleaseSRWLockExclusive(&alock);
}

struct module *module_of(const void *p)
{
	struct module *m = NULL;
	RtlAcquireSRWLockShared(&alock);
	ULONG lo = 0, hi = nbyaddr;
	while (lo < hi) { ULONG k = (lo + hi) / 2; if (byaddr[k].start <= (ULONG64)p) lo = k + 1; else hi = k; }
	if (lo && (ULONG64)p < byaddr[lo - 1].end) m = byaddr[lo - 1].m;
	RtlReleaseSRWLockShared(&alock);
	return m;
}

static struct module *by_handle(const void *h) { struct module *m = module_of(h); return m && m->e.DllBase == h ? m : NULL; }

/* a .NET assembly without machine code: nothing in it is bound or called here, its runtime reads it */
static BOOL il_only(void *base)
{
	ULONG n;
	const IMAGE_COR20_HEADER *il = image_dir(base, IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR, &n);
	return il && (il->Flags & COMIMAGE_FLAGS_ILONLY);
}

static struct module *module_new(void *base, const WCHAR *full)
{
	struct module *m = rx_alloc(sizeof *m);
	if (!m) return NULL;
	m->nt = RtlImageNtHeader(base);
	m->e.DllBase = base;
	m->e.SizeOfImage = m->nt->OptionalHeader.SizeOfImage;
	m->e.EntryPoint = m->nt->OptionalHeader.AddressOfEntryPoint ? (BYTE *)base + m->nt->OptionalHeader.AddressOfEntryPoint : NULL;
	m->e.OriginalBase = m->nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC ? ((IMAGE_NT_HEADERS32 *)m->nt)->OptionalHeader.ImageBase : m->nt->OptionalHeader.ImageBase;
	m->e.TimeDateStamp = m->nt->FileHeader.TimeDateStamp;
	m->isdll = !!(m->nt->FileHeader.Characteristics & IMAGE_FILE_DLL);
	m->e.Flags = LDRP_ENTRY_PROCESSED | (m->isdll ? LDRP_IMAGE_DLL : 0);
	WCHAR *copy = wdup(full, wlen(full)), *b = wcsrchr(copy, '\\');
	RtlInitUnicodeString(&m->e.FullDllName, copy);
	RtlInitUnicodeString(&m->e.BaseDllName, b ? b + 1 : copy);
	m->e.BaseNameHashValue = name_hash(m->e.BaseDllName.Buffer);
	m->e.LoadCount = m->e.ReferenceCount = 1;
	m->e.LoadTime.QuadPart = real_100ns();
	m->exp = image_dir(base, IMAGE_DIRECTORY_ENTRY_EXPORT, &m->explen);
	ULONG n;
#ifdef _WIN64
	m->pdata = image_dir(base, IMAGE_DIRECTORY_ENTRY_EXCEPTION, &n);
	m->npdata = m->pdata ? n / sizeof *m->pdata : 0;
#endif
	m->tls = image_dir(base, IMAGE_DIRECTORY_ENTRY_TLS, &n);
	link_tail(&ldr.InLoadOrderModuleList, &m->e.InLoadOrderLinks);
	link_tail(&ldr.InMemoryOrderModuleList, &m->e.InMemoryOrderLinks);
	struct module **h = &hashtab[m->e.BaseNameHashValue & 63];
	while (*h) h = &(*h)->hash;
	*h = m;
	addr_add(m);
	functable_add_module(m);
	return m;
}

static void module_forget(struct module *m)
{
	for (struct module **h = &hashtab[m->e.BaseNameHashValue & 63]; *h; h = &(*h)->hash) if (*h == m) { *h = m->hash; break; }
	unlink(&m->e.InLoadOrderLinks);
	unlink(&m->e.InMemoryOrderLinks);
	unlink(&m->e.InInitializationOrderLinks);
	addr_del(m);
	functable_del_module(m);
	tls_del(m);
	NtUnmapViewOfSection(NtCurrentProcess(), m->e.DllBase);
	rx_free(m->e.FullDllName.Buffer);
	rx_free(m->deps);
	rx_free(m);
}

static struct module *by_base(const WCHAR *base)
{
	ULONG h = name_hash(base);
	for (struct module *m = hashtab[h & 63]; m; m = m->hash)
		if (m->e.BaseNameHashValue == h && !m->failed && !wicmp(m->e.BaseDllName.Buffer, base)) return m;
	return NULL;
}

static void depends(struct module *m, struct module *on)
{
	if (m == on || on == g_ntdll) return;
	for (ULONG i = 0; i < m->ndeps; i++) if (m->deps[i] == on) return;
	if (m->ndeps == m->capdeps) {
		struct module **n = rx_alloc((m->capdeps * 2 + 8) * sizeof *n);
		memcpy(n, m->deps, m->ndeps * sizeof *n);
		rx_free(m->deps);
		m->deps = n;
		m->capdeps = m->capdeps * 2 + 8;
	}
	m->deps[m->ndeps++] = on;
	if (on->refs >= 0) on->refs++;
}

/* ---- finding and mapping --------------------------------------------------------------- */

static NTSTATUS map_file(const WCHAR *dos, void **base)
{
	UNICODE_STRING nt;
	OBJECT_ATTRIBUTES oa;
	IO_STATUS_BLOCK io;
	HANDLE f, s;
	SIZE_T size = 0;
	NTSTATUS st = RtlDosPathNameToNtPathName_U_WithStatus(dos, &nt, NULL, NULL);
	if (!NT_SUCCESS(st)) return st;
	InitializeObjectAttributes(&oa, &nt, OBJ_CASE_INSENSITIVE, NULL, NULL);
	st = NtOpenFile(&f, FILE_READ_DATA | FILE_EXECUTE | FILE_READ_ATTRIBUTES | SYNCHRONIZE, &oa, &io, FILE_SHARE_READ | FILE_SHARE_DELETE, 0x60 /* synchronous, no directory */);
	RtlFreeUnicodeString(&nt);
	if (!NT_SUCCESS(st)) return st;
	st = NtCreateSection(&s, SECTION_MAP_READ | SECTION_MAP_WRITE | SECTION_MAP_EXECUTE | SECTION_QUERY, NULL, NULL, PAGE_EXECUTE_READ, SEC_IMAGE, f);
	NtClose(f);
	if (!NT_SUCCESS(st)) return st;
	*base = NULL;
	st = NtMapViewOfSection(s, NtCurrentProcess(), base, 0, 0, NULL, &size, ViewShare, 0, PAGE_EXECUTE_WRITECOPY);
	NtClose(s);
	if (!NT_SUCCESS(st)) return st;
	IMAGE_NT_HEADERS *nh = RtlImageNtHeader(*base);
	if (!nh || nh->FileHeader.Machine != OUR_MACHINE) {
		/* pure IL assemblies are marked i386 and have no code of their own; everything else for another CPU is refused */
		if (!nh || !il_only(*base)) {
			NtUnmapViewOfSection(NtCurrentProcess(), *base);
			return STATUS_INVALID_IMAGE_FORMAT;
		}
	}
	return STATUS_SUCCESS;
}

static BOOL has_path(const WCHAR *s) { for (; *s; s++) if (*s == '\\' || *s == '/' || (*s == ':')) return TRUE; return FALSE; }

/* "foo" -> "foo.dll", "foo." -> "foo", "foo.bar" stays */
static void add_dll(WCHAR *s, SIZE_T max)
{
	SIZE_T n = wlen(s), i = n;
	while (i && s[i - 1] != '\\' && s[i - 1] != '/') {
		if (s[--i] != '.') continue;
		if (i == n - 1) s[i] = 0;
		return;
	}
	if (n + 5 < max) wcscpy(s + n, L".dll");
}

static WCHAR *userdirs[16];             /* AddDllDirectory */
static WCHAR *dlldir;                   /* SetDllDirectory */

#define GONE(st) ((st) == STATUS_OBJECT_NAME_NOT_FOUND || (st) == STATUS_OBJECT_PATH_NOT_FOUND || (st) == STATUS_NO_SUCH_FILE || \
	(st) == STATUS_OBJECT_NAME_INVALID || (st) == STATUS_OBJECT_PATH_SYNTAX_BAD || (st) == STATUS_FILE_IS_A_DIRECTORY || (st) == STATUS_NOT_A_DIRECTORY)

static NTSTATUS try_dir(const WCHAR *dir, SIZE_T n, const WCHAR *name, WCHAR *full, void **base)
{
	SIZE_T l = wlen(name);
	if (!n || n + l + 2 > 1024) return STATUS_OBJECT_NAME_NOT_FOUND;
	memcpy(full, dir, n * 2);
	if (full[n - 1] != '\\' && full[n - 1] != '/') full[n++] = '\\';
	memcpy(full + n, name, l * 2 + 2);
	return map_file(full, base);
}

static NTSTATUS search_path(const WCHAR *name, WCHAR *full, void **base)
{
	static const UNICODE_STRING key = RTL_CONSTANT_STRING(L"PATH");
	UNICODE_STRING v = { 0, 0, NULL };
	NTSTATUS st = RtlQueryEnvironmentVariable_U(NULL, &key, &v);
	if (st != STATUS_BUFFER_TOO_SMALL) return STATUS_OBJECT_NAME_NOT_FOUND;
	v.MaximumLength = v.Length + 2;
	v.Buffer = rx_alloc(v.MaximumLength);
	RtlQueryEnvironmentVariable_U(NULL, &key, &v);
	v.Buffer[v.Length / 2] = 0;
	st = STATUS_OBJECT_NAME_NOT_FOUND;
	for (WCHAR *p = v.Buffer; *p && GONE(st); ) {
		WCHAR *e = p;
		while (*e && *e != ';') e++;
		SIZE_T n = e - p;
		if (n > 1 && *p == '"' && p[n - 1] == '"') { p++; n -= 2; }
		st = try_dir(p, n, name, full, base);
		p = *e ? e + 1 : e;
	}
	rx_free(v.Buffer);
	return st;
}

/* a name without a path: the documented order */
static NTSTATUS search_all(const WCHAR *name, const struct search *s, WCHAR *full, void **base)
{
	NTSTATUS st = STATUS_OBJECT_NAME_NOT_FOUND;
	ULONG f = s->flags;
#define TRY(d) do { const WCHAR *_d = (d); if (_d && GONE(st)) st = try_dir(_d, wlen(_d), name, full, base); } while (0)
	if (dll_known(name)) { TRY(sysdir); if (!GONE(st)) return st; }
	if (f & 0x1f00) {
		if (f & LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR) TRY(s->loaddir);
		if (f & (LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS)) TRY(appdir);
		if (f & (LOAD_LIBRARY_SEARCH_USER_DIRS | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS)) for (ULONG i = 0; i < COUNT(userdirs); i++) TRY(userdirs[i]);
		if (f & (LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS)) TRY(sysdir);
		return st;
	}
	if ((f & LOAD_WITH_ALTERED_SEARCH_PATH) && s->loaddir) TRY(s->loaddir);
	else TRY(appdir);
	TRY(dlldir);
	TRY(sysdir);
	TRY(L"C:\\windows\\");
	if (!dlldir && GONE(st)) {
		WCHAR cwd[512];
		ULONG n = RtlGetCurrentDirectory_U(sizeof cwd, cwd);
		if (n && n < sizeof cwd) TRY(cwd);
	}
	if (GONE(st)) st = search_path(name, full, base);
	return st;
#undef TRY
}

/* ---- exports ------------------------------------------------------------------------------- */

static NTSTATUS load(const WCHAR *, const struct search *, struct module **);

static void *forwarded(struct module *m, const char *s)
{
	WCHAR dll[128];
	const char *dot = strrchr(s, '.');
	struct module *to;
	SIZE_T n = dot ? (SIZE_T)(dot - s) : 0;
	if (!n || n > 120) return NULL;
	for (SIZE_T i = 0; i < n; i++) dll[i] = s[i];
	wcscpy(dll + n, L".dll");
	struct search how = { 0, NULL };
	loader_lock();
	NTSTATUS st = load(dll, &how, &to);
	if (NT_SUCCESS(st)) depends(m, to);
	loader_unlock();
	if (!NT_SUCCESS(st)) { if (g_trace & TRACE_LOAD) RtxLog("%wZ forwards to %s: %08x", &m->e.BaseDllName, s, st); return NULL; }
	if (dot[1] != '#') return module_export(to, dot + 1, 0);
	ULONG o = 0;
	for (const char *p = dot + 2; *p >= '0' && *p <= '9'; p++) o = o * 10 + *p - '0';
	return module_export(to, NULL, o);
}

static void *export_at(struct module *m, ULONG i)
{
	const BYTE *b = m->e.DllBase;
	if (i >= m->exp->NumberOfFunctions) return NULL;
	ULONG rva = ((const ULONG *)(b + m->exp->AddressOfFunctions))[i];
	if (!rva) return NULL;
	const BYTE *p = b + rva;
	if (p >= (const BYTE *)m->exp && p < (const BYTE *)m->exp + m->explen) return forwarded(m, (const char *)p);
	return (void *)p;
}

/* name, or NULL and an ordinal; with a name `ord` is a hint where it could be */
void *module_export(struct module *m, const char *name, ULONG ord)
{
	const BYTE *b = m->e.DllBase;
	if (!m->exp) return NULL;
	if (!name) return ord < m->exp->Base ? NULL : export_at(m, ord - m->exp->Base);
	const ULONG *n = (const ULONG *)(b + m->exp->AddressOfNames);
	const USHORT *o = (const USHORT *)(b + m->exp->AddressOfNameOrdinals);
	ULONG lo = 0, hi = m->exp->NumberOfNames;
	if (ord < hi && !strcmp((const char *)b + n[ord], name)) return export_at(m, o[ord]);
	while (lo < hi) {
		ULONG k = (lo + hi) / 2;
		int c = strcmp(name, (const char *)b + n[k]);
		if (!c) return export_at(m, o[k]);
		if (c < 0) hi = k; else lo = k + 1;
	}
	return NULL;
}

/* ---- imports ---------------------------------------------------------------------------------- */

struct writable { void *at; SIZE_T n; ULONG old; };

/* make [at, at+n) writable; returns FALSE when it is already */
static BOOL unprotect(struct module *m, void *at, SIZE_T n, struct writable *w)
{
	ULONG rva = (BYTE *)at - (BYTE *)m->e.DllBase;
	IMAGE_SECTION_HEADER *s = IMAGE_FIRST_SECTION(m->nt);
	for (ULONG i = 0; i < m->nt->FileHeader.NumberOfSections; i++)
		if (rva >= s[i].VirtualAddress && rva < s[i].VirtualAddress + s[i].Misc.VirtualSize && (s[i].Characteristics & IMAGE_SCN_MEM_WRITE)) return FALSE;
	*w = (struct writable){ at, n, 0 };
	return NT_SUCCESS(NtProtectVirtualMemory(NtCurrentProcess(), &w->at, &w->n, PAGE_READWRITE, &w->old));
}

static void reprotect(struct writable *w) { NtProtectVirtualMemory(NtCurrentProcess(), &w->at, &w->n, w->old, &w->old); }

static void bind_one(struct module *m, struct module *dep, const char *dll, const IMAGE_THUNK_DATA *want, IMAGE_THUNK_DATA *at)
{
	const BYTE *b = m->e.DllBase;
	char num[16];
	const char *name = num;
	void *fn;
	if (IMAGE_SNAP_BY_ORDINAL(want->u1.Ordinal)) {
		ULONG o = IMAGE_ORDINAL(want->u1.Ordinal);
		fn = dep ? module_export(dep, NULL, o) : NULL;
		if (!fn || g_trace & TRACE_CALLS) rx_snprintf(num, sizeof num, "#%u", o);
	} else {
		const IMAGE_IMPORT_BY_NAME *n = (const void *)(b + want->u1.AddressOfData);
		name = (const char *)n->Name;
		fn = dep ? module_export(dep, name, n->Hint) : NULL;
	}
	if (!fn) {
		if (g_trace & (TRACE_STUBS | TRACE_LOAD)) RtxLog("%wZ: %s!%s is missing", &m->e.BaseDllName, dll, name);
		fn = stub_missing(dll, name);
	} else if ((g_trace & TRACE_CALLS) && !m->builtin) fn = stub_trace(dep, name, fn);
	if (fn == (void *)RtxUnixOpen) g_unixwant = TRUE;
	at->u1.Function = (ULONG_PTR)fn;
}

/* The core contracts and kernelbase.dll hold on Windows what is in several DLLs here
 * (OpenProcessToken is in api-ms-win-core-processthreads): a function that the first of
 * them does not have is looked for in the others. The one that has it, or NULL. */
static struct module *elsewhere(const char *name, const char *dll, const struct search *how)
{
	static const WCHAR *const parts[] = { L"kernel32.dll", L"advapi32.dll", L"ntdll.dll", L"shlwapi.dll", L"combase.dll", L"user32.dll", L"version.dll" };
	WCHAR wide[128];
	utf8_to_16(dll, strlen(dll) + 1, wide, COUNT(wide));
	wide[COUNT(wide) - 1] = 0;
	if (!apiset_is_core(wide)) return NULL;
	for (ULONG i = 0; i < COUNT(parts); i++) {
		struct module *dep;
		if (NT_SUCCESS(load(parts[i], how, &dep)) && module_export(dep, name, 0)) return dep;
	}
	return NULL;
}

static NTSTATUS bind_module(struct module *m, const struct search *how)
{
	BYTE *b = m->e.DllBase;
	ULONG n, iatlen;
	const IMAGE_IMPORT_DESCRIPTOR *d = image_dir(b, IMAGE_DIRECTORY_ENTRY_IMPORT, &n);
	BYTE *iat = image_dir(b, IMAGE_DIRECTORY_ENTRY_IAT, &iatlen);
	struct writable all, one;
	BOOL open = FALSE;
	m->bound = TRUE;
	if (!d) return STATUS_SUCCESS;
	if (iat && iatlen) open = unprotect(m, iat, iatlen, &all);
	for (; d->Name && d->FirstThunk; d++) {
		const char *dll = (const char *)b + d->Name;
		WCHAR wide[128];
		struct module *dep = NULL;
		utf8_to_16(dll, strlen(dll) + 1, wide, COUNT(wide));
		wide[COUNT(wide) - 1] = 0;
		NTSTATUS st = load(wide, how, &dep);
		if (NT_SUCCESS(st)) depends(m, dep);
		else {
			/* a system DLL that is not written yet: the program may never call it. A call raises an exception that names the function. */
			if (!GONE(st)) { RtxLog("%wZ needs %s, which cannot be loaded (%08x)", &m->e.BaseDllName, dll, st); return st; }
			if (g_trace & (TRACE_LOAD | TRACE_STUBS)) RtxLog("%wZ needs %s, which does not exist", &m->e.BaseDllName, dll);
			dep = NULL;
		}
		IMAGE_THUNK_DATA *at = (void *)(b + d->FirstThunk);
		const IMAGE_THUNK_DATA *want = d->OriginalFirstThunk ? (void *)(b + d->OriginalFirstThunk) : at;
		ULONG count = 0;
		while (want[count].u1.AddressOfData) count++;
		BOOL inside = open && (BYTE *)at >= (BYTE *)all.at && (BYTE *)(at + count) <= (BYTE *)all.at + all.n;
		BOOL mine = !inside && unprotect(m, at, count * sizeof *at + 1, &one);
		for (ULONG i = 0; i < count; i++) {
			struct module *from = dep;
			if (dep && !IMAGE_SNAP_BY_ORDINAL(want[i].u1.Ordinal)) {
				const IMAGE_IMPORT_BY_NAME *f = (const void *)(b + want[i].u1.AddressOfData);
				if (!module_export(dep, (const char *)f->Name, f->Hint) && (from = elsewhere((const char *)f->Name, dll, how))) depends(m, from);
				if (!from) from = dep;
			}
			bind_one(m, from, dll, &want[i], &at[i]);
		}
		if (mine) reprotect(&one);
	}
	if (open) reprotect(&all);
	return STATUS_SUCCESS;
}

/* ---- start and end of a module -------------------------------------------------------------------- */

typedef BOOL (WINAPI *dllmain_fn)(HANDLE, DWORD, void *);

static BOOL call_main(struct module *m, ULONG reason, void *reserved)
{
	if (!m->isdll || !m->e.EntryPoint) return TRUE;
	if (g_trace & TRACE_LOAD) RtxLog("%wZ: DllMain(%u)", &m->e.BaseDllName, reason);
	return ((dllmain_fn)m->e.EntryPoint)(m->e.DllBase, reason, reserved);
}

static NTSTATUS start(struct module *m, void *reserved)
{
	if (m->inited) return STATUS_SUCCESS;
	m->inited = TRUE;
	for (ULONG i = 0; i < m->ndeps; i++) {
		NTSTATUS st = start(m->deps[i], reserved);
		if (!NT_SUCCESS(st)) return st;
	}
	if (!m->isdll) return STATUS_SUCCESS;           /* the program: its callbacks come last */
	link_tail(&ldr.InInitializationOrderModuleList, &m->e.InInitializationOrderLinks);
	tls_callbacks(m, DLL_PROCESS_ATTACH, reserved);
	m->e.Flags |= LDRP_ATTACH_CALLED;
	if (!m->nothread && (m->e.EntryPoint || (m->tls && m->tls->AddressOfCallBacks))) ncallouts++;
	if (call_main(m, DLL_PROCESS_ATTACH, reserved)) return STATUS_SUCCESS;
	if (g_trace & TRACE_LOAD) RtxLog("%wZ: DllMain failed", &m->e.BaseDllName);
	return STATUS_DLL_INIT_FAILED;
}

static void stop(struct module *m, void *reserved)
{
	if (!(m->e.Flags & LDRP_ATTACH_CALLED)) return;
	m->e.Flags &= ~LDRP_ATTACH_CALLED;
	if (!m->nothread && (m->e.EntryPoint || (m->tls && m->tls->AddressOfCallBacks))) ncallouts--;
	tls_callbacks(m, DLL_PROCESS_DETACH, reserved);
	call_main(m, DLL_PROCESS_DETACH, reserved);
}

static void unref(struct module *m)
{
	if (m->refs < 0 || --m->refs > 0) return;
	if (g_trace & TRACE_LOAD) RtxLog("%wZ: unloaded", &m->e.BaseDllName);
	m->refs = 0;
	m->failed = TRUE;                               /* not to be found while it goes */
	stop(m, NULL);
	for (ULONG i = m->ndeps; i--; ) unref(m->deps[i]);
	module_forget(m);
}

/* ---- load ------------------------------------------------------------------------------------------------ */

static BOOL same_file(const struct module *m, const WCHAR *full) { return !wicmp(m->e.FullDllName.Buffer, full); }

/* finds or maps a module and everything it imports; nothing is started. Takes no reference. */
static NTSTATUS load(const WCHAR *name, const struct search *how, struct module **out)
{
	WCHAR *full = rx_alloc(1100 * 2), *t = full + 1;
	void *base = NULL;
	NTSTATUS st;
	const char *host = apiset_host(name);
	(void)t;
	*out = NULL;
	if (!full) return STATUS_NO_MEMORY;
	if (host) {
		WCHAR w[32];
		SIZE_T n = strlen(host);
		for (SIZE_T i = 0; i <= n; i++) w[i] = host[i];
		rx_free(full);
		return load(w, how, out);
	}
	BOOL path = has_path(name);
	if (path) {
		ULONG n = RtlGetFullPathName_U(name, 1000 * 2, full, NULL);
		if (!n || n >= 1000 * 2) { rx_free(full); return STATUS_OBJECT_NAME_INVALID; }
		add_dll(full, 1100);
		const WCHAR *b = wcsrchr(full, '\\');
		struct module *m = by_base(b ? b + 1 : full);
		if (m && (same_file(m, full) || (m->builtin && dll_known(b + 1)))) { *out = m; rx_free(full); return STATUS_SUCCESS; }
		for EACH(k) if (!k->failed && same_file(k, full)) { *out = k; rx_free(full); return STATUS_SUCCESS; }
		st = map_file(full, &base);
		if (GONE(st) && b && dll_known(b + 1)) st = try_dir(sysdir, wlen(sysdir), wdup(b + 1, wlen(b + 1)), full, &base);
	} else {
		WCHAR base_name[260];
		SIZE_T n = wlen(name);
		if (!n || n > 250) { rx_free(full); return STATUS_OBJECT_NAME_INVALID; }
		memcpy(base_name, name, n * 2 + 2);
		add_dll(base_name, COUNT(base_name));
		if ((*out = by_base(base_name))) { rx_free(full); return STATUS_SUCCESS; }
		st = search_all(base_name, how, full, &base);
	}
	if (!NT_SUCCESS(st)) {
		if (g_trace & TRACE_LOAD) RtxLog("load %S: %08x", name, st);
		if (GONE(st)) { ULONG n = wlen(name); if (n > COUNT(g_missing) - 1) n = COUNT(g_missing) - 1; memcpy(g_missing, name, n * 2); g_missing[n] = 0; }
		rx_free(full);
		return st;
	}
	struct module *m = module_new(base, full);
	m->builtin = !wnicmp(full, sysdir, COUNT(sysdir) - 1);
	if (g_trace & TRACE_LOAD) RtxLog("load %S at %p", full, base);
	/* what the new DLL imports is looked for beside it when it was asked for by its path */
	struct search next = *how;
	WCHAR *dir = NULL;
	if (path) {
		dir = wdup(full, wlen(full));
		wcsrchr(dir, '\\')[1] = 0;
		next.loaddir = dir;
	}
	if (il_only(base)) { m->e.EntryPoint = NULL; m->tls = NULL; }
	else if (!(how->flags & DONT_RESOLVE_DLL_REFERENCES)) st = bind_module(m, &next);
	else m->e.EntryPoint = NULL;
	if (NT_SUCCESS(st) && m->tls) st = tls_add(m);
	rx_free(dir);
	rx_free(full);
	if (!NT_SUCCESS(st)) {
		m->failed = TRUE;
		if (started) { m->refs = 1; unref(m); }
		return st;
	}
	*out = m;
	return STATUS_SUCCESS;
}

NTSTATUS module_load(const WCHAR *name, const WCHAR *loaddir, ULONG flags, struct module **out)
{
	struct search how = { flags, loaddir };
	loader_lock();
	NTSTATUS st = load(name, &how, out);
	if (NT_SUCCESS(st)) {
		if ((*out)->refs >= 0) (*out)->refs++;
		if (started) {
			st = start(*out, NULL);
			if (!NT_SUCCESS(st)) { (*out)->failed = TRUE; unref(*out); *out = NULL; }
		}
	}
	loader_unlock();
	return GONE(st) ? STATUS_DLL_NOT_FOUND : st;
}

/* ---- process and thread ------------------------------------------------------------------------------------- */

/* once, on the first thread: the program and all it imports */
void loader_init(void)
{
	PEB *peb = rx_peb();
	ldr.Length = sizeof ldr;
	ldr.Initialized = TRUE;
	ldr.InLoadOrderModuleList.Flink = ldr.InLoadOrderModuleList.Blink = &ldr.InLoadOrderModuleList;
	ldr.InMemoryOrderModuleList.Flink = ldr.InMemoryOrderModuleList.Blink = &ldr.InMemoryOrderModuleList;
	ldr.InInitializationOrderModuleList.Flink = ldr.InInitializationOrderModuleList.Blink = &ldr.InInitializationOrderModuleList;
	peb->Ldr = &ldr;
	RtlInitializeCriticalSection(&llock);
	peb->LoaderLock = &llock;
	loader_lock();
	const WCHAR *exe = peb->ProcessParameters->ImagePathName.Buffer;
	g_exe = module_new(peb->ImageBaseAddress, exe);
	g_exe->refs = -1;
	WCHAR *slash = wcsrchr(exe, '\\');
	appdir = wdup(exe, slash ? slash + 1 - exe : 0);
	g_ntdll = module_new(g_start->ntdll_base, L"C:\\windows\\system32\\ntdll.dll");
	g_ntdll->refs = -1;
	g_ntdll->builtin = g_ntdll->bound = g_ntdll->inited = TRUE;
	link_tail(&ldr.InInitializationOrderModuleList, &g_ntdll->e.InInitializationOrderLinks);

	struct search how = { 0, NULL };
	struct module *k;
	NTSTATUS st = load(L"kernel32.dll", &how, &k);
	if (!NT_SUCCESS(st)) fatal("kernel32.dll cannot be loaded (%08x)", st);
	st = bind_module(g_exe, &how);
	if (NT_SUCCESS(st) && g_exe->tls) st = tls_add(g_exe);
	if (!NT_SUCCESS(st)) fatal("%S cannot be started (%08x)", exe, st);
	for EACH(m) m->refs = -1;                       /* what the program imports stays until the end */
	tls_thread_init();
	started = TRUE;
	/* a DLL that is loaded statically hears of it: the third argument is not 0 */
	st = start(k, (void *)1);
	if (NT_SUCCESS(st)) st = start(g_exe, (void *)1);
	if (!NT_SUCCESS(st)) fatal("%S cannot be started: a DLL failed to initialise (%08x)", exe, st);
	tls_callbacks(g_exe, DLL_PROCESS_ATTACH, (void *)1);
	loader_unlock();
}

void loader_thread_start(void)
{
	if (!ncallouts && !(g_exe->tls && g_exe->tls->AddressOfCallBacks)) return;
	loader_lock();
	for (LIST_ENTRY *e = ldr.InInitializationOrderModuleList.Flink; e != &ldr.InInitializationOrderModuleList; e = e->Flink) {
		struct module *m = CONTAINING_RECORD(e, struct module, e.InInitializationOrderLinks);
		if (m->nothread || !(m->e.Flags & LDRP_ATTACH_CALLED)) continue;
		tls_callbacks(m, DLL_THREAD_ATTACH, NULL);
		call_main(m, DLL_THREAD_ATTACH, NULL);
	}
	tls_callbacks(g_exe, DLL_THREAD_ATTACH, NULL);
	loader_unlock();
}

void loader_thread_end(void)
{
	if (!ncallouts && !(g_exe->tls && g_exe->tls->AddressOfCallBacks)) return;
	loader_lock();
	tls_callbacks(g_exe, DLL_THREAD_DETACH, NULL);
	for (LIST_ENTRY *e = ldr.InInitializationOrderModuleList.Blink, *prev; e != &ldr.InInitializationOrderModuleList; e = prev) {
		struct module *m = CONTAINING_RECORD(e, struct module, e.InInitializationOrderLinks);
		prev = e->Blink;
		if (m->nothread || !(m->e.Flags & LDRP_ATTACH_CALLED)) continue;
		tls_callbacks(m, DLL_THREAD_DETACH, NULL);
		call_main(m, DLL_THREAD_DETACH, NULL);
	}
	loader_unlock();
}

EXPORT VOID NTAPI LdrShutdownThread(void) { loader_thread_end(); }

EXPORT BOOLEAN NTAPI RtlDllShutdownInProgress(void) { return ending; }

/* the other threads are gone already */
EXPORT VOID NTAPI LdrShutdownProcess(void)
{
	if (ending) return;
	ending = TRUE;
	ldr.ShutdownInProgress = TRUE;
	ldr.ShutdownThreadId = rx_teb()->ClientId.UniqueThread;
	tls_callbacks(g_exe, DLL_PROCESS_DETACH, (void *)1);
	for (LIST_ENTRY *e = ldr.InInitializationOrderModuleList.Blink, *prev; e != &ldr.InInitializationOrderModuleList; e = prev) {
		prev = e->Blink;
		stop(CONTAINING_RECORD(e, struct module, e.InInitializationOrderLinks), (void *)1);
	}
}

/* ---- exported ---------------------------------------------------------------------------------------------------- */

/* ours, for LoadLibraryEx: flags are its flags */
EXPORT NTSTATUS NTAPI RtxLoadDll(const WCHAR *name, ULONG flags, HANDLE *h)
{
	struct module *m;
	NTSTATUS st = module_load(name, NULL, flags, &m);
	*h = NT_SUCCESS(st) ? m->e.DllBase : NULL;
	return st;
}

EXPORT NTSTATUS NTAPI LdrLoadDll(PCWSTR path, PULONG flags, PCUNICODE_STRING name, PHANDLE h)
{
	WCHAR *w = wdup(name->Buffer, name->Length / 2);
	(void)path;
	NTSTATUS st = RtxLoadDll(w, flags ? *flags & (DONT_RESOLVE_DLL_REFERENCES | LOAD_WITH_ALTERED_SEARCH_PATH | 0x1f00) : 0, h);
	rx_free(w);
	return st;
}

EXPORT NTSTATUS NTAPI LdrUnloadDll(PVOID h)
{
	loader_lock();
	struct module *m = by_handle(h);
	if (m && !ending) unref(m);
	loader_unlock();
	return m ? STATUS_SUCCESS : STATUS_DLL_NOT_FOUND;
}

/* flags: 1 = do not count, 2 = pin */
EXPORT NTSTATUS NTAPI LdrGetDllHandleEx(ULONG flags, PCWSTR path, PULONG unused, PCUNICODE_STRING name, PHANDLE h)
{
	WCHAR w[1100];
	struct module *m = NULL;
	SIZE_T n = name->Length / 2;
	(void)path; (void)unused;
	*h = NULL;
	if (!n || n > 1000) return STATUS_DLL_NOT_FOUND;
	memcpy(w, name->Buffer, n * 2);
	w[n] = 0;
	const char *host = apiset_host(w);
	if (host) for (n = 0; (w[n] = host[n]); n++) ;
	loader_lock();
	if (has_path(w)) {
		WCHAR *full = rx_alloc(1100 * 2);
		RtlGetFullPathName_U(w, 1000 * 2, full, NULL);
		add_dll(full, 1100);
		for EACH(k) if (!k->failed && same_file(k, full)) { m = k; break; }
		rx_free(full);
	} else { add_dll(w, COUNT(w)); m = by_base(w); }
	if (m && m->refs >= 0) { if (flags & 2) m->refs = -1; else if (!(flags & 1)) m->refs++; }
	loader_unlock();
	if (!m) return STATUS_DLL_NOT_FOUND;
	*h = m->e.DllBase;
	return STATUS_SUCCESS;
}

EXPORT NTSTATUS NTAPI LdrGetDllHandle(PCWSTR path, PULONG flags, PCUNICODE_STRING name, PHANDLE h) { return LdrGetDllHandleEx(1, path, flags, name, h); }

EXPORT NTSTATUS NTAPI LdrAddRefDll(ULONG flags, PVOID h)
{
	loader_lock();
	struct module *m = by_handle(h);
	if (m && m->refs >= 0) { if (flags & 1) m->refs = -1; else m->refs++; }
	loader_unlock();
	return m ? STATUS_SUCCESS : STATUS_INVALID_PARAMETER;
}

EXPORT NTSTATUS NTAPI LdrGetProcedureAddress(PVOID h, const ANSI_STRING *name, ULONG ord, PVOID *fn)
{
	struct module *m = by_handle(h);
	if (!m) return STATUS_DLL_NOT_FOUND;
	*fn = module_export(m, name ? name->Buffer : NULL, name ? 0 : ord);
	if (!*fn) {
		if (g_trace & (TRACE_LOAD | TRACE_STUBS)) { if (name) RtxLog("GetProcAddress: %wZ has no %s", &m->e.BaseDllName, name->Buffer); else RtxLog("GetProcAddress: %wZ has no #%u", &m->e.BaseDllName, ord); }
		return name ? STATUS_ENTRYPOINT_NOT_FOUND : STATUS_ORDINAL_NOT_FOUND;
	}
	/* a forwarder may just have loaded a DLL */
	if (started) { loader_lock(); for (ULONG i = 0; i < m->ndeps; i++) start(m->deps[i], NULL); loader_unlock(); }
	if ((g_trace & TRACE_CALLS) && name) *fn = stub_trace(m, name->Buffer, *fn);
	return STATUS_SUCCESS;
}

EXPORT NTSTATUS NTAPI LdrGetProcedureAddressEx(PVOID h, const ANSI_STRING *name, ULONG ord, PVOID *fn, ULONG flags) { (void)flags; return LdrGetProcedureAddress(h, name, ord, fn); }
EXPORT NTSTATUS NTAPI LdrGetProcedureAddressForCaller(PVOID h, const ANSI_STRING *name, ULONG ord, PVOID *fn, ULONG flags, PVOID *caller) { (void)flags; (void)caller; return LdrGetProcedureAddress(h, name, ord, fn); }

EXPORT NTSTATUS NTAPI LdrFindEntryForAddress(PVOID p, PLDR_DATA_TABLE_ENTRY *e)
{
	struct module *m = module_of(p);
	*e = m ? &m->e : NULL;
	return m ? STATUS_SUCCESS : STATUS_NO_MORE_ENTRIES;
}

EXPORT NTSTATUS NTAPI LdrDisableThreadCalloutsForDll(PVOID h)
{
	loader_lock();
	struct module *m = by_handle(h);
	NTSTATUS st = !m ? STATUS_DLL_NOT_FOUND : m->tls ? STATUS_UNSUCCESSFUL : STATUS_SUCCESS;
	if (NT_SUCCESS(st) && !m->nothread) {
		m->nothread = TRUE;
		m->e.Flags |= LDRP_DONT_CALL_THREADS;
		if (m->e.Flags & LDRP_ATTACH_CALLED) ncallouts--;
	}
	loader_unlock();
	return st;
}

EXPORT NTSTATUS NTAPI LdrLockLoaderLock(ULONG flags, PULONG result, PULONG_PTR cookie)
{
	if (result) *result = 1;
	if (flags & 2) { if (!RtlTryEnterCriticalSection(&llock)) { if (result) *result = 2; return STATUS_SUCCESS; } }
	else loader_lock();
	if (cookie) *cookie = (ULONG_PTR)rx_teb()->ClientId.UniqueThread;
	return STATUS_SUCCESS;
}

EXPORT NTSTATUS NTAPI LdrUnlockLoaderLock(ULONG flags, ULONG_PTR cookie) { (void)flags; (void)cookie; loader_unlock(); return STATUS_SUCCESS; }

typedef VOID (NTAPI *enum_fn)(PLDR_DATA_TABLE_ENTRY, PVOID, BOOLEAN *);
EXPORT NTSTATUS NTAPI LdrEnumerateLoadedModules(ULONG unused, enum_fn fn, PVOID arg)
{
	BOOLEAN end = FALSE;
	(void)unused;
	loader_lock();
	for EACH(m) { fn(&m->e, arg, &end); if (end) break; }
	loader_unlock();
	return STATUS_SUCCESS;
}

/* SetDllDirectory: NULL = the default order again */
EXPORT NTSTATUS NTAPI LdrSetDllDirectory(PCUNICODE_STRING s)
{
	WCHAR *n = s && s->Buffer ? wdup(s->Buffer, s->Length / 2) : NULL, *old;
	loader_lock();
	old = dlldir;
	dlldir = n;
	loader_unlock();
	rx_free(old);
	return STATUS_SUCCESS;
}

EXPORT NTSTATUS NTAPI LdrGetDllDirectory(PUNICODE_STRING s)
{
	loader_lock();
	SIZE_T n = dlldir ? wlen(dlldir) * 2 : 0;
	NTSTATUS st = n + 2 > s->MaximumLength ? STATUS_BUFFER_TOO_SMALL : STATUS_SUCCESS;
	if (NT_SUCCESS(st)) { memcpy(s->Buffer, dlldir ? dlldir : L"", n + 2); s->Length = n; } else s->Length = n + 2;
	loader_unlock();
	return st;
}

EXPORT NTSTATUS NTAPI LdrAddDllDirectory(PCUNICODE_STRING s, PVOID *cookie)
{
	NTSTATUS st = STATUS_INSUFFICIENT_RESOURCES;
	loader_lock();
	for (ULONG i = 0; i < COUNT(userdirs); i++) if (!userdirs[i]) { *cookie = userdirs[i] = wdup(s->Buffer, s->Length / 2); st = STATUS_SUCCESS; break; }
	loader_unlock();
	return st;
}

EXPORT NTSTATUS NTAPI LdrRemoveDllDirectory(PVOID cookie)
{
	NTSTATUS st = STATUS_INVALID_PARAMETER;
	loader_lock();
	for (ULONG i = 0; i < COUNT(userdirs); i++) if (cookie && userdirs[i] == cookie) { userdirs[i] = NULL; rx_free(cookie); st = STATUS_SUCCESS; break; }
	loader_unlock();
	return st;
}

/* delay-loaded imports that the program leaves to the system (linker option /DELAYLOAD with the newer helper) */
EXPORT PVOID NTAPI LdrResolveDelayLoadedAPI(PVOID base, const IMAGE_DELAYLOAD_DESCRIPTOR *d, PVOID fail_dll, PVOID fail_sys, IMAGE_THUNK_DATA *thunk, ULONG flags)
{
	BYTE *b = base;
	HMODULE *slot = (HMODULE *)(b + d->ModuleHandleRVA);
	const char *dll = (const char *)b + d->DllNameRVA;
	struct module *m = module_of(base), *dep;
	WCHAR wide[128];
	(void)fail_dll; (void)fail_sys; (void)flags;
	utf8_to_16(dll, strlen(dll) + 1, wide, COUNT(wide));
	NTSTATUS st = module_load(wide, NULL, 0, &dep);
	SIZE_T i = thunk - (IMAGE_THUNK_DATA *)(b + d->ImportAddressTableRVA);
	const IMAGE_THUNK_DATA *want = (const IMAGE_THUNK_DATA *)(b + d->ImportNameTableRVA) + i;
	if (!NT_SUCCESS(st)) dep = NULL; else *slot = dep->e.DllBase;
	struct writable w;
	BOOL mine = unprotect(m, thunk, sizeof *thunk, &w);
	bind_one(m, dep, dll, want, thunk);
	if (mine) reprotect(&w);
	return (void *)thunk->u1.Function;
}

EXPORT NTSTATUS NTAPI LdrResolveDelayLoadsFromDll(PVOID a, LPCSTR b, ULONG c) { (void)a; (void)b; (void)c; return STATUS_SUCCESS; }

/* a copy of the list for K32EnumProcessModules and Toolhelp */
EXPORT ULONG NTAPI RtxModules(PVOID *base, ULONG max)
{
	ULONG n = 0;
	loader_lock();
	for EACH(m) { if (n < max) base[n] = m->e.DllBase; n++; }
	loader_unlock();
	return n;
}
