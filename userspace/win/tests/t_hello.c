/* SPDX-License-Identifier: EUPL-1.2 */
/* t_hello.c: the smallest Windows program: no C runtime, only kernel32 */
#include <windows.h>

void start(void)
{
	static const char text[] = "hello from a Windows program\n";
	DWORD n;
	WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), text, sizeof text - 1, &n, NULL);
	ExitProcess(n == sizeof text - 1 ? 7 : 1);
}
