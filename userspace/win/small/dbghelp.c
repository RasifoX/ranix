/* SPDX-License-Identifier: EUPL-1.2 */
/* dbghelp.dll: stack traces with modules and offsets. PDB files are not read, so there are no names and no lines. */
#include "small.h"
#include <dbghelp.h>

static DWORD options;
static BOOL no(DWORD e) { SetLastError(e); return FALSE; }

EXPORT DWORD WINAPI SymSetOptions(DWORD o) { return options = o; }
EXPORT DWORD WINAPI SymGetOptions(void) { return options; }
EXPORT WINBOOL WINAPI SymInitialize(HANDLE p, PCSTR path, WINBOOL all) { (void)p; (void)path; (void)all; return TRUE; }
EXPORT WINBOOL WINAPI SymInitializeW(HANDLE p, PCWSTR path, WINBOOL all) { (void)p; (void)path; (void)all; return TRUE; }
EXPORT WINBOOL WINAPI SymCleanup(HANDLE p) { (void)p; return TRUE; }
EXPORT WINBOOL WINAPI SymGetSymFromAddr64(HANDLE p, DWORD64 a, PDWORD64 off, PIMAGEHLP_SYMBOL64 s) { (void)p; (void)a; (void)off; (void)s; return no(ERROR_MOD_NOT_FOUND); }
EXPORT WINBOOL WINAPI SymFromAddr(HANDLE p, DWORD64 a, PDWORD64 off, PSYMBOL_INFO s) { (void)p; (void)a; (void)off; (void)s; return no(ERROR_MOD_NOT_FOUND); }
EXPORT WINBOOL WINAPI SymGetLineFromAddr64(HANDLE p, DWORD64 a, PDWORD off, PIMAGEHLP_LINE64 l) { (void)p; (void)a; (void)off; (void)l; return no(ERROR_INVALID_ADDRESS); }
static HMODULE at(DWORD64 a) { HMODULE m = NULL; return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)a, &m) ? m : NULL; }
EXPORT DWORD64 WINAPI SymGetModuleBase64(HANDLE p, DWORD64 a) { (void)p; return (DWORD64)at(a); }
EXPORT WINBOOL WINAPI SymGetModuleInfo64(HANDLE p, DWORD64 a, PIMAGEHLP_MODULE64 i)
{
	HMODULE m = at(a);
	DWORD size = i ? i->SizeOfStruct : 0;
	IMAGEHLP_MODULE64 r;
	(void)p;
	if (!m) return no(ERROR_MOD_NOT_FOUND);
	if (size < offsetof(IMAGEHLP_MODULE64, LoadedPdbName) || size > sizeof r) return no(ERROR_INVALID_PARAMETER);
	IMAGE_NT_HEADERS *h = (void *)((BYTE *)m + ((IMAGE_DOS_HEADER *)m)->e_lfanew);
	memset(&r, 0, sizeof r);
	r.SizeOfStruct = size;
	r.BaseOfImage = (DWORD64)m;
	r.ImageSize = h->OptionalHeader.SizeOfImage;
	r.TimeDateStamp = h->FileHeader.TimeDateStamp;
	r.CheckSum = h->OptionalHeader.CheckSum;
	r.SymType = SymNone;
	GetModuleFileNameA(m, r.ImageName, sizeof r.ImageName);
	char *b = r.ImageName;
	for (char *c = b; *c; c++) if (*c == '\\') b = c + 1;
	lstrcpynA(r.ModuleName, b, sizeof r.ModuleName);
	for (char *c = r.ModuleName; *c; c++) if (*c == '.') { *c = 0; break; }
	memcpy(i, &r, size);
	return TRUE;
}
/* the path is kept, though nothing is looked for in it */
static WCHAR search[1024];
EXPORT WINBOOL WINAPI SymSetSearchPathW(HANDLE p, PCWSTR s) { (void)p; if (s && wcslen(s) >= COUNT(search)) return no(ERROR_INVALID_PARAMETER); if (s) lstrcpyW(search, s); else search[0] = 0; return TRUE; }
EXPORT WINBOOL WINAPI SymGetSearchPathW(HANDLE p, PWSTR s, DWORD n) { (void)p; if (!s || n <= wcslen(search)) return no(ERROR_INSUFFICIENT_BUFFER); lstrcpyW(s, search); return TRUE; }

