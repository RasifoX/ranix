/* SPDX-License-Identifier: EUPL-1.2 */
/* d3d11ctx.cpp: contexts of Direct3D 11, see d3d11ctx.h */
#include "d3d11ctx.h"

#include <d3d10.h>

namespace rxd3d {

constexpr uint32_t OUTPUTS = D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_STREAM_OUTPUT;

Context11::Context11(Device11 *d, bool deferred, UINT flags) : Child11(d), front(d), deferred(deferred), flags(flags)
{
	state.Reset();
	to = deferred ? static_cast<Stream *>(&recorder) : &d->main;
	if (deferred)
		recorder.Begin();
}

HRESULT Context11::QueryInterface(REFIID riid, void **out)
{
	if (out && riid == IID_ID3DUserDefinedAnnotation)
		return Give(static_cast<ID3DUserDefinedAnnotation *>(&notes), out);
	if (out && !deferred && (riid == IID_ID3D11Multithread || riid == IID_ID3D10Multithread))	// the two are the same
		return Give(static_cast<ID3D11Multithread *>(front), out);
	return Answer(static_cast<ID3D11DeviceContext4 *>(this), this, { &IID_ID3D11DeviceChild, &IID_ID3D11DeviceContext, &IID_ID3D11DeviceContext1, &IID_ID3D11DeviceContext2, &IID_ID3D11DeviceContext3,
		&IID_ID3D11DeviceContext4 }, riid, out);
}

void Context11::Shut()
{
	Emptied();
	Object::Drop();
}

void Context11::Gone()
{
	if (deferred) {
		Emptied();
		list.chunks.push_back(recorder.chunk);
		recorder.chunk = nullptr;
		Drop();
	}
	Child11::Gone();
}

// ---- recording -------------------------------------------------------------------------

void Context11::Recording::Begin()
{
	chunk = context.front->NewChunk();
	context.recording = NextId();
}

void Context11::Recording::Full()
{
	context.list.chunks.push_back(chunk);
	chunk = context.front->NewChunk();
}

void Context11::Drop()
{
	for (Object *o : list.holds)
		o->Drop();
	for (Chunk *c : list.chunks)
		front->OldChunk(c);
	for (Slice *s : list.slices)		// no command with them was ever sent
		front->pool.Put(s);
	list = {};
}

void CommandList11::Gone()
{
	for (Object *o : holds)
		o->Drop();
	Child11::Gone();
}

void CommandList11::Free(Gpu &g)
{
	for (Slice *s : slices)
		g.Later(s);
	for (Chunk *c : chunks)
		device->OldChunk(c);
}

void ContextState11::Gone()
{
	Each(bound, [](auto *&p) {
		if (p)
			p->Drop();
	});
	Child11::Gone();
}

HRESULT Context11::FinishCommandList(WINBOOL restore, ID3D11CommandList **out)
{
	if (out)
		*out = nullptr;
	if (!deferred)
		return DXGI_ERROR_INVALID_CALL;
	list.chunks.push_back(recorder.chunk);
	if (out) {
		CommandList11 *l = new CommandList11(front);
		l->chunks.swap(list.chunks);
		l->holds.swap(list.holds);
		l->slices.swap(list.slices);
		l->counted.swap(list.counted);
		l->ended.swap(list.ended);
		for (const auto &r : list.renamed)
			l->renamed.push_back({ r.first, r.second });
		*out = l;
	}
	Drop();
	recorder.Begin();
	if (restore) {
		const Bound *b = Copy();
		Emit([b](Gpu &g) { g.Restore(*b); });
	} else {
		Emptied();
	}
	return out ? S_OK : S_FALSE;
}

void Context11::ExecuteCommandList(ID3D11CommandList *p, WINBOOL restore)
{
	const Guard hold(*this);
	if (!p)
		return;
	CommandList11 *l = static_cast<CommandList11 *>(p);
	Name(l);
	for (const CommandList11::Renamed &r : l->renamed)
		if (deferred) {
			list.renamed[r.buffer] = nullptr;	// not ours to write into
		} else {
			r.buffer->cpu = r.slice->cpu;
			r.buffer->lent = true;
		}
	for (const CommandList11::Counted &c : l->counted)
		Count(c.in ? c.resource : nullptr, c.in ? nullptr : c.resource);
	for (Query *q : l->ended)
		if (deferred)
			list.ended.push_back(q);
		else
			q->asked++;
	Chunk *const *chunks = l->chunks.data();
	const size_t n = l->chunks.size();
	Emit([chunks, n, restore](Gpu &g) { g.Execute(chunks, n, restore); });
	if (!restore)
		Emptied();
	Drawn();
}

// ---- all of the state -----------------------------------------------------------------------

void Context11::Emptied()
{
	Each(state, [](auto *&p) {
		if (p)
			p->Drop();
	});
	state.Reset();
	memset(watch, 0, sizeof watch);
	uavs[0] = uavs[1] = 0;
}

void Context11::ClearState()
{
	const Guard hold(*this);
	Emit([](Gpu &g) { g.Reset(); });
	Emptied();
}

Bound *Context11::Copy()
{
	Each(state, [this](auto *&p) { Name(p); });
	Bound *b = static_cast<Bound *>(to->Data(sizeof *b));
	*b = state;
	return b;
}

void Context11::Watch()
{
	for (int s = 0; s < STAGES; s++)
		for (uint32_t i = 0; i < MAX_SRVS; i++) {
			const View *v = state.stage[s].srv[i];
			const uint64_t bit = 1ull << (i & 63);
			if (v && v->resource->bind & OUTPUTS)
				watch[s][i >> 6] |= bit;
			else
				watch[s][i >> 6] &= ~bit;
		}
	for (int side = 0; side < 2; side++) {
		uavs[side] = 0;
		for (uint32_t i = 0; i < MAX_UAVS; i++)
			uavs[side] |= (uint64_t)(state.uav[side][i] != nullptr) << i;
	}
}

void Context11::SwapDeviceContextState(ID3DDeviceContextState *in, ID3DDeviceContextState **out)
{
	const Guard hold(*this);
	if (out)
		*out = nullptr;
	if (deferred || !in)
		return;
	ContextState11 *s = static_cast<ContextState11 *>(in);
	Bound next = s->bound;
	Each(next, [](auto *&p) {
		if (p)
			p->Hold();
	});
	if (out) {
		ContextState11 *old = new ContextState11(front);
		old->bound = state;		// with its holds
		*out = old;
	} else {
		Emptied();
	}
	state = next;
	Watch();
	const Bound *b = Copy();
	Emit([b](Gpu &g) { g.Restore(*b); });
}

// ---- what shaders read ------------------------------------------------------------------------

void Context11::SetShader(Stage s, ShaderObject *o)
{
	const Guard hold(*this);
	ShaderObject *&at = state.stage[(int)s].shader;
	if (at == o)
		return;
	Assign(at, o);
	Name(o);
	Emit([s, o](Gpu &g) { g.SetShader(s, o); });
}

void Context11::Constants(Stage s, UINT first, UINT n, ID3D11Buffer *const *buffers, const UINT *from, const UINT *count)
{
	const Guard hold(*this);
	if (first >= MAX_CBS || n > MAX_CBS - first)
		return;
	for (UINT i = 0; i < n; i++) {
		Buffer *b = buffers ? CoreOf(buffers[i]) : nullptr;
		ConstantRange &r = state.stage[(int)s].cb[first + i];
		const uint32_t offset = b && from ? from[i] * 16 : 0, size = b && count ? count[i] * 16 : 0, slot = first + i;
		if (r.buffer == b && r.offset == offset && r.size == size)
			continue;
		Assign(r.buffer, b);
		r.offset = offset;
		r.size = size;
		Name(b);
		Emit([s, slot, b, offset, size](Gpu &g) { g.SetConstants(s, slot, b, offset, size); });
	}
}

void Context11::GetConstants(Stage s, UINT first, UINT n, ID3D11Buffer **out, UINT *from, UINT *count)
{
	const Guard hold(*this);
	for (UINT i = 0; i < n; i++) {
		static const ConstantRange none = {};
		const ConstantRange &r = first + i < MAX_CBS ? state.stage[(int)s].cb[first + i] : none;
		if (out)
			Back(&out[i], static_cast<Buffer11 *>(r.buffer));
		if (from)
			from[i] = r.offset / 16;
		if (count)
			count[i] = r.size ? r.size / 16 : r.buffer ? 4096 : 0;
	}
}

// may anybody write to what v shows?
bool Context11::IsOutput(const View &v) const
{
	for (const View *t : state.target)
		if (t && v.Overlaps(*t))
			return true;
	if (const View *d = state.depth)	// a depth buffer that is only looked at may be read
		if (v.Overlaps(*d) && v.planes & d->planes & ~d->flags)
			return true;
	for (int side = 0; side < 2; side++)
		for (uint64_t m = uavs[side]; m; m &= m - 1)
			if (v.Overlaps(*state.uav[side][__builtin_ctzll(m)]))
				return true;
	for (const Buffer *b : state.so)
		if (b && v.resource == b)
			return true;
	return false;
}

void Context11::SetView(int stage, uint32_t slot, View *v)
{
	View *&at = state.stage[stage].srv[slot];
	if (at == v)
		return;
	Assign(at, v);
	const uint64_t bit = 1ull << (slot & 63);
	if (v && v->resource->bind & OUTPUTS)
		watch[stage][slot >> 6] |= bit;
	else
		watch[stage][slot >> 6] &= ~bit;
	Name(v);
	Emit([stage, slot, v](Gpu &g) { g.SetSrv((Stage)stage, slot, v); });
}

void Context11::Views(Stage s, UINT first, UINT n, ID3D11ShaderResourceView *const *views)
{
	const Guard hold(*this);
	if (first >= MAX_SRVS || n > MAX_SRVS - first)
		return;
	for (UINT i = 0; i < n; i++) {
		View *v = views ? CoreOf(views[i]) : nullptr;
		if (v && v->resource->bind & OUTPUTS && IsOutput(*v))
			v = nullptr;
		SetView((int)s, first + i, v);
	}
}

void Context11::GetViews(Stage s, UINT first, UINT n, ID3D11ShaderResourceView **out)
{
	const Guard hold(*this);
	for (UINT i = 0; out && i < n; i++)
		Back(&out[i], first + i < MAX_SRVS ? static_cast<Srv11 *>(state.stage[(int)s].srv[first + i]) : nullptr);
}

void Context11::Samplers(Stage s, UINT first, UINT n, ID3D11SamplerState *const *samplers)
{
	const Guard hold(*this);
	if (first >= MAX_SAMPLERS || n > MAX_SAMPLERS - first)
		return;
	for (UINT i = 0; i < n; i++) {
		Sampler *p = samplers ? static_cast<Sampler11 *>(samplers[i]) : nullptr, *&at = state.stage[(int)s].sampler[first + i];
		if (at == p)
			continue;
		Assign(at, p);
		Name(p);
		const uint32_t slot = first + i;
		Emit([s, slot, p](Gpu &g) { g.SetSampler(s, slot, p); });
	}
}

void Context11::GetSamplers(Stage s, UINT first, UINT n, ID3D11SamplerState **out)
{
	const Guard hold(*this);
	for (UINT i = 0; out && i < n; i++)
		Back(&out[i], first + i < MAX_SAMPLERS ? static_cast<Sampler11 *>(state.stage[(int)s].sampler[first + i]) : nullptr);
}

// ---- what they write -----------------------------------------------------------------------------

void Context11::NoInput(const View &o)
{
	if (o.resource->type == D3D11_RESOURCE_DIMENSION_BUFFER) {
		NoInput(o.buffer());
		return;
	}
	if (!(o.resource->bind & D3D11_BIND_SHADER_RESOURCE))
		return;
	const uint32_t planes = o.use == View::Target && o.format->num == Num::Depth ? o.planes & ~o.flags : o.planes;
	for (int s = 0; s < STAGES; s++)
		for (uint32_t word = 0; word < 2; word++)
			for (uint64_t m = watch[s][word]; m; m &= m - 1) {
				const uint32_t slot = word * 64 + (uint32_t)__builtin_ctzll(m);
				const View *v = state.stage[s].srv[slot];
				if (v->Overlaps(o) && v->planes & planes)
					SetView(s, slot, nullptr);
			}
}

void Context11::NoInput(const Buffer *o)
{
	for (int s = 0; s < STAGES; s++)
		for (uint32_t word = 0; word < 2; word++)
			for (uint64_t m = watch[s][word]; m; m &= m - 1) {
				const uint32_t slot = word * 64 + (uint32_t)__builtin_ctzll(m);
				if (state.stage[s].srv[slot]->resource == o)
					SetView(s, slot, nullptr);
			}
	if (o->bind & D3D11_BIND_VERTEX_BUFFER)
		for (uint32_t i = 0; i < MAX_VBS; i++)
			if (state.vb[i].buffer == o) {
				Assign(state.vb[i].buffer, (Buffer *)nullptr);
				Emit([i](Gpu &g) { g.SetVertices(i, nullptr, 0, 0); });
			}
	if (o->bind & D3D11_BIND_INDEX_BUFFER && state.ib == o)
		IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0);
}

