/* SPDX-License-Identifier: EUPL-1.2 */
/* gtest.h: small helpers of the test programs for windows, drawing, input and sound */
#ifndef GTEST_H
#define GTEST_H
#include <windows.h>
#include <stdint.h>

#define COUNT(a) ((int)(sizeof(a) / sizeof *(a)))
__declspec(dllimport) void *memcpy(void *, const void *, SIZE_T);
__declspec(dllimport) void *memset(void *, int, SIZE_T);
__declspec(dllimport) int memcmp(const void *, const void *, SIZE_T);
__declspec(dllimport) int _snprintf(char *, SIZE_T, const char *, ...);
__declspec(dllimport) SIZE_T strlen(const char *);

static int failures, checks;

static void out(const char *b, int k, int max)
{
	DWORD n;
	WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), b, k < 0 || k > max ? max : k, &n, NULL);
}
#define say(...) do { char b_[1024]; int k_ = _snprintf(b_, sizeof b_, __VA_ARGS__); out(b_, k_, sizeof b_); } while (0)
#define CHECK(c, ...) do { checks++; if (!(c)) { failures++; say("%s:%d: %s: ", __FILE__, __LINE__, #c); say("" __VA_ARGS__); say("\n"); } } while (0)
static void done(const char *name) { say("%s: %d checks, %d failed\n", name, checks, failures); ExitProcess(failures ? 1 : 0); }

/* a 32 bit picture as .bmp, top row first in memory */
static inline void save_bmp(const wchar_t *file, const void *bits, int w, int h)
{
	BITMAPFILEHEADER f = { 0x4d42, 54 + w * h * 4, 0, 0, 54 };
	BITMAPINFOHEADER i = { sizeof i, w, -h, 1, 32, BI_RGB, w * h * 4, 0, 0, 0, 0 };
	DWORD n;
	HANDLE o = CreateFileW(file, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL);
	WriteFile(o, &f, sizeof f, &n, NULL);
	WriteFile(o, &i, sizeof i, &n, NULL);
	WriteFile(o, bits, w * h * 4, &n, NULL);
	CloseHandle(o);
}
#endif
