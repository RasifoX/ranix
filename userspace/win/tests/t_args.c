/* SPDX-License-Identifier: EUPL-1.2 */
/* t_args.c: what the program was started as and with, in UTF-8, one a line: its
 * file, argv, and what is in the file each argument after "-read" names */
#include <windows.h>

static void say(const WCHAR *s)
{
	char b[4096];
	DWORD n = WideCharToMultiByte(CP_UTF8, 0, s, -1, b, sizeof b - 1, NULL, NULL), done;
	if (!n) ExitProcess(2);
	b[n - 1] = '\n';
	WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), b, n, &done, NULL);
}

int wmain(int argc, WCHAR **argv)
{
	WCHAR name[1024];
	int read = 0;
	if (!GetModuleFileNameW(NULL, name, 1024)) return 3;
	say(name);
	for (int i = 0; i < argc; i++) {
		say(argv[i]);
		if (read) {
			char b[256];
			DWORD n = 0, done;
			HANDLE h = CreateFileW(argv[i], GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
			if (h == INVALID_HANDLE_VALUE || !ReadFile(h, b, sizeof b, &n, NULL)) return 4;
			WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), b, n, &done, NULL);
			CloseHandle(h);
		}
		if (!lstrcmpW(argv[i], L"-read")) read = 1;
	}
	return 7;
}
