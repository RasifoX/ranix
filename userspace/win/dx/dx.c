/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * dx.c: starts win_d3d.so. Linked into each of the DLLs: whichever a program
 * calls first loads the module, the others get the same table.
 */
#include "dx.h"
#include <stddef.h>

static const RXG_D3D *table;
static INIT_ONCE once = INIT_ONCE_STATIC_INIT;

#define F(member, name) { offsetof(RXG_D3D_HOST, member), name }
static const struct from { size_t at; const char *name; } from_user32[] = {
	F(Acquire, "RtxGfxAcquire"), F(Query, "RtxGfxQuery"), F(Release, "RtxGfxRelease"), F(IsWindow, "IsWindow"), F(IsIconic, "IsIconic"), F(GetClientRect, "GetClientRect"),
	F(GetWindowRect, "GetWindowRect"), F(SetWindowPos, "SetWindowPos"), F(GetWindowLongPtrW, "GetWindowLongPtrW"), F(SetWindowLongPtrW, "SetWindowLongPtrW"),
	F(MonitorFromWindow, "MonitorFromWindow"), F(GetMonitorInfoW, "GetMonitorInfoW"), F(EnumDisplayMonitors, "EnumDisplayMonitors"), F(EnumDisplaySettingsW, "EnumDisplaySettingsW"),
	F(ChangeDisplaySettingsExW, "ChangeDisplaySettingsExW"),
}, from_kernel32[] = {
	F(CreateSemaphoreW, "CreateSemaphoreW"), F(ReleaseSemaphore, "ReleaseSemaphore"), F(SetEvent, "SetEvent"), F(CloseHandle, "CloseHandle"),
};

static void fill(RXG_D3D_HOST *host, HMODULE dll, const struct from *f, size_t n)
{
	for (size_t i = 0; dll && i < n; i++) *(FARPROC *)((char *)host + f[i].at) = GetProcAddress(dll, f[i].name);
}

static BOOL CALLBACK start(PINIT_ONCE o, void *arg, void **ctx)
{
	RXG_D3D_HOST host = { .size = sizeof host, .version = RXG_VERSION };
	HMODULE nt = GetModuleHandleW(L"ntdll.dll");
	void *(NTAPI *open)(const char *) = (void *)GetProcAddress(nt, "RtxUnixOpen");
	void *(NTAPI *sym)(void *, const char *) = (void *)GetProcAddress(nt, "RtxUnixSym");
	(void)o; (void)arg; (void)ctx;
	/* a program without windows may do without user32 too */
	fill(&host, LoadLibraryW(L"user32.dll"), from_user32, ARRAYSIZE(from_user32));
	fill(&host, GetModuleHandleW(L"kernel32.dll"), from_kernel32, ARRAYSIZE(from_kernel32));
	void *so = open && sym ? open("win_d3d.so") : NULL;
	RXG_D3D_INIT init = so ? (RXG_D3D_INIT)sym(so, "win_d3d_init") : NULL;
	table = init ? init(&host) : NULL;
	return TRUE;
}

const RXG_D3D *dx(void)
{
	InitOnceExecuteOnce(&once, start, NULL, NULL);
	return table;
}

BOOL WINAPI DllMain(HINSTANCE self, DWORD why, void *reserved)
{
	(void)reserved;
	if (why == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(self);
	return TRUE;
}
