/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * d3d11ctx.h: a context of Direct3D 11. It remembers what is bound, checks
 * what the program asks for and writes commands: the immediate context into
 * the device's stream, a deferred one into chunks that become a command list.
 */
#ifndef RANIX_WIN_D3D_D3D11CTX_H
#define RANIX_WIN_D3D_D3D11CTX_H

#include "d3d11.h"

#include <unordered_map>

namespace rxd3d {

template<class F> void Each(Bound &b, const F &f)	// all pointers to objects in there
{
	for (Bound::PerStage &s : b.stage) {
		f(s.shader);
		for (ConstantRange &c : s.cb)
			f(c.buffer);
		for (View *&v : s.srv)
			f(v);
		for (Sampler *&p : s.sampler)
			f(p);
	}
	for (auto &side : b.uav)
		for (View *&v : side)
			f(v);
	f(b.layout);
	for (VertexRange &v : b.vb)
		f(v.buffer);
	f(b.ib);
	for (View *&v : b.target)
		f(v);
	f(b.depth);
	f(b.blend);
	f(b.depthstate);
	f(b.raster);
	for (Buffer *&s : b.so)
		f(s);
	f(b.predicate);
}

class Context11 final : public Child11<ID3D11DeviceContext4, Object> {
public:
	Context11(Device11 *, bool deferred, UINT flags = 0);
	void Shut();			// the device goes
	void Unbind(const Resource *);	// from the outputs
	void Gone() override;
	HRESULT METHOD QueryInterface(REFIID, void **) override;

#define STAGE11(P, S) \
	void METHOD P##SetConstantBuffers(UINT first, UINT n, ID3D11Buffer *const *b) override { Constants(Stage::S, first, n, b, nullptr, nullptr); } \
	void METHOD P##SetConstantBuffers1(UINT first, UINT n, ID3D11Buffer *const *b, const UINT *from, const UINT *count) override { Constants(Stage::S, first, n, b, from, count); } \
	void METHOD P##GetConstantBuffers(UINT first, UINT n, ID3D11Buffer **b) override { GetConstants(Stage::S, first, n, b, nullptr, nullptr); } \
	void METHOD P##GetConstantBuffers1(UINT first, UINT n, ID3D11Buffer **b, UINT *from, UINT *count) override { GetConstants(Stage::S, first, n, b, from, count); } \
	void METHOD P##SetShaderResources(UINT first, UINT n, ID3D11ShaderResourceView *const *v) override { Views(Stage::S, first, n, v); } \
	void METHOD P##GetShaderResources(UINT first, UINT n, ID3D11ShaderResourceView **v) override { GetViews(Stage::S, first, n, v); } \
	void METHOD P##SetSamplers(UINT first, UINT n, ID3D11SamplerState *const *s) override { Samplers(Stage::S, first, n, s); } \
	void METHOD P##GetSamplers(UINT first, UINT n, ID3D11SamplerState **s) override { GetSamplers(Stage::S, first, n, s); } \
	void METHOD P##SetShader(ID3D11##S##Shader *s, ID3D11ClassInstance *const *, UINT) override { SetShader(Stage::S, static_cast<S##Shader11 *>(s)); } \
	void METHOD P##GetShader(ID3D11##S##Shader **s, ID3D11ClassInstance **, UINT *n) override \
	{ \
		if (n) \
			*n = 0; \
		Back(s, static_cast<S##Shader11 *>(state.stage[(int)Stage::S].shader)); \
	}
	STAGE11(VS, Vertex)
	STAGE11(HS, Hull)
	STAGE11(DS, Domain)
	STAGE11(GS, Geometry)
	STAGE11(PS, Pixel)
	STAGE11(CS, Compute)
#undef STAGE11
	void METHOD CSSetUnorderedAccessViews(UINT, UINT, ID3D11UnorderedAccessView *const *, const UINT *) override;
	void METHOD CSGetUnorderedAccessViews(UINT, UINT, ID3D11UnorderedAccessView **) override;

	void METHOD IASetInputLayout(ID3D11InputLayout *) override;
	void METHOD IASetVertexBuffers(UINT, UINT, ID3D11Buffer *const *, const UINT *, const UINT *) override;
	void METHOD IASetIndexBuffer(ID3D11Buffer *, DXGI_FORMAT, UINT) override;
	void METHOD IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY) override;
	void METHOD IAGetInputLayout(ID3D11InputLayout **) override;
	void METHOD IAGetVertexBuffers(UINT, UINT, ID3D11Buffer **, UINT *, UINT *) override;
	void METHOD IAGetIndexBuffer(ID3D11Buffer **, DXGI_FORMAT *, UINT *) override;
	void METHOD IAGetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY *) override;

