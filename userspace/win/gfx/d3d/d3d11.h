/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * d3d11.h: the COM objects of Direct3D 11 in front of core.h. An object and
 * its core are one: the interface is what programs see, the core what the rest
 * of the module works with.
 */
#ifndef RANIX_WIN_D3D_D3D11_H
#define RANIX_WIN_D3D_D3D11_H

#include "com.h"
#include "gpu.h"

#include <dxgi1_6.h>
#include <map>

namespace rxd3d {

class Device11;
class Context11;
Device *CoreOf(Device11 *);

extern const GUID IID_Core;	// our own question to an object: its Object, without a reference

template<class I> HRESULT Answer(I *self, Object *core, std::initializer_list<const IID *> ids, REFIID riid, void **out)
{
	if (!out)
		return E_POINTER;
	*out = nullptr;
	if (riid == IID_Core) {
		*out = core;
		return S_OK;
	}
	if (riid == IID_IUnknown)
		return Give(self, out);
	for (const IID *id : ids)
		if (riid == *id)
			return Give(self, out);
	return E_NOINTERFACE;
}

// what every child of a device answers
template<class I, class Core> class Child11 : public I, public Core {
public:
	template<class... A> explicit Child11(Device11 *d, A... a) : Core(CoreOf(d), a...) {}
	ULONG METHOD AddRef() override { return this->Ref(); }
	ULONG METHOD Release() override { return this->Unref(); }
	void METHOD GetDevice(ID3D11Device **out) override;
	HRESULT METHOD GetPrivateData(REFGUID g, UINT *size, void *data) override { return hung.Get(g, size, data); }
	HRESULT METHOD SetPrivateData(REFGUID g, UINT size, const void *data) override { return hung.Set(g, size, data); }
	HRESULT METHOD SetPrivateDataInterface(REFGUID g, const IUnknown *p) override { return hung.SetInterface(g, p); }
	void Gone() override
	{
		hung.Clear();
		Core::Gone();
	}
	PrivateData hung;
};
#define INTERFACES(I, ...) \
	HRESULT METHOD QueryInterface(REFIID riid, void **out) override { return Answer(static_cast<I *>(this), this, { &IID_ID3D11DeviceChild, __VA_ARGS__ }, riid, out); }

// ---- resources ---------------------------------------------------------------------

template<class I, class Core, D3D11_RESOURCE_DIMENSION D> class Resource11 : public Child11<I, Core> {
public:
	using Child11<I, Core>::Child11;
	void METHOD GetType(D3D11_RESOURCE_DIMENSION *out) override { *out = D; }
	void METHOD SetEvictionPriority(UINT p) override { this->priority = p; }
	UINT METHOD GetEvictionPriority() override { return this->priority; }
};

class Buffer11 final : public Resource11<ID3D11Buffer, Buffer, D3D11_RESOURCE_DIMENSION_BUFFER> {
public:
	Buffer11(Device11 *d, const D3D11_BUFFER_DESC &desc) : Resource11(d), desc(desc) {}
	INTERFACES(ID3D11Buffer, &IID_ID3D11Resource, &IID_ID3D11Buffer)
	void METHOD GetDesc(D3D11_BUFFER_DESC *out) override { *out = desc; }
	const D3D11_BUFFER_DESC desc;
};

class Texture1D11 final : public Resource11<ID3D11Texture1D, Texture, D3D11_RESOURCE_DIMENSION_TEXTURE1D> {
public:
	Texture1D11(Device11 *d, const D3D11_TEXTURE1D_DESC &desc) : Resource11(d, D3D11_RESOURCE_DIMENSION_TEXTURE1D), desc(desc) {}
	INTERFACES(ID3D11Texture1D, &IID_ID3D11Resource, &IID_ID3D11Texture1D)
	void METHOD GetDesc(D3D11_TEXTURE1D_DESC *out) override { *out = desc; }
	D3D11_TEXTURE1D_DESC desc;
};

class Texture3D11 final : public Resource11<ID3D11Texture3D1, Texture, D3D11_RESOURCE_DIMENSION_TEXTURE3D> {
public:
	Texture3D11(Device11 *d, const D3D11_TEXTURE3D_DESC1 &desc) : Resource11(d, D3D11_RESOURCE_DIMENSION_TEXTURE3D), desc(desc) {}
	INTERFACES(ID3D11Texture3D1, &IID_ID3D11Resource, &IID_ID3D11Texture3D, &IID_ID3D11Texture3D1)
	void METHOD GetDesc(D3D11_TEXTURE3D_DESC *out) override { memcpy(out, &desc, sizeof *out); }
	void METHOD GetDesc1(D3D11_TEXTURE3D_DESC1 *out) override { *out = desc; }
	D3D11_TEXTURE3D_DESC1 desc;
};

// two methods of this interface have the name of others and another result
class SharedResource : public IDXGIResource1 {
public:
	HRESULT METHOD SetEvictionPriority(UINT p) final { return SetPriority(p); }
	HRESULT METHOD GetEvictionPriority(UINT *out) final { return GetPriority(out); }
	virtual HRESULT SetPriority(UINT) = 0;
	virtual HRESULT GetPriority(UINT *) = 0;
};

class Texture2D11 final : public Resource11<ID3D11Texture2D1, Texture, D3D11_RESOURCE_DIMENSION_TEXTURE2D>, public IDXGISurface2, public SharedResource {
public:
	Texture2D11(Device11 *d, const D3D11_TEXTURE2D_DESC1 &desc) : Resource11(d, D3D11_RESOURCE_DIMENSION_TEXTURE2D), desc(desc) {}
	HRESULT METHOD QueryInterface(REFIID, void **) override;
	ULONG METHOD AddRef() override { return Ref(); }
	ULONG METHOD Release() override { return Unref(); }
	HRESULT METHOD GetPrivateData(REFGUID g, UINT *size, void *data) override { return hung.Get(g, size, data); }
	HRESULT METHOD SetPrivateData(REFGUID g, UINT size, const void *data) override { return hung.Set(g, size, data); }
	HRESULT METHOD SetPrivateDataInterface(REFGUID g, const IUnknown *p) override { return hung.SetInterface(g, p); }
	void METHOD GetDesc(D3D11_TEXTURE2D_DESC *out) override { memcpy(out, &desc, sizeof *out); }
	void METHOD GetDesc1(D3D11_TEXTURE2D_DESC1 *out) override { *out = desc; }
	// as a surface
	using Child11::GetDevice;
	HRESULT METHOD GetParent(REFIID, void **) override;
	HRESULT METHOD GetDevice(REFIID, void **) override;
	HRESULT METHOD GetDesc(DXGI_SURFACE_DESC *) override;
	HRESULT METHOD Map(DXGI_MAPPED_RECT *, UINT) override;
	HRESULT METHOD Unmap() override;
	HRESULT METHOD GetDC(WINBOOL, HDC *) override { return E_NOTIMPL; }
	HRESULT METHOD ReleaseDC(RECT *) override { return E_NOTIMPL; }
	HRESULT METHOD GetResource(REFIID, void **, UINT *) override;
	HRESULT METHOD GetSharedHandle(HANDLE *) override { return E_NOTIMPL; }
	HRESULT METHOD GetUsage(DXGI_USAGE *) override;
	HRESULT METHOD CreateSubresourceSurface(UINT, IDXGISurface2 **) override;
	HRESULT METHOD CreateSharedHandle(const SECURITY_ATTRIBUTES *, DWORD, const WCHAR *, HANDLE *) override { return E_NOTIMPL; }
	HRESULT SetPriority(UINT p) override { priority = p; return S_OK; }
	HRESULT GetPriority(UINT *out) override { *out = priority; return S_OK; }
	D3D11_TEXTURE2D_DESC1 desc;
	bool backbuffer = false;
};

// Direct3D has depth in the low bits and stencil in the high ones, OpenGL the other way round. in: to OpenGL's way
void TurnDepth(const Format *, uint8_t *row, uint32_t bytes, bool in);

Resource *CoreOf(ID3D11Resource *);
inline Buffer *CoreOf(ID3D11Buffer *b) { return static_cast<Buffer11 *>(b); }

// ---- views -------------------------------------------------------------------------------

template<class I, class Desc> class View11 : public Child11<I, View> {
public:
	View11(Device11 *d, Resource *r, View::Use u, ID3D11Resource *front, const Desc &desc) : Child11<I, View>(d, r, u), desc(desc), front(front) {}
	void METHOD GetResource(ID3D11Resource **out) override
	{
		front->AddRef();
		*out = front;
	}
	Desc desc;
	ID3D11Resource *const front;	// held as View::resource
};

class Srv11 final : public View11<ID3D11ShaderResourceView1, D3D11_SHADER_RESOURCE_VIEW_DESC1> {
public:
	using View11::View11;
	INTERFACES(ID3D11ShaderResourceView1, &IID_ID3D11View, &IID_ID3D11ShaderResourceView, &IID_ID3D11ShaderResourceView1)
	void METHOD GetDesc(D3D11_SHADER_RESOURCE_VIEW_DESC *out) override;
	void METHOD GetDesc1(D3D11_SHADER_RESOURCE_VIEW_DESC1 *out) override { *out = desc; }
};
class Rtv11 final : public View11<ID3D11RenderTargetView1, D3D11_RENDER_TARGET_VIEW_DESC1> {
public:
	using View11::View11;
	INTERFACES(ID3D11RenderTargetView1, &IID_ID3D11View, &IID_ID3D11RenderTargetView, &IID_ID3D11RenderTargetView1)
	void METHOD GetDesc(D3D11_RENDER_TARGET_VIEW_DESC *out) override;
	void METHOD GetDesc1(D3D11_RENDER_TARGET_VIEW_DESC1 *out) override { *out = desc; }
};
class Uav11 final : public View11<ID3D11UnorderedAccessView1, D3D11_UNORDERED_ACCESS_VIEW_DESC1> {
public:
	using View11::View11;
	INTERFACES(ID3D11UnorderedAccessView1, &IID_ID3D11View, &IID_ID3D11UnorderedAccessView, &IID_ID3D11UnorderedAccessView1)
	void METHOD GetDesc(D3D11_UNORDERED_ACCESS_VIEW_DESC *out) override;
	void METHOD GetDesc1(D3D11_UNORDERED_ACCESS_VIEW_DESC1 *out) override { *out = desc; }
};
class Dsv11 final : public View11<ID3D11DepthStencilView, D3D11_DEPTH_STENCIL_VIEW_DESC> {
public:
	using View11::View11;
	INTERFACES(ID3D11DepthStencilView, &IID_ID3D11View, &IID_ID3D11DepthStencilView)
	void METHOD GetDesc(D3D11_DEPTH_STENCIL_VIEW_DESC *out) override { *out = desc; }
};
inline View *CoreOf(ID3D11ShaderResourceView *v) { return static_cast<Srv11 *>(v); }
inline View *CoreOf(ID3D11RenderTargetView *v) { return static_cast<Rtv11 *>(v); }
inline View *CoreOf(ID3D11DepthStencilView *v) { return static_cast<Dsv11 *>(v); }
inline View *CoreOf(ID3D11UnorderedAccessView *v) { return static_cast<Uav11 *>(v); }

// ---- states: a description has one object, whoever asks for it --------------------------------

class Sampler11 final : public Child11<ID3D11SamplerState, Sampler> {
public:
	using Child11::Child11;
	INTERFACES(ID3D11SamplerState, &IID_ID3D11SamplerState)
	void METHOD GetDesc(D3D11_SAMPLER_DESC *out) override { *out = desc; }
	void Gone() override;
};
class Blend11 final : public Child11<ID3D11BlendState1, Blend> {
public:
	using Child11::Child11;
	INTERFACES(ID3D11BlendState1, &IID_ID3D11BlendState, &IID_ID3D11BlendState1)
	void METHOD GetDesc(D3D11_BLEND_DESC *) override;
	void METHOD GetDesc1(D3D11_BLEND_DESC1 *out) override { *out = desc; }
	void Gone() override;
};
class Depth11 final : public Child11<ID3D11DepthStencilState, DepthState> {
public:
	using Child11::Child11;
	INTERFACES(ID3D11DepthStencilState, &IID_ID3D11DepthStencilState)
	void METHOD GetDesc(D3D11_DEPTH_STENCIL_DESC *out) override { *out = desc; }
	void Gone() override;
};
class Raster11 final : public Child11<ID3D11RasterizerState2, Raster> {
public:
	using Child11::Child11;
	INTERFACES(ID3D11RasterizerState2, &IID_ID3D11RasterizerState, &IID_ID3D11RasterizerState1, &IID_ID3D11RasterizerState2)
	void METHOD GetDesc(D3D11_RASTERIZER_DESC *out) override { memcpy(out, &desc, sizeof *out); }
	void METHOD GetDesc1(D3D11_RASTERIZER_DESC1 *out) override { memcpy(out, &desc, sizeof *out); }
	void METHOD GetDesc2(D3D11_RASTERIZER_DESC2 *out) override { *out = desc; }
	void Gone() override;
};
class Layout11 final : public Child11<ID3D11InputLayout, Layout> {
public:
	using Child11::Child11;
	INTERFACES(ID3D11InputLayout, &IID_ID3D11InputLayout)
};

// ---- shaders, queries, lists -----------------------------------------------------------------------

template<class I, const IID *ID> class Shader11 final : public Child11<I, ShaderObject> {
public:
	using Child11<I, ShaderObject>::Child11;
	INTERFACES(I, ID)
};
using VertexShader11 = Shader11<ID3D11VertexShader, &IID_ID3D11VertexShader>;
using HullShader11 = Shader11<ID3D11HullShader, &IID_ID3D11HullShader>;
using DomainShader11 = Shader11<ID3D11DomainShader, &IID_ID3D11DomainShader>;
using GeometryShader11 = Shader11<ID3D11GeometryShader, &IID_ID3D11GeometryShader>;
using PixelShader11 = Shader11<ID3D11PixelShader, &IID_ID3D11PixelShader>;
using ComputeShader11 = Shader11<ID3D11ComputeShader, &IID_ID3D11ComputeShader>;

class Query11 final : public Child11<ID3D11Query1, Query> {
public:
	using Child11::Child11;
	INTERFACES(ID3D11Query1, &IID_ID3D11Asynchronous, &IID_ID3D11Query, &IID_ID3D11Query1)
	UINT METHOD GetDataSize() override { return size; }
	void METHOD GetDesc(D3D11_QUERY_DESC *out) override { memcpy(out, &desc, sizeof *out); }
	void METHOD GetDesc1(D3D11_QUERY_DESC1 *out) override { *out = desc; }
};
class Predicate11 final : public Child11<ID3D11Predicate, Query> {
public:
	using Child11::Child11;
	INTERFACES(ID3D11Predicate, &IID_ID3D11Asynchronous, &IID_ID3D11Query, &IID_ID3D11Predicate)
	UINT METHOD GetDataSize() override { return size; }
	void METHOD GetDesc(D3D11_QUERY_DESC *out) override { memcpy(out, &desc, sizeof *out); }
};

class CommandList11 final : public Child11<ID3D11CommandList, Object> {
public:
	using Child11::Child11;
	INTERFACES(ID3D11CommandList, &IID_ID3D11CommandList)
	UINT METHOD GetContextFlags() override { return 0; }
	void Gone() override;
	void Free(Gpu &) override;
	std::vector<Chunk *> chunks;
	std::vector<Object *> holds;		// everything the commands name
	std::vector<Slice *> slices;		// what they read
	// what the program's side has to do when the list is executed
	struct Renamed { Buffer *buffer; Slice *slice; };
	std::vector<Renamed> renamed;		// buffers that have another memory afterwards
	struct Counted { Resource *resource; bool in; };
	std::vector<Counted> counted;		// copies from and to staging resources
	std::vector<Query *> ended;
};

class ContextState11 final : public Child11<ID3DDeviceContextState, Object> {
public:
	using Child11::Child11;
	INTERFACES(ID3DDeviceContextState, &IID_ID3DDeviceContextState)
	void Gone() override;
	Bound bound;				// it holds what is in there
};

class Linkage11 final : public Child11<ID3D11ClassLinkage, Object> {	// instances of interfaces in shaders are not there yet
public:
	using Child11::Child11;
	INTERFACES(ID3D11ClassLinkage, &IID_ID3D11ClassLinkage)
	HRESULT METHOD GetClassInstance(LPCSTR, UINT, ID3D11ClassInstance **) override { return E_NOTIMPL; }
	HRESULT METHOD CreateClassInstance(LPCSTR, UINT, UINT, UINT, UINT, ID3D11ClassInstance **) override { return E_NOTIMPL; }
};

// ---- the device ---------------------------------------------------------------------------------------

template<class D> struct Less {		// descriptions as keys; they have no padding, or it was cleared
	bool operator()(const D &a, const D &b) const { return memcmp(&a, &b, sizeof a) < 0; }
};

class Device11 final : public ID3D11Device5, public IDXGIDevice4, public ID3D11Multithread, public Device {
public:
	Device11(IDXGIAdapter *adapter, D3D_FEATURE_LEVEL level, UINT flags);
	HRESULT Start(const RXG_SURFACE &);