/*
 * "?name@Class@Space@@..." as Space::Class::name. The types behind it are not
 * read, so the name comes alone whatever was asked for. What is not understood,
 * templates among it, stays as it is.
 */
static const char *const plain[] = { NULL, NULL, "operator new", "operator delete", "operator=", "operator>>", "operator<<", "operator!", "operator==", "operator!=" };
static const char *const more[] = { "operator[]", NULL, "operator->", "operator*", "operator++", "operator--", "operator-", "operator+", "operator&", "operator->*", "operator/", "operator%", "operator<", "operator<=", "operator>", "operator>=",
	"operator,", "operator()", "operator~", "operator^", "operator|", "operator&&", "operator||", "operator*=", "operator+=", "operator-=" };
static BOOL undecorate(const char *s, char *out, DWORD max)
{
	const char *part[32], *known[10], *op = NULL;
	int len[32], klen[10], n = 0, k = 0, special = -1;
	DWORD at = 0;
	if (*s++ != '?') return FALSE;
	if (*s == '?') {
		char c = *++s;
		if (c == '0' || c == '1') special = c - '0';
		else if (c >= '2' && c <= '9') op = plain[c - '0'];
		else if (c >= 'A' && c <= 'Z') op = more[c - 'A'];
		if (special < 0 && !op) return FALSE;
		s++;
	}
	while (*s != '@') {
		if (n == 32 || !*s) return FALSE;
		if (*s >= '0' && *s <= '9') { int i = *s++ - '0'; if (i >= k) return FALSE; part[n] = known[i]; len[n++] = klen[i]; continue; }
		const char *e = s;
		if (*s == '?') {
			if (s[1] != 'A') return FALSE;
			while (*e && *e != '@') e++;
			part[n] = "`anonymous namespace'"; len[n] = 21;
		} else {
			while (*e && *e != '@') e++;
			part[n] = s; len[n] = (int)(e - s);
		}
		if (!*e || !len[n]) return FALSE;
		if (k < 10) { known[k] = part[n]; klen[k++] = len[n]; }
		n++;
		s = e + 1;
	}
	if (!n && !op) return FALSE;
#define ADD(p, l) do { DWORD l_ = (l); if (at + l_ >= max) l_ = max - 1 - at; memcpy(out + at, p, l_); at += l_; } while (0)
	for (int i = n; i--; ) { ADD(part[i], (DWORD)len[i]); if (i || op || special >= 0) ADD("::", 2); }
	if (special == 1) ADD("~", 1);
	if (special >= 0) ADD(part[0], (DWORD)len[0]);
	if (op) ADD(op, (DWORD)strlen(op));
	out[at] = 0;
	return TRUE;
}
EXPORT DWORD WINAPI UnDecorateSymbolName(PCSTR s, PSTR out, DWORD max, DWORD f)
{
	(void)f;
	if (!s || !out || !max) { SetLastError(ERROR_INVALID_PARAMETER); return 0; }
	if (!undecorate(s, out, max)) lstrcpynA(out, s, max > 0x7fffffff ? 0x7fffffff : (int)max);
	return (DWORD)strlen(out);
}
#ifdef _WIN64
EXPORT PVOID WINAPI SymFunctionTableAccess64(HANDLE p, DWORD64 a) { DWORD64 b; (void)p; return RtlLookupFunctionEntry(a, &b, NULL); }
/* the frames of a thread of this process, from the unwind tables; c changes with every step */
EXPORT WINBOOL WINAPI StackWalk64(DWORD machine, HANDLE p, HANDLE t, LPSTACKFRAME64 f, PVOID ctx, PREAD_PROCESS_MEMORY_ROUTINE64 rd, PFUNCTION_TABLE_ACCESS_ROUTINE64 ft, PGET_MODULE_BASE_ROUTINE64 mb, PTRANSLATE_ADDRESS_ROUTINE64 tr)
{
	CONTEXT *c = ctx;
	DWORD64 base, est;
	PVOID data;
	(void)t; (void)rd; (void)ft; (void)mb; (void)tr;
	if (machine != IMAGE_FILE_MACHINE_AMD64 || !c || GetProcessId(p) != GetCurrentProcessId()) return no(ERROR_NOT_SUPPORTED);
	if (f->Virtual) {               /* not the first call */
		if (!c->Rip) return FALSE;
		RUNTIME_FUNCTION *fn = RtlLookupFunctionEntry(c->Rip, &base, NULL);
		if (fn) RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, c->Rip, fn, c, &data, &est, NULL);
		else {
			MEMORY_BASIC_INFORMATION m;
			if (c->Rsp & 7 || !VirtualQuery((void *)c->Rsp, &m, sizeof m) || m.State != MEM_COMMIT) return FALSE;
			c->Rip = *(DWORD64 *)c->Rsp;
			c->Rsp += 8;
		}
		if (!c->Rip) return FALSE;
	}
	f->Virtual = TRUE;
	f->AddrPC = (ADDRESS64){ c->Rip, 0, AddrModeFlat };
	f->AddrStack = (ADDRESS64){ c->Rsp, 0, AddrModeFlat };
	f->AddrFrame = (ADDRESS64){ c->Rbp, 0, AddrModeFlat };
	f->AddrReturn = (ADDRESS64){ 0, 0, AddrModeFlat };
	return TRUE;
}
#else
EXPORT PVOID WINAPI SymFunctionTableAccess64(HANDLE p, DWORD64 a) { (void)p; (void)a; return NULL; }
/* 32-bit code has no unwind tables: the chain of frames from ebp, as long as it goes up */
EXPORT WINBOOL WINAPI StackWalk64(DWORD machine, HANDLE p, HANDLE t, LPSTACKFRAME64 f, PVOID ctx, PREAD_PROCESS_MEMORY_ROUTINE64 rd, PFUNCTION_TABLE_ACCESS_ROUTINE64 ft, PGET_MODULE_BASE_ROUTINE64 mb, PTRANSLATE_ADDRESS_ROUTINE64 tr)
{
	DWORD pc = (DWORD)f->AddrPC.Offset, bp = (DWORD)f->AddrFrame.Offset;
	MEMORY_BASIC_INFORMATION m;
	(void)t; (void)rd; (void)ft; (void)mb; (void)tr; (void)ctx;
	if (machine != IMAGE_FILE_MACHINE_I386 || GetProcessId(p) != GetCurrentProcessId()) return no(ERROR_NOT_SUPPORTED);
	if (f->Virtual) {               /* not the first call */
		if (bp & 3 || !VirtualQuery((void *)bp, &m, sizeof m) || m.State != MEM_COMMIT || m.Protect & (PAGE_NOACCESS | PAGE_GUARD) || bp + 8 > (DWORD)m.BaseAddress + m.RegionSize) return FALSE;
		DWORD up = ((DWORD *)bp)[0];
		pc = ((DWORD *)bp)[1];
		if (!pc || (up && up <= bp)) return FALSE;
		bp = up;
	}
	f->Virtual = TRUE;
	f->AddrPC = (ADDRESS64){ pc, 0, AddrModeFlat };
	f->AddrFrame = (ADDRESS64){ bp, 0, AddrModeFlat };
	f->AddrReturn = (ADDRESS64){ 0, 0, AddrModeFlat };
	return TRUE;
}
#endif
EXPORT WINBOOL WINAPI MiniDumpWriteDump(HANDLE p, DWORD pid, HANDLE f, MINIDUMP_TYPE t, CONST PMINIDUMP_EXCEPTION_INFORMATION e, CONST PMINIDUMP_USER_STREAM_INFORMATION u, CONST PMINIDUMP_CALLBACK_INFORMATION c) { (void)p; (void)pid; (void)f; (void)t; (void)e; (void)u; (void)c; return no(ERROR_CALL_NOT_IMPLEMENTED); }
EXPORT IMAGE_NT_HEADERS *WINAPI ImageNtHeader(void *base)
{
	const IMAGE_DOS_HEADER *d = base;
	if (!d || d->e_magic != IMAGE_DOS_SIGNATURE || d->e_lfanew < 0 || d->e_lfanew > 0x10000000) { SetLastError(ERROR_INVALID_PARAMETER); return NULL; }
	IMAGE_NT_HEADERS *n = (IMAGE_NT_HEADERS *)((char *)base + d->e_lfanew);
	return n->Signature == IMAGE_NT_SIGNATURE ? n : NULL;
}
DLL_MAIN