	void METHOD OMSetRenderTargets(UINT, ID3D11RenderTargetView *const *, ID3D11DepthStencilView *) override;
	void METHOD OMSetRenderTargetsAndUnorderedAccessViews(UINT, ID3D11RenderTargetView *const *, ID3D11DepthStencilView *, UINT, UINT, ID3D11UnorderedAccessView *const *, const UINT *) override;
	void METHOD OMSetBlendState(ID3D11BlendState *, const FLOAT[4], UINT) override;
	void METHOD OMSetDepthStencilState(ID3D11DepthStencilState *, UINT) override;
	void METHOD OMGetRenderTargets(UINT, ID3D11RenderTargetView **, ID3D11DepthStencilView **) override;
	void METHOD OMGetRenderTargetsAndUnorderedAccessViews(UINT, ID3D11RenderTargetView **, ID3D11DepthStencilView **, UINT, UINT, ID3D11UnorderedAccessView **) override;
	void METHOD OMGetBlendState(ID3D11BlendState **, FLOAT[4], UINT *) override;
	void METHOD OMGetDepthStencilState(ID3D11DepthStencilState **, UINT *) override;
	void METHOD SOSetTargets(UINT, ID3D11Buffer *const *, const UINT *) override;
	void METHOD SOGetTargets(UINT, ID3D11Buffer **) override;
	void METHOD RSSetState(ID3D11RasterizerState *) override;
	void METHOD RSSetViewports(UINT, const D3D11_VIEWPORT *) override;
	void METHOD RSSetScissorRects(UINT, const D3D11_RECT *) override;
	void METHOD RSGetState(ID3D11RasterizerState **) override;
	void METHOD RSGetViewports(UINT *, D3D11_VIEWPORT *) override;
	void METHOD RSGetScissorRects(UINT *, D3D11_RECT *) override;

	void METHOD Draw(UINT, UINT) override;
	void METHOD DrawIndexed(UINT, UINT, INT) override;
	void METHOD DrawInstanced(UINT, UINT, UINT, UINT) override;
	void METHOD DrawIndexedInstanced(UINT, UINT, UINT, INT, UINT) override;
	void METHOD DrawAuto() override;
	void METHOD DrawIndexedInstancedIndirect(ID3D11Buffer *, UINT) override;
	void METHOD DrawInstancedIndirect(ID3D11Buffer *, UINT) override;
	void METHOD Dispatch(UINT, UINT, UINT) override;
	void METHOD DispatchIndirect(ID3D11Buffer *, UINT) override;

	HRESULT METHOD Map(ID3D11Resource *, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE *) override;
	void METHOD Unmap(ID3D11Resource *, UINT) override;
	void METHOD CopySubresourceRegion(ID3D11Resource *, UINT, UINT, UINT, UINT, ID3D11Resource *, UINT, const D3D11_BOX *) override;
	void METHOD CopySubresourceRegion1(ID3D11Resource *to, UINT sub, UINT x, UINT y, UINT z, ID3D11Resource *from, UINT fromsub, const D3D11_BOX *b, UINT) override { CopySubresourceRegion(to, sub, x, y, z, from, fromsub, b); }
	void METHOD CopyResource(ID3D11Resource *, ID3D11Resource *) override;
	void METHOD UpdateSubresource(ID3D11Resource *, UINT, const D3D11_BOX *, const void *, UINT, UINT) override;
	void METHOD UpdateSubresource1(ID3D11Resource *to, UINT sub, const D3D11_BOX *b, const void *data, UINT row, UINT slice, UINT) override { UpdateSubresource(to, sub, b, data, row, slice); }
	void METHOD CopyStructureCount(ID3D11Buffer *, UINT, ID3D11UnorderedAccessView *) override;
	void METHOD ClearRenderTargetView(ID3D11RenderTargetView *, const FLOAT[4]) override;
	void METHOD ClearUnorderedAccessViewUint(ID3D11UnorderedAccessView *, const UINT[4]) override;
	void METHOD ClearUnorderedAccessViewFloat(ID3D11UnorderedAccessView *, const FLOAT[4]) override;
	void METHOD ClearDepthStencilView(ID3D11DepthStencilView *, UINT, FLOAT, UINT8) override;
	void METHOD ClearView(ID3D11View *, const FLOAT[4], const D3D11_RECT *, UINT) override;
	void METHOD GenerateMips(ID3D11ShaderResourceView *) override;
	void METHOD SetResourceMinLOD(ID3D11Resource *, FLOAT) override;
	FLOAT METHOD GetResourceMinLOD(ID3D11Resource *) override;
	void METHOD ResolveSubresource(ID3D11Resource *, UINT, ID3D11Resource *, UINT, DXGI_FORMAT) override;
	void METHOD DiscardResource(ID3D11Resource *) override {}	// advice
	void METHOD DiscardView(ID3D11View *) override {}
	void METHOD DiscardView1(ID3D11View *, const D3D11_RECT *, UINT) override {}

