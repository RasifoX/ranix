/* SPDX-License-Identifier: EUPL-1.2 */
/* t_dotnet.c: functions that .NET's runtime imports and few others do */
#include <windows.h>
#include <stdio.h>
#include <string.h>

typedef HRESULT (WINAPI *cyfn)(const DECIMAL *, CY *);
static int bad;
static void ok(int c, const char *what) { if (!c) { printf("wrong: %s\n", what); bad++; } }

static void money(cyfn f)
{
	static const struct { ULONG hi; ULONG64 lo; BYTE scale, sign; HRESULT r; LONG64 v; } t[] = {
		{ 0, 0, 0, 0, S_OK, 0 },
		{ 0, 12345, 2, 0, S_OK, 1234500 },
		{ 0, 12345, 2, 0x80, S_OK, -1234500 },
		{ 0, 12345, 4, 0, S_OK, 12345 },
		{ 0, 15, 5, 0, S_OK, 2 },		/* 1.5 -> 2 */
		{ 0, 25, 5, 0, S_OK, 2 },		/* 2.5 -> 2: the even one */
		{ 0, 2501, 7, 0, S_OK, 3 },		/* 2.501 -> 3 */
		{ 0, 25, 5, 0x80, S_OK, -2 },
		{ 0, 922337203685477ull, 0, 0, S_OK, 9223372036854770000ll },
		{ 0, 9223372036854775807ull, 4, 0, S_OK, 0x7fffffffffffffffll },
		{ 0, 9223372036854775808ull, 4, 0x80, S_OK, (LONG64)0x8000000000000000ull },
		{ 0, 9223372036854775808ull, 4, 0, DISP_E_OVERFLOW, 0 },
		{ 0, 922337203685478ull, 0, 0, DISP_E_OVERFLOW, 0 },
		{ 0xffffffff, ~0ull, 0, 0, DISP_E_OVERFLOW, 0 },
		{ 0xffffffff, ~0ull, 28, 0, S_OK, 79228 },	/* 7.92281... */
		{ 0, 1, 29, 0, E_INVALIDARG, 0 },
	};
	for (unsigned i = 0; i < sizeof t / sizeof *t; i++) {
		DECIMAL d;
		CY c = { .int64 = 0 };
		memset(&d, 0, sizeof d);
		d.Hi32 = t[i].hi; d.Lo64 = t[i].lo; d.scale = t[i].scale; d.sign = t[i].sign;
		HRESULT r = f(&d, &c);
		if (r != t[i].r || (!r && c.int64 != t[i].v)) { printf("wrong: money %u: %lx %lld\n", i, r, c.int64); bad++; }
	}
}

/* a DLL with a 32-bit head, one section and a CLI header with these flags; without one if flags is 0. Its entry point is an int3 */
static HMODULE any_cpu(ULONG flags, DWORD *err)
{
	static BYTE b[1024];
	IMAGE_NT_HEADERS32 *n = (void *)(b + 64);
	IMAGE_SECTION_HEADER *s = (void *)(n + 1);
	IMAGE_COR20_HEADER *c = (void *)(b + 512);
	DWORD done;
	memset(b, 0, sizeof b);
	((IMAGE_DOS_HEADER *)b)->e_magic = IMAGE_DOS_SIGNATURE;
	((IMAGE_DOS_HEADER *)b)->e_lfanew = 64;
	n->Signature = IMAGE_NT_SIGNATURE;
	n->FileHeader = (IMAGE_FILE_HEADER){ .Machine = IMAGE_FILE_MACHINE_I386, .NumberOfSections = 1, .SizeOfOptionalHeader = sizeof n->OptionalHeader,
		.Characteristics = IMAGE_FILE_DLL | IMAGE_FILE_EXECUTABLE_IMAGE };
	n->OptionalHeader = (IMAGE_OPTIONAL_HEADER32){ .Magic = IMAGE_NT_OPTIONAL_HDR32_MAGIC, .AddressOfEntryPoint = 0x1100, .ImageBase = 0x10000000, .SectionAlignment = 4096,
		.FileAlignment = 512, .MajorSubsystemVersion = 4, .SizeOfImage = 0x2000, .SizeOfHeaders = 512, .Subsystem = 3, .NumberOfRvaAndSizes = 16 };
	if (flags) n->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_COM_DESCRIPTOR] = (IMAGE_DATA_DIRECTORY){ 0x1000, sizeof *c };
	*s = (IMAGE_SECTION_HEADER){ .Name = ".text", .Misc.VirtualSize = 512, .VirtualAddress = 0x1000, .SizeOfRawData = 512, .PointerToRawData = 512, .Characteristics = 0x60000020 };
	c->cb = sizeof *c;
	c->Flags = flags;
	b[512 + 256] = 0xcc;
	HANDLE f = CreateFileA("any.dll", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	WriteFile(f, b, sizeof b, &done, NULL);
	CloseHandle(f);
	SetLastError(0);
	HMODULE m = LoadLibraryA(".\\any.dll");
	*err = GetLastError();
	if (m) { ok(!memcmp(m, b, 512) && !memcmp((BYTE *)m + 0x1000, b + 512, 512), "an assembly is mapped as its file says"); FreeLibrary(m); }
	DeleteFileA("any.dll");
	return m;
}

static void assemblies(void)
{
	DWORD e;
	ok(!!any_cpu(1, &e), "assembly for any processor");
	ok(!!any_cpu(1 | 2 | 0x20000, &e), "assembly that would like 32 bits");
	ok(!any_cpu(1 | 2, &e) && e == ERROR_BAD_EXE_FORMAT, "assembly for 32 bits only");
	ok(!any_cpu(0x10, &e) && e == ERROR_BAD_EXE_FORMAT, "32-bit file with IL and machine code");
	ok(!any_cpu(0, &e) && e == ERROR_BAD_EXE_FORMAT, "32-bit file without IL");
}

int main(void)
{
	HMODULE ole = LoadLibraryA("oleaut32.dll"), adv = LoadLibraryA("advapi32.dll"), k = GetModuleHandleA("kernel32.dll");
	cyfn cy = (cyfn)(void *)GetProcAddress(ole, (LPCSTR)228);
	WINBOOL (WINAPI *set)(HANDLE, SECURITY_INFORMATION, PSECURITY_DESCRIPTOR) = (void *)GetProcAddress(adv, "SetKernelObjectSecurity");
	HRESULT (WINAPI *wer)(PCWSTR, PVOID) = (void *)GetProcAddress(k, "WerRegisterRuntimeExceptionModule");
	ok(!!cy && cy == (cyfn)(void *)GetProcAddress(ole, "VarCyFromDec"), "VarCyFromDec by number and by name");
	ok(!!set, "SetKernelObjectSecurity");
	ok(!!wer, "WerRegisterRuntimeExceptionModule");
	if (bad) return 1;
	money(cy);
	assemblies();
	SECURITY_DESCRIPTOR sd;
	InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION);
	HANDLE f = CreateFileA("kobj.txt", GENERIC_WRITE | WRITE_DAC, 0, NULL, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, NULL);
	ok(!set(f, DACL_SECURITY_INFORMATION, NULL) && GetLastError() == ERROR_INVALID_SECURITY_DESCR, "no descriptor");
	ok(set(f, 0, &sd), "nothing to change");
	CloseHandle(f);
	ok(!set(f, 0, &sd), "a closed handle");
	ok(wer(L"C:\\none.dll", NULL) != S_OK, "no reports, so no module for them");
	return !!bad;
}