void Context11::SetUav(bool compute, uint32_t slot, View *v, uint32_t initial)
{
	View *&at = state.uav[compute][slot];
	if (at == v && (!v || !v->counted || initial == ~0u))
		return;
	if (v && at != v) {
		NoInput(*v);
		for (uint64_t m = uavs[!compute]; m; m &= m - 1) {
			const uint32_t other = (uint32_t)__builtin_ctzll(m);
			if (state.uav[!compute][other]->Overlaps(*v))
				SetUav(!compute, other, nullptr, ~0u);
		}
	}
	Assign(at, v);
	const uint64_t bit = 1ull << slot;
	uavs[compute] = v ? uavs[compute] | bit : uavs[compute] & ~bit;
	Name(v);
	Emit([compute, slot, v, initial](Gpu &g) { g.SetUav(compute, slot, v, initial); });
}

void Context11::CSSetUnorderedAccessViews(UINT first, UINT n, ID3D11UnorderedAccessView *const *views, const UINT *initial)
{
	const Guard hold(*this);
	if (first >= MAX_UAVS || n > MAX_UAVS - first)
		return;
	for (UINT i = 0; i < n; i++)
		SetUav(true, first + i, views ? CoreOf(views[i]) : nullptr, initial ? initial[i] : ~0u);
}

