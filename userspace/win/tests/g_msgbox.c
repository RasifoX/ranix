/* SPDX-License-Identifier: EUPL-1.2 */
/* g_msgbox.c: one message box; prints what was answered. Arguments: flags in hex, milliseconds until it closes by itself */
#include "gtest.h"

WINUSERAPI int WINAPI MessageBoxTimeoutW(HWND, LPCWSTR, LPCWSTR, UINT, WORD, DWORD);

void start(void)
{
	const WCHAR *c = GetCommandLineW();
	UINT v[2] = { MB_YESNOCANCEL | MB_ICONINFORMATION, INFINITE };
	/* the numbers behind the name of the program */
	BOOL quote = FALSE;
	for (; *c && (quote || *c != ' '); c++) if (*c == '"') quote = !quote;
	for (int i = 0; i < 2; i++) {
		while (*c == ' ') c++;
		if (!*c) break;
		UINT n = 0;
		for (; *c && *c != ' '; c++) { UINT d = *c >= '0' && *c <= '9' ? *c - '0' : ((*c | 32) - 'a' + 10); n = i ? n * 10 + d : n * 16 + d; }
		v[i] = n;
	}
	int r = MessageBoxTimeoutW(NULL, L"The quick brown fox jumps over the lazy dog.\n\nIs this text easy to read?", L"Ranix message box", v[0], 0, v[1]);
	say("answer %d\n", r);
	ExitProcess((UINT)r);
}
