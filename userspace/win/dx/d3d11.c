/* SPDX-License-Identifier: EUPL-1.2 */
/* d3d11.c: d3d11.dll */
#include "dx.h"
#include <d3d11.h>

EXPORT HRESULT WINAPI D3D11CreateDeviceAndSwapChain(IDXGIAdapter *adapter, D3D_DRIVER_TYPE driver, HMODULE software, UINT flags, const D3D_FEATURE_LEVEL *levels, UINT nlevels, UINT sdk,
	const DXGI_SWAP_CHAIN_DESC *desc, IDXGISwapChain **swapchain, ID3D11Device **device, D3D_FEATURE_LEVEL *level, ID3D11DeviceContext **context)
{
	const RXG_D3D *t = dx();
	return t ? t->D3D11CreateDeviceAndSwapChain(adapter, driver, software, flags, (const UINT *)levels, nlevels, sdk, desc, (void **)swapchain, (void **)device, (UINT *)level, (void **)context)
		: DXGI_ERROR_UNSUPPORTED;
}

EXPORT HRESULT WINAPI D3D11CreateDevice(IDXGIAdapter *adapter, D3D_DRIVER_TYPE driver, HMODULE software, UINT flags, const D3D_FEATURE_LEVEL *levels, UINT nlevels, UINT sdk,
	ID3D11Device **device, D3D_FEATURE_LEVEL *level, ID3D11DeviceContext **context)
{
	return D3D11CreateDeviceAndSwapChain(adapter, driver, software, flags, levels, nlevels, sdk, NULL, NULL, device, level, context);
}