void Context11::CSGetUnorderedAccessViews(UINT first, UINT n, ID3D11UnorderedAccessView **out)
{
	const Guard hold(*this);
	for (UINT i = 0; out && i < n; i++)
		Back(&out[i], first + i < MAX_UAVS ? static_cast<Uav11 *>(state.uav[1][first + i]) : nullptr);
}

void Context11::SetTargets(View *const *targets, View *depth)
{
	if (!memcmp(targets, state.target, sizeof state.target) && depth == state.depth)
		return;
	auto change = [this](View *&at, View *v) {
		if (at == v)
			return;
		if (v) {
			NoInput(*v);
			for (uint64_t m = uavs[1]; m; m &= m - 1) {
				const uint32_t slot = (uint32_t)__builtin_ctzll(m);
				if (state.uav[1][slot]->Overlaps(*v))
					SetUav(true, slot, nullptr, ~0u);
			}
		}
		Assign(at, v);
		Name(v);
	};
	for (uint32_t i = 0; i < MAX_TARGETS; i++)
		change(state.target[i], targets[i]);
	change(state.depth, depth);
	struct { View *target[MAX_TARGETS], *depth; } all;
	memcpy(all.target, targets, sizeof all.target);
	all.depth = depth;
	Emit([all](Gpu &g) { g.SetTargets(all.target, all.depth); });
}

void Context11::OMSetRenderTargetsAndUnorderedAccessViews(UINT n, ID3D11RenderTargetView *const *targets, ID3D11DepthStencilView *depth, UINT first, UINT nuavs, ID3D11UnorderedAccessView *const *views, const UINT *initial)
{
	const Guard hold(*this);
	if (n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL) {
		if (n > MAX_TARGETS)
			return;
		View *want[MAX_TARGETS] = {};
		for (UINT i = 0; i < n; i++)
			want[i] = targets ? CoreOf(targets[i]) : nullptr;
		SetTargets(want, CoreOf(depth));
	}
	if (nuavs == D3D11_KEEP_UNORDERED_ACCESS_VIEWS)
		return;
	if (first >= MAX_UAVS || nuavs > MAX_UAVS - first)
		first = nuavs = 0;
	for (uint64_t m = uavs[0]; m; m &= m - 1) {	// all others go
		const uint32_t slot = (uint32_t)__builtin_ctzll(m);
		if (slot < first || slot >= first + nuavs)
			SetUav(false, slot, nullptr, ~0u);
	}
	for (UINT i = 0; i < nuavs; i++)
		SetUav(false, first + i, views ? CoreOf(views[i]) : nullptr, initial ? initial[i] : ~0u);
}

void Context11::Unbind(const Resource *r)
{
	View *want[MAX_TARGETS], *depth = state.depth && state.depth->resource == r ? nullptr : state.depth;
	for (uint32_t i = 0; i < MAX_TARGETS; i++)
		want[i] = state.target[i] && state.target[i]->resource == r ? nullptr : state.target[i];
	SetTargets(want, depth);
}

void Context11::OMSetRenderTargets(UINT n, ID3D11RenderTargetView *const *targets, ID3D11DepthStencilView *depth)
{
	OMSetRenderTargetsAndUnorderedAccessViews(n, targets, depth, 0, 0, nullptr, nullptr);
}

void Context11::OMGetRenderTargetsAndUnorderedAccessViews(UINT n, ID3D11RenderTargetView **targets, ID3D11DepthStencilView **depth, UINT first, UINT nuavs, ID3D11UnorderedAccessView **views)
{
	const Guard hold(*this);
	for (UINT i = 0; targets && i < n; i++)
		Back(&targets[i], i < MAX_TARGETS ? static_cast<Rtv11 *>(state.target[i]) : nullptr);
	Back(depth, static_cast<Dsv11 *>(state.depth));
	for (UINT i = 0; views && i < nuavs; i++)
		Back(&views[i], first + i < MAX_UAVS ? static_cast<Uav11 *>(state.uav[0][first + i]) : nullptr);
}

void Context11::OMGetRenderTargets(UINT n, ID3D11RenderTargetView **targets, ID3D11DepthStencilView **depth)
{
	OMGetRenderTargetsAndUnorderedAccessViews(n, targets, depth, 0, 0, nullptr);
}

void Context11::SOSetTargets(UINT n, ID3D11Buffer *const *buffers, const UINT *offsets)
{
	const Guard hold(*this);
	if (n > MAX_SO)
		return;
	struct { Buffer *buffer[MAX_SO]; uint32_t offset[MAX_SO]; } all = {};
	for (UINT i = 0; i < MAX_SO; i++) {
		Buffer *b = i < n && buffers ? CoreOf(buffers[i]) : nullptr;
		if (b)
			NoInput(b);
		Assign(state.so[i], b);
		Name(b);
		all.buffer[i] = b;
		all.offset[i] = i < n && offsets ? offsets[i] : 0;
	}
	Emit([all](Gpu &g) { g.SetOutputs(all.buffer, all.offset); });
}

