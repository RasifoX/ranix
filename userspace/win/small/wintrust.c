/* SPDX-License-Identifier: EUPL-1.2 */
/* wintrust.dll: signatures of files. Nothing here can check one, so nothing is ever said to be trusted. */
#include "small.h"

EXPORT LONG WINAPI WinVerifyTrust(HWND w, GUID *action, void *data) { (void)w; (void)action; (void)data; SetLastError((DWORD)TRUST_E_PROVIDER_UNKNOWN); return TRUST_E_PROVIDER_UNKNOWN; }
EXPORT LONG WINAPI WinVerifyTrustEx(HWND w, GUID *action, void *data) { return WinVerifyTrust(w, action, data); }
DLL_MAIN
