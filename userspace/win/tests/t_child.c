/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * t_child.c: a program of one width starts one of the same or the other width.
 * t_child.exe PROGRAM: starts PROGRAM as its child; the child sees its
 * arguments, a variable, the directory and an inherited event, and its exit
 * code comes back. The calendar functions are looked at beside it.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

static int bad, seen;
#define OK(x) do { if (!(x)) { printf("FAIL line %d: %s (error %lu)\n", __LINE__, #x, GetLastError()); bad++; } } while (0)

static BOOL CALLBACK on_calendar(LPWSTR s) { seen += *s != 0; return TRUE; }

static int child(int argc, char **argv)
{
	WCHAR v[32] = { 0 }, dir[MAX_PATH], want[MAX_PATH];
	OK(argc == 5 && !strcmp(argv[2], "a \"b") && !strcmp(argv[3], ""));
	OK(GetEnvironmentVariableW(L"T_CHILD", v, 32) == 3 && !wcscmp(v, L"\x131\x15f\x4e2d"));
	OK(GetEnvironmentVariableW(L"T_DIR", want, MAX_PATH) && GetCurrentDirectoryW(MAX_PATH, dir) && !lstrcmpiW(dir, want));
	OK(argc == 5 && SetEvent((HANDLE)(ULONG_PTR)strtoul(argv[4], NULL, 10)));
	STARTUPINFOW si = { .cb = sizeof si };
	GetStartupInfoW(&si);
	OK(si.dwFlags & STARTF_USESHOWWINDOW && si.wShowWindow == SW_SHOWMINNOACTIVE && !wcscmp(si.lpTitle, L"title"));
	return bad ? 1 : 37;
}

int main(int argc, char **argv)
{
	if (argc > 2) return child(argc, argv);
	WCHAR dir[MAX_PATH];
	char cmd[1200];
	SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
	HANDLE e = CreateEventW(&sa, TRUE, FALSE, NULL);
	STARTUPINFOA si = { .cb = sizeof si, .lpTitle = "title", .dwFlags = STARTF_USESHOWWINDOW, .wShowWindow = SW_SHOWMINNOACTIVE };
	PROCESS_INFORMATION pi = { 0 };
	DWORD code = 0;
	OK(CreateDirectoryW(L"sub", NULL) || GetLastError() == ERROR_ALREADY_EXISTS);
	OK(GetFullPathNameW(L"sub", MAX_PATH, dir, NULL));
	OK(SetEnvironmentVariableW(L"T_DIR", dir) && SetEnvironmentVariableW(L"T_CHILD", L"\x131\x15f\x4e2d"));
	snprintf(cmd, sizeof cmd, "\"%s\" child \"a \\\"b\" \"\" %lu", argc == 2 ? argv[1] : argv[0], (unsigned long)(ULONG_PTR)e);
	OK(CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, "sub", &si, &pi));
	if (bad) return 1;
	OK(WaitForSingleObject(pi.hProcess, 20000) == WAIT_OBJECT_0);
	OK(GetExitCodeProcess(pi.hProcess, &code) && code == 37);
	OK(WaitForSingleObject(e, 0) == WAIT_OBJECT_0);
	OK(EnumCalendarInfoW(on_calendar, LOCALE_USER_DEFAULT, ENUM_ALL_CALENDARS, CAL_SCALNAME) && seen == 1);
	OK(!EnumCalendarInfoW(on_calendar, LOCALE_USER_DEFAULT, CAL_HEBREW, CAL_SCALNAME) && seen == 1);
	/* the name of an open directory has a drive letter and opens it again */
	WCHAR here[MAX_PATH], full[MAX_PATH + 8];
	HANDLE d = CreateFileW(L".", GENERIC_READ, 7, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
	OK(d != INVALID_HANDLE_VALUE && GetCurrentDirectoryW(MAX_PATH, here) && GetFinalPathNameByHandleW(d, full, MAX_PATH + 8, 0));
	OK(!wcsncmp(full, L"\\\\?\\", 4) && !lstrcmpiW(full + 4, here) && GetFileAttributesW(full) & FILE_ATTRIBUTE_DIRECTORY && GetFileAttributesW(full) != INVALID_FILE_ATTRIBUTES);
	CloseHandle(d);
	/* shell32 number 89: an item list, or 0 for a folder that is none */
	HMODULE sh = LoadLibraryW(L"shell32.dll");
	void *(WINAPI *idl)(HWND, int, BOOL) = (void *)GetProcAddress(sh, (LPCSTR)89);
	BOOL (WINAPI *path)(void *, LPWSTR) = (void *)GetProcAddress(sh, "SHGetPathFromIDListW");
	void *l = idl ? idl(NULL, 0x26 /* CSIDL_PROGRAM_FILES */, FALSE) : NULL;
	OK(l && path && path(l, here) && GetFileAttributesW(here) & FILE_ATTRIBUTE_DIRECTORY);
	OK(idl && !idl(NULL, 0x3f, FALSE));
	HMODULE wts = LoadLibraryW(L"wtsapi32.dll"), ole = LoadLibraryW(L"ole32.dll");
	BOOL (WINAPI *news)(HWND, DWORD) = (void *)GetProcAddress(wts, "WTSRegisterSessionNotification");
	BOOL (WINAPI *same)(const GUID *, const GUID *) = (void *)GetProcAddress(ole, "IsEqualGUID");
	GUID g = { 1, 2, 3, { 4 } }, k = g;
	OK(news && !news((HWND)0x1234, 0) && GetLastError() == ERROR_INVALID_WINDOW_HANDLE);
	OK(same && same(&g, &k) && (k.Data4[7] = 1) && !same(&g, &k));
#ifdef __i386__
	HMODULE nt = GetModuleHandleW(L"ntdll.dll");
	void *shl = (void *)GetProcAddress(nt, "_allshl"), *shr = (void *)GetProcAddress(nt, "_aullshr");
	OK(shl && shr);
	for (int n = 0; shl && shr && n < 70; n++) {
		unsigned long long v = 0x9234567890abcdefull, a = v, b = v;
		int c = n;
		__asm__("call *%2" : "+A"(a), "+c"(c) : "r"(shl) : "cc");
		c = n;
		__asm__("call *%2" : "+A"(b), "+c"(c) : "r"(shr) : "cc");
		OK(a == (n < 64 ? v << n : 0) && b == (n < 64 ? v >> n : 0));
	}
#endif
	return bad != 0;
}