void Context11::SOGetTargets(UINT n, ID3D11Buffer **out)
{
	const Guard hold(*this);
	for (UINT i = 0; out && i < n; i++)
		Back(&out[i], i < MAX_SO ? static_cast<Buffer11 *>(state.so[i]) : nullptr);
}

// ---- vertices ----------------------------------------------------------------------------------------

void Context11::IASetInputLayout(ID3D11InputLayout *p)
{
	const Guard hold(*this);
	Layout *l = static_cast<Layout11 *>(p);
	if (state.layout == l)
		return;
	Assign(state.layout, l);
	Name(l);
	Emit([l](Gpu &g) { g.SetLayout(l); });
}

void Context11::IASetVertexBuffers(UINT first, UINT n, ID3D11Buffer *const *buffers, const UINT *strides, const UINT *offsets)
{
	const Guard hold(*this);
	if (first >= MAX_VBS || n > MAX_VBS - first)
		return;
	for (UINT i = 0; i < n; i++) {
		Buffer *b = buffers ? CoreOf(buffers[i]) : nullptr;
		if (b && b->bind & D3D11_BIND_STREAM_OUTPUT && (b == state.so[0] || b == state.so[1] || b == state.so[2] || b == state.so[3]))
			b = nullptr;
		const uint32_t slot = first + i, stride = strides ? strides[i] : 0, offset = offsets ? offsets[i] : 0;
		VertexRange &r = state.vb[slot];
		if (r.buffer == b && r.stride == stride && r.offset == offset)
			continue;
		Assign(r.buffer, b);
		r.stride = stride;
		r.offset = offset;
		Name(b);
		Emit([slot, b, offset, stride](Gpu &g) { g.SetVertices(slot, b, offset, stride); });
	}
}

void Context11::IASetIndexBuffer(ID3D11Buffer *p, DXGI_FORMAT f, UINT offset)
{
	const Guard hold(*this);
	Buffer *b = CoreOf(p);
	if (state.ib == b && state.ibformat == f && state.iboffset == offset)
		return;
	Assign(state.ib, b);
	state.ibformat = f;
	state.iboffset = offset;
	Name(b);
	Emit([b, f, offset](Gpu &g) { g.SetIndices(b, f, offset); });
}

void Context11::IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY t)
{
	const Guard hold(*this);
	if (state.topology == t)
		return;
	state.topology = t;
	Emit([t](Gpu &g) { g.SetTopology(t); });
}

void Context11::IAGetInputLayout(ID3D11InputLayout **out)
{
	const Guard hold(*this);
	Back(out, static_cast<Layout11 *>(state.layout));
}

void Context11::IAGetVertexBuffers(UINT first, UINT n, ID3D11Buffer **out, UINT *strides, UINT *offsets)
{
	const Guard hold(*this);
	for (UINT i = 0; i < n; i++) {
		static const VertexRange none = {};
		const VertexRange &r = first + i < MAX_VBS ? state.vb[first + i] : none;
		if (out)
			Back(&out[i], static_cast<Buffer11 *>(r.buffer));
		if (strides)
			strides[i] = r.stride;
		if (offsets)
			offsets[i] = r.offset;
	}
}

void Context11::IAGetIndexBuffer(ID3D11Buffer **out, DXGI_FORMAT *f, UINT *offset)
{
	const Guard hold(*this);
	Back(out, static_cast<Buffer11 *>(state.ib));
	if (f)
		*f = state.ibformat;
	if (offset)
		*offset = state.iboffset;
}

void Context11::IAGetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY *out)
{
	*out = state.topology;
}

// ---- states ---------------------------------------------------------------------------------------------

void Context11::OMSetBlendState(ID3D11BlendState *p, const FLOAT factor[4], UINT mask)
{
	const Guard hold(*this);
	Blend *b = static_cast<Blend11 *>(p);
	static const FLOAT ones[4] = { 1, 1, 1, 1 };
	struct { FLOAT f[4]; } v;
	memcpy(v.f, factor ? factor : ones, sizeof v.f);
	if (state.blend == b && state.samplemask == mask && !memcmp(state.factor, v.f, sizeof v.f))
		return;
	Assign(state.blend, b);
	memcpy(state.factor, v.f, sizeof v.f);
	state.samplemask = mask;
	Name(b);
	Emit([b, v, mask](Gpu &g) { g.SetBlend(b, v.f, mask); });
}

void Context11::OMSetDepthStencilState(ID3D11DepthStencilState *p, UINT ref)
{
	const Guard hold(*this);
	DepthState *d = static_cast<Depth11 *>(p);
	if (state.depthstate == d && state.stencilref == ref)
		return;
	Assign(state.depthstate, d);
	state.stencilref = ref;
	Name(d);
	Emit([d, ref](Gpu &g) { g.SetDepthState(d, ref); });
}

void Context11::OMGetBlendState(ID3D11BlendState **out, FLOAT factor[4], UINT *mask)
{
	const Guard hold(*this);
	Back(out, static_cast<Blend11 *>(state.blend));
	if (factor)
		memcpy(factor, state.factor, sizeof state.factor);
	if (mask)
		*mask = state.samplemask;
}

void Context11::OMGetDepthStencilState(ID3D11DepthStencilState **out, UINT *ref)
{
	const Guard hold(*this);
	Back(out, static_cast<Depth11 *>(state.depthstate));
	if (ref)
		*ref = state.stencilref;
}

void Context11::RSSetState(ID3D11RasterizerState *p)
{
	const Guard hold(*this);
	Raster *r = static_cast<Raster11 *>(p);
	if (state.raster == r)
		return;
	Assign(state.raster, r);
	Name(r);
	Emit([r](Gpu &g) { g.SetRaster(r); });
}

void Context11::RSGetState(ID3D11RasterizerState **out)
{
	const Guard hold(*this);
	Back(out, static_cast<Raster11 *>(state.raster));
}

void Context11::RSSetViewports(UINT n, const D3D11_VIEWPORT *v)
{
	const Guard hold(*this);
	if (n > MAX_VIEWPORTS || (n && !v) || (state.viewports == n && !memcmp(state.viewport, v, n * sizeof *v)))
		return;
	state.viewports = n;
	memcpy(state.viewport, v, n * sizeof *v);
	memset(state.viewport + n, 0, (MAX_VIEWPORTS - n) * sizeof *v);
	if (n == 1) {
		const D3D11_VIEWPORT one = *v;
		Emit([one](Gpu &g) { g.SetViewports(1, &one); });
		return;
	}
	D3D11_VIEWPORT *all = static_cast<D3D11_VIEWPORT *>(to->Data(MAX_VIEWPORTS * sizeof *all));
	memcpy(all, v, n * sizeof *v);
	Emit([all, n](Gpu &g) { g.SetViewports(n, all); });
}