	uint32_t KeepDevice() override { return refs.fetch_add(1, std::memory_order_relaxed) + 1; }
	uint32_t LeaveDevice() override;
	HRESULT METHOD QueryInterface(REFIID, void **) override;
	ULONG METHOD AddRef() override { return KeepDevice(); }
	ULONG METHOD Release() override { return LeaveDevice(); }

	HRESULT METHOD CreateBuffer(const D3D11_BUFFER_DESC *, const D3D11_SUBRESOURCE_DATA *, ID3D11Buffer **) override;
	HRESULT METHOD CreateTexture1D(const D3D11_TEXTURE1D_DESC *, const D3D11_SUBRESOURCE_DATA *, ID3D11Texture1D **) override;
	HRESULT METHOD CreateTexture2D(const D3D11_TEXTURE2D_DESC *, const D3D11_SUBRESOURCE_DATA *, ID3D11Texture2D **) override;
	HRESULT METHOD CreateTexture3D(const D3D11_TEXTURE3D_DESC *, const D3D11_SUBRESOURCE_DATA *, ID3D11Texture3D **) override;
	HRESULT METHOD CreateShaderResourceView(ID3D11Resource *, const D3D11_SHADER_RESOURCE_VIEW_DESC *, ID3D11ShaderResourceView **) override;
	HRESULT METHOD CreateUnorderedAccessView(ID3D11Resource *, const D3D11_UNORDERED_ACCESS_VIEW_DESC *, ID3D11UnorderedAccessView **) override;
	HRESULT METHOD CreateRenderTargetView(ID3D11Resource *, const D3D11_RENDER_TARGET_VIEW_DESC *, ID3D11RenderTargetView **) override;
	HRESULT METHOD CreateDepthStencilView(ID3D11Resource *, const D3D11_DEPTH_STENCIL_VIEW_DESC *, ID3D11DepthStencilView **) override;
	HRESULT METHOD CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC *, UINT, const void *, SIZE_T, ID3D11InputLayout **) override;
	HRESULT METHOD CreateVertexShader(const void *, SIZE_T, ID3D11ClassLinkage *, ID3D11VertexShader **) override;
	HRESULT METHOD CreateGeometryShader(const void *, SIZE_T, ID3D11ClassLinkage *, ID3D11GeometryShader **) override;
	HRESULT METHOD CreateGeometryShaderWithStreamOutput(const void *, SIZE_T, const D3D11_SO_DECLARATION_ENTRY *, UINT, const UINT *, UINT, UINT, ID3D11ClassLinkage *, ID3D11GeometryShader **) override;
	HRESULT METHOD CreatePixelShader(const void *, SIZE_T, ID3D11ClassLinkage *, ID3D11PixelShader **) override;
	HRESULT METHOD CreateHullShader(const void *, SIZE_T, ID3D11ClassLinkage *, ID3D11HullShader **) override;
	HRESULT METHOD CreateDomainShader(const void *, SIZE_T, ID3D11ClassLinkage *, ID3D11DomainShader **) override;
	HRESULT METHOD CreateComputeShader(const void *, SIZE_T, ID3D11ClassLinkage *, ID3D11ComputeShader **) override;
	HRESULT METHOD CreateClassLinkage(ID3D11ClassLinkage **) override;
	HRESULT METHOD CreateBlendState(const D3D11_BLEND_DESC *, ID3D11BlendState **) override;
	HRESULT METHOD CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC *, ID3D11DepthStencilState **) override;
	HRESULT METHOD CreateRasterizerState(const D3D11_RASTERIZER_DESC *, ID3D11RasterizerState **) override;
	HRESULT METHOD CreateSamplerState(const D3D11_SAMPLER_DESC *, ID3D11SamplerState **) override;
	HRESULT METHOD CreateQuery(const D3D11_QUERY_DESC *, ID3D11Query **) override;
	HRESULT METHOD CreatePredicate(const D3D11_QUERY_DESC *, ID3D11Predicate **) override;
	HRESULT METHOD CreateCounter(const D3D11_COUNTER_DESC *, ID3D11Counter **) override;
	HRESULT METHOD CreateDeferredContext(UINT, ID3D11DeviceContext **) override;
	HRESULT METHOD OpenSharedResource(HANDLE, REFIID, void **) override { return E_NOTIMPL; }
	HRESULT METHOD CheckFormatSupport(DXGI_FORMAT, UINT *) override;
	HRESULT METHOD CheckMultisampleQualityLevels(DXGI_FORMAT, UINT, UINT *) override;
	void METHOD CheckCounterInfo(D3D11_COUNTER_INFO *) override;
	HRESULT METHOD CheckCounter(const D3D11_COUNTER_DESC *, D3D11_COUNTER_TYPE *, UINT *, LPSTR, UINT *, LPSTR, UINT *, LPSTR, UINT *) override { return DXGI_ERROR_UNSUPPORTED; }
	HRESULT METHOD CheckFeatureSupport(D3D11_FEATURE, void *, UINT) override;
	HRESULT METHOD GetPrivateData(REFGUID g, UINT *size, void *data) override { return hung.Get(g, size, data); }
	HRESULT METHOD SetPrivateData(REFGUID g, UINT size, const void *data) override { return hung.Set(g, size, data); }
	HRESULT METHOD SetPrivateDataInterface(REFGUID g, const IUnknown *p) override { return hung.SetInterface(g, p); }
	D3D_FEATURE_LEVEL METHOD GetFeatureLevel() override { return level; }
	UINT METHOD GetCreationFlags() override { return flags; }
	HRESULT METHOD GetDeviceRemovedReason() override { return lost ? DXGI_ERROR_DEVICE_RESET : S_OK; }
	void METHOD GetImmediateContext(ID3D11DeviceContext **) override;
	HRESULT METHOD SetExceptionMode(UINT f) override { exceptions = f; return S_OK; }
	UINT METHOD GetExceptionMode() override { return exceptions; }
	// 11.1
	void METHOD GetImmediateContext1(ID3D11DeviceContext1 **) override;
	HRESULT METHOD CreateDeferredContext1(UINT, ID3D11DeviceContext1 **) override;
	HRESULT METHOD CreateBlendState1(const D3D11_BLEND_DESC1 *, ID3D11BlendState1 **) override;
	HRESULT METHOD CreateRasterizerState1(const D3D11_RASTERIZER_DESC1 *, ID3D11RasterizerState1 **) override;
	HRESULT METHOD CreateDeviceContextState(UINT, const D3D_FEATURE_LEVEL *, UINT, UINT, REFIID, D3D_FEATURE_LEVEL *, ID3DDeviceContextState **) override;
	HRESULT METHOD OpenSharedResource1(HANDLE, REFIID, void **) override { return E_NOTIMPL; }
	HRESULT METHOD OpenSharedResourceByName(LPCWSTR, DWORD, REFIID, void **) override { return E_NOTIMPL; }
	// 11.2
	void METHOD GetImmediateContext2(ID3D11DeviceContext2 **) override;
	HRESULT METHOD CreateDeferredContext2(UINT, ID3D11DeviceContext2 **) override;
	void METHOD GetResourceTiling(ID3D11Resource *, UINT *, D3D11_PACKED_MIP_DESC *, D3D11_TILE_SHAPE *, UINT *, UINT, D3D11_SUBRESOURCE_TILING *) override {}
	HRESULT METHOD CheckMultisampleQualityLevels1(DXGI_FORMAT f, UINT n, UINT flags, UINT *out) override { return flags ? E_INVALIDARG : CheckMultisampleQualityLevels(f, n, out); }
	// 11.3
	HRESULT METHOD CreateTexture2D1(const D3D11_TEXTURE2D_DESC1 *, const D3D11_SUBRESOURCE_DATA *, ID3D11Texture2D1 **) override;
	HRESULT METHOD CreateTexture3D1(const D3D11_TEXTURE3D_DESC1 *, const D3D11_SUBRESOURCE_DATA *, ID3D11Texture3D1 **) override;
	HRESULT METHOD CreateRasterizerState2(const D3D11_RASTERIZER_DESC2 *, ID3D11RasterizerState2 **) override;
	HRESULT METHOD CreateShaderResourceView1(ID3D11Resource *, const D3D11_SHADER_RESOURCE_VIEW_DESC1 *, ID3D11ShaderResourceView1 **) override;
	HRESULT METHOD CreateUnorderedAccessView1(ID3D11Resource *, const D3D11_UNORDERED_ACCESS_VIEW_DESC1 *, ID3D11UnorderedAccessView1 **) override;
	HRESULT METHOD CreateRenderTargetView1(ID3D11Resource *, const D3D11_RENDER_TARGET_VIEW_DESC1 *, ID3D11RenderTargetView1 **) override;
	HRESULT METHOD CreateQuery1(const D3D11_QUERY_DESC1 *, ID3D11Query1 **) override;
	void METHOD GetImmediateContext3(ID3D11DeviceContext3 **) override;
	HRESULT METHOD CreateDeferredContext3(UINT, ID3D11DeviceContext3 **) override;
	void METHOD WriteToSubresource(ID3D11Resource *, UINT, const D3D11_BOX *, const void *, UINT, UINT) override {}
	void METHOD ReadFromSubresource(void *, UINT, UINT, ID3D11Resource *, UINT, const D3D11_BOX *) override {}
	// 11.4
	HRESULT METHOD RegisterDeviceRemovedEvent(HANDLE, DWORD *) override { return E_NOTIMPL; }
	void METHOD UnregisterDeviceRemoved(DWORD) override {}
	HRESULT METHOD OpenSharedFence(HANDLE, REFIID, void **) override { return E_NOTIMPL; }
	HRESULT METHOD CreateFence(UINT64, D3D11_FENCE_FLAG, REFIID, void **) override { return E_NOTIMPL; }

	// ID3D11Multithread
	void METHOD Enter() override { gate.lock(); }
	void METHOD Leave() override { gate.unlock(); }
	WINBOOL METHOD SetMultithreadProtected(WINBOOL on) override;
	WINBOOL METHOD GetMultithreadProtected() override { return guarded; }

	// IDXGIDevice
	HRESULT METHOD GetParent(REFIID riid, void **out) override { return adapter->QueryInterface(riid, out); }
	HRESULT METHOD GetAdapter(IDXGIAdapter **) override;
	HRESULT METHOD CreateSurface(const DXGI_SURFACE_DESC *, UINT, DXGI_USAGE, const DXGI_SHARED_RESOURCE *, IDXGISurface **) override;
	HRESULT METHOD QueryResourceResidency(IUnknown *const *, DXGI_RESIDENCY *, UINT) override;
	HRESULT METHOD SetGPUThreadPriority(INT p) override { priority = p; return S_OK; }
	HRESULT METHOD GetGPUThreadPriority(INT *p) override { *p = priority; return S_OK; }
	HRESULT METHOD SetMaximumFrameLatency(UINT n) override;
	HRESULT METHOD GetMaximumFrameLatency(UINT *n) override { *n = latency; return S_OK; }
	HRESULT METHOD OfferResources(UINT, IDXGIResource *const *, DXGI_OFFER_RESOURCE_PRIORITY) override { return S_OK; }
	HRESULT METHOD ReclaimResources(UINT, IDXGIResource *const *, WINBOOL *) override;
	HRESULT METHOD EnqueueSetEvent(HANDLE) override { return E_NOTIMPL; }
	void METHOD Trim() override {}
	HRESULT METHOD OfferResources1(UINT, IDXGIResource *const *, DXGI_OFFER_RESOURCE_PRIORITY, UINT) override { return S_OK; }
	HRESULT METHOD ReclaimResources1(UINT, IDXGIResource *const *, DXGI_RECLAIM_RESOURCE_RESULTS *) override;

	// a texture, on this and that way
	HRESULT MakeTexture(Texture *, const D3D11_SUBRESOURCE_DATA *);
	// to: null for one just made; keep: for a command list, which needs the data as long as it lives
	void Upload(Stream *to, Texture *, uint32_t subresource, const Gpu::Box &, const void *data, uint32_t row, uint32_t slice, std::vector<Slice *> *keep = nullptr);

	IDXGIAdapter *const adapter;
	const D3D_FEATURE_LEVEL level;
	const UINT flags;
	Context11 *immediate = nullptr;
	std::atomic<uint32_t> refs{ 1 };
	PrivateData hung;
	std::recursive_mutex gate;	// ID3D11Multithread
	bool guarded = false;
	UINT exceptions = 0, latency = 3;
	INT priority = 0;

	std::mutex states;		// for these
	std::map<D3D11_SAMPLER_DESC, Sampler11 *, Less<D3D11_SAMPLER_DESC>> samplers;
	std::map<D3D11_BLEND_DESC1, Blend11 *, Less<D3D11_BLEND_DESC1>> blends;
	std::map<D3D11_DEPTH_STENCIL_DESC, Depth11 *, Less<D3D11_DEPTH_STENCIL_DESC>> depths;
	std::map<D3D11_RASTERIZER_DESC2, Raster11 *, Less<D3D11_RASTERIZER_DESC2>> rasters;

private:
	template<class T, class I> HRESULT MakeShader(Stage, const void *, SIZE_T, std::unique_ptr<StreamOut>, uint32_t rasterized, I **);
	template<class T, class M, class D> T *State(M &, const D &, bool *made);
	bool Describe(Query *, const D3D11_QUERY_DESC1 &);
};

inline Device11 *Front(Device *d) { return static_cast<Device11 *>(d); }
inline Device *CoreOf(Device11 *d) { return d; }
template<class I, class Core> void Child11<I, Core>::GetDevice(ID3D11Device **out)
{
	Device11 *d = Front(this->device);
	d->AddRef();
	*out = d;
}

UINT BindOf(DXGI_USAGE);
HRESULT CreateDevice11(IDXGIAdapter *, const RXG_SURFACE &where, UINT flags, const D3D_FEATURE_LEVEL *, UINT levels, ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);

}

#endif
