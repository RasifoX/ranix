/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * sysinfo.c: facts about the machine and its processes for
 * NtQuerySystemInformation, read from the Linux interface of the kernel.
 */
#include "ntdll.h"

static ULONG64 number(const char **p) { ULONG64 v = 0; while (**p && (**p < '0' || **p > '9')) (*p)++; while (**p >= '0' && **p <= '9') v = v * 10 + *(*p)++ - '0'; return v; }

static SIZE_T slurp(const char *path, char *b, SIZE_T max)
{
	int f = lx(LX_open, path, 0x80000 /* O_CLOEXEC */, 0);
	SIZE_T n = 0;
	LONG_PTR k;
	*b = 0;
	if (f < 0) return 0;
	while (n + 1 < max && (k = lx(LX_read, f, b + n, max - 1 - n)) > 0) n += k;
	lx(LX_close, f);
	b[n] = 0;
	return n;
}

static ULONG64 meminfo(const char *b, const char *key) { const char *p = strstr(b, key); return p ? number(&p) * 1024 : 0; }

/* ours, for GlobalMemoryStatusEx and GetPerformanceInfo: total, available, swap total, swap free, cached */
EXPORT VOID NTAPI RtxMemory(ULONG64 *v)
{
	char b[4096];
	slurp("/proc/meminfo", b, sizeof b);
	v[0] = meminfo(b, "MemTotal:"); v[1] = meminfo(b, "MemAvailable:"); v[2] = meminfo(b, "SwapTotal:"); v[3] = meminfo(b, "SwapFree:"); v[4] = meminfo(b, "\nCached:");
}

/* ---- processors ------------------------------------------------------------------------------------- */

struct cpu { ULONG core, package; };

static ULONG file_number(const char *fmt, ULONG cpu, ULONG other)
{
	char p[128], b[64];
	const char *s = b;
	rx_snprintf(p, sizeof p, fmt, cpu);
	return slurp(p, b, sizeof b) ? (ULONG)number(&s) : other;
}

static ULONG cpus(struct cpu *c, ULONG max)
{
	ULONG n = rx_peb()->NumberOfProcessors;
	if (n > max) n = max;
	for (ULONG i = 0; i < n; i++) {
		c[i].core = file_number("/sys/devices/system/cpu/cpu%u/topology/core_id", i, i);
		c[i].package = file_number("/sys/devices/system/cpu/cpu%u/topology/physical_package_id", i, 0);
	}
	return n;
}

static ULONG size_text(const char *s) { ULONG v = number(&s); return *s == 'K' ? v << 10 : *s == 'M' ? v << 20 : v; }

static BOOL cache(ULONG i, CACHE_DESCRIPTOR *d, ULONG *shared)
{
	char p[128], b[256];
	rx_snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu0/cache/index%u/size", i);
	if (!slurp(p, b, sizeof b)) return FALSE;
	d->Size = size_text(b);
	d->Level = file_number("/sys/devices/system/cpu/cpu0/cache/index%u/level", i, 1);
	d->LineSize = file_number("/sys/devices/system/cpu/cpu0/cache/index%u/coherency_line_size", i, 64);
	d->Associativity = file_number("/sys/devices/system/cpu/cpu0/cache/index%u/ways_of_associativity", i, 8);
	rx_snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu0/cache/index%u/type", i);
	slurp(p, b, sizeof b);
	d->Type = *b == 'D' ? CacheData : *b == 'I' ? CacheInstruction : CacheUnified;
	rx_snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu0/cache/index%u/shared_cpu_list", i);
	slurp(p, b, sizeof b);
	ULONG n = 0;
	for (const char *s = b; *s >= '0'; ) { ULONG a = number(&s), z = a; if (*s == '-') { s++; z = number(&s); } n += z - a + 1; if (*s == ',') s++; else break; }
	*shared = n ? n : 1;
	return TRUE;
}

#define GROUP 64