void Context11::RSSetScissorRects(UINT n, const D3D11_RECT *r)
{
	const Guard hold(*this);
	if (n > MAX_VIEWPORTS || (n && !r) || (state.scissors == n && !memcmp(state.scissor, r, n * sizeof *r)))
		return;
	state.scissors = n;
	memcpy(state.scissor, r, n * sizeof *r);
	memset(state.scissor + n, 0, (MAX_VIEWPORTS - n) * sizeof *r);
	if (n == 1) {
		const D3D11_RECT one = *r;
		Emit([one](Gpu &g) { g.SetScissors(1, &one); });
		return;
	}
	D3D11_RECT *all = static_cast<D3D11_RECT *>(to->Data(MAX_VIEWPORTS * sizeof *all));
	memcpy(all, r, n * sizeof *r);
	Emit([all, n](Gpu &g) { g.SetScissors(n, all); });
}

void Context11::RSGetViewports(UINT *n, D3D11_VIEWPORT *out)
{
	const Guard hold(*this);
	if (!n)
		return;
	if (!out) {
		*n = state.viewports;
		return;
	}
	for (UINT i = 0; i < *n && i < MAX_VIEWPORTS; i++)
		out[i] = state.viewport[i];
	if (*n > state.viewports)
		*n = state.viewports;
}

void Context11::RSGetScissorRects(UINT *n, D3D11_RECT *out)
{
	const Guard hold(*this);
	if (!n)
		return;
	if (!out) {
		*n = state.scissors;
		return;
	}
	for (UINT i = 0; i < *n && i < MAX_VIEWPORTS; i++)
		out[i] = state.scissor[i];
	if (*n > state.scissors)
		*n = state.scissors;
}

// ---- draws -------------------------------------------------------------------------------------------------

void Context11::Draw(UINT n, UINT first)
{
	const Guard hold(*this);
	Emit([n, first](Gpu &g) { g.Draw(n, 1, first, 0); });
	Drawn();
}

void Context11::DrawIndexed(UINT n, UINT first, INT base)
{
	const Guard hold(*this);
	Emit([n, first, base](Gpu &g) { g.DrawIndexed(n, 1, first, base, 0); });
	Drawn();
}

void Context11::DrawInstanced(UINT n, UINT instances, UINT first, UINT firstinstance)
{
	const Guard hold(*this);
	Emit([n, instances, first, firstinstance](Gpu &g) { g.Draw(n, instances, first, firstinstance); });
	Drawn();
}

void Context11::DrawIndexedInstanced(UINT n, UINT instances, UINT first, INT base, UINT firstinstance)
{
	const Guard hold(*this);
	Emit([n, instances, first, base, firstinstance](Gpu &g) { g.DrawIndexed(n, instances, first, base, firstinstance); });
	Drawn();
}

void Context11::DrawAuto()
{
	const Guard hold(*this);
	Emit([](Gpu &g) { g.DrawAuto(); });
	Drawn();
}

void Context11::DrawIndexedInstancedIndirect(ID3D11Buffer *p, UINT offset)
{
	const Guard hold(*this);
	Buffer *b = CoreOf(p);
	Name(b);
	Emit([b, offset](Gpu &g) { g.DrawIndirect(b, offset, true); });
	Drawn();
}

void Context11::DrawInstancedIndirect(ID3D11Buffer *p, UINT offset)
{
	const Guard hold(*this);
	Buffer *b = CoreOf(p);
	Name(b);
	Emit([b, offset](Gpu &g) { g.DrawIndirect(b, offset, false); });
	Drawn();
}

void Context11::Dispatch(UINT x, UINT y, UINT z)
{
	const Guard hold(*this);
	if (!x || !y || !z)
		return;
	Emit([x, y, z](Gpu &g) { g.Dispatch(x, y, z); });
	Drawn();
}

void Context11::DispatchIndirect(ID3D11Buffer *p, UINT offset)
{
	const Guard hold(*this);
	Buffer *b = CoreOf(p);
	Name(b);
	Emit([b, offset](Gpu &g) { g.DispatchIndirect(b, offset); });
	Drawn();
}

// ---- memory that the program writes ------------------------------------------------------------------------------

// null: no memory
Slice *Context11::Fresh(Buffer *b)
{
	Slice *s = front->pool.Get((b->size + 15u) & ~15u);
	if (!s)
		return nullptr;
	Name(b);
	if (deferred) {		// the list has it, the buffer borrows it at each execution
		list.slices.push_back(s);
		list.renamed[b] = s;
		Emit([b, s](Gpu &g) {
			s->uses++;
			g.Rename(b, s);
		});
	} else {
		b->cpu = s->cpu;
		b->lent = false;
		Emit([b, s](Gpu &g) { g.Rename(b, s); });
	}
	return s;
}

void Context11::Own(Buffer *b)
{
	const uint8_t *old = nullptr;
	if (deferred) {
		auto i = list.renamed.find(b);
		if (i != list.renamed.end() && i->second)
			old = i->second->cpu;	// what the list wrote before must stay as it is
	} else if (b->lent) {
		old = b->cpu;
	}
	if (!old)
		return;
	if (Slice *s = Fresh(b)) {
		memcpy(s->cpu, old, b->size);
		Emit([b, s](Gpu &g) { g.Written(s, 0, b->size); });
	}
}

void Context11::Update(Buffer *b, uint32_t offset, uint32_t size, const void *data)
{
	if (offset >= b->size)
		return;
	if (size > b->size - offset)
		size = b->size - offset;
	Name(b);
	if (b->cpu && !b->Staging()) {
		if (size == b->size && !state.predicate) {
			if (Slice *s = Fresh(b)) {
				memcpy(s->cpu, data, size);
				if (s->shadow)
					Emit([s, size](Gpu &g) { g.Written(s, 0, size); });
			}
			return;
		}
		Own(b);
	}
	void *copy = to->Data(size);
	memcpy(copy, data, size);
	Emit([b, offset, size, copy](Gpu &g) { g.UpdateBuffer(b, offset, size, copy); });
}

