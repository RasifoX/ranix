/* SPDX-License-Identifier: EUPL-1.2 */
/* module.cpp: what d3d11.dll and dxgi.dll get from win_d3d.so, see rxgfx.h */
#include "dxgi.h"

using namespace rxd3d;

static HRESULT WINAPI CreateFactory(UINT flags, const void *iid, void **out)
{
	if (!out)
		return DXGI_ERROR_INVALID_CALL;
	Factory *f = new Factory(flags);
	const HRESULT hr = f->QueryInterface(*(const IID *)iid, out);
	f->Release();
	return hr;
}

static HRESULT WINAPI Create11(void *given, UINT driver, HMODULE software, UINT flags, const UINT *levels, UINT nlevels, UINT sdk, const void *swapdesc, void **swapchain, void **device, UINT *level, void **context)
{
	if (swapchain)
		*swapchain = nullptr;
	if (device)
		*device = nullptr;
	if (context)
		*context = nullptr;
	if (level)
		*level = 0;
	if (sdk != D3D11_SDK_VERSION || (given && driver != D3D_DRIVER_TYPE_UNKNOWN) || (!given && driver == D3D_DRIVER_TYPE_UNKNOWN) || software || (swapchain && !swapdesc))
		return E_INVALIDARG;
	if (flags & D3D11_CREATE_DEVICE_DEBUG)
		return DXGI_ERROR_SDK_COMPONENT_MISSING;	// comes with Microsoft's SDK, not with Windows
	IDXGIAdapter *adapter = (IDXGIAdapter *)given;
	HRESULT hr = S_OK;
	if (adapter) {
		adapter->AddRef();
	} else {
		Factory *f = new Factory(0);
		hr = f->EnumAdapters(0, &adapter);
		f->Release();
		if (hr != S_OK)
			return DXGI_ERROR_UNSUPPORTED;
	}
	ID3D11Device *d = nullptr;
	ID3D11DeviceContext *c = nullptr;
	const bool want = device || context || swapchain;
	hr = CreateDevice11(adapter, Screenless(), flags, (const D3D_FEATURE_LEVEL *)levels, nlevels, want ? &d : nullptr, (D3D_FEATURE_LEVEL *)level, context ? &c : nullptr);
	if (SUCCEEDED(hr) && swapchain) {
		IDXGIFactory *f = nullptr;
		DXGI_SWAP_CHAIN_DESC desc = *(const DXGI_SWAP_CHAIN_DESC *)swapdesc;
		hr = adapter->GetParent(IID_IDXGIFactory, (void **)&f);
		if (hr == S_OK) {
			hr = f->CreateSwapChain(d, &desc, (IDXGISwapChain **)swapchain);
			f->Release();
		}
	}
	adapter->Release();
	if (SUCCEEDED(hr) && context)
		*context = c;
	else if (c)
		c->Release();
	if (SUCCEEDED(hr) && device)
		*device = d;
	else if (d)
		d->Release();
	return hr;
}

extern "C" __attribute__((visibility("default"))) const RXG_D3D *WINAPI win_d3d_init(const RXG_D3D_HOST *h)
{
	static const RXG_D3D table = { sizeof table, RXG_VERSION, CreateFactory, Create11 };
	if (h->version != RXG_VERSION)
		return nullptr;
	// each of the DLLs calls this, all with the same functions: the first call counts
	static const bool once = [h] {
		memcpy((void *)&host, h, h->size < sizeof host ? h->size : sizeof host);
		return true;
	}();
	return once ? &table : nullptr;
}