static NTSTATUS processors(void *out, ULONG max, ULONG *need)
{
	SYSTEM_LOGICAL_PROCESSOR_INFORMATION *o = out;
	struct cpu c[1024];
	ULONG n = cpus(c, GROUP), k = 0, cap = max / sizeof *o;
#define PUSH(rel, mask, ...) do { if (k < cap) { memset(&o[k], 0, sizeof *o); o[k].ProcessorMask = (mask); o[k].Relationship = (rel); __VA_ARGS__; } k++; } while (0)
	ULONG64 done = 0, all = n == 64 ? ~0ull : (1ull << n) - 1;
	for (ULONG i = 0; i < n; i++) {
		if (done >> i & 1) continue;
		ULONG64 m = 0;
		for (ULONG j = i; j < n; j++) if (c[j].core == c[i].core && c[j].package == c[i].package) m |= 1ull << j;
		done |= m;
		PUSH(RelationProcessorCore, m, o[k].ProcessorCore.Flags = (m & (m - 1)) != 0);
	}
	done = 0;
	for (ULONG i = 0; i < n; i++) {
		if (done >> i & 1) continue;
		ULONG64 m = 0;
		for (ULONG j = i; j < n; j++) if (c[j].package == c[i].package) m |= 1ull << j;
		done |= m;
		PUSH(RelationProcessorPackage, m, (void)0);
	}
	PUSH(RelationNumaNode, all, o[k].NumaNode.NodeNumber = 0);
	CACHE_DESCRIPTOR d;
	ULONG shared;
	for (ULONG i = 0; i < 8 && cache(i, &d, &shared); i++)
		for (ULONG j = 0; j < n; j += shared) PUSH(RelationCache, shared >= 64 ? all : (((1ull << shared) - 1) << j) & all, o[k].Cache = d);
#undef PUSH
	*need = k * sizeof *o;
	return k <= cap ? STATUS_SUCCESS : STATUS_INFO_LENGTH_MISMATCH;
}