void Context11::UpdateSubresource(ID3D11Resource *p, UINT sub, const D3D11_BOX *box, const void *data, UINT row, UINT slice)
{
	const Guard hold(*this);
	Resource *r = CoreOf(p);
	if (!r || !data || r->usage == D3D11_USAGE_IMMUTABLE || (box && (box->right <= box->left || box->bottom <= box->top || box->back <= box->front)))
		return;
	if (r->type == D3D11_RESOURCE_DIMENSION_BUFFER) {
		Buffer *b = static_cast<Buffer *>(r);
		Update(b, box ? box->left : 0, box ? box->right - box->left : b->size, data);
		return;
	}
	Texture *t = static_cast<Texture *>(r);
	if (sub >= t->Count() || t->samples > 1)
		return;
	const uint32_t level = sub % t->levels, w = t->Width(level), h = t->Height(level), d = t->Depth(level), block = t->format->block;
	Gpu::Box b = { 0, 0, 0, w, h, d };
	if (box) {
		if (box->left >= w || box->top >= h || box->front >= d || box->left % block || box->top % block)
			return;
		b = { box->left, box->top, box->front, box->right - box->left, box->bottom - box->top, box->back - box->front };
		b.w = b.w > w - b.x ? w - b.x : b.w;
		b.h = b.h > h - b.y ? h - b.y : b.h;
		b.d = b.d > d - b.z ? d - b.z : b.d;
	}
	Name(t);
	front->Upload(to, t, sub, b, data, row, slice, deferred ? &list.slices : nullptr);
	Drawn();
}

HRESULT Context11::MapStaging(Resource *r, const Place &p, D3D11_MAP type, UINT how, D3D11_MAPPED_SUBRESOURCE *out)
{
	if (deferred || (unsigned)type - 1 > 2 || (type != D3D11_MAP_WRITE && !(r->cpuaccess & D3D11_CPU_ACCESS_READ)) || (type != D3D11_MAP_READ && !(r->cpuaccess & D3D11_CPU_ACCESS_WRITE)))
		return E_INVALIDARG;
	const bool write = type != D3D11_MAP_READ;
	auto ready = [&] { return r->landed.load(std::memory_order_acquire) >= r->in && (!write || r->left.load(std::memory_order_acquire) >= r->out); };
	if (!ready()) {
		front->Send();
		if (how & D3D11_MAP_FLAG_DO_NOT_WAIT) {
			if (!ready())
				return DXGI_ERROR_WAS_STILL_DRAWING;
		} else {
			front->WaitFor(r->landed, r->in);
			if (write)
				front->WaitFor(r->left, r->out);
		}
	}
	*out = { r->cpu + p.offset, p.row, p.layer };
	return S_OK;
}

HRESULT Context11::Map(ID3D11Resource *front11, UINT sub, D3D11_MAP type, UINT how, D3D11_MAPPED_SUBRESOURCE *out)
{
	const Guard hold(*this);
	D3D11_MAPPED_SUBRESOURCE none;
	if (!out)
		out = &none;
	*out = {};
	Resource *r = CoreOf(front11);
	if (!r || (r->usage != D3D11_USAGE_DYNAMIC && r->usage != D3D11_USAGE_STAGING))
		return E_INVALIDARG;
	if (r->type == D3D11_RESOURCE_DIMENSION_BUFFER) {
		Buffer *b = static_cast<Buffer *>(r);
		if (sub)
			return E_INVALIDARG;
		Slice *s = nullptr;
		if (b->Staging()) {
			if (HRESULT hr = MapStaging(b, { 0, b->size, b->size, b->size }, type, how, out))
				return hr;
		} else if (type == D3D11_MAP_WRITE_DISCARD) {
			if (!(s = Fresh(b)))
				return E_OUTOFMEMORY;
			*out = { s->cpu, b->size, b->size };
		} else if (type == D3D11_MAP_WRITE_NO_OVERWRITE) {
			if (deferred) {		// only behind a discard of its own
				auto i = list.renamed.find(b);
				if (i == list.renamed.end() || !i->second)
					return E_INVALIDARG;
				s = i->second;
				*out = { s->cpu, b->size, b->size };
			} else {
				Own(b);
				*out = { b->cpu, b->size, b->size };
			}
		} else {
			return E_INVALIDARG;
		}
		if (!front->caps.storage)
			mapped.push_back({ b, 0, s, type });
		return S_OK;
	}
	Texture *t = static_cast<Texture *>(r);
	if (sub >= t->Count())
		return E_INVALIDARG;
	const Place p = t->Where(sub);
	if (t->Staging()) {
		if (HRESULT hr = MapStaging(t, p, type, how, out))
			return hr;
		TurnDepth(t->format, t->cpu + p.offset, p.bytes, false);	// for writing too: what the program leaves alone stays as it is
		if (!front->caps.storage || t->format->internal == GL_DEPTH24_STENCIL8)
			mapped.push_back({ t, sub, nullptr, type });
		return S_OK;
	}
	if (type != D3D11_MAP_WRITE_DISCARD)
		return E_INVALIDARG;
	Slice *s = front->pool.Get(p.bytes);
	if (!s)
		return E_OUTOFMEMORY;
	Name(t);
	mapped.push_back({ t, sub, s, type });
	*out = { s->cpu, p.row, p.layer };
	return S_OK;
}

void Context11::Unmap(ID3D11Resource *front11, UINT sub)
{
	const Guard hold(*this);
	if (mapped.empty())
		return;
	Resource *r = CoreOf(front11);
	Mapped m = {};
	for (size_t i = mapped.size(); i-- > 0;)
		if (mapped[i].resource == r && mapped[i].sub == sub) {
			m = mapped[i];
			mapped.erase(mapped.begin() + (ptrdiff_t)i);
			break;
		}
	if (!m.resource)
		return;
	if (r->type == D3D11_RESOURCE_DIMENSION_BUFFER) {
		if (m.type == D3D11_MAP_READ)
			return;
		Buffer *b = static_cast<Buffer *>(r);
		Emit([b](Gpu &g) { g.Written(b->store, 0, b->size); });
		return;
	}
	Texture *t = static_cast<Texture *>(r);
	const Place p = t->Where(sub);
	if (t->Staging()) {
		TurnDepth(t->format, t->cpu + p.offset, p.bytes, true);
		if (m.type != D3D11_MAP_READ)
			Emit([t, p](Gpu &g) { g.Written(t->store, p.offset, p.bytes); });
		return;
	}
	TurnDepth(t->format, m.slice->cpu, p.bytes, true);
	Slice *s = m.slice;
	const uint32_t level = sub % t->levels, layer = sub / t->levels;
	const Gpu::Box b = { 0, 0, 0, t->Width(level), t->Height(level), t->Depth(level) };
	const bool once = !deferred;
	if (deferred)
		list.slices.push_back(s);
	Emit([t, s, p, b, level, layer, once](Gpu &g) {
		g.Written(s, 0, p.bytes);
		g.UpdateTexture(t, level, layer, b, nullptr, s, p.row, p.layer);
		if (once)
			g.Later(s);
	});
}

