/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * image.c: reading PE images in memory: headers, directories, resources; and
 * the little pieces of code made for imports nobody provides.
 */
#include "ntdll.h"
#include "loader.h"

EXPORT NTSTATUS NTAPI RtlImageNtHeaderEx(ULONG flags, PVOID base, ULONG64 size, PIMAGE_NT_HEADERS *out)
{
	const IMAGE_DOS_HEADER *d = base;
	*out = NULL;
	if (!base || base == (void *)-1 || d->e_magic != IMAGE_DOS_SIGNATURE || d->e_lfanew <= 0 || d->e_lfanew > 0x10000000) return STATUS_INVALID_IMAGE_FORMAT;
	if (!(flags & 1) && (ULONG64)d->e_lfanew + sizeof(IMAGE_NT_HEADERS) > size) return STATUS_INVALID_IMAGE_FORMAT;
	IMAGE_NT_HEADERS *n = (void *)((BYTE *)base + d->e_lfanew);
	if (n->Signature != IMAGE_NT_SIGNATURE) return STATUS_INVALID_IMAGE_FORMAT;
	*out = n;
	return STATUS_SUCCESS;
}

EXPORT PIMAGE_NT_HEADERS NTAPI RtlImageNtHeader(PVOID base)
{
	IMAGE_NT_HEADERS *n;
	RtlImageNtHeaderEx(1, base, 0, &n);
	return n;
}

EXPORT PIMAGE_SECTION_HEADER NTAPI RtlImageRvaToSection(PIMAGE_NT_HEADERS n, PVOID base, ULONG rva)
{
	IMAGE_SECTION_HEADER *s = IMAGE_FIRST_SECTION(n);
	(void)base;
	for (ULONG i = 0; i < n->FileHeader.NumberOfSections; i++, s++) {
		ULONG size = s->Misc.VirtualSize > s->SizeOfRawData ? s->Misc.VirtualSize : s->SizeOfRawData;
		if (rva >= s->VirtualAddress && rva - s->VirtualAddress < size) return s;
	}
	return NULL;
}

/* base is a flat copy of the file */
EXPORT PVOID NTAPI RtlImageRvaToVa(PIMAGE_NT_HEADERS n, PVOID base, ULONG rva, PIMAGE_SECTION_HEADER *last)
{
	IMAGE_SECTION_HEADER *s = RtlImageRvaToSection(n, base, rva);
	if (last) *last = s;
	if (!s) return rva < n->OptionalHeader.SizeOfHeaders ? (BYTE *)base + rva : NULL;
	return rva - s->VirtualAddress < s->SizeOfRawData ? (BYTE *)base + s->PointerToRawData + rva - s->VirtualAddress : NULL;
}

/* low bit of base set: mapped as a data file (LOAD_LIBRARY_AS_DATAFILE), not as an image */
EXPORT PVOID NTAPI RtlImageDirectoryEntryToData(PVOID base, BOOLEAN image, USHORT which, PULONG size)
{
	if ((ULONG_PTR)base & 1) { base = (void *)((ULONG_PTR)base & ~3ull); image = FALSE; }
	base = (void *)((ULONG_PTR)base & ~3ull);
	IMAGE_NT_HEADERS *n = RtlImageNtHeader(base);
	const IMAGE_DATA_DIRECTORY *d;
	ULONG max;
	*size = 0;
	if (!n) return NULL;
	if (n->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
		const IMAGE_OPTIONAL_HEADER32 *o = (const void *)&n->OptionalHeader;
		d = o->DataDirectory;
		max = o->NumberOfRvaAndSizes;
	} else {
		d = n->OptionalHeader.DataDirectory;
		max = n->OptionalHeader.NumberOfRvaAndSizes;
	}
	if (which >= max || !d[which].VirtualAddress) return NULL;
	*size = d[which].Size;
	return image || d[which].VirtualAddress < n->OptionalHeader.SizeOfHeaders ? (BYTE *)base + d[which].VirtualAddress : RtlImageRvaToVa(n, base, d[which].VirtualAddress, NULL);
}

EXPORT PVOID NTAPI RtlImageDirectoryEntryToDataEx(PVOID base, BOOLEAN image, USHORT which, PULONG size) { return RtlImageDirectoryEntryToData(base, image, which, size); }

void *image_dir(void *base, int which, ULONG *size)
{
	void *p = RtlImageDirectoryEntryToData(base, TRUE, which, size);
	return *size ? p : NULL;
}

/* ---- resources: a tree of type, name, language ---------------------------------------------- */

static int res_cmp(const WCHAR *want, ULONG n, const IMAGE_RESOURCE_DIR_STRING_U *s)
{
	ULONG k = n < s->Length ? n : s->Length;
	for (ULONG i = 0; i < k; i++) { int d = (int)upc(want[i]) - (int)upc(s->NameString[i]); if (d) return d; }
	return (int)n - (int)s->Length;
}