static NTSTATUS processors_ex(ULONG rel, void *out, ULONG max, ULONG *need)
{
	BYTE *b = out;
	struct cpu c[1024];
	ULONG n = cpus(c, COUNT(c)), at = 0, groups = (n + GROUP - 1) / GROUP;
	BYTE done[1024] = { 0 };
#define ITEM(kind, size) ({ SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *_e = NULL; ULONG _s = UP(size, 8); if (at + _s <= max) { _e = (void *)(b + at); memset(_e, 0, _s); _e->Relationship = (kind); _e->Size = _s; } at += _s; _e; })
	if (rel == RelationProcessorCore || rel == RelationAll) for (ULONG i = 0; i < n; i++) {
		if (done[i]) continue;
		ULONG64 m = 0;
		for (ULONG j = i; j < n && j / GROUP == i / GROUP; j++) if (c[j].core == c[i].core && c[j].package == c[i].package) { m |= 1ull << j % GROUP; done[j] = 1; }
		SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *e = ITEM(RelationProcessorCore, 8 + sizeof(PROCESSOR_RELATIONSHIP));
		if (e) { e->Processor.Flags = (m & (m - 1)) != 0; e->Processor.GroupCount = 1; e->Processor.GroupMask[0] = (GROUP_AFFINITY){ .Mask = m, .Group = i / GROUP }; }
	}
	if (rel == RelationNumaNode || rel == RelationAll) for (ULONG g = 0; g < groups; g++) {
		ULONG k = n - g * GROUP;
		SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *e = ITEM(RelationNumaNode, 8 + sizeof(NUMA_NODE_RELATIONSHIP));
		if (e) { e->NumaNode.NodeNumber = g; e->NumaNode.GroupMask = (GROUP_AFFINITY){ .Mask = k >= 64 ? ~0ull : (1ull << k) - 1, .Group = g }; }
	}
	if (rel == RelationCache || rel == RelationAll) {
		CACHE_DESCRIPTOR d;
		ULONG shared;
		for (ULONG i = 0; i < 8 && cache(i, &d, &shared); i++) for (ULONG j = 0; j < n; j += shared > GROUP ? GROUP : shared) {
			ULONG k = shared > GROUP ? GROUP : shared, left = n - j;
			SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *e = ITEM(RelationCache, 8 + sizeof(CACHE_RELATIONSHIP));
			if (!e) continue;
			if (k > left) k = left;
			e->Cache.Level = d.Level; e->Cache.Associativity = d.Associativity; e->Cache.LineSize = d.LineSize; e->Cache.CacheSize = d.Size; e->Cache.Type = d.Type;
			e->Cache.GroupMask = (GROUP_AFFINITY){ .Mask = (k >= 64 ? ~0ull : (1ull << k) - 1) << j % GROUP, .Group = j / GROUP };
		}
	}
	if (rel == RelationProcessorPackage || rel == RelationAll) {
		ULONG last = ~0u;
		for (ULONG i = 0; i < n; i++) {
			if (c[i].package == last) continue;
			BOOL seen = FALSE;
			for (ULONG j = 0; j < i; j++) if (c[j].package == c[i].package) seen = TRUE;
			last = c[i].package;
			if (seen) continue;
			SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *e = ITEM(RelationProcessorPackage, 8 + sizeof(PROCESSOR_RELATIONSHIP) + (groups - 1) * sizeof(GROUP_AFFINITY));
			if (!e) continue;
			e->Processor.GroupCount = groups;
			for (ULONG j = 0; j < n; j++) if (c[j].package == c[i].package) { e->Processor.GroupMask[j / GROUP].Mask |= 1ull << j % GROUP; e->Processor.GroupMask[j / GROUP].Group = j / GROUP; }
		}
	}
	if (rel == RelationGroup || rel == RelationAll) {
		SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *e = ITEM(RelationGroup, 8 + sizeof(GROUP_RELATIONSHIP) + (groups - 1) * sizeof(PROCESSOR_GROUP_INFO));
		if (e) {
			e->Group.MaximumGroupCount = e->Group.ActiveGroupCount = groups;
			for (ULONG g = 0; g < groups; g++) {
				ULONG k = n - g * GROUP;
				if (k > GROUP) k = GROUP;
				e->Group.GroupInfo[g].MaximumProcessorCount = e->Group.GroupInfo[g].ActiveProcessorCount = k;
				e->Group.GroupInfo[g].ActiveProcessorMask = k >= 64 ? ~0ull : (1ull << k) - 1;
			}
		}
	}
#undef ITEM
	*need = at;
	return at <= max ? STATUS_SUCCESS : STATUS_INFO_LENGTH_MISMATCH;
}

/* ---- processes ------------------------------------------------------------------------------------------- */

typedef struct {
	ULONG NextEntryOffset, NumberOfThreads;
	LARGE_INTEGER Reserved[3], CreateTime, UserTime, KernelTime;
	UNICODE_STRING ImageName;
	LONG BasePriority;
	HANDLE UniqueProcessId, InheritedFromUniqueProcessId;
	ULONG HandleCount, SessionId;
	ULONG_PTR PageDirectoryBase;
	SIZE_T PeakVirtualSize, VirtualSize;
	ULONG PageFaultCount;
	SIZE_T PeakWorkingSetSize, WorkingSetSize, QuotaPeakPagedPoolUsage, QuotaPagedPoolUsage, QuotaPeakNonPagedPoolUsage, QuotaNonPagedPoolUsage,
		PagefileUsage, PeakPagefileUsage, PrivatePageCount;
	LARGE_INTEGER ReadOperationCount, WriteOperationCount, OtherOperationCount, ReadTransferCount, WriteTransferCount, OtherTransferCount;
} PROC_INFO;

typedef struct {
	LARGE_INTEGER KernelTime, UserTime, CreateTime;
	ULONG WaitTime;
	PVOID StartAddress;
	CLIENT_ID ClientId;
	LONG Priority, BasePriority;
	ULONG ContextSwitches, ThreadState, WaitReason;
} THREAD_INFO;

struct dent { ULONG64 ino, off; USHORT len; BYTE type; char name[]; };