// ---- copies ------------------------------------------------------------------------------------------------------------

void Context11::Count(Resource *into, Resource *outof)
{
	if (into && into->Staging()) {
		if (deferred)
			list.counted.push_back({ into, true });
		else
			into->in++;
	}
	if (outof && outof->Staging()) {
		if (deferred)
			list.counted.push_back({ outof, false });
		else
			outof->out++;
	}
}

void Context11::Copy(Resource *dst, uint32_t tosub, uint32_t x, uint32_t y, uint32_t z, Resource *src, uint32_t fromsub, const D3D11_BOX *box)
{
	if (!dst || !src || dst->type != src->type || dst->usage == D3D11_USAGE_IMMUTABLE || (box && (box->right <= box->left || box->bottom <= box->top || box->back <= box->front)))
		return;
	const bool into = dst->Staging(), outof = src->Staging();
	if (dst->type == D3D11_RESOURCE_DIMENSION_BUFFER) {
		Buffer *t = static_cast<Buffer *>(dst), *f = static_cast<Buffer *>(src);
		const uint32_t offset = box ? box->left : 0, size = box ? box->right - box->left : f->size;
		if (tosub || fromsub || offset > f->size || size > f->size - offset || x > t->size || size > t->size - x)
			return;
		if (t->cpu && !into)
			Own(t);
		Name(t);
		Name(f);
		Count(t, f);
		Emit([t, x, f, offset, size, into, outof](Gpu &g) {
			g.CopyBuffer(t, x, f, offset, size);
			if (into)
				g.Came(t);
			if (outof)
				g.Went(f);
		});
		return;
	}
	Texture *t = static_cast<Texture *>(dst), *f = static_cast<Texture *>(src);
	if (tosub >= t->Count() || fromsub >= f->Count() || t->samples != f->samples)
		return;
	const uint32_t fl = fromsub % f->levels, tl = tosub % t->levels, w = f->Width(fl), h = f->Height(fl), d = f->Depth(fl), fb = f->format->block, tb = t->format->block;
	Gpu::Box b = { 0, 0, 0, w, h, d };
	if (box) {
		if (box->left >= w || box->top >= h || box->front >= d)
			return;
		b = { box->left, box->top, box->front, box->right - box->left, box->bottom - box->top, box->back - box->front };
		b.w = b.w > w - b.x ? w - b.x : b.w;
		b.h = b.h > h - b.y ? h - b.y : b.h;
		b.d = b.d > d - b.z ? d - b.z : b.d;
	}
	// what does not fit is left out; blocks and texels of one size are the same thing here
	const uint32_t tw = t->Width(tl), th = t->Height(tl), td = t->Depth(tl);
	if (x >= tw || y >= th || z >= td)
		return;
	const uint32_t roomw = (tw - x + tb - 1) / tb * fb, roomh = (th - y + tb - 1) / tb * fb, roomd = td - z;
	b.w = b.w > roomw ? roomw : b.w;
	b.h = b.h > roomh ? roomh : b.h;
	b.d = b.d > roomd ? roomd : b.d;
	Name(t);
	Name(f);
	Count(t, f);
	Emit([t, tosub, x, y, z, f, fromsub, b, into, outof](Gpu &g) {
		g.CopyTexture(t, tosub, x, y, z, f, fromsub, b);
		if (into)
			g.Came(t);
		if (outof)
			g.Went(f);
	});
}

void Context11::CopySubresourceRegion(ID3D11Resource *dst, UINT tosub, UINT x, UINT y, UINT z, ID3D11Resource *src, UINT fromsub, const D3D11_BOX *box)
{
	const Guard hold(*this);
	Copy(CoreOf(dst), tosub, x, y, z, CoreOf(src), fromsub, box);
	Drawn();
}

void Context11::CopyResource(ID3D11Resource *dst, ID3D11Resource *src)
{
	const Guard hold(*this);
	Resource *t = CoreOf(dst), *f = CoreOf(src);
	if (!t || !f || t == f || t->type != f->type)
		return;
	const uint32_t n = t->type == D3D11_RESOURCE_DIMENSION_BUFFER ? 1 : static_cast<Texture *>(f)->Count();
	for (uint32_t i = 0; i < n; i++)
		Copy(t, i, 0, 0, 0, f, i, nullptr);
	Drawn();
}

void Context11::ResolveSubresource(ID3D11Resource *dst, UINT tosub, ID3D11Resource *src, UINT fromsub, DXGI_FORMAT id)
{
	const Guard hold(*this);
	Resource *a = CoreOf(dst), *b = CoreOf(src);
	const Format *format = FindFormat(id);
	if (!a || !b || !format || a->type != D3D11_RESOURCE_DIMENSION_TEXTURE2D || b->type != a->type)
		return;
	Texture *t = static_cast<Texture *>(a), *f = static_cast<Texture *>(b);
	if (tosub >= t->Count() || fromsub >= f->Count() || t->samples > 1)
		return;
	Name(t);
	Name(f);
	Emit([t, tosub, f, fromsub, format](Gpu &g) { g.Resolve(t, tosub, f, fromsub, format); });
	Drawn();
}

void Context11::CopyStructureCount(ID3D11Buffer *p, UINT offset, ID3D11UnorderedAccessView *view)
{
	const Guard hold(*this);
	Buffer *b = CoreOf(p);
	View *v = CoreOf(view);
	if (!b || !v || !v->counted)
		return;
	Name(b);
	Name(v);
	Count(b, nullptr);
	const bool into = b->Staging();
	Emit([b, offset, v, into](Gpu &g) {
		g.CopyCount(b, offset, v);
		if (into)
			g.Came(b);
	});
}

void Context11::GenerateMips(ID3D11ShaderResourceView *p)
{
	const Guard hold(*this);
	View *v = CoreOf(p);
	if (!v || !(v->resource->misc & D3D11_RESOURCE_MISC_GENERATE_MIPS))
		return;
	Name(v);
	Emit([v](Gpu &g) { g.Mipmaps(v); });
	Drawn();
}

void Context11::SetResourceMinLOD(ID3D11Resource *p, FLOAT lod)
{
	if (Resource *r = CoreOf(p))
		r->minlod = lod;
}