static const IMAGE_RESOURCE_DIRECTORY_ENTRY *res_entry(const BYTE *root, const IMAGE_RESOURCE_DIRECTORY *dir, ULONG_PTR id)
{
	const IMAGE_RESOURCE_DIRECTORY_ENTRY *e = (const void *)(dir + 1);
	ULONG num = 0;
	BOOL isnum = !(id >> 16);
	if (isnum) num = id;
	else {
		const WCHAR *s = (const WCHAR *)id;
		if (*s == '#') { for (s++; *s >= '0' && *s <= '9'; s++) num = num * 10 + *s - '0'; isnum = TRUE; }
	}
	if (isnum) {
		e += dir->NumberOfNamedEntries;
		for (ULONG lo = 0, hi = dir->NumberOfIdEntries; lo < hi; ) {
			ULONG m = (lo + hi) / 2;
			if (e[m].Id == num) return &e[m];
			if (num < e[m].Id) hi = m; else lo = m + 1;
		}
		return NULL;
	}
	/* names are sorted by their upper case form, but not every tool does it right */
	ULONG n = wlen((const WCHAR *)id);
	for (ULONG i = 0; i < dir->NumberOfNamedEntries; i++) if (!res_cmp((const WCHAR *)id, n, (const void *)(root + e[i].NameOffset))) return &e[i];
	return NULL;
}

static NTSTATUS res_find(PVOID base, const ULONG_PTR *id, ULONG level, const void **out, BOOL dirwanted)
{
	ULONG size;
	const BYTE *root = RtlImageDirectoryEntryToData(base, !((ULONG_PTR)base & 1), IMAGE_DIRECTORY_ENTRY_RESOURCE, &size);
	const IMAGE_RESOURCE_DIRECTORY *dir = (const void *)root;
	if (!root) return STATUS_RESOURCE_DATA_NOT_FOUND;
	for (ULONG i = 0; i < level; i++) {
		const IMAGE_RESOURCE_DIRECTORY_ENTRY *e = NULL, *first = (const void *)(dir + 1);
		ULONG n = dir->NumberOfNamedEntries + dir->NumberOfIdEntries;
		if (i < 2) e = res_entry(root, dir, id[i]);
		else {
			/* language: exact, the same primary language, neutral, English, then whatever is there */
			ULONG want = id[2], user = user_lang();
			ULONG order[] = { want, PRIMARYLANGID(want), want ? want : user, PRIMARYLANGID(user), 0, MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US), LANG_ENGLISH };
			for (ULONG k = 0; k < COUNT(order) && !e; k++) if (k < 2 || !want || 1) e = res_entry(root, dir, order[k]);
			if (!e && n) e = first;
		}
		if (!e) return i == 0 ? STATUS_RESOURCE_TYPE_NOT_FOUND : i == 1 ? STATUS_RESOURCE_NAME_NOT_FOUND : STATUS_RESOURCE_LANG_NOT_FOUND;
		if (e->DataIsDirectory) dir = (const void *)(root + e->OffsetToDirectory);
		else { if (dirwanted) return STATUS_RESOURCE_DATA_NOT_FOUND; *out = root + e->OffsetToData; return STATUS_SUCCESS; }
	}
	if (!dirwanted) return STATUS_RESOURCE_DATA_NOT_FOUND;
	*out = dir;
	return STATUS_SUCCESS;
}

EXPORT NTSTATUS NTAPI LdrFindResource_U(PVOID base, const ULONG_PTR *id, ULONG level, PIMAGE_RESOURCE_DATA_ENTRY *e)
{
	const void *p = NULL;
	NTSTATUS st = res_find(base, id, level, &p, FALSE);
	*e = (void *)p;
	return st;
}

EXPORT NTSTATUS NTAPI LdrFindResourceDirectory_U(PVOID base, const ULONG_PTR *id, ULONG level, PVOID *dir)
{
	const void *p = NULL;
	NTSTATUS st = res_find(base, id, level, &p, TRUE);
	*dir = (void *)p;
	return st;
}

EXPORT NTSTATUS NTAPI LdrAccessResource(PVOID base, PIMAGE_RESOURCE_DATA_ENTRY e, PVOID *data, PULONG size)
{
	BOOL flat = (ULONG_PTR)base & 1;
	BYTE *b = (void *)((ULONG_PTR)base & ~3ull);
	if (data) *data = flat ? RtlImageRvaToVa(RtlImageNtHeader(b), b, e->OffsetToData, NULL) : b + e->OffsetToData;
	if (size) *size = e->Size;
	return STATUS_SUCCESS;
}

/* message tables (RT_MESSAGETABLE = 11): blocks of consecutive ids */
EXPORT NTSTATUS NTAPI RtlFindMessage(PVOID base, ULONG type, ULONG lang, ULONG id, const MESSAGE_RESOURCE_ENTRY **out)
{
	ULONG_PTR path[3] = { type, 1, lang };
	IMAGE_RESOURCE_DATA_ENTRY *e;
	void *p;
	NTSTATUS st = LdrFindResource_U(base, path, 3, &e);
	if (!NT_SUCCESS(st)) return st;
	LdrAccessResource(base, e, &p, NULL);
	const MESSAGE_RESOURCE_DATA *d = p;
	for (ULONG i = 0; i < d->NumberOfBlocks; i++) {
		if (id < d->Blocks[i].LowId || id > d->Blocks[i].HighId) continue;
		const MESSAGE_RESOURCE_ENTRY *m = (const void *)((const BYTE *)d + d->Blocks[i].OffsetToEntries);
		for (ULONG k = d->Blocks[i].LowId; k < id; k++) m = (const void *)((const BYTE *)m + m->Length);
		*out = m;
		return STATUS_SUCCESS;
	}
	return STATUS_MESSAGE_NOT_FOUND;
}