/* fields of /proc/PID/stat behind the name: [0] = state */
static BOOL stat_of(const char *path, char *name, ULONG64 *f, int max)
{
	char b[1024], *p, *q;
	if (!slurp(path, b, sizeof b) || !(p = strchr(b, '(')) || !(q = strrchr(b, ')'))) return FALSE;
	*q = 0;
	rx_snprintf(name, 64, "%s", p + 1);
	const char *s = q + 2;
	f[0] = *s++;
	for (int i = 1; i < max; i++) { while (*s == ' ' || *s == '-') s++; f[i] = number(&s); }
	return TRUE;
}

static LONG64 boot_time(void) { struct lx_timespec b; lx(LX_clock_gettime, 7 /* CLOCK_BOOTTIME */, &b); return real_100ns() - (b.sec * 10000000 + b.nsec / 100); }

static NTSTATUS processes(void *out, ULONG max, ULONG *need)
{
	BYTE *b = out;
	ULONG at = 0, last = ~0u;
	char dents[8192], path[64], name[64];
	int f = lx(LX_open, "/proc", 0x90000 /* directory, cloexec */, 0);
	LONG64 boot = boot_time();
	LONG_PTR n;
	if (f < 0) return STATUS_UNSUCCESSFUL;
	while ((n = lx(LX_getdents64, f, dents, sizeof dents)) > 0) for (LONG_PTR i = 0; i < n; i += ((struct dent *)(dents + i))->len) {
		const char *s = ((struct dent *)(dents + i))->name;
		ULONG64 v[24] = { 0 };
		if (*s < '0' || *s > '9') continue;
		ULONG pid = number(&s);
		rx_snprintf(path, sizeof path, "/proc/%u/stat", pid);
		if (!stat_of(path, name, v, COUNT(v))) continue;
		ULONG threads = v[17] ? v[17] : 1, len = strlen(name) * 2 + 2;
		ULONG size = UP(sizeof(PROC_INFO) + threads * sizeof(THREAD_INFO) + len, 8);
		if (at + size <= max) {
			PROC_INFO *p = (void *)(b + at);
			memset(p, 0, size);
			THREAD_INFO *t = (void *)(p + 1);
			ULONG got = 0;
			char td[2048];
			rx_snprintf(path, sizeof path, "/proc/%u/task", pid);
			int g = lx(LX_open, path, 0x90000, 0);
			LONG_PTR m;
			while (g >= 0 && (m = lx(LX_getdents64, g, td, sizeof td)) > 0) for (LONG_PTR j = 0; j < m; j += ((struct dent *)(td + j))->len) {
				const char *q = ((struct dent *)(td + j))->name;
				if (*q < '0' || *q > '9' || got == threads) continue;
				t[got].ClientId = (CLIENT_ID){ (HANDLE)(ULONG_PTR)pid, (HANDLE)(ULONG_PTR)number(&q) };
				t[got].Priority = t[got].BasePriority = 8;
				t[got].ThreadState = 5;
				t[got++].WaitReason = 6;
			}
			if (g >= 0) lx(LX_close, g);
			p->NumberOfThreads = got;
			p->CreateTime.QuadPart = boot + v[19] * 100000;
			p->UserTime.QuadPart = v[11] * 100000;
			p->KernelTime.QuadPart = v[12] * 100000;
			WCHAR *w = (WCHAR *)(t + threads);
			ULONG k = utf8_to_16(name, strlen(name), w, len / 2);
			p->ImageName = (UNICODE_STRING){ k * 2, k * 2 + 2, w };
			p->BasePriority = 8;
			p->UniqueProcessId = (HANDLE)(ULONG_PTR)pid;
			p->InheritedFromUniqueProcessId = (HANDLE)(ULONG_PTR)v[1];
			p->VirtualSize = p->PeakVirtualSize = v[20];
			p->WorkingSetSize = p->PeakWorkingSetSize = v[21] * 4096;
			p->PrivatePageCount = p->PagefileUsage = p->PeakPagefileUsage = v[21] * 4096;
			p->SessionId = 1;
			p->NextEntryOffset = size;
			last = at;
		}
		at += size;
	}
	lx(LX_close, f);
	if (last != ~0u) ((PROC_INFO *)(b + last))->NextEntryOffset = 0;
	*need = at;
	return at <= max ? STATUS_SUCCESS : STATUS_INFO_LENGTH_MISMATCH;
}

