/* SPDX-License-Identifier: EUPL-1.2 */
/* dxgi.c: dxgi.dll */
#include "dx.h"
#include <dxgi1_6.h>

EXPORT HRESULT WINAPI CreateDXGIFactory2(UINT flags, REFIID iid, void **factory)
{
	const RXG_D3D *t = dx();
	if (!factory) return DXGI_ERROR_INVALID_CALL;
	*factory = NULL;
	return t ? t->CreateDXGIFactory2(flags, iid, factory) : DXGI_ERROR_UNSUPPORTED;
}
EXPORT HRESULT WINAPI CreateDXGIFactory1(REFIID iid, void **factory) { return CreateDXGIFactory2(0, iid, factory); }
EXPORT HRESULT WINAPI CreateDXGIFactory(REFIID iid, void **factory) { return CreateDXGIFactory2(0, iid, factory); }

/* the debug layer comes with Microsoft's SDK, not with Windows */
EXPORT HRESULT WINAPI DXGIGetDebugInterface1(UINT flags, REFIID iid, void **debug)
{
	(void)flags; (void)iid;
	if (debug) *debug = NULL;
	return E_NOINTERFACE;
}
EXPORT HRESULT WINAPI DXGIDeclareAdapterRemovalSupport(void) { return S_OK; }
