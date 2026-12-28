/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * dxgi.h: DXGI: the graphics card, the screens and swap chains. A swap chain
 * has one back buffer, an ordinary texture; Present sends it to the window's
 * native surface on the draw thread (present.cpp).
 */
#ifndef RANIX_WIN_D3D_DXGI_H
#define RANIX_WIN_D3D_DXGI_H

#include "d3d11ctx.h"

namespace rxd3d {

extern RXG_D3D_HOST host;

// what all four have: references and private data. P: the object it came from
template<class I> class Dxgi : public I {
public:
	explicit Dxgi(IUnknown *parent) : parent(parent)
	{
		if (parent)
			parent->AddRef();
	}
	virtual ~Dxgi()
	{
		if (parent)
			parent->Release();
	}
	ULONG METHOD AddRef() override { return refs.fetch_add(1, std::memory_order_relaxed) + 1; }
	ULONG METHOD Release() override
	{
		const uint32_t n = refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
		if (!n)
			delete this;
		return n;
	}
	HRESULT METHOD GetPrivateData(REFGUID g, UINT *size, void *data) override { return hung.Get(g, size, data); }
	HRESULT METHOD SetPrivateData(REFGUID g, UINT size, const void *data) override { return hung.Set(g, size, data); }
	HRESULT METHOD SetPrivateDataInterface(REFGUID g, const IUnknown *p) override { return hung.SetInterface(g, p); }
	HRESULT METHOD GetParent(REFIID riid, void **out) override { return parent ? parent->QueryInterface(riid, out) : E_NOINTERFACE; }

protected:
	HRESULT Is(REFIID riid, void **out, std::initializer_list<const IID *> ids)
	{
		if (!out)
			return E_POINTER;
		*out = nullptr;
		for (const IID *id : ids)
			if (riid == *id)
				return Give(static_cast<I *>(this), out);
		return E_NOINTERFACE;
	}
	IUnknown *const parent;
	std::atomic<uint32_t> refs{ 1 };
	PrivateData hung;
};

class Factory final : public Dxgi<IDXGIFactory7> {
public:
	explicit Factory(UINT flags) : Dxgi(nullptr), flags(flags) {}
	HRESULT METHOD QueryInterface(REFIID riid, void **out) override
	{
		return Is(riid, out, { &IID_IUnknown, &IID_IDXGIObject, &IID_IDXGIFactory, &IID_IDXGIFactory1, &IID_IDXGIFactory2, &IID_IDXGIFactory3, &IID_IDXGIFactory4, &IID_IDXGIFactory5, &IID_IDXGIFactory6, &IID_IDXGIFactory7 });
	}
	HRESULT METHOD EnumAdapters(UINT, IDXGIAdapter **) override;
	HRESULT METHOD EnumAdapters1(UINT, IDXGIAdapter1 **) override;
	HRESULT METHOD EnumAdapterByLuid(LUID, REFIID, void **) override;
	HRESULT METHOD EnumWarpAdapter(REFIID, void **) override;
	HRESULT METHOD EnumAdapterByGpuPreference(UINT, DXGI_GPU_PREFERENCE, REFIID, void **) override;
	HRESULT METHOD CreateSoftwareAdapter(HMODULE, IDXGIAdapter **) override { return DXGI_ERROR_UNSUPPORTED; }
	HRESULT METHOD MakeWindowAssociation(HWND w, UINT) override { associated = w; return S_OK; }
	HRESULT METHOD GetWindowAssociation(HWND *w) override { *w = associated; return S_OK; }
	HRESULT METHOD CreateSwapChain(IUnknown *, DXGI_SWAP_CHAIN_DESC *, IDXGISwapChain **) override;
	HRESULT METHOD CreateSwapChainForHwnd(IUnknown *, HWND, const DXGI_SWAP_CHAIN_DESC1 *, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC *, IDXGIOutput *, IDXGISwapChain1 **) override;
	HRESULT METHOD CreateSwapChainForCoreWindow(IUnknown *, IUnknown *, const DXGI_SWAP_CHAIN_DESC1 *, IDXGIOutput *, IDXGISwapChain1 **) override { return E_NOTIMPL; }
	HRESULT METHOD CreateSwapChainForComposition(IUnknown *, const DXGI_SWAP_CHAIN_DESC1 *, IDXGIOutput *, IDXGISwapChain1 **) override { return E_NOTIMPL; }
	WINBOOL METHOD IsCurrent() override { return TRUE; }
	WINBOOL METHOD IsWindowedStereoEnabled() override { return FALSE; }
	HRESULT METHOD GetSharedResourceAdapterLuid(HANDLE, LUID *) override { return E_NOTIMPL; }
	HRESULT METHOD RegisterStereoStatusWindow(HWND, UINT, DWORD *) override { return E_NOTIMPL; }
	HRESULT METHOD RegisterStereoStatusEvent(HANDLE, DWORD *) override { return E_NOTIMPL; }
	void METHOD UnregisterStereoStatus(DWORD) override {}
	HRESULT METHOD RegisterOcclusionStatusWindow(HWND, UINT, DWORD *cookie) override { *cookie = 1; return S_OK; }	// it never changes
	HRESULT METHOD RegisterOcclusionStatusEvent(HANDLE, DWORD *cookie) override { *cookie = 1; return S_OK; }
	void METHOD UnregisterOcclusionStatus(DWORD) override {}
	UINT METHOD GetCreationFlags() override { return flags; }
	HRESULT METHOD CheckFeatureSupport(DXGI_FEATURE, void *, UINT) override;
	HRESULT METHOD RegisterAdaptersChangedEvent(HANDLE, DWORD *cookie) override { *cookie = 1; return S_OK; }	// nor do these
	HRESULT METHOD UnregisterAdaptersChangedEvent(DWORD) override { return S_OK; }

private:
	const UINT flags;
	HWND associated = nullptr;
};

class Adapter final : public Dxgi<IDXGIAdapter4> {
public:
	explicit Adapter(Factory *f) : Dxgi(static_cast<IDXGIFactory7 *>(f)) {}
	HRESULT METHOD QueryInterface(REFIID riid, void **out) override
	{
		return Is(riid, out, { &IID_IUnknown, &IID_IDXGIObject, &IID_IDXGIAdapter, &IID_IDXGIAdapter1, &IID_IDXGIAdapter2, &IID_IDXGIAdapter3, &IID_IDXGIAdapter4 });
	}
	HRESULT METHOD EnumOutputs(UINT, IDXGIOutput **) override;
	HRESULT METHOD GetDesc(DXGI_ADAPTER_DESC *) override;
	HRESULT METHOD GetDesc1(DXGI_ADAPTER_DESC1 *) override;
	HRESULT METHOD GetDesc2(DXGI_ADAPTER_DESC2 *) override;
	HRESULT METHOD GetDesc3(DXGI_ADAPTER_DESC3 *) override;
	HRESULT METHOD CheckInterfaceSupport(REFGUID, LARGE_INTEGER *) override;
	HRESULT METHOD RegisterHardwareContentProtectionTeardownStatusEvent(HANDLE, DWORD *) override { return E_NOTIMPL; }
	void METHOD UnregisterHardwareContentProtectionTeardownStatus(DWORD) override {}
	HRESULT METHOD QueryVideoMemoryInfo(UINT, DXGI_MEMORY_SEGMENT_GROUP, DXGI_QUERY_VIDEO_MEMORY_INFO *) override;
	HRESULT METHOD SetVideoMemoryReservation(UINT, DXGI_MEMORY_SEGMENT_GROUP, UINT64) override { return S_OK; }
	HRESULT METHOD RegisterVideoMemoryBudgetChangeNotificationEvent(HANDLE, DWORD *cookie) override { *cookie = 1; return S_OK; }
	void METHOD UnregisterVideoMemoryBudgetChangeNotification(DWORD) override {}
};

struct Screen { HMONITOR monitor; RECT at; WCHAR name[32]; };
std::vector<Screen> Screens();		// at least one

class Output final : public Dxgi<IDXGIOutput6> {
public:
	Output(Adapter *a, const Screen &s) : Dxgi(static_cast<IDXGIAdapter4 *>(a)), screen(s) {}
	HRESULT METHOD QueryInterface(REFIID riid, void **out) override
	{
		return Is(riid, out, { &IID_IUnknown, &IID_IDXGIObject, &IID_IDXGIOutput, &IID_IDXGIOutput1, &IID_IDXGIOutput2, &IID_IDXGIOutput3, &IID_IDXGIOutput4, &IID_IDXGIOutput5, &IID_IDXGIOutput6 });
	}
	HRESULT METHOD GetDesc(DXGI_OUTPUT_DESC *) override;
	HRESULT METHOD GetDesc1(DXGI_OUTPUT_DESC1 *) override;
	HRESULT METHOD GetDisplayModeList(DXGI_FORMAT, UINT, UINT *, DXGI_MODE_DESC *) override;
	HRESULT METHOD GetDisplayModeList1(DXGI_FORMAT, UINT, UINT *, DXGI_MODE_DESC1 *) override;
	HRESULT METHOD FindClosestMatchingMode(const DXGI_MODE_DESC *, DXGI_MODE_DESC *, IUnknown *) override;
	HRESULT METHOD FindClosestMatchingMode1(const DXGI_MODE_DESC1 *, DXGI_MODE_DESC1 *, IUnknown *) override;
	HRESULT METHOD WaitForVBlank() override;
	HRESULT METHOD TakeOwnership(IUnknown *, WINBOOL) override { return S_OK; }
	void METHOD ReleaseOwnership() override {}
	HRESULT METHOD GetGammaControlCapabilities(DXGI_GAMMA_CONTROL_CAPABILITIES *) override;
	HRESULT METHOD SetGammaControl(const DXGI_GAMMA_CONTROL *) override { return S_OK; }
	HRESULT METHOD GetGammaControl(DXGI_GAMMA_CONTROL *) override;
	HRESULT METHOD SetDisplaySurface(IDXGISurface *) override { return DXGI_ERROR_UNSUPPORTED; }
	HRESULT METHOD GetDisplaySurfaceData(IDXGISurface *) override { return DXGI_ERROR_UNSUPPORTED; }
	HRESULT METHOD GetDisplaySurfaceData1(IDXGIResource *) override { return DXGI_ERROR_UNSUPPORTED; }
	HRESULT METHOD GetFrameStatistics(DXGI_FRAME_STATISTICS *) override { return DXGI_ERROR_FRAME_STATISTICS_DISJOINT; }
	HRESULT METHOD DuplicateOutput(IUnknown *, IDXGIOutputDuplication **) override { return DXGI_ERROR_UNSUPPORTED; }
	HRESULT METHOD DuplicateOutput1(IUnknown *, UINT, UINT, const DXGI_FORMAT *, IDXGIOutputDuplication **) override { return DXGI_ERROR_UNSUPPORTED; }
	WINBOOL METHOD SupportsOverlays() override { return FALSE; }
	HRESULT METHOD CheckOverlaySupport(DXGI_FORMAT, IUnknown *, UINT *f) override { *f = 0; return S_OK; }
	HRESULT METHOD CheckOverlayColorSpaceSupport(DXGI_FORMAT, DXGI_COLOR_SPACE_TYPE, IUnknown *, UINT *f) override { *f = 0; return S_OK; }
	HRESULT METHOD CheckHardwareCompositionSupport(UINT *f) override { *f = 0; return S_OK; }

