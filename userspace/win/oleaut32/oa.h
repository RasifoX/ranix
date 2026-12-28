/* SPDX-License-Identifier: EUPL-1.2 */
/* oa.h: what the files of oleaut32.dll share */
#ifndef RANIX_WIN_OA_H
#define RANIX_WIN_OA_H
#define _OLEAUT32_
#define COBJMACROS
#define _WIN32_WINNT 0x0A00
#include "nt.h"
#include <objbase.h>
#include <oleauto.h>
#include "guidll.h"
#define SAME(a, b) (!memcmp(a, b, sizeof(GUID)))
static inline HRESULT got(void **out, void *p) { *out = p; IUnknown_AddRef((IUnknown *)p); return S_OK; }
UINT size_of(VARTYPE);                          /* of an element of a safe array */
#endif