	void METHOD Begin(ID3D11Asynchronous *) override;
	void METHOD End(ID3D11Asynchronous *) override;
	HRESULT METHOD GetData(ID3D11Asynchronous *, void *, UINT, UINT) override;
	void METHOD SetPredication(ID3D11Predicate *, WINBOOL) override;
	void METHOD GetPredication(ID3D11Predicate **, WINBOOL *) override;

	void METHOD ExecuteCommandList(ID3D11CommandList *, WINBOOL) override;
	HRESULT METHOD FinishCommandList(WINBOOL, ID3D11CommandList **) override;
	void METHOD ClearState() override;
	void METHOD SwapDeviceContextState(ID3DDeviceContextState *, ID3DDeviceContextState **) override;
	void METHOD Flush() override;
	void METHOD Flush1(D3D11_CONTEXT_TYPE, HANDLE) override { Flush(); }
	D3D11_DEVICE_CONTEXT_TYPE METHOD GetType() override { return deferred ? D3D11_DEVICE_CONTEXT_DEFERRED : D3D11_DEVICE_CONTEXT_IMMEDIATE; }
	UINT METHOD GetContextFlags() override { return flags; }

	// tiled resources: CheckFeatureSupport says that there are none
	HRESULT METHOD UpdateTileMappings(ID3D11Resource *, UINT, const D3D11_TILED_RESOURCE_COORDINATE *, const D3D11_TILE_REGION_SIZE *, ID3D11Buffer *, UINT, const UINT *, const UINT *, const UINT *, UINT) override { return E_INVALIDARG; }
	HRESULT METHOD CopyTileMappings(ID3D11Resource *, const D3D11_TILED_RESOURCE_COORDINATE *, ID3D11Resource *, const D3D11_TILED_RESOURCE_COORDINATE *, const D3D11_TILE_REGION_SIZE *, UINT) override { return E_INVALIDARG; }
	void METHOD CopyTiles(ID3D11Resource *, const D3D11_TILED_RESOURCE_COORDINATE *, const D3D11_TILE_REGION_SIZE *, ID3D11Buffer *, UINT64, UINT) override {}
	void METHOD UpdateTiles(ID3D11Resource *, const D3D11_TILED_RESOURCE_COORDINATE *, const D3D11_TILE_REGION_SIZE *, const void *, UINT) override {}
	HRESULT METHOD ResizeTilePool(ID3D11Buffer *, UINT64) override { return E_INVALIDARG; }
	void METHOD TiledResourceBarrier(ID3D11DeviceChild *, ID3D11DeviceChild *) override {}
	// names for debuggers
	WINBOOL METHOD IsAnnotationEnabled() override { return FALSE; }
	void METHOD SetMarkerInt(const WCHAR *, int) override {}
	void METHOD BeginEventInt(const WCHAR *, int) override {}
	void METHOD EndEvent() override {}
	void METHOD SetHardwareProtectionState(WINBOOL) override {}
	void METHOD GetHardwareProtectionState(WINBOOL *on) override { *on = FALSE; }
	HRESULT METHOD Signal(ID3D11Fence *, UINT64) override { return E_NOTIMPL; }
	HRESULT METHOD Wait(ID3D11Fence *, UINT64) override { return E_NOTIMPL; }