FLOAT Context11::GetResourceMinLOD(ID3D11Resource *p)
{
	const Resource *r = CoreOf(p);
	return r ? r->minlod : 0;
}

// ---- clears ----------------------------------------------------------------------------------------------------------------

void Context11::ClearRenderTargetView(ID3D11RenderTargetView *p, const FLOAT color[4])
{
	const Guard hold(*this);
	View *v = CoreOf(p);
	if (!v || !color)
		return;
	struct { FLOAT f[4]; } c;
	memcpy(c.f, color, sizeof c.f);
	Name(v);
	Emit([v, c](Gpu &g) { g.ClearTarget(v, c.f, nullptr, 0); });
	Drawn();
}

void Context11::ClearDepthStencilView(ID3D11DepthStencilView *p, UINT what, FLOAT depth, UINT8 stencil)
{
	const Guard hold(*this);
	View *v = CoreOf(p);
	if (!v)
		return;
	const float z = depth >= 0 ? depth <= 1 ? depth : 1 : 0;	// and NaN is 0
	Name(v);
	Emit([v, what, z, stencil](Gpu &g) { g.ClearDepth(v, what, z, stencil, nullptr, 0); });
	Drawn();
}

void Context11::ClearUnorderedAccessViewUint(ID3D11UnorderedAccessView *p, const UINT values[4])
{
	const Guard hold(*this);
	View *v = CoreOf(p);
	if (!v || !values)
		return;
	struct { UINT u[4]; } c;
	memcpy(c.u, values, sizeof c.u);
	Name(v);
	Emit([v, c](Gpu &g) { g.ClearUav(v, c.u, false); });
	Drawn();
}

void Context11::ClearUnorderedAccessViewFloat(ID3D11UnorderedAccessView *p, const FLOAT values[4])
{
	const Guard hold(*this);
	View *v = CoreOf(p);
	if (!v || !values || !v->format || IsInteger(v->format))
		return;
	struct { UINT u[4]; } c;
	memcpy(c.u, values, sizeof c.u);
	Name(v);
	Emit([v, c](Gpu &g) { g.ClearUav(v, c.u, true); });
	Drawn();
}

void Context11::ClearView(ID3D11View *p, const FLOAT color[4], const D3D11_RECT *rects, UINT n)
{
	const Guard hold(*this);
	void *core = nullptr;
	if (p)
		p->QueryInterface(IID_Core, &core);
	if (!core || !color)
		return;
	View *v = static_cast<View *>(static_cast<Object *>(core));
	struct { FLOAT f[4]; } c;
	memcpy(c.f, color, sizeof c.f);
	D3D11_RECT *all = nullptr;
	Name(v);
	if (rects && n) {
		all = static_cast<D3D11_RECT *>(to->Data(n * sizeof *all));
		memcpy(all, rects, n * sizeof *all);
	}
	if (v->use == View::Target && v->format->num != Num::Depth)
		Emit([v, c, all, n](Gpu &g) { g.ClearTarget(v, c.f, all, n); });
	else if (v->use == View::Target)
		Emit([v, c, all, n](Gpu &g) { g.ClearDepth(v, D3D11_CLEAR_DEPTH, c.f[0], 0, all, n); });
	else if (v->use == View::Write && !all && v->format)
		Emit([v, c](Gpu &g) {
			uint32_t u[4];
			memcpy(u, c.f, sizeof u);
			if (IsInteger(v->format))
				for (int i = 0; i < 4; i++)
					u[i] = v->format->num == Num::Sint ? (uint32_t)(int32_t)c.f[i] : (uint32_t)c.f[i];
			g.ClearUav(v, u, !IsInteger(v->format));
		});
	Drawn();
}

// ---- queries -------------------------------------------------------------------------------------------------------------------

void Context11::Begin(ID3D11Asynchronous *p)
{
	const Guard hold(*this);
	Query *q = CoreOf(p);
	if (!q || q->desc.Query == D3D11_QUERY_EVENT || q->desc.Query == D3D11_QUERY_TIMESTAMP)
		return;
	Name(q);
	q->begun = true;
	Emit([q](Gpu &g) { g.Begin(q); });
}

void Context11::End(ID3D11Asynchronous *p)
{
	const Guard hold(*this);
	Query *q = CoreOf(p);
	if (!q)
		return;
	Name(q);
	q->begun = false;
	if (deferred)
		list.ended.push_back(q);
	else
		q->asked++;
	Emit([q](Gpu &g) { g.End(q); });
	Drawn();
}

HRESULT Context11::GetData(ID3D11Asynchronous *p, void *out, UINT size, UINT how)
{
	const Guard hold(*this);
	Query *q = CoreOf(p);
	if (!q || (size && (!out || size != q->size)))
		return E_INVALIDARG;
	if (deferred || q->begun || !q->asked)
		return DXGI_ERROR_INVALID_CALL;
	if (q->answered.load(std::memory_order_acquire) < q->asked) {
		if (!(how & D3D11_ASYNC_GETDATA_DONOTFLUSH))
			front->Send();
		if (q->answered.load(std::memory_order_acquire) < q->asked)
			return S_FALSE;
	}
	if (!size)
		return S_OK;
	if (size == sizeof(BOOL)) {
		const BOOL yes = q->result[0] != 0;
		memcpy(out, &yes, sizeof yes);
	} else if (q->desc.Query == D3D11_QUERY_TIMESTAMP_DISJOINT) {
		D3D11_QUERY_DATA_TIMESTAMP_DISJOINT d = {};
		d.Frequency = q->result[0];
		d.Disjoint = q->result[1] != 0;
		memcpy(out, &d, sizeof d);
	} else {
		memcpy(out, q->result, size);
	}
	return S_OK;
}

void Context11::SetPredication(ID3D11Predicate *p, WINBOOL value)
{
	const Guard hold(*this);
	Query *q = static_cast<Predicate11 *>(p);
	const bool v = value;
	Assign(state.predicate, q);
	state.predicatevalue = v;
	Name(q);
	Emit([q, v](Gpu &g) { g.SetPredicate(q, v); });
}

void Context11::GetPredication(ID3D11Predicate **out, WINBOOL *value)
{
	const Guard hold(*this);
	Back(out, static_cast<Predicate11 *>(state.predicate));
	if (value)
		*value = state.predicatevalue;
}

void Context11::Flush()
{
	const Guard hold(*this);
	if (deferred)
		return;
	Emit([](Gpu &g) { g.Flush(); });
	front->Send();
}

}
