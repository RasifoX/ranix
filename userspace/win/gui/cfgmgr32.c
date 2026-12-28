/* SPDX-License-Identifier: EUPL-1.2 */
/* cfgmgr32.dll: the tree of devices; setupapi.dll has the functions */
#include "nt.h"
BOOL WINAPI DllMain(HINSTANCE h, DWORD why, LPVOID r) { (void)r; if (why == DLL_PROCESS_ATTACH) DisableThreadLibraryCalls(h); return TRUE; }
