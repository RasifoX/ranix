/* SPDX-License-Identifier: EUPL-1.2 */
/* ole.h: what the files of ole32.dll share */
#ifndef RANIX_WIN_OLE_H
#define RANIX_WIN_OLE_H
#define _OLE32_
#define COBJMACROS
#define _WIN32_WINNT 0x0A00
#include "nt.h"
#include <objbase.h>
#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>
#include "guidll.h"
#define SAME(a, b) (!memcmp(a, b, sizeof(GUID)))
static inline HRESULT got(void **out, void *p) { *out = p; IUnknown_AddRef((IUnknown *)p); return S_OK; }

IDataObject *data_from_clipboard(void);
IDataObject *data_from_drop(HDROP);             /* takes the handle over */
#endif
