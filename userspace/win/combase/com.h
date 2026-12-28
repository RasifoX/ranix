/* SPDX-License-Identifier: EUPL-1.2 */
/* com.h: what the files of combase.dll share */
#ifndef RANIX_WIN_COM_H
#define RANIX_WIN_COM_H

#define _OLE32_
#define _ROAPI_
#define COBJMACROS
#define _WIN32_WINNT 0x0A00
#define NTDDI_VERSION 0x0A000006
#include "nt.h"
#include <objbase.h>
#include <roapi.h>
#include <winstring.h>
typedef struct IRestrictedErrorInfo IRestrictedErrorInfo;
#include "guidll.h"

/* what a thread told CoInitialize */
struct apt { int kind, count; IUnknown *state; IUnknown *filter; ULONG_PTR token; };    /* kind: 0 none, 1 single-threaded, 2 multithreaded */
struct apt *apt_get(BOOL make);
extern LONG mta_users;                          /* threads in the multithreaded apartment */

/* objects with one interface beside IUnknown */
#ifndef E_BOUNDS
#define E_BOUNDS ((HRESULT)0x8000000BL)
#endif
#define SAME(a, b) (!memcmp(a, b, sizeof(GUID)))
static inline HRESULT got(void **out, void *p) { *out = p; IUnknown_AddRef((IUnknown *)p); return S_OK; }

HRESULT class_from_registry(const CLSID *, WCHAR *path, int n);
void *bstr_block(BSTR);                         /* the memory of a BSTR: oleaut32/bstr.c has the other half */
#endif