/* ---- stubs made at run time ---------------------------------------------------------------------- */

void missing_entry(void);
void trace_entry(void);

struct missing { const char *dll, *name; };
struct traced { void *fn; const char *dll, *name; };

static BYTE *stubs;
static ULONG nstubs;
static RTL_SRWLOCK slock;

/* 32 bytes that load one register with a pointer and jump */
/* 32 bytes of code */
static BYTE *slot(void)
{
	RtlAcquireSRWLockExclusive(&slock);
	if (!(nstubs & 2047)) {
		SIZE_T n = 65536;
		void *p = NULL;
		NtAllocateVirtualMemory(NtCurrentProcess(), &p, 0, &n, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
		stubs = p;
	}
	BYTE *c = stubs + (nstubs++ & 2047) * 32;
	RtlReleaseSRWLockExclusive(&slock);
	return c;
}

void missing_import(const struct missing *);
#ifdef _WIN64
static void *stub(BYTE rex, BYTE op, void *info, void (*to)(void))
{
	BYTE *c = slot();
	c[0] = rex; c[1] = op;                                  /* mov reg, info */
	*(UNALIGNED ULONG64 *)(c + 2) = (ULONG64)info;
	c[10] = 0x49; c[11] = 0xba;                             /* mov r10, to */
	*(UNALIGNED ULONG64 *)(c + 12) = (ULONG64)to;
	c[20] = 0x41; c[21] = 0xff; c[22] = 0xe2;               /* jmp r10 */
	return c;
}

#else
/* fn(arg), never to return: push arg; push 0; mov eax, fn; jmp eax */
static void *stub32(void *arg, void (*fn)(const struct missing *))
{
	BYTE *c = slot();
	c[0] = 0x68; *(UNALIGNED ULONG *)(c + 1) = (ULONG)arg;
	c[5] = 0x6a; c[6] = 0;
	c[7] = 0xb8; *(UNALIGNED ULONG *)(c + 8) = (ULONG)fn;
	c[12] = 0xff; c[13] = 0xe0;
	return c;
}
#endif

static const char *keep(const char *s) { SIZE_T n = strlen(s) + 1; return memcpy(rx_alloc(n), s, n); }

void *stub_missing(const char *dll, const char *name)
{
	struct missing *m = rx_alloc(sizeof *m);
	m->dll = keep(dll);
	m->name = keep(name);
#ifdef _WIN64
	return stub(0x48, 0xb8, m, missing_entry);              /* rax */
#else
	return stub32(m, missing_import);
#endif
}

#ifndef _WIN64
void *stub_trace(struct module *m, const char *name, void *fn) { (void)m; (void)name; return fn; }
#else
void *stub_trace(struct module *m, const char *name, void *fn)
{
	struct traced *t = rx_alloc(sizeof *t);
	char dll[64];
	/* data exports must stay as they are: only code is wrapped */
	const IMAGE_SECTION_HEADER *s = RtlImageRvaToSection(m->nt, m->e.DllBase, (BYTE *)fn - (BYTE *)m->e.DllBase);
	struct module *real = module_of(fn);
	if (real && real != m) s = RtlImageRvaToSection(real->nt, real->e.DllBase, (BYTE *)fn - (BYTE *)real->e.DllBase);
	if (!s || !(s->Characteristics & IMAGE_SCN_MEM_EXECUTE)) return fn;
	utf16_to_8(m->e.BaseDllName.Buffer, wlen(m->e.BaseDllName.Buffer) + 1, dll, sizeof dll);
	dll[63] = 0;
	t->fn = fn;
	t->dll = keep(dll);
	t->name = keep(name);
	return stub(0x49, 0xbb, t, trace_entry);                /* r11 */
}
#endif

void missing_import(const struct missing *m)
{
	RtxLog("the program calls %s in %s, which Ranix does not have", m->name, m->dll);
	EXCEPTION_RECORD r = { .ExceptionCode = STATUS_ENTRYPOINT_NOT_FOUND, .ExceptionFlags = EXCEPTION_NONCONTINUABLE, .NumberParameters = 2,
		.ExceptionInformation = { (ULONG_PTR)m->dll, (ULONG_PTR)m->name } };
	RtlRaiseException(&r);
}

void trace_call(const struct traced *t, const ULONG64 *r)
{
	/* r: r11 r10 rax r9 r8 rdx rcx return */
	RtxLog("%s!%s(%I64x, %I64x, %I64x, %I64x) from %p", t->dll, t->name, r[6], r[5], r[4], r[3], r[7]);
}
