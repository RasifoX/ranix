/* SPDX-License-Identifier: EUPL-1.2 */
/* memory.c: heaps, Global/LocalAlloc, virtual memory, file mappings, facts about the machine */
#include "k32.h"
#include <psapi.h>

/* ---- heaps (HeapAlloc, HeapReAlloc, HeapSize are forwarded to ntdll) -------------- */

EXPORT HANDLE WINAPI HeapCreate(DWORD flags, SIZE_T init, SIZE_T max) { HANDLE h = RtlCreateHeap(flags | (max ? 0 : HEAP_GROWABLE), NULL, max, init, NULL, NULL); if (!h) set_error(ERROR_NOT_ENOUGH_MEMORY); return h; }
EXPORT WINBOOL WINAPI HeapDestroy(HANDLE h) { if (!RtlDestroyHeap(h)) return TRUE; return fail(ERROR_INVALID_HANDLE); }
EXPORT WINBOOL WINAPI HeapFree(HANDLE h, DWORD flags, LPVOID p) { return RtlFreeHeap(h, flags, p); }
EXPORT HANDLE WINAPI GetProcessHeap(void) { return rx_peb()->ProcessHeap; }
EXPORT DWORD WINAPI GetProcessHeaps(DWORD n, PHANDLE h) { if (n) h[0] = rx_peb()->ProcessHeap; return 1; }
EXPORT WINBOOL WINAPI HeapValidate(HANDLE h, DWORD flags, LPCVOID p) { return RtlValidateHeap(h, flags, (void *)p); }
EXPORT SIZE_T WINAPI HeapCompact(HANDLE h, DWORD flags) { (void)h; (void)flags; return 0x100000; }
EXPORT WINBOOL WINAPI HeapSetInformation(HANDLE h, HEAP_INFORMATION_CLASS c, PVOID p, SIZE_T n) { (void)h; (void)c; (void)p; (void)n; return TRUE; }
EXPORT WINBOOL WINAPI HeapQueryInformation(HANDLE h, HEAP_INFORMATION_CLASS c, PVOID p, SIZE_T n, PSIZE_T need)
{
	(void)h;
	if (need) *need = 4;
	if (c != HeapCompatibilityInformation) return fail(ERROR_INVALID_PARAMETER);
	if (n < 4) return fail(ERROR_INSUFFICIENT_BUFFER);
	*(ULONG *)p = 2;                /* low-fragmentation heap */
	return TRUE;
}
NTDLL BOOLEAN NTAPI RtlLockHeap(PVOID);
NTDLL BOOLEAN NTAPI RtlUnlockHeap(PVOID);
EXPORT WINBOOL WINAPI HeapLock(HANDLE h) { return RtlLockHeap(h); }
EXPORT WINBOOL WINAPI HeapUnlock(HANDLE h) { return RtlUnlockHeap(h); }
EXPORT WINBOOL WINAPI HeapWalk(HANDLE h, LPPROCESS_HEAP_ENTRY e) { (void)h; (void)e; return fail(ERROR_NO_MORE_ITEMS); }
EXPORT WINBOOL WINAPI HeapSummary(HANDLE h, DWORD flags, LPHEAP_SUMMARY s) { (void)h; (void)flags; memset(s, 0, sizeof *s); return fail(ERROR_CALL_NOT_IMPLEMENTED); }

/* ---- Global and Local: fixed blocks are heap pointers; a movable block is a handle with a lock count ----- */

struct movable { ULONG magic; USHORT locks, flags; void *p; };
#define MOVABLE_MAGIC 0x4c564f4du
#define ISMOV(h) ((ULONG_PTR)(h) & 8)           /* the handle points 8 bytes into the struct: heap blocks are 16-aligned */

static struct movable *mov(HGLOBAL h)
{
	struct movable *m = (void *)((ULONG_PTR)h - 8);
	return ISMOV(h) && m->magic == MOVABLE_MAGIC ? m : NULL;
}