	const Screen screen;

private:
	std::vector<DXGI_MODE_DESC1> Modes(DXGI_FORMAT, UINT flags) const;
	DXGI_GAMMA_CONTROL gamma = {};
};

class SwapChain final : public Dxgi<IDXGISwapChain4> {
public:
	SwapChain(Factory *, Device11 *, HWND, const DXGI_SWAP_CHAIN_DESC1 &, const DXGI_SWAP_CHAIN_FULLSCREEN_DESC &);
	~SwapChain() override;
	HRESULT Start();
	HRESULT METHOD QueryInterface(REFIID riid, void **out) override
	{
		return Is(riid, out, { &IID_IUnknown, &IID_IDXGIObject, &IID_IDXGIDeviceSubObject, &IID_IDXGISwapChain, &IID_IDXGISwapChain1, &IID_IDXGISwapChain2, &IID_IDXGISwapChain3, &IID_IDXGISwapChain4 });
	}
	HRESULT METHOD GetDevice(REFIID riid, void **out) override { return device->QueryInterface(riid, out); }
	HRESULT METHOD Present(UINT, UINT) override;
	HRESULT METHOD Present1(UINT n, UINT f, const DXGI_PRESENT_PARAMETERS *) override { return Present(n, f); }
	HRESULT METHOD GetBuffer(UINT, REFIID, void **) override;
	HRESULT METHOD SetFullscreenState(WINBOOL, IDXGIOutput *) override;
	HRESULT METHOD GetFullscreenState(WINBOOL *, IDXGIOutput **) override;
	HRESULT METHOD GetDesc(DXGI_SWAP_CHAIN_DESC *) override;
	HRESULT METHOD GetDesc1(DXGI_SWAP_CHAIN_DESC1 *out) override { *out = desc; return S_OK; }
	HRESULT METHOD GetFullscreenDesc(DXGI_SWAP_CHAIN_FULLSCREEN_DESC *) override;
	HRESULT METHOD ResizeBuffers(UINT, UINT, UINT, DXGI_FORMAT, UINT) override;
	HRESULT METHOD ResizeBuffers1(UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT flags, const UINT *, IUnknown *const *) override { return ResizeBuffers(n, w, h, f, flags); }
	HRESULT METHOD ResizeTarget(const DXGI_MODE_DESC *) override;
	HRESULT METHOD GetContainingOutput(IDXGIOutput **) override;
	HRESULT METHOD GetFrameStatistics(DXGI_FRAME_STATISTICS *) override;
	HRESULT METHOD GetLastPresentCount(UINT *n) override { *n = presents; return S_OK; }
	HRESULT METHOD GetHwnd(HWND *w) override { *w = window; return S_OK; }
	HRESULT METHOD GetCoreWindow(REFIID, void **out) override { *out = nullptr; return DXGI_ERROR_INVALID_CALL; }
	WINBOOL METHOD IsTemporaryMonoSupported() override { return FALSE; }
	HRESULT METHOD GetRestrictToOutput(IDXGIOutput **out) override { *out = nullptr; return S_OK; }
	HRESULT METHOD SetBackgroundColor(const DXGI_RGBA *c) override { background = *c; return S_OK; }
	HRESULT METHOD GetBackgroundColor(DXGI_RGBA *c) override { *c = background; return S_OK; }
	HRESULT METHOD SetRotation(DXGI_MODE_ROTATION r) override { return r <= DXGI_MODE_ROTATION_IDENTITY ? S_OK : DXGI_ERROR_INVALID_CALL; }
	HRESULT METHOD GetRotation(DXGI_MODE_ROTATION *r) override { *r = DXGI_MODE_ROTATION_IDENTITY; return S_OK; }
	HRESULT METHOD SetSourceSize(UINT w, UINT h) override { return w == desc.Width && h == desc.Height ? S_OK : DXGI_ERROR_INVALID_CALL; }
	HRESULT METHOD GetSourceSize(UINT *w, UINT *h) override { *w = desc.Width; *h = desc.Height; return S_OK; }
	HRESULT METHOD SetMaximumFrameLatency(UINT) override;
	HRESULT METHOD GetMaximumFrameLatency(UINT *) override;
	HANDLE METHOD GetFrameLatencyWaitableObject() override;
	HRESULT METHOD SetMatrixTransform(const DXGI_MATRIX_3X2_F *) override { return DXGI_ERROR_INVALID_CALL; }
	HRESULT METHOD GetMatrixTransform(DXGI_MATRIX_3X2_F *) override { return DXGI_ERROR_INVALID_CALL; }
	UINT METHOD GetCurrentBackBufferIndex() override { return Flips() ? presents % desc.BufferCount : 0; }
	HRESULT METHOD CheckColorSpaceSupport(DXGI_COLOR_SPACE_TYPE c, UINT *out) override { *out = c == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ? DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT : 0; return S_OK; }
	HRESULT METHOD SetColorSpace1(DXGI_COLOR_SPACE_TYPE c) override { return c == DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709 ? S_OK : DXGI_ERROR_INVALID_CALL; }
	HRESULT METHOD SetHDRMetaData(DXGI_HDR_METADATA_TYPE t, UINT, void *) override { return t == DXGI_HDR_METADATA_TYPE_NONE ? S_OK : DXGI_ERROR_INVALID_CALL; }

private:
	bool Flips() const { return desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL || desc.SwapEffect == DXGI_SWAP_EFFECT_FLIP_DISCARD; }
	void Fill();			// a size of 0 is the window's
	HRESULT Buffers();
	bool Where(RXG_SURFACE *);
	Device11 *const device;
	const HWND window;
	DXGI_SWAP_CHAIN_DESC1 desc;
	DXGI_SWAP_CHAIN_FULLSCREEN_DESC full;
	Window *shown = nullptr;
	Texture2D11 *back = nullptr;
	UINT presents = 0, latency = 1;
	uint64_t frames = 0;
	HANDLE waitable = nullptr;
	DXGI_RGBA background = {};
	RECT before = {};		// the window outside fullscreen
	LONG_PTR style = 0, exstyle = 0;
};

// the display server programs draw to
RXG_SURFACE Screenless();

}

#endif
