/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
#include <stdio.h>
#include <string.h>
#include <windows.h>
/* t_hello32: prints, reads its arguments, writes and reads a file, uses a thread and an exception handler, ends with 7 */
static DWORD WINAPI worker(void *p) { *(int *)p = 42; return 5; }
static LONG CALLBACK veh(EXCEPTION_POINTERS *p)
{
	if (p->ExceptionRecord->ExceptionCode != STATUS_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
	p->ContextRecord->Eip += 2;             /* mov [eax], eax */
	return EXCEPTION_CONTINUE_EXECUTION;
}
int main(int argc, char **argv)
{
	char line[64] = "";
	int seen = 0;
	DWORD code = 0, n;
	printf("%d-bit, %d arguments:", (int)sizeof(void *) * 8, argc - 1);
	for (int i = 1; i < argc; i++) printf(" [%s]", argv[i]);
	printf("\n%.3f %lld\n", 2.0 / 3, 1234567890123LL);
	FILE *f = fopen("t32.txt", "wb");
	if (!f || fprintf(f, "line %d\n", 1) != 7 || fclose(f)) return 1;
	f = fopen("t32.txt", "rb");
	if (!f || !fgets(line, sizeof line, f) || strcmp(line, "line 1\n")) return 2;
	fclose(f);
	HANDLE h = CreateFileA("t32.txt", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
	if (h == INVALID_HANDLE_VALUE || !ReadFile(h, line, 64, &n, NULL) || n != 7 || GetFileSize(h, NULL) != 7) return 3;
	CloseHandle(h);
	if (!DeleteFileA("t32.txt")) return 4;
	h = CreateThread(NULL, 0, worker, &seen, 0, NULL);
	if (!h || WaitForSingleObject(h, 10000) || !GetExitCodeThread(h, &code) || code != 5 || seen != 42) return 5;
	AddVectoredExceptionHandler(1, veh);
	__asm__ volatile("mov %%eax, (%%eax)" : : "a"(0) : "memory");
	puts("done");
	return 7;
}