	Device11 *const front;
	const bool deferred;
	const UINT flags;

private:
	struct Guard {		// the program wants to use the immediate context from several threads
		explicit Guard(const Context11 &c) : device(!c.deferred && c.front->guarded ? c.front : nullptr)
		{
			if (device)
				device->gate.lock();
		}
		~Guard()
		{
			if (device)
				device->gate.unlock();
		}
		Device11 *const device;
	};
	class Recording : public Stream {
	public:
		explicit Recording(Context11 &c) : context(c) {}
		void Begin();
		void Full() override;
		friend class Context11;
		Context11 &context;
	};
	struct Notes final : ID3DUserDefinedAnnotation {
		explicit Notes(Context11 &c) : context(c) {}
		HRESULT METHOD QueryInterface(REFIID riid, void **out) override { return context.QueryInterface(riid, out); }
		ULONG METHOD AddRef() override { return context.AddRef(); }
		ULONG METHOD Release() override { return context.Release(); }
		INT METHOD BeginEvent(LPCWSTR) override { return -1; }
		INT METHOD EndEvent() override { return -1; }
		void METHOD SetMarker(LPCWSTR) override {}
		WINBOOL METHOD GetStatus() override { return FALSE; }
		Context11 &context;
	};

	template<class F> void Emit(const F &f) { to->Emit(f); }
	template<class I, class T> static void Back(I **out, T *core)
	{
		if (!out)
			return;
		if (core)
			core->AddRef();
		*out = core;
	}
	void Name(Object *o)		// a command list needs it as long as it lives
	{
		if (deferred && o && o->named.load(std::memory_order_relaxed) != recording) {
			o->named.store(recording, std::memory_order_relaxed);
			o->Hold();
			list.holds.push_back(o);
		}
	}
	void Drawn()
	{
		if (!deferred && to->Used() > 4096 && front->Hungry())
			front->Send();
	}
	void SetShader(Stage, ShaderObject *);
	void Constants(Stage, UINT, UINT, ID3D11Buffer *const *, const UINT *, const UINT *);
	void GetConstants(Stage, UINT, UINT, ID3D11Buffer **, UINT *, UINT *);
	void Views(Stage, UINT, UINT, ID3D11ShaderResourceView *const *);
	void GetViews(Stage, UINT, UINT, ID3D11ShaderResourceView **);
	void Samplers(Stage, UINT, UINT, ID3D11SamplerState *const *);
	void GetSamplers(Stage, UINT, UINT, ID3D11SamplerState **);
	void SetView(int stage, uint32_t slot, View *);
	void SetUav(bool compute, uint32_t slot, View *, uint32_t initial);
	void SetTargets(View *const *targets, View *depth);
	bool IsOutput(const View &) const;
	void NoInput(const View &output);	// nobody may read it any more
	void NoInput(const Buffer *output);
	void Empty();				// nothing is bound
	void Emptied();
	void Watch();
	void SetAll(const Bound &);
	Bound *Copy();				// of what is bound, for the command that is written next

	Slice *Fresh(Buffer *b);		// new memory for all of it
	void Own(Buffer *b);			// before a part of it is written
	void Update(Buffer *, uint32_t offset, uint32_t size, const void *data);
	void Copy(Resource *to, uint32_t tosub, uint32_t x, uint32_t y, uint32_t z, Resource *from, uint32_t fromsub, const D3D11_BOX *);
	void Count(Resource *to, Resource *from);
	HRESULT MapStaging(Resource *, const Place &, D3D11_MAP, UINT flags, D3D11_MAPPED_SUBRESOURCE *);

	Stream *to;
	Recording recorder{ *this };
	Notes notes{ *this };
	Bound state;
	// inputs that may be outputs elsewhere, a bit a slot; and what is an output now
	uint64_t watch[STAGES][2] = {}, uavs[2] = {};

	struct Mapped { Resource *resource; uint32_t sub; Slice *slice; D3D11_MAP type; };
	std::vector<Mapped> mapped;

	// what is recorded: a command list without its front
	struct {
		std::vector<Chunk *> chunks;
		std::vector<Object *> holds;
		std::vector<Slice *> slices;
		std::vector<CommandList11::Counted> counted;
		std::vector<Query *> ended;
		std::unordered_map<Buffer *, Slice *> renamed;
	} list;
	uint32_t recording = 0;
	void Drop();				// all of that
};

inline Query *CoreOf(ID3D11Asynchronous *a)
{
	void *p = nullptr;
	if (a)
		a->QueryInterface(IID_Core, &p);
	return static_cast<Query *>(static_cast<Object *>(p));
}

}

#endif
