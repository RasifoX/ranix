/* SPDX-License-Identifier: EUPL-1.2 */
/* bcryptprimitives.dll: random bytes */
#include "nt.h"
#define EXPORT __declspec(dllexport)
__declspec(dllimport) BOOLEAN NTAPI RtxRandom(PVOID, SIZE_T);

EXPORT WINBOOL WINAPI ProcessPrng(PBYTE p, SIZE_T n) { return RtxRandom(p, n); }
BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID r) { (void)h; (void)why; (void)r; return TRUE; }