/* ---- the call ----------------------------------------------------------------------------------------------- */

EXPORT NTSTATUS NTAPI NtQuerySystemInformationEx(ULONG cls, PVOID in, ULONG inlen, PVOID out, ULONG max, PULONG need)
{
	ULONG n = 0;
	NTSTATUS st = STATUS_SUCCESS;
	(void)inlen;
	if (cls == 107) { st = processors_ex(in ? *(ULONG *)in : RelationAll, out, max, &n); if (need) *need = n; return st; }
	return NtQuerySystemInformation(cls, out, max, need);
}

EXPORT NTSTATUS NTAPI NtQuerySystemInformation(ULONG cls, PVOID out, ULONG max, PULONG need)
{
	ULONG n = 0, own;
	NTSTATUS st = STATUS_SUCCESS;
	ULONG64 mem[5];
	if (!need) need = &own;
	switch (cls) {
	case 0: case 114: {             /* SystemBasicInformation */
		struct { ULONG r, resolution, page, pages, low, high, gran; ULONG_PTR min, max, affinity; char cpus; } *o = out;
		n = sizeof *o;
		if (max < n) break;
		RtxMemory(mem);
		memset(o, 0, n);
		o->resolution = 156250; o->page = 4096; o->pages = mem[0] / 4096; o->low = 1; o->high = o->pages; o->gran = 65536;
		o->min = 0x10000; o->max = sizeof(PVOID) == 8 ? (ULONG_PTR)0x7ffffffeffffull : 0x7ffeffff;
		o->cpus = rx_peb()->NumberOfProcessors > 64 ? 64 : rx_peb()->NumberOfProcessors;
		o->affinity = o->cpus == 64 ? ~0ull : (1ull << o->cpus) - 1;
		break;
	}
	case 1: {                       /* SystemProcessorInformation */
		struct { USHORT arch, level, revision, maxcpus; ULONG features; } *o = out;
		n = sizeof *o;
		if (max < n) break;
		ULONG a, b, c, d;
		__asm__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
		o->arch = 9; o->level = ((a >> 8) & 15) + (((a >> 8) & 15) == 15 ? (a >> 20) & 255 : 0);
		o->revision = (((a >> 16) & 15) << 4 | ((a >> 4) & 15)) << 8 | (a & 15);
		o->maxcpus = rx_peb()->NumberOfProcessors; o->features = 0x21fb;
		break;
	}
	case 2: {                       /* SystemPerformanceInformation: 344 bytes; free, committed and limit are read by programs */
		n = 344;
		if (max < 312) break;
		if (max < n) n = max;
		memset(out, 0, n);
		RtxMemory(mem);
		char b[512];
		const char *p = b;
		slurp("/proc/uptime", b, sizeof b);
		while (*p && *p != ' ') p++;
		((LONG64 *)out)[0] = number(&p) * 10000000;     /* idle time: the second number, in whole seconds */
		((ULONG *)out)[11] = mem[1] / 4096;
		((ULONG *)out)[12] = (mem[0] - mem[1]) / 4096;
		((ULONG *)out)[13] = (mem[0] + mem[2]) / 4096;
		((ULONG *)out)[14] = (mem[0] - mem[1]) / 4096;
		break;
	}
	case 3: {                       /* SystemTimeOfDayInformation */
		struct { LARGE_INTEGER boot, now, bias; ULONG tz, r; ULONG64 bootbias, sleepbias; } o = { 0 };
		n = sizeof o;
		o.boot.QuadPart = boot_time();
		o.now.QuadPart = real_100ns();
		memcpy(out, &o, max < n ? max : n);
		*need = max < n ? max : n;
		return STATUS_SUCCESS;
	}
	case 5: case 57: case 148: st = processes(out, max, need); return st;
	case 8: {                       /* SystemProcessorPerformanceInformation: idle, kernel (with idle), user, dpc, interrupt, count */
		struct { LARGE_INTEGER idle, kernel, user, dpc, irq; ULONG count; } *o = out;
		ULONG cpusn = rx_peb()->NumberOfProcessors, k = 0;
		n = cpusn * sizeof *o;
		if (max < sizeof *o) break;
		SIZE_T len = 65536;
		char *b = rx_alloc(len), *p = b;
		slurp("/proc/stat", b, len);
		for (; (p = strstr(p, "\ncpu")) && k < max / sizeof *o && k < cpusn; k++) {
			const char *s = p + 4;
			number(&s);
			ULONG64 v[8];
			for (int i = 0; i < 8; i++) v[i] = number(&s) * 100000;
			o[k].user.QuadPart = v[0] + v[1]; o[k].idle.QuadPart = v[3] + v[4]; o[k].kernel.QuadPart = v[2] + v[3] + v[4] + v[5] + v[6];
			o[k].irq.QuadPart = v[5]; o[k].dpc.QuadPart = v[6]; o[k].count = 0;
			p += 4;
		}
		rx_free(b);
		*need = k * sizeof *o;
		return STATUS_SUCCESS;
	}
	case 11: n = 8; if (max >= n) *(ULONG64 *)out = 0; break;               /* SystemModuleInformation: no drivers to show */
	case 21: n = 64; if (max >= 36) memset(out, 0, n = max < 64 ? max : 64); break;
	case 23: n = rx_peb()->NumberOfProcessors * 24; if (max >= n) memset(out, 0, n); break;
	case 28: n = 12; if (max >= n) { ULONG *o = out; o[0] = 156250; o[1] = 156250; o[2] = 1; } break;
	case 35: n = 2; if (max >= n) { ((BYTE *)out)[0] = 0; ((BYTE *)out)[1] = 1; } break;           /* no kernel debugger */
	case 44: { static const ULONG zero[43]; n = 172; if (max >= n) memcpy(out, zero, n); break; }
	case 73: st = processors(out, max, need); return st;
	case 107: st = processors_ex(RelationAll, out, max, need); return st;
	case 90: { n = 32; if (max >= n) { memset(out, 0, n); ((ULONG *)out)[4] = 2; } break; }         /* SystemBootEnvironmentInformation: UEFI */
	case 103: n = 8; if (max >= n) ((ULONG *)out)[1] = 1; break;            /* code integrity: enabled */
	case 149: n = 4; if (max >= n) *(ULONG *)out = 0; break;
	default:
		if (g_trace & TRACE_MISC) RtxLog("NtQuerySystemInformation: class %u", cls);
		return STATUS_INVALID_INFO_CLASS;
	}
	*need = n;
	return max < n ? STATUS_INFO_LENGTH_MISMATCH : st;
}

