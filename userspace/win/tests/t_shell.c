/* SPDX-License-Identifier: EUPL-1.2 */
/* t_shell.c: one small job per start, for check_shell.sh: what a shell and a Windows program share */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static HANDLE out, in;
static volatile LONG event = -1;

static void put(const char *s) { DWORD n; WriteFile(out, s, (DWORD)strlen(s), &n, NULL); }
static BOOL WINAPI on_event(DWORD what) { InterlockedExchange(&event, (LONG)what); return TRUE; }
static BOOL WINAPI on_close(DWORD what) { char b[40]; sprintf(b, "saved %lu\n", what); put(b); return FALSE; }

static int copy(int bytes)
{
	char b[100];
	DWORD n;
	while (bytes-- > 0 && ReadFile(in, b, 1, &n, NULL) && n) WriteFile(out, b, 1, &n, NULL);
	return 0;
}

/* another program gets the same output, between two lines of this one */
static int child(char *self)
{
	char line[600];
	STARTUPINFOA s = { .cb = sizeof s };
	PROCESS_INFORMATION p;
	snprintf(line, sizeof line, "\"%s\" write child", self);
	put("before\n");
	if (!CreateProcessA(NULL, line, NULL, NULL, TRUE, 0, NULL, NULL, &s, &p)) return 1;
	WaitForSingleObject(p.hProcess, INFINITE);
	put("after\n");
	return 0;
}

static int where(void)
{
	char b[80];
	LARGE_INTEGER z = { .QuadPart = 0 }, at, end;
	OVERLAPPED o = { .Offset = 1 };
	DWORD n;
	SetFilePointerEx(out, z, &at, FILE_CURRENT);
	put("0123456789");
	SetFilePointer(out, -4, NULL, FILE_CURRENT);
	put("xy");
	WriteFile(out, "A", 1, &n, &o);         /* a place of its own: the position is behind it then */
	SetFilePointerEx(out, z, &end, FILE_CURRENT);
	SetFilePointer(out, 0, NULL, FILE_END);
	sprintf(b, "|%d %d\n", (int)at.QuadPart, (int)end.QuadPart);
	put(b);
	return 0;
}

static int box(void)
{
	SetLastError(0);
	int a = MessageBoxA(NULL, "Overwrite?", "Question", MB_YESNO), e = (int)GetLastError();
	int b = MessageBoxA(NULL, "Done", "Note", MB_OK);
	printf("yes/no %d%s, ok %d\n", a, e ? " with an error" : "", b);
	return 0;
}

static int clip(void)
{
	SetLastError(0);
	BOOL o = OpenClipboard(NULL);
	DWORD e = GetLastError();
	HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, 8);
	HANDLE h = SetClipboardData(CF_TEXT, g);
	printf("open %d%s, set %d\n", o, e ? " with an error" : "", h != NULL);
	return 0;
}

static int wait_event(void)
{
	char b[40];
	if (!SetConsoleCtrlHandler(on_event, TRUE)) { put("refused\n"); return 1; }
	put("ready\n");
	for (int i = 0; i < 500 && event < 0; i++) Sleep(10);
	sprintf(b, "event %ld\n", event);
	put(b);
	return 0;
}

int main(int argc, char **argv)
{
	const char *job = argc > 1 ? argv[1] : "", *arg = argc > 2 ? argv[2] : "";
	out = GetStdHandle(STD_OUTPUT_HANDLE);
	in = GetStdHandle(STD_INPUT_HANDLE);
	if (!strcmp(job, "write")) { put(arg); put("\n"); return 0; }
	if (!strcmp(job, "print")) { printf("%s\n", arg); fprintf(stderr, "%s, too\n", arg); return 0; }
	if (!strcmp(job, "copy")) return copy(atoi(arg));
	if (!strcmp(job, "child")) return child(argv[0]);
	if (!strcmp(job, "where")) return where();
	if (!strcmp(job, "box")) return box();
	if (!strcmp(job, "clip")) return clip();
	if (!strcmp(job, "event")) return wait_event();
	if (!strcmp(job, "close")) { if (!SetConsoleCtrlHandler(on_close, TRUE)) return 1; put("ready\n"); Sleep(5000); put("not ended\n"); return 0; }
	if (!strcmp(job, "ignore")) { SetConsoleCtrlHandler(NULL, TRUE); put("ready\n"); Sleep(700); put("goes on\n"); return 0; }
	return 2;
}
