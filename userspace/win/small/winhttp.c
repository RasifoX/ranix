/* SPDX-License-Identifier: EUPL-1.2 */
/* winhttp.dll: what the user has set about proxies, which is nothing */
#include "small.h"
#include <winhttp.h>

EXPORT WINBOOL WINAPI WinHttpGetIEProxyConfigForCurrentUser(WINHTTP_CURRENT_USER_IE_PROXY_CONFIG *o)
{
	if (!o) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
	*o = (WINHTTP_CURRENT_USER_IE_PROXY_CONFIG){ 0 };
	return TRUE;
}
EXPORT WINBOOL WINAPI WinHttpGetDefaultProxyConfiguration(WINHTTP_PROXY_INFO *o)
{
	if (!o) { SetLastError(ERROR_INVALID_PARAMETER); return FALSE; }
	*o = (WINHTTP_PROXY_INFO){ .dwAccessType = WINHTTP_ACCESS_TYPE_NO_PROXY };
	return TRUE;
}
DLL_MAIN
