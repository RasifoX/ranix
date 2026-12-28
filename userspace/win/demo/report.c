/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * report.c: the Windows program of scripts/windemo.sh. It reads a limit from
 * the file limit.txt, numbers from the pipe that is its input, says which are
 * above the limit, and writes what it found to report.txt. Win32 calls only.
 */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

static HANDLE in, out;

static void say(HANDLE h, const char *text)
{
	DWORD n;
	WriteFile(h, text, lstrlenA(text), &n, NULL);
}

/* one line without its end; FALSE: no more */
static BOOL line(HANDLE h, char *b, int room)
{
	DWORD n;
	int at = 0;
	while (at < room - 1 && ReadFile(h, b + at, 1, &n, NULL) && n && b[at] != '\n') at++;
	b[at] = 0;
	return at > 0;
}

int main(void)
{
	char b[200];
	int limit, n = 0, sum = 0, above = 0;
	in = GetStdHandle(STD_INPUT_HANDLE);
	out = GetStdHandle(STD_ERROR_HANDLE);
	if (GetFileType(in) != FILE_TYPE_PIPE) { say(out, "report.exe: the input is not a pipe\n"); return 1; }
	/* the first reading comes after the limit is written */
	BOOL more = line(in, b, sizeof b);
	int first = atoi(b);
	HANDLE f = CreateFileW(L"limit.txt", GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
	if (f == INVALID_HANDLE_VALUE || !line(f, b, sizeof b)) { say(out, "report.exe: no limit.txt\n"); return 1; }
	CloseHandle(f);
	limit = atoi(b);
	snprintf(b, sizeof b, "[report.exe, PE%d, pid %lu] limit %d read from limit.txt\n", (int)sizeof(void *) * 8, GetCurrentProcessId(), limit);
	say(out, b);
	for (int v = first; more; v = atoi(b)) {
		n++;
		sum += v;
		above += v > limit;
		snprintf(b, sizeof b, "[report.exe] reading %2d: %2d%s\n", n, v, v > limit ? "  above the limit" : "");
		say(out, b);
		more = line(in, b, sizeof b);
	}
	f = CreateFileW(L"report.txt", GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (f == INVALID_HANDLE_VALUE) { say(out, "report.exe: report.txt cannot be made\n"); return 1; }
	snprintf(b, sizeof b, "%d readings, sum %d, %d above %d\n", n, sum, above, limit);
	say(f, b);
	CloseHandle(f);
	return 0;
}