EXPORT HGLOBAL WINAPI GlobalAlloc(UINT flags, SIZE_T n)
{
	HANDLE heap = rx_peb()->ProcessHeap;
	DWORD z = flags & GMEM_ZEROINIT ? HEAP_ZERO_MEMORY : 0;
	if (!(flags & GMEM_MOVEABLE)) { void *p = RtlAllocateHeap(heap, z, n); if (!p) set_error(ERROR_NOT_ENOUGH_MEMORY); return p; }
	struct movable *m = mem_get(sizeof *m);
	if (!m) { set_error(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
	m->magic = MOVABLE_MAGIC;
	m->flags = flags & 0xff00;
	if (n && !(m->p = RtlAllocateHeap(heap, z, n))) { mem_put(m); set_error(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
	return (BYTE *)m + 8;
}

EXPORT LPVOID WINAPI GlobalLock(HGLOBAL h)
{
	if (!ISMOV(h)) return h;
	struct movable *m = mov(h);
	if (!m) { set_error(ERROR_INVALID_HANDLE); return NULL; }
	if (!m->p) { set_error(ERROR_DISCARDED); return NULL; }
	m->locks++;
	return m->p;
}

EXPORT WINBOOL WINAPI GlobalUnlock(HGLOBAL h)
{
	if (!ISMOV(h)) return TRUE;
	struct movable *m = mov(h);
	if (!m) return fail(ERROR_INVALID_HANDLE);
	if (!m->locks) return fail(ERROR_NOT_LOCKED);
	if (--m->locks) return TRUE;
	set_error(0);
	return FALSE;
}

EXPORT HGLOBAL WINAPI GlobalFree(HGLOBAL h)
{
	if (!h) return NULL;
	if (!ISMOV(h)) { if (RtlFreeHeap(rx_peb()->ProcessHeap, 0, h)) return NULL; set_error(ERROR_INVALID_HANDLE); return h; }
	struct movable *m = mov(h);
	if (!m) { set_error(ERROR_INVALID_HANDLE); return h; }
	m->magic = 0;
	mem_put(m->p);
	mem_put(m);
	return NULL;
}

EXPORT SIZE_T WINAPI GlobalSize(HGLOBAL h)
{
	struct movable *m = NULL;
	if (!h || (ISMOV(h) && !(m = mov(h)))) { set_error(ERROR_INVALID_HANDLE); return 0; }
	void *p = m ? m->p : h;
	return p ? RtlSizeHeap(rx_peb()->ProcessHeap, 0, p) : 0;
}

EXPORT HGLOBAL WINAPI GlobalReAlloc(HGLOBAL h, SIZE_T n, UINT flags)
{
	HANDLE heap = rx_peb()->ProcessHeap;
	DWORD z = flags & GMEM_ZEROINIT ? HEAP_ZERO_MEMORY : 0;
	if (!ISMOV(h)) {
		if (flags & GMEM_MODIFY) return h;
		void *p = RtlReAllocateHeap(heap, z, h, n);
		if (!p) set_error(ERROR_NOT_ENOUGH_MEMORY);
		return p;
	}
	struct movable *m = mov(h);
	if (!m) { set_error(ERROR_INVALID_HANDLE); return NULL; }
	if (flags & GMEM_MODIFY) return h;
	void *p = m->p ? RtlReAllocateHeap(heap, z, m->p, n) : RtlAllocateHeap(heap, z, n);
	if (!p) { set_error(ERROR_NOT_ENOUGH_MEMORY); return NULL; }
	m->p = p;
	return h;
}

EXPORT HGLOBAL WINAPI GlobalHandle(LPCVOID p) { return (HGLOBAL)p; }
EXPORT UINT WINAPI GlobalFlags(HGLOBAL h) { struct movable *m = mov(h); return m ? m->locks | m->flags : 0; }
EXPORT HLOCAL WINAPI LocalAlloc(UINT f, SIZE_T n) { return GlobalAlloc(f, n); }
EXPORT HLOCAL WINAPI LocalReAlloc(HLOCAL h, SIZE_T n, UINT f) { return GlobalReAlloc(h, n, f); }
EXPORT LPVOID WINAPI LocalLock(HLOCAL h) { return GlobalLock(h); }
EXPORT WINBOOL WINAPI LocalUnlock(HLOCAL h) { return GlobalUnlock(h); }
EXPORT HLOCAL WINAPI LocalFree(HLOCAL h) { return GlobalFree(h); }
EXPORT SIZE_T WINAPI LocalSize(HLOCAL h) { return GlobalSize(h); }
EXPORT HLOCAL WINAPI LocalHandle(LPCVOID p) { return (HLOCAL)p; }
EXPORT UINT WINAPI LocalFlags(HLOCAL h) { return GlobalFlags(h); }
EXPORT VOID WINAPI GlobalMemoryStatus(LPMEMORYSTATUS s)
{
	MEMORYSTATUSEX x = { .dwLength = sizeof x };
	GlobalMemoryStatusEx(&x);
	*s = (MEMORYSTATUS){ sizeof *s, x.dwMemoryLoad, x.ullTotalPhys, x.ullAvailPhys, x.ullTotalPageFile, x.ullAvailPageFile, x.ullTotalVirtual, x.ullAvailVirtual };
}

/* ---- virtual memory ---------------------------------------------------------------------------------------------- */

EXPORT LPVOID WINAPI VirtualAllocEx(HANDLE p, LPVOID at, SIZE_T n, DWORD type, DWORD prot)
{
	if (at && (ULONG_PTR)at < 0x10000) { set_error(ERROR_INVALID_PARAMETER); return NULL; }
	return good(NtAllocateVirtualMemory(p, &at, 0, &n, type, prot)) ? at : NULL;
}
EXPORT LPVOID WINAPI VirtualAlloc(LPVOID at, SIZE_T n, DWORD type, DWORD prot) { return VirtualAllocEx(NtCurrentProcess(), at, n, type, prot); }
EXPORT LPVOID WINAPI VirtualAllocExNuma(HANDLE p, LPVOID at, SIZE_T n, DWORD type, DWORD prot, DWORD node) { (void)node; return VirtualAllocEx(p, at, n, type, prot); }
EXPORT PVOID WINAPI VirtualAlloc2(HANDLE p, PVOID at, SIZE_T n, ULONG type, ULONG prot, MEM_EXTENDED_PARAMETER *x, ULONG count) { (void)x; (void)count; return VirtualAllocEx(p ? p : NtCurrentProcess(), at, n, type, prot); }
EXPORT WINBOOL WINAPI VirtualFreeEx(HANDLE p, LPVOID at, SIZE_T n, DWORD type)
{
	if ((type & MEM_RELEASE) && n && !(type & 2 /* keep as placeholder */)) return fail(ERROR_INVALID_PARAMETER);
	return good(NtFreeVirtualMemory(p, &at, &n, type));
}
EXPORT WINBOOL WINAPI VirtualFree(LPVOID at, SIZE_T n, DWORD type) { return VirtualFreeEx(NtCurrentProcess(), at, n, type); }
EXPORT WINBOOL WINAPI VirtualProtectEx(HANDLE p, LPVOID at, SIZE_T n, DWORD prot, PDWORD old)
{
	ULONG o;
	if (!old) return fail(ERROR_NOACCESS);
	if (!good(NtProtectVirtualMemory(p, &at, &n, prot, &o))) return FALSE;
	*old = o;
	return TRUE;
}
EXPORT WINBOOL WINAPI VirtualProtect(LPVOID at, SIZE_T n, DWORD prot, PDWORD old) { return VirtualProtectEx(NtCurrentProcess(), at, n, prot, old); }
EXPORT SIZE_T WINAPI VirtualQueryEx(HANDLE p, LPCVOID at, PMEMORY_BASIC_INFORMATION i, SIZE_T n) { SIZE_T r = 0; return good(NtQueryVirtualMemory(p, at, MemoryBasicInformation, i, n, &r)) ? r : 0; }
EXPORT SIZE_T WINAPI VirtualQuery(LPCVOID at, PMEMORY_BASIC_INFORMATION i, SIZE_T n) { return VirtualQueryEx(NtCurrentProcess(), at, i, n); }
EXPORT WINBOOL WINAPI VirtualLock(LPVOID at, SIZE_T n) { return good(NtLockVirtualMemory(NtCurrentProcess(), &at, &n, 1)); }
EXPORT WINBOOL WINAPI VirtualUnlock(LPVOID at, SIZE_T n) { return good(NtUnlockVirtualMemory(NtCurrentProcess(), &at, &n, 1)); }
EXPORT DWORD WINAPI DiscardVirtualMemory(PVOID at, SIZE_T n) { return VirtualAlloc(at, n, MEM_RESET, PAGE_READWRITE) ? 0 : last_error(); }
EXPORT UINT WINAPI GetWriteWatch(DWORD flags, PVOID at, SIZE_T n, PVOID *a, ULONG_PTR *count, LPDWORD gran) { ULONG g; if (!good(NtGetWriteWatch(NtCurrentProcess(), flags, at, n, a, count, &g))) return ~0u; *gran = g; return 0; }
EXPORT UINT WINAPI ResetWriteWatch(LPVOID at, SIZE_T n) { return good(NtResetWriteWatch(NtCurrentProcess(), at, n)) ? 0 : ~0u; }
EXPORT WINBOOL WINAPI ReadProcessMemory(HANDLE p, LPCVOID at, LPVOID out, SIZE_T n, SIZE_T *got) { SIZE_T g = 0; NTSTATUS st = NtReadVirtualMemory(p, at, out, n, &g); if (got) *got = g; return good(st); }
EXPORT WINBOOL WINAPI WriteProcessMemory(HANDLE p, LPVOID at, LPCVOID in, SIZE_T n, SIZE_T *got) { SIZE_T g = 0; NTSTATUS st = NtWriteVirtualMemory(p, at, in, n, &g); if (got) *got = g; return good(st); }
EXPORT WINBOOL WINAPI FlushInstructionCache(HANDLE p, LPCVOID at, SIZE_T n) { return good(NtFlushInstructionCache(p, at, n)); }
EXPORT VOID WINAPI FlushProcessWriteBuffers(void) { NtFlushProcessWriteBuffers(); }
EXPORT SIZE_T WINAPI GetLargePageMinimum(void) { return 0; }

EXPORT WINBOOL WINAPI IsBadReadPtr(const VOID *p, UINT_PTR n)
{
	MEMORY_BASIC_INFORMATION i;
	for (const BYTE *a = p, *e = a + n; a < e; a = (const BYTE *)i.BaseAddress + i.RegionSize)
		if (!VirtualQuery(a, &i, sizeof i) || i.State != MEM_COMMIT || (i.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return TRUE;
	return FALSE;
}
EXPORT WINBOOL WINAPI IsBadWritePtr(LPVOID p, UINT_PTR n)
{
	MEMORY_BASIC_INFORMATION i;
	for (BYTE *a = p, *e = a + n; a < e; a = (BYTE *)i.BaseAddress + i.RegionSize)
		if (!VirtualQuery(a, &i, sizeof i) || i.State != MEM_COMMIT || !(i.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) || (i.Protect & PAGE_GUARD)) return TRUE;
	return FALSE;
}
EXPORT WINBOOL WINAPI IsBadCodePtr(FARPROC p) { return IsBadReadPtr((void *)p, 1); }
EXPORT WINBOOL WINAPI IsBadStringPtrA(LPCSTR s, UINT_PTR n) { return IsBadReadPtr(s, n ? 1 : 0); }
EXPORT WINBOOL WINAPI IsBadStringPtrW(LPCWSTR s, UINT_PTR n) { return IsBadReadPtr(s, n ? 2 : 0); }

/* ---- file mappings ---------------------------------------------------------------------------------------------------- */

EXPORT HANDLE WINAPI CreateFileMappingW(HANDLE file, LPSECURITY_ATTRIBUTES sa, DWORD prot, DWORD hi, DWORD lo, LPCWSTR name)
{
	WCHAR buf[MAX_PATH + 20];
	UNICODE_STRING u;
	OBJECT_ATTRIBUTES oa;
	LARGE_INTEGER size = { .LowPart = lo, .HighPart = hi };
	HANDLE h = NULL;
	ULONG kind = prot & 0xffff0000, access = SECTION_QUERY | SECTION_MAP_READ | STANDARD_RIGHTS_REQUIRED;
	prot &= 0xffff;
	if (prot == PAGE_READWRITE || prot == PAGE_EXECUTE_READWRITE || prot == PAGE_WRITECOPY || prot == PAGE_EXECUTE_WRITECOPY) access |= SECTION_MAP_WRITE;
	if (prot >= PAGE_EXECUTE) access |= SECTION_MAP_EXECUTE;
	if (file == INVALID_HANDLE_VALUE) { file = NULL; if (!size.QuadPart) { set_error(ERROR_INVALID_PARAMETER); return NULL; } }
	object_name(&oa, &u, buf, name, sa);
	NTSTATUS st = NtCreateSection(&h, access, &oa, size.QuadPart ? &size : NULL, prot, kind ? kind : SEC_COMMIT, file);
	if (!good(st)) return NULL;
	set_error(st == STATUS_OBJECT_NAME_EXISTS ? ERROR_ALREADY_EXISTS : 0);
	return h;
}
EXPORT HANDLE WINAPI CreateFileMappingA(HANDLE f, LPSECURITY_ATTRIBUTES sa, DWORD prot, DWORD hi, DWORD lo, LPCSTR name) { WTMP(w, name); return CreateFileMappingW(f, sa, prot, hi, lo, w.s); }
EXPORT HANDLE WINAPI CreateFileMappingNumaW(HANDLE f, LPSECURITY_ATTRIBUTES sa, DWORD prot, DWORD hi, DWORD lo, LPCWSTR name, DWORD node) { (void)node; return CreateFileMappingW(f, sa, prot, hi, lo, name); }
EXPORT HANDLE WINAPI OpenFileMappingW(DWORD access, WINBOOL inherit, LPCWSTR name)
{
	WCHAR buf[MAX_PATH + 20];
	UNICODE_STRING u;
	OBJECT_ATTRIBUTES oa;
	SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, inherit };
	HANDLE h;
	if (access == FILE_MAP_COPY) access = FILE_MAP_READ;
	return good(NtOpenSection(&h, access, object_name(&oa, &u, buf, name, &sa))) ? h : NULL;
}
EXPORT HANDLE WINAPI OpenFileMappingA(DWORD access, WINBOOL inherit, LPCSTR name) { WTMP(w, name); return OpenFileMappingW(access, inherit, w.s); }

EXPORT LPVOID WINAPI MapViewOfFileEx(HANDLE h, DWORD access, DWORD hi, DWORD lo, SIZE_T n, LPVOID at)
{
	LARGE_INTEGER off = { .LowPart = lo, .HighPart = hi };
	BOOL x = access & FILE_MAP_EXECUTE;
	ULONG prot = (access & 0xf001f) == FILE_MAP_COPY ? (x ? PAGE_EXECUTE_WRITECOPY : PAGE_WRITECOPY) : access & FILE_MAP_WRITE ? (x ? PAGE_EXECUTE_READWRITE : PAGE_READWRITE) :
		access & FILE_MAP_READ ? (x ? PAGE_EXECUTE_READ : PAGE_READONLY) : PAGE_NOACCESS;
	return good(NtMapViewOfSection(h, NtCurrentProcess(), &at, 0, 0, &off, &n, ViewShare, 0, prot)) ? at : NULL;
}
EXPORT LPVOID WINAPI MapViewOfFile(HANDLE h, DWORD access, DWORD hi, DWORD lo, SIZE_T n) { return MapViewOfFileEx(h, access, hi, lo, n, NULL); }
EXPORT LPVOID WINAPI MapViewOfFileExNuma(HANDLE h, DWORD access, DWORD hi, DWORD lo, SIZE_T n, LPVOID at, DWORD node) { (void)node; return MapViewOfFileEx(h, access, hi, lo, n, at); }
EXPORT WINBOOL WINAPI UnmapViewOfFile(LPCVOID p) { return good(NtUnmapViewOfSection(NtCurrentProcess(), (void *)p)); }
EXPORT WINBOOL WINAPI UnmapViewOfFileEx(PVOID p, ULONG flags) { (void)flags; return UnmapViewOfFile(p); }
EXPORT WINBOOL WINAPI FlushViewOfFile(LPCVOID p, SIZE_T n) { IO_STATUS_BLOCK io; NTSTATUS st = NtFlushVirtualMemory(NtCurrentProcess(), &p, &n, &io); return st == STATUS_NOT_MAPPED_DATA || good(st); }

/* ---- the machine ------------------------------------------------------------------------------------------------------------ */

EXPORT VOID WINAPI GetSystemInfo(LPSYSTEM_INFO s)
{
	struct { USHORT arch, level, revision, max; ULONG features; } c;
	DWORD n = rx_peb()->NumberOfProcessors;
	NtQuerySystemInformation(1, &c, sizeof c, NULL);
	memset(s, 0, sizeof *s);
	if (n > 64) n = 64;             /* one processor group */
	s->wProcessorArchitecture = OUR_MACHINE == IMAGE_FILE_MACHINE_I386 ? PROCESSOR_ARCHITECTURE_INTEL : PROCESSOR_ARCHITECTURE_AMD64;
	s->dwPageSize = 4096;
	s->lpMinimumApplicationAddress = (void *)0x10000;
	s->lpMaximumApplicationAddress = (void *)(ULONG_PTR)(sizeof(void *) == 8 ? 0x7ffffffeffff : 0x7ffeffff);
	s->dwActiveProcessorMask = n == 64 ? ~0ull : (1ull << n) - 1;
	s->dwNumberOfProcessors = n;
	s->dwProcessorType = PROCESSOR_AMD_X8664;
	s->dwAllocationGranularity = 65536;
	s->wProcessorLevel = c.level;
	s->wProcessorRevision = c.revision;
}
EXPORT VOID WINAPI GetNativeSystemInfo(LPSYSTEM_INFO s) { GetSystemInfo(s); }

EXPORT WINBOOL WINAPI GlobalMemoryStatusEx(LPMEMORYSTATUSEX s)
{
	ULONG64 v[5];
	if (s->dwLength != sizeof *s) return fail(ERROR_INVALID_PARAMETER);
	RtxMemory(v);
	s->ullTotalPhys = v[0];
	s->ullAvailPhys = v[1];
	s->dwMemoryLoad = v[0] ? (v[0] - v[1]) * 100 / v[0] : 0;
	s->ullTotalPageFile = v[0] + v[2];
	s->ullAvailPageFile = v[1] + v[3];
	s->ullTotalVirtual = sizeof(void *) == 8 ? 0x7ffffffe0000 : 0x7ffe0000;
	s->ullAvailVirtual = sizeof(void *) == 8 ? 0x7ffffffe0000 - 0x100000000 : 0x60000000;      /* a guess: nobody counts it */
	s->ullAvailExtendedVirtual = 0;
	return TRUE;
}
EXPORT WINBOOL WINAPI GetPhysicallyInstalledSystemMemory(PULONGLONG kb) { ULONG64 v[5]; RtxMemory(v); *kb = UP(v[0], 1ull << 28) / 1024; return TRUE; }

EXPORT WINBOOL WINAPI GetLogicalProcessorInformation(PSYSTEM_LOGICAL_PROCESSOR_INFORMATION p, PDWORD n)
{
	ULONG need;
	NTSTATUS st = NtQuerySystemInformation(73, p, *n, &need);
	*n = need;
	return st == STATUS_INFO_LENGTH_MISMATCH ? fail(ERROR_INSUFFICIENT_BUFFER) : good(st);
}
NTDLL NTSTATUS NTAPI NtQuerySystemInformationEx(ULONG, PVOID, ULONG, PVOID, ULONG, PULONG);
EXPORT WINBOOL WINAPI GetLogicalProcessorInformationEx(LOGICAL_PROCESSOR_RELATIONSHIP r, PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX p, PDWORD n)
{
	ULONG need, rel = r;
	NTSTATUS st = NtQuerySystemInformationEx(107, &rel, 4, p, *n, &need);
	*n = need;
	return st == STATUS_INFO_LENGTH_MISMATCH ? fail(ERROR_INSUFFICIENT_BUFFER) : good(st);
}

static DWORD cpus(void) { return rx_peb()->NumberOfProcessors; }
/* every processor as a set of its own, as Windows numbers them (from 0x100); which share a core or a cache, and how
 * fast a core is, is what GetLogicalProcessorInformationEx says. */
struct cpuset { DWORD size, type, id; WORD group; BYTE cpu, core, cache, node, efficiency, flags; DWORD zero; DWORD64 tag; };
_Static_assert(sizeof(struct cpuset) == 32, "SYSTEM_CPU_SET_INFORMATION");
static void cpuset_mark(struct cpuset *s, DWORD n, LOGICAL_PROCESSOR_RELATIONSHIP rel)
{
	DWORD len = 0;
	if (GetLogicalProcessorInformationEx(rel, NULL, &len) || !len) return;
	BYTE *b = mem_get(len);
	if (!b) return;
	if (GetLogicalProcessorInformationEx(rel, (void *)b, &len)) for (DWORD at = 0; at < len; ) {
		SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *r = (void *)(b + at);
		if (!r->Size) break;
		at += r->Size;                    /* EfficiencyClass is the byte after Flags; older headers do not name it */
		int core = rel == RelationProcessorCore;
		if (!core && r->Cache.Level != 3) continue;
		GROUP_AFFINITY *g = core ? r->Processor.GroupMask : &r->Cache.GroupMask;
		int low = -1;                     /* the first of them gives the number */
		for (DWORD i = 0; i < n; i++) {
			if (s[i].group != g->Group || !(g->Mask >> s[i].cpu & 1)) continue;
			if (low < 0) low = s[i].cpu;
			if (core) { s[i].core = (BYTE)low; s[i].efficiency = b[at - r->Size + 9]; } else s[i].cache = (BYTE)low;
		}
	}
	mem_put(b);
}
EXPORT WINBOOL WINAPI GetSystemCpuSetInformation(PVOID out, ULONG len, PULONG need, HANDLE p, ULONG flags)
{
	DWORD n = cpus();
	struct cpuset *s = out;
	(void)p;
	if (flags) return fail(ERROR_INVALID_PARAMETER);
	*need = n * sizeof *s;
	if (len < *need) return fail(ERROR_INSUFFICIENT_BUFFER);
	for (DWORD i = 0; i < n; i++) s[i] = (struct cpuset){ .size = sizeof *s, .id = 0x100 + i, .group = (WORD)(i / 64), .cpu = (BYTE)(i % 64), .core = (BYTE)(i % 64) };
	cpuset_mark(s, n, RelationProcessorCore);
	cpuset_mark(s, n, RelationCache);
	return TRUE;
}
EXPORT DWORD WINAPI GetActiveProcessorCount(WORD group) { return group == ALL_PROCESSOR_GROUPS ? cpus() : cpus() > group * 64u ? (cpus() - group * 64u > 64 ? 64 : cpus() - group * 64u) : 0; }
EXPORT DWORD WINAPI GetMaximumProcessorCount(WORD group) { return GetActiveProcessorCount(group); }
EXPORT WORD WINAPI GetActiveProcessorGroupCount(void) { return (cpus() + 63) / 64; }
EXPORT WORD WINAPI GetMaximumProcessorGroupCount(void) { return (cpus() + 63) / 64; }
EXPORT VOID WINAPI GetCurrentProcessorNumberEx(PPROCESSOR_NUMBER p) { DWORD n = GetCurrentProcessorNumber(); p->Group = n / 64; p->Number = n % 64; p->Reserved = 0; }
/* one memory node: how several are used is not described to programs */
EXPORT WINBOOL WINAPI GetNumaHighestNodeNumber(PULONG n) { *n = 0; return TRUE; }
EXPORT WINBOOL WINAPI GetNumaNodeProcessorMaskEx(USHORT node, PGROUP_AFFINITY a) { memset(a, 0, sizeof *a); if (node) return fail(ERROR_INVALID_PARAMETER); DWORD n = GetActiveProcessorCount(0); a->Mask = n >= 64 ? ~0ull : (1ull << n) - 1; return TRUE; }
EXPORT WINBOOL WINAPI GetNumaNodeProcessorMask(UCHAR node, PULONGLONG m) { GROUP_AFFINITY a; if (!GetNumaNodeProcessorMaskEx(node, &a)) return FALSE; *m = a.Mask; return TRUE; }
EXPORT WINBOOL WINAPI GetNumaProcessorNode(UCHAR p, PUCHAR node) { (void)p; *node = 0; return TRUE; }
EXPORT WINBOOL WINAPI GetNumaProcessorNodeEx(PPROCESSOR_NUMBER p, PUSHORT node) { (void)p; *node = 0; return TRUE; }
EXPORT WINBOOL WINAPI GetNumaAvailableMemoryNodeEx(USHORT node, PULONGLONG n) { ULONG64 v[5]; if (node) return fail(ERROR_INVALID_PARAMETER); RtxMemory(v); *n = v[1]; return TRUE; }
EXPORT WINBOOL WINAPI GetNumaAvailableMemoryNode(UCHAR node, PULONGLONG n) { return GetNumaAvailableMemoryNodeEx(node, n); }

EXPORT WINBOOL WINAPI IsProcessorFeaturePresent(DWORD f)
{
	ULONG a, b, c, d, b7 = 0, c7 = 0, t;
	__asm__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
	__asm__("cpuid" : "=a"(t), "=b"(b7), "=c"(c7), "=d"(t) : "a"(7), "c"(0));
	BOOL ymm = FALSE, zmm = FALSE;
	if (c >> 27 & 1) { ULONG lo, hi; __asm__("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0)); ymm = (lo & 6) == 6; zmm = (lo & 0xe6) == 0xe6; }
	switch (f) {
	case PF_COMPARE_EXCHANGE_DOUBLE: case PF_MMX_INSTRUCTIONS_AVAILABLE: case PF_XMMI_INSTRUCTIONS_AVAILABLE: case PF_RDTSC_INSTRUCTION_AVAILABLE:
	case PF_PAE_ENABLED: case PF_XMMI64_INSTRUCTIONS_AVAILABLE: case PF_NX_ENABLED: case PF_FASTFAIL_AVAILABLE: return TRUE;
	case PF_SSE3_INSTRUCTIONS_AVAILABLE: return c & 1;
	case PF_COMPARE_EXCHANGE128: return c >> 13 & 1;
	case PF_COMPARE64_EXCHANGE128: return FALSE;
	case PF_XSAVE_ENABLED: return c >> 27 & 1;
	case 36: return c >> 9 & 1;                     /* SSSE3 */
	case 37: return c >> 19 & 1;                    /* SSE4.1 */
	case 38: return c >> 20 & 1;                    /* SSE4.2 */
	case 39: return ymm && (c >> 28 & 1);           /* AVX */
	case 40: return ymm && (b7 >> 5 & 1);           /* AVX2 */
	case 41: return zmm && (b7 >> 16 & 1);          /* AVX-512F */
	}
	return FALSE;
}
EXPORT DWORD64 WINAPI GetEnabledXStateFeatures(void) { ULONG a, b, c, d, lo = 3, hi; __asm__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0)); if (c >> 27 & 1) __asm__("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0)); return lo & 0xe7; }

EXPORT WINBOOL WINAPI K32GetProcessMemoryInfo(HANDLE p, PPROCESS_MEMORY_COUNTERS c, DWORD n)
{
	SIZE_T v[11] = { 0 };                   /* VM_COUNTERS: peak virtual, virtual, faults, peak working set, working set, pools, page file, peak */
	if (n < sizeof *c) return fail(ERROR_INSUFFICIENT_BUFFER);
	if (!good(NtQueryInformationProcess(p, ProcessVmCounters, v, sizeof v, NULL))) return FALSE;
	memset(c, 0, n);
	c->cb = sizeof *c;
	c->PageFaultCount = v[2];
	c->PeakWorkingSetSize = v[3]; c->WorkingSetSize = v[4];
	c->QuotaPeakPagedPoolUsage = v[5]; c->QuotaPagedPoolUsage = v[6]; c->QuotaPeakNonPagedPoolUsage = v[7]; c->QuotaNonPagedPoolUsage = v[8];
	c->PagefileUsage = v[9]; c->PeakPagefileUsage = v[10];
	if (n >= sizeof(PROCESS_MEMORY_COUNTERS_EX)) { ((PROCESS_MEMORY_COUNTERS_EX *)c)->PrivateUsage = v[9]; c->cb = sizeof(PROCESS_MEMORY_COUNTERS_EX); }
	return TRUE;
}
EXPORT WINBOOL WINAPI K32EmptyWorkingSet(HANDLE p) { (void)p; return TRUE; }
EXPORT WINBOOL WINAPI SetProcessWorkingSetSize(HANDLE p, SIZE_T lo, SIZE_T hi) { (void)p; (void)lo; (void)hi; return TRUE; }
EXPORT WINBOOL WINAPI SetProcessWorkingSetSizeEx(HANDLE p, SIZE_T lo, SIZE_T hi, DWORD f) { (void)p; (void)lo; (void)hi; (void)f; return TRUE; }
EXPORT WINBOOL WINAPI GetProcessWorkingSetSize(HANDLE p, PSIZE_T lo, PSIZE_T hi) { (void)p; *lo = 200 * 1024; *hi = 1380 * 1024; return TRUE; }
EXPORT WINBOOL WINAPI GetProcessWorkingSetSizeEx(HANDLE p, PSIZE_T lo, PSIZE_T hi, PDWORD f) { *f = 0; return GetProcessWorkingSetSize(p, lo, hi); }
EXPORT WINBOOL WINAPI GetSystemFileCacheSize(PSIZE_T lo, PSIZE_T hi, PDWORD f) { *lo = 1 << 20; *hi = sizeof(PVOID) == 8 ? (SIZE_T)(1ull << 40) : 1u << 30; *f = 0; return TRUE; }
EXPORT WINBOOL WINAPI K32GetPerformanceInfo(PPERFORMANCE_INFORMATION p, DWORD n)
{
	ULONG64 v[5];
	if (n < sizeof *p) return fail(ERROR_BAD_LENGTH);
	RtxMemory(v);
	memset(p, 0, sizeof *p);
	p->cb = sizeof *p; p->PageSize = 4096;
	p->PhysicalTotal = v[0] / 4096; p->PhysicalAvailable = v[1] / 4096; p->SystemCache = v[4] / 4096;
	p->CommitTotal = p->CommitPeak = (v[0] - v[1]) / 4096; p->CommitLimit = (v[0] + v[2]) / 4096;
	p->ProcessCount = p->ThreadCount = p->HandleCount = 100;
	return TRUE;
}