EXPORT NTSTATUS NTAPI NtSetSystemInformation(ULONG cls, PVOID in, ULONG n) { (void)cls; (void)in; (void)n; return STATUS_PRIVILEGE_NOT_HELD; }

/* ---- version ------------------------------------------------------------------------------------------------------- */

EXPORT NTSTATUS NTAPI RtlGetVersion(PRTL_OSVERSIONINFOW v)
{
	const PEB *p = rx_peb();
	v->dwMajorVersion = p->OSMajorVersion;
	v->dwMinorVersion = p->OSMinorVersion;
	v->dwBuildNumber = p->OSBuildNumber;
	v->dwPlatformId = p->OSPlatformId;
	v->szCSDVersion[0] = 0;
	if (v->dwOSVersionInfoSize == sizeof(RTL_OSVERSIONINFOEXW)) {
		RTL_OSVERSIONINFOEXW *x = (void *)v;
		x->wServicePackMajor = x->wServicePackMinor = 0;
		x->wSuiteMask = VER_SUITE_SINGLEUSERTS;
		x->wProductType = VER_NT_WORKSTATION;
		x->wReserved = 0;
	}
	return STATUS_SUCCESS;
}

EXPORT VOID NTAPI RtlGetNtVersionNumbers(PULONG major, PULONG minor, PULONG build)
{
	const PEB *p = rx_peb();
	if (major) *major = p->OSMajorVersion;
	if (minor) *minor = p->OSMinorVersion;
	if (build) *build = 0xf0000000u | p->OSBuildNumber;
}

EXPORT NTSTATUS NTAPI RtlVerifyVersionInfo(PRTL_OSVERSIONINFOEXW want, ULONG types, ULONGLONG cond)
{
	RTL_OSVERSIONINFOEXW v = { .dwOSVersionInfoSize = sizeof v };
	RtlGetVersion((void *)&v);
#define COND(bit) ((ULONG)(cond >> (bit) * 3) & 7)
#define CHECK(have, w, c) do { ULONG _h = (have), _w = (w); BOOL ok = (c) == VER_EQUAL ? _h == _w : (c) == VER_GREATER ? _h > _w : (c) == VER_GREATER_EQUAL ? _h >= _w : \
	(c) == VER_LESS ? _h < _w : (c) == VER_LESS_EQUAL ? _h <= _w : FALSE; if (!ok) return STATUS_REVISION_MISMATCH; } while (0)
	if (types & VER_PRODUCT_TYPE) CHECK(v.wProductType, want->wProductType, COND(7));
	if (types & VER_PLATFORMID) CHECK(v.dwPlatformId, want->dwPlatformId, COND(3));
	if (types & VER_BUILDNUMBER) CHECK(v.dwBuildNumber, want->dwBuildNumber, COND(2));
	if (types & VER_SUITENAME) { ULONG c = COND(6); if (c == VER_AND ? (v.wSuiteMask & want->wSuiteMask) != want->wSuiteMask : !(v.wSuiteMask & want->wSuiteMask)) return STATUS_REVISION_MISMATCH; }
	/* major, minor and service pack are one number, compared by the condition of the highest one asked for */
	ULONG64 have = 0, w = 0;
	ULONG c = 0;
	if (types & VER_MAJORVERSION) { have = v.dwMajorVersion; w = want->dwMajorVersion; c = COND(1); }
	if (types & VER_MINORVERSION) { have = have << 16 | v.dwMinorVersion; w = w << 16 | want->dwMinorVersion; if (!c) c = COND(0); }
	if (types & VER_SERVICEPACKMAJOR) { have = have << 8 | v.wServicePackMajor; w = w << 8 | want->wServicePackMajor; if (!c) c = COND(5); }
	if (types & VER_SERVICEPACKMINOR) { have = have << 8 | v.wServicePackMinor; w = w << 8 | want->wServicePackMinor; if (!c) c = COND(4); }
	if (c && have != w) { if (c == VER_EQUAL) return STATUS_REVISION_MISMATCH; if ((have > w) != (c == VER_GREATER || c == VER_GREATER_EQUAL)) return STATUS_REVISION_MISMATCH; }
	else if (c == VER_GREATER || c == VER_LESS) return STATUS_REVISION_MISMATCH;
	return STATUS_SUCCESS;
}

EXPORT ULONGLONG NTAPI VerSetConditionMask(ULONGLONG mask, ULONG type, BYTE cond)
{
	for (int i = 0; i < 8; i++) if (type & (1u << i)) mask |= (ULONGLONG)(cond & 7) << i * 3;
	return mask | 1ull << 63;
}

EXPORT BOOLEAN NTAPI RtlGetProductInfo(DWORD a, DWORD b, DWORD c, DWORD d, PDWORD type) { (void)a; (void)b; (void)c; (void)d; *type = 0x30 /* PRODUCT_PROFESSIONAL */; return TRUE; }
EXPORT BOOLEAN NTAPI RtlIsMultiSessionSku(void) { return FALSE; }
