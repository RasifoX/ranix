/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * d3d11.cpp: ID3D11Device: what programs ask for is checked and described
 * here; the draw thread makes it (transfer.cpp, compile.cpp).
 */
#include "d3d11.h"
#include "d3d11ctx.h"

#include <math.h>
#include <strings.h>

namespace rxd3d {

extern const GUID IID_Core = { 0x5d2f1b0e, 0x6a34, 0x4c58, { 0x9e, 0x21, 0x72, 0x78, 0x64, 0x33, 0x64, 0x01 } };

Resource *CoreOf(ID3D11Resource *r)
{
	if (!r)
		return nullptr;
	D3D11_RESOURCE_DIMENSION d;
	r->GetType(&d);
	switch (d) {
	case D3D11_RESOURCE_DIMENSION_BUFFER: return static_cast<Buffer11 *>(static_cast<ID3D11Buffer *>(r));
	case D3D11_RESOURCE_DIMENSION_TEXTURE1D: return static_cast<Texture1D11 *>(static_cast<ID3D11Texture1D *>(r));
	case D3D11_RESOURCE_DIMENSION_TEXTURE2D: return static_cast<Texture2D11 *>(static_cast<ID3D11Texture2D1 *>(static_cast<ID3D11Texture2D *>(r)));
	default: return static_cast<Texture3D11 *>(static_cast<ID3D11Texture3D1 *>(static_cast<ID3D11Texture3D *>(r)));
	}
}

// ---- buffers -------------------------------------------------------------------------

HRESULT Device11::CreateBuffer(const D3D11_BUFFER_DESC *d, const D3D11_SUBRESOURCE_DATA *init, ID3D11Buffer **out)
{
	if (out)
		*out = nullptr;
	if (!d || !d->ByteWidth || (unsigned)d->Usage > D3D11_USAGE_STAGING)
		return E_INVALIDARG;
	const bool structured = d->MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
	if (d->BindFlags & D3D11_BIND_CONSTANT_BUFFER && (d->BindFlags != D3D11_BIND_CONSTANT_BUFFER || d->ByteWidth & 15))
		return E_INVALIDARG;
	if (structured && (!d->StructureByteStride || d->StructureByteStride > 2048 || d->StructureByteStride & 3 || d->ByteWidth % d->StructureByteStride))
		return E_INVALIDARG;
	if (d->Usage == D3D11_USAGE_IMMUTABLE && (!init || !init->pSysMem || d->CPUAccessFlags))
		return E_INVALIDARG;
	if (d->Usage == D3D11_USAGE_DYNAMIC && (d->CPUAccessFlags != D3D11_CPU_ACCESS_WRITE || !d->BindFlags || d->BindFlags & (D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_RENDER_TARGET)))
		return E_INVALIDARG;
	if (d->Usage == D3D11_USAGE_STAGING && (d->BindFlags || !d->CPUAccessFlags))
		return E_INVALIDARG;
	if (init && !init->pSysMem)
		return E_INVALIDARG;
	if (!out)
		return S_FALSE;
	Buffer11 *b = new Buffer11(this, *d);
	b->usage = d->Usage;
	b->bind = d->BindFlags;
	b->cpuaccess = d->CPUAccessFlags;
	b->misc = d->MiscFlags;
	b->size = d->ByteWidth;
	b->stride = structured ? d->StructureByteStride : 0;
	Buffer *core = b;
	if (d->Usage == D3D11_USAGE_DYNAMIC || d->Usage == D3D11_USAGE_STAGING || d->BindFlags & D3D11_BIND_CONSTANT_BUFFER) {
		// in memory that both sides see; constants change too often for anything else
		Slice *s = pool.Get((d->ByteWidth + 15u) & ~15u, d->Usage == D3D11_USAGE_STAGING);
		if (!s) {
			b->Release();
			return E_OUTOFMEMORY;
		}
		if (init)
			memcpy(s->cpu, init->pSysMem, d->ByteWidth);
		else
			memset(s->cpu, 0, d->ByteWidth);
		b->cpu = s->cpu;
		Make([core, s](Gpu &g) {
			core->store = s;
			g.Written(s, 0, core->size);
		});
	} else if (init) {
		Make(init->pSysMem, d->ByteWidth, [core](Gpu &g, const void *data) { g.MakeBuffer(core, data); });
	} else {
		Make([core](Gpu &g) { g.MakeBuffer(core, nullptr); });
	}
	*out = b;
	return S_OK;
}

// ---- textures --------------------------------------------------------------------------

void TurnDepth(const Format *f, uint8_t *p, uint32_t bytes, bool in)
{
	if (f->internal != GL_DEPTH24_STENCIL8)
		return;
	for (uint32_t x = 0; x < bytes; x += 4) {
		uint32_t v;
		memcpy(&v, p + x, 4);
		v = in ? v << 8 | v >> 24 : v >> 8 | v << 24;
		memcpy(p + x, &v, 4);
	}
}

static uint32_t FullChain(uint32_t w, uint32_t h, uint32_t d)
{
	uint32_t n = w > h ? w : h, levels = 1;
	n = n > d ? n : d;
	while (n >>= 1)
		levels++;
	return levels;
}

void Device11::Upload(Stream *to, Texture *t, uint32_t subresource, const Gpu::Box &b, const void *data, uint32_t row, uint32_t slice, std::vector<Slice *> *keep)
{
	const Format *f = t->format;
	const uint32_t rows = Rows(f, b.h), bytes = (b.w + f->block - 1) / f->block * f->bytes, ownrow = RowBytes(f, b.w), ownslice = ownrow * rows;
	Slice *s = pool.Get((size_t)ownslice * b.d);
	if (!s)
		return;
	for (uint32_t z = 0; z < b.d; z++)
		for (uint32_t y = 0; y < rows; y++) {
			uint8_t *p = s->cpu + (size_t)z * ownslice + (size_t)y * ownrow;
			const uint8_t *q = (const uint8_t *)data + (size_t)z * slice + (size_t)y * row;
			memcpy(p, q, bytes);
			TurnDepth(f, p, bytes, true);
		}
	const uint32_t level = subresource % t->levels, layer = subresource / t->levels;
	const bool once = !keep;
	if (keep)
		keep->push_back(s);
	auto run = [t, s, b, level, layer, ownrow, ownslice, once](Gpu &g) {
		g.Written(s, 0, ownslice * b.d);
		g.UpdateTexture(t, level, layer, b, nullptr, s, ownrow, ownslice);
		if (once)
			g.Later(s);
	};
	if (to)
		to->Emit(run);
	else
		Make(run);
}

HRESULT Device11::MakeTexture(Texture *t, const D3D11_SUBRESOURCE_DATA *init)
{
	if (t->Staging()) {
		uint32_t total = 0;
		t->Where(0, &total);
		Slice *s = pool.Get(total, true);
		if (!s)
			return E_OUTOFMEMORY;
		t->cpu = s->cpu;
		if (init)
			for (uint32_t i = 0; i < t->Count(); i++) {
				const Place p = t->Where(i);
				const uint32_t level = i % t->levels, rows = Rows(t->format, t->Height(level)), n = (t->Width(level) + t->format->block - 1) / t->format->block * t->format->bytes;
				for (uint32_t z = 0; z < t->Depth(level); z++)
					for (uint32_t y = 0; y < rows; y++) {
						uint8_t *to = s->cpu + p.offset + z * p.layer + y * p.row;
						memcpy(to, (const uint8_t *)init[i].pSysMem + z * init[i].SysMemSlicePitch + y * init[i].SysMemPitch, n);
						TurnDepth(t->format, to, n, true);
					}
			}
		else
			memset(s->cpu, 0, total);
		Make([t, s, total](Gpu &g) {
			t->store = s;
			g.Written(s, 0, total);
		});
		return S_OK;
	}
	const bool fresh = !init;
	Make([t, fresh](Gpu &g) {
		g.MakeTexture(t);
		if (fresh)
			g.Zero(t);
	});
	if (init)
		for (uint32_t i = 0; i < t->Count(); i++) {
			const uint32_t level = i % t->levels;
			Upload(nullptr, t, i, { 0, 0, 0, t->Width(level), t->Height(level), t->Depth(level) }, init[i].pSysMem, init[i].SysMemPitch, init[i].SysMemSlicePitch);
		}
	return S_OK;
}

// can a texture of the format have so many samples?
static bool Samples(const Format *f, uint32_t count, const Caps &caps)
{
	return count == 1 || (f->uses & D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET && (count & (count - 1)) == 0 && count <= (uint32_t)caps.samples);
}

// the rules that all textures share. shape: D3D11_FORMAT_SUPPORT_TEXTURE1D, 2D or 3D. S_OK: go on
static HRESULT Check(const Format *f, uint32_t shape, D3D11_USAGE usage, UINT bind, UINT cpu, UINT misc, const D3D11_SUBRESOURCE_DATA *init, uint32_t count)
{
	const uint32_t need = shape | (bind & D3D11_BIND_SHADER_RESOURCE ? D3D11_FORMAT_SUPPORT_SHADER_LOAD : 0) | (bind & D3D11_BIND_RENDER_TARGET ? D3D11_FORMAT_SUPPORT_RENDER_TARGET : 0) |
		(bind & D3D11_BIND_DEPTH_STENCIL ? D3D11_FORMAT_SUPPORT_DEPTH_STENCIL : 0) | (bind & D3D11_BIND_UNORDERED_ACCESS ? D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW : 0);
	if (!f || (f->uses & need) != need || (f->num == Num::Depth && f->plane != Plane::Both && f->layout == 0))	// the last ones are for views
		return E_INVALIDARG;
	switch (usage) {
	case D3D11_USAGE_DEFAULT: break;
	case D3D11_USAGE_IMMUTABLE:
		if (!init || cpu)
			return E_INVALIDARG;
		break;
	case D3D11_USAGE_DYNAMIC:
		if (cpu != D3D11_CPU_ACCESS_WRITE || bind != D3D11_BIND_SHADER_RESOURCE || count != 1)
			return E_INVALIDARG;
		break;
	case D3D11_USAGE_STAGING:
		if (bind || !cpu)
			return E_INVALIDARG;
		break;
	default: return E_INVALIDARG;
	}
	if (misc & D3D11_RESOURCE_MISC_GENERATE_MIPS && (bind & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE)) != (D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE))
		return E_INVALIDARG;
	if (init)
		for (uint32_t i = 0; i < count; i++)
			if (!init[i].pSysMem)
				return E_INVALIDARG;
	return S_OK;
}

static void Fill(Texture *t, const Format *f, D3D11_USAGE usage, UINT bind, UINT cpu, UINT misc)
{
	t->declared = f->id;
	if (f->num == Num::Typeless)
		f = FindFormat(bind & D3D11_BIND_DEPTH_STENCIL || !FindFormat(f->storage) ? f->depth : f->storage);
	t->format = f;
	t->usage = usage;
	t->bind = bind;
	t->cpuaccess = cpu;
	t->misc = misc;
}

HRESULT Device11::CreateTexture1D(const D3D11_TEXTURE1D_DESC *d, const D3D11_SUBRESOURCE_DATA *init, ID3D11Texture1D **out)
{
	if (out)
		*out = nullptr;
	if (!d || !d->Width || d->Width > 16384 || !d->ArraySize || d->ArraySize > 2048 || d->MipLevels > FullChain(d->Width, 1, 1))
		return E_INVALIDARG;
	const Format *f = FindFormat(d->Format);
	const uint32_t levels = d->MipLevels ? d->MipLevels : FullChain(d->Width, 1, 1);
	if (HRESULT hr = Check(f, D3D11_FORMAT_SUPPORT_TEXTURE1D, d->Usage, d->BindFlags, d->CPUAccessFlags, d->MiscFlags, init, levels * d->ArraySize))
		return hr;
	if (!out)
		return S_FALSE;
	Texture1D11 *t = new Texture1D11(this, *d);
	t->desc.MipLevels = levels;
	Fill(t, f, d->Usage, d->BindFlags, d->CPUAccessFlags, d->MiscFlags);
	t->width = d->Width;
	t->levels = levels;
	t->layers = d->ArraySize;
	t->target = d->ArraySize > 1 ? GL_TEXTURE_1D_ARRAY : GL_TEXTURE_1D;
	if (HRESULT hr = MakeTexture(t, init)) {
		t->Release();
		return hr;
	}
	*out = t;
	return S_OK;
}

HRESULT Device11::CreateTexture2D1(const D3D11_TEXTURE2D_DESC1 *d, const D3D11_SUBRESOURCE_DATA *init, ID3D11Texture2D1 **out)
{
	if (out)
		*out = nullptr;
	if (!d || !d->Width || !d->Height || d->Width > 16384 || d->Height > 16384 || !d->ArraySize || d->ArraySize > 2048 || d->MipLevels > FullChain(d->Width, d->Height, 1) || !d->SampleDesc.Count)
		return E_INVALIDARG;
	const Format *f = FindFormat(d->Format);
	const bool cube = d->MiscFlags & D3D11_RESOURCE_MISC_TEXTURECUBE, many = d->SampleDesc.Count > 1;
	const uint32_t levels = d->MipLevels ? d->MipLevels : many ? 1 : FullChain(d->Width, d->Height, 1);
	if (HRESULT hr = Check(f, D3D11_FORMAT_SUPPORT_TEXTURE2D, d->Usage, d->BindFlags, d->CPUAccessFlags, d->MiscFlags, init, levels * d->ArraySize))
		return hr;
	if (cube && (d->ArraySize % 6 || d->Width != d->Height || many))
		return E_INVALIDARG;
	if (f->block > 1 && (d->Width % 4 || d->Height % 4))
		return E_INVALIDARG;
	if (!Samples(f, d->SampleDesc.Count, caps) || (many && (levels > 1 || init || d->Usage != D3D11_USAGE_DEFAULT)))
		return E_INVALIDARG;
	if (d->SampleDesc.Quality && !(many && d->SampleDesc.Quality == (UINT)D3D11_STANDARD_MULTISAMPLE_PATTERN))	// one level: 0
		return E_INVALIDARG;
	if (!out)
		return S_FALSE;
	Texture2D11 *t = new Texture2D11(this, *d);
	t->desc.MipLevels = levels;
	Fill(t, f, d->Usage, d->BindFlags, d->CPUAccessFlags, d->MiscFlags);
	t->width = d->Width;
	t->height = d->Height;
	t->levels = levels;
	t->layers = d->ArraySize;
	t->samples = d->SampleDesc.Count;
	t->target = many ? (d->ArraySize > 1 ? GL_TEXTURE_2D_MULTISAMPLE_ARRAY : GL_TEXTURE_2D_MULTISAMPLE) : cube ? (d->ArraySize == 6 ? GL_TEXTURE_CUBE_MAP : GL_TEXTURE_CUBE_MAP_ARRAY) :
		d->ArraySize > 1 ? GL_TEXTURE_2D_ARRAY : GL_TEXTURE_2D;
	if (HRESULT hr = MakeTexture(t, init)) {
		t->Release();
		return hr;
	}
	*out = t;
	return S_OK;
}

HRESULT Device11::CreateTexture2D(const D3D11_TEXTURE2D_DESC *d, const D3D11_SUBRESOURCE_DATA *init, ID3D11Texture2D **out)
{
	if (!d)
		return E_INVALIDARG;
	D3D11_TEXTURE2D_DESC1 e = {};
	memcpy(&e, d, sizeof *d);
	ID3D11Texture2D1 *t = nullptr;
	const HRESULT hr = CreateTexture2D1(&e, init, out ? &t : nullptr);
	if (out)
		*out = t;
	return hr;
}

HRESULT Device11::CreateTexture3D1(const D3D11_TEXTURE3D_DESC1 *d, const D3D11_SUBRESOURCE_DATA *init, ID3D11Texture3D1 **out)
{
	if (out)
		*out = nullptr;
	if (!d || !d->Width || !d->Height || !d->Depth || d->Width > 2048 || d->Height > 2048 || d->Depth > 2048 || d->MipLevels > FullChain(d->Width, d->Height, d->Depth))
		return E_INVALIDARG;
	const Format *f = FindFormat(d->Format);
	const uint32_t levels = d->MipLevels ? d->MipLevels : FullChain(d->Width, d->Height, d->Depth);
	if (HRESULT hr = Check(f, D3D11_FORMAT_SUPPORT_TEXTURE3D, d->Usage, d->BindFlags, d->CPUAccessFlags, d->MiscFlags, init, levels))
		return hr;
	if (d->BindFlags & D3D11_BIND_DEPTH_STENCIL)
		return E_INVALIDARG;
	if (!out)
		return S_FALSE;
	Texture3D11 *t = new Texture3D11(this, *d);
	t->desc.MipLevels = levels;
	Fill(t, f, d->Usage, d->BindFlags, d->CPUAccessFlags, d->MiscFlags);
	t->width = d->Width;
	t->height = d->Height;
	t->depth = d->Depth;
	t->levels = levels;
	t->target = GL_TEXTURE_3D;
	if (HRESULT hr = MakeTexture(t, init)) {
		t->Release();
		return hr;
	}
	*out = t;
	return S_OK;
}

HRESULT Device11::CreateTexture3D(const D3D11_TEXTURE3D_DESC *d, const D3D11_SUBRESOURCE_DATA *init, ID3D11Texture3D **out)
{
	if (!d)
		return E_INVALIDARG;
	D3D11_TEXTURE3D_DESC1 e = {};
	memcpy(&e, d, sizeof *d);
	ID3D11Texture3D1 *t = nullptr;
	const HRESULT hr = CreateTexture3D1(&e, init, out ? &t : nullptr);
	if (out)
		*out = t;
	return hr;
}

// ---- a 2D texture as a DXGI surface --------------------------------------------------------

HRESULT Texture2D11::QueryInterface(REFIID riid, void **out)
{
	if (!out)
		return E_POINTER;
	if (riid == IID_IDXGISurface || riid == IID_IDXGISurface1 || riid == IID_IDXGISurface2) {
		*out = nullptr;
		return levels == 1 && layers == 1 ? Give(static_cast<IDXGISurface2 *>(this), out) : E_NOINTERFACE;
	}
	if (riid == IID_IDXGIResource || riid == IID_IDXGIResource1)
		return Give(static_cast<IDXGIResource1 *>(this), out);
	if (riid == IID_IDXGIObject || riid == IID_IDXGIDeviceSubObject)
		return Give(static_cast<IDXGISurface2 *>(this), out);
	return Answer(static_cast<ID3D11Texture2D1 *>(this), this, { &IID_ID3D11DeviceChild, &IID_ID3D11Resource, &IID_ID3D11Texture2D, &IID_ID3D11Texture2D1 }, riid, out);
}

HRESULT Texture2D11::GetParent(REFIID riid, void **out) { return Front(device)->QueryInterface(riid, out); }
HRESULT Texture2D11::GetDevice(REFIID riid, void **out) { return Front(device)->QueryInterface(riid, out); }

HRESULT Texture2D11::GetDesc(DXGI_SURFACE_DESC *out)
{
	if (!out)
		return E_INVALIDARG;
	*out = { desc.Width, desc.Height, desc.Format, desc.SampleDesc };
	return S_OK;
}

HRESULT Texture2D11::Map(DXGI_MAPPED_RECT *out, UINT how)
{
	const bool read = how & DXGI_MAP_READ, write = how & DXGI_MAP_WRITE;
	const D3D11_MAP type = how & DXGI_MAP_DISCARD ? D3D11_MAP_WRITE_DISCARD : read && write ? D3D11_MAP_READ_WRITE : read ? D3D11_MAP_READ : D3D11_MAP_WRITE;
	D3D11_MAPPED_SUBRESOURCE m = {};
	const HRESULT hr = Front(device)->immediate->Map(this, 0, type, 0, &m);
	*out = { (INT)m.RowPitch, (BYTE *)m.pData };
	return hr;
}

HRESULT Texture2D11::Unmap()
{
	Front(device)->immediate->Unmap(this, 0);
	return S_OK;
}

HRESULT Texture2D11::GetResource(REFIID riid, void **out, UINT *index)
{
	if (index)
		*index = 0;
	return QueryInterface(riid, out);
}

HRESULT Texture2D11::GetUsage(DXGI_USAGE *out)
{
	*out = (bind & D3D11_BIND_SHADER_RESOURCE ? DXGI_USAGE_SHADER_INPUT : 0) | (bind & D3D11_BIND_RENDER_TARGET ? DXGI_USAGE_RENDER_TARGET_OUTPUT : 0) | (bind & D3D11_BIND_UNORDERED_ACCESS ? DXGI_USAGE_UNORDERED_ACCESS : 0) |
		(backbuffer ? DXGI_USAGE_BACK_BUFFER : 0);
	return S_OK;
}

HRESULT Texture2D11::CreateSubresourceSurface(UINT, IDXGISurface2 **out)
{
	*out = nullptr;
	return E_NOTIMPL;
}

UINT BindOf(DXGI_USAGE usage)
{
	UINT bind = 0;
	if (usage & DXGI_USAGE_RENDER_TARGET_OUTPUT)
		bind |= D3D11_BIND_RENDER_TARGET;
	if (usage & DXGI_USAGE_SHADER_INPUT)
		bind |= D3D11_BIND_SHADER_RESOURCE;
	if (usage & DXGI_USAGE_UNORDERED_ACCESS)
		bind |= D3D11_BIND_UNORDERED_ACCESS;
	return bind;
}

HRESULT Device11::CreateSurface(const DXGI_SURFACE_DESC *d, UINT n, DXGI_USAGE usage, const DXGI_SHARED_RESOURCE *, IDXGISurface **out)
{
	if (!d || !out)
		return E_INVALIDARG;
	const D3D11_TEXTURE2D_DESC1 e = { d->Width, d->Height, 1, 1, d->Format, d->SampleDesc, D3D11_USAGE_DEFAULT,
		BindOf(usage), 0, 0, D3D11_TEXTURE_LAYOUT_UNDEFINED };
	for (UINT i = 0; i < n; i++) {
		ID3D11Texture2D1 *t;
		if (HRESULT hr = CreateTexture2D1(&e, nullptr, &t))
			return hr;
		out[i] = static_cast<IDXGISurface2 *>(static_cast<Texture2D11 *>(t));
	}
	return S_OK;
}

// ---- views ------------------------------------------------------------------------------------

static uint32_t Common(uint32_t a, uint32_t b)	// smallest multiple of both
{
	uint32_t x = a, y = b;
	while (y) {
		const uint32_t r = x % y;
		x = y;
		y = r;
	}
	return a / x * b;
}

// elements of a buffer. format: null for structured ones
static bool BufferView(View *v, const Format *f, uint32_t first, uint32_t count, bool raw, const Caps &caps)
{
	const Buffer *b = v->buffer();
	const uint32_t bytes = raw ? 4 : f ? f->bytes : b->stride;
	if (!bytes || !count || (uint64_t)(first + (uint64_t)count) * bytes > b->size)
		return false;
	v->format = f;
	v->offset = first * bytes;
	v->size = count * bytes;
	if (raw || !f) {
		v->dim = raw ? Dim::Raw : Dim::Structured;
		v->stride = raw ? 0 : b->stride;
		v->skew = v->offset % (uint32_t)caps.storagealign / 4;
	} else {
		if (!IsTexelFormat(f))
			return false;
		v->dim = Dim::Buffer;
		v->skew = v->offset % Common((uint32_t)caps.texelalign, bytes) / bytes;
	}
	return true;
}

// what part of a texture. levels, layers ~0: all that are left
static bool TextureView(View *v, const Format *f, Dim dim, uint32_t level, uint32_t levels, uint32_t layer, uint32_t layers)
{
	const Texture *t = v->texture();
	if (!f || f->num == Num::Typeless || level >= t->levels || t->name == ~0u)
		return false;
	const bool volume = t->type == D3D11_RESOURCE_DIMENSION_TEXTURE3D;
	const uint32_t all = volume ? (v->use == View::Read ? 1 : t->Depth(level)) : t->layers;
	if (levels == ~0u)
		levels = t->levels - level;
	if (layers == ~0u && layer < all)
		layers = all - layer;
	if (!levels || !layers || levels > t->levels - level || layer >= all || layers > all - layer)
		return false;
	const Format *declared = FindFormat(t->declared);
	const bool word = v->use == View::Write && f->family == DXGI_FORMAT_R32_TYPELESS && IsWord(declared);
	if (!word && (declared->family != f->family || (declared->num != Num::Typeless && declared->id != f->id && !t->castable)))
		return false;
	v->format = f;
	v->dim = dim;
	v->level = level;
	v->levels = levels;
	v->layer = layer;
	v->layers = layers;
	v->planes = f->plane == Plane::Stencil ? 2 : f->plane == Plane::Both ? 3 : 1;
	v->width = t->Width(level);
	v->height = t->Height(level);
	v->samples = (uint8_t)t->samples;
	return true;
}

template<class T> static HRESULT Finish(Device *d, T *view, bool good)
{
	if (!good)
		return E_INVALIDARG;
	View *v = view;
	d->Make([v](Gpu &g) { g.MakeView(v); });
	return S_OK;
}

HRESULT Device11::CreateShaderResourceView1(ID3D11Resource *front, const D3D11_SHADER_RESOURCE_VIEW_DESC1 *given, ID3D11ShaderResourceView1 **out)
{
	if (out)
		*out = nullptr;
	Resource *r = CoreOf(front);
	if (!r || !(r->bind & D3D11_BIND_SHADER_RESOURCE))
		return E_INVALIDARG;
	D3D11_SHADER_RESOURCE_VIEW_DESC1 d = {};
	if (given)
		d = *given;
	const bool buffer = r->type == D3D11_RESOURCE_DIMENSION_BUFFER;
	Buffer *b = buffer ? static_cast<Buffer *>(r) : nullptr;
	Texture *t = buffer ? nullptr : static_cast<Texture *>(r);
	if (!given) {		// all of it
		if (buffer) {
			if (!b->stride)
				return E_INVALIDARG;
			d.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
			d.Buffer.NumElements = b->size / b->stride;
		} else if (r->type == D3D11_RESOURCE_DIMENSION_TEXTURE1D) {
			d.ViewDimension = t->layers > 1 ? D3D11_SRV_DIMENSION_TEXTURE1DARRAY : D3D11_SRV_DIMENSION_TEXTURE1D;
		} else if (r->type == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
			d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D;
		} else if (r->misc & D3D11_RESOURCE_MISC_TEXTURECUBE) {
			d.ViewDimension = t->layers > 6 ? D3D11_SRV_DIMENSION_TEXTURECUBEARRAY : D3D11_SRV_DIMENSION_TEXTURECUBE;
		} else {
			d.ViewDimension = t->samples > 1 ? (t->layers > 1 ? D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY : D3D11_SRV_DIMENSION_TEXTURE2DMS) : t->layers > 1 ? D3D11_SRV_DIMENSION_TEXTURE2DARRAY : D3D11_SRV_DIMENSION_TEXTURE2D;
		}
		if (!buffer) {
			d.Texture2DArray.MipLevels = ~0u;	// the first two members of all
			if (d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE1DARRAY || d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY)
				d.Texture2DArray.ArraySize = t->layers;
			else if (d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY)
				d.Texture2DMSArray = { 0, t->layers };
			else if (d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURECUBEARRAY)
				d.TextureCubeArray.NumCubes = t->layers / 6;
		}
	}
	if (d.Format == DXGI_FORMAT_UNKNOWN && !buffer)
		d.Format = (DXGI_FORMAT)t->declared;
	const Format *f = FindFormat(d.Format);
	Srv11 *v = new Srv11(this, r, View::Read, front, d);
	bool good = false;
	switch (d.ViewDimension) {
	case D3D11_SRV_DIMENSION_BUFFER: good = buffer && BufferView(v, f, d.Buffer.FirstElement, d.Buffer.NumElements, false, caps); break;
	case D3D11_SRV_DIMENSION_BUFFEREX: {
		const bool raw = d.BufferEx.Flags & D3D11_BUFFEREX_SRV_FLAG_RAW;
		good = buffer && (!raw || r->misc & D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS) && BufferView(v, f, d.BufferEx.FirstElement, d.BufferEx.NumElements, raw, caps);
		break;
	}
	case D3D11_SRV_DIMENSION_TEXTURE1D: good = r->type == D3D11_RESOURCE_DIMENSION_TEXTURE1D && TextureView(v, f, Dim::Tex1D, d.Texture1D.MostDetailedMip, d.Texture1D.MipLevels, 0, 1); break;
	case D3D11_SRV_DIMENSION_TEXTURE1DARRAY:
		good = r->type == D3D11_RESOURCE_DIMENSION_TEXTURE1D && TextureView(v, f, Dim::Tex1DArray, d.Texture1DArray.MostDetailedMip, d.Texture1DArray.MipLevels, d.Texture1DArray.FirstArraySlice, d.Texture1DArray.ArraySize);
		break;
	case D3D11_SRV_DIMENSION_TEXTURE2D: good = r->type == D3D11_RESOURCE_DIMENSION_TEXTURE2D && t->samples == 1 && TextureView(v, f, Dim::Tex2D, d.Texture2D.MostDetailedMip, d.Texture2D.MipLevels, 0, 1); break;
	case D3D11_SRV_DIMENSION_TEXTURE2DARRAY:
		good = r->type == D3D11_RESOURCE_DIMENSION_TEXTURE2D && t->samples == 1 &&
			TextureView(v, f, Dim::Tex2DArray, d.Texture2DArray.MostDetailedMip, d.Texture2DArray.MipLevels, d.Texture2DArray.FirstArraySlice, d.Texture2DArray.ArraySize);
		break;
	case D3D11_SRV_DIMENSION_TEXTURE2DMS: good = r->type == D3D11_RESOURCE_DIMENSION_TEXTURE2D && t->samples > 1 && TextureView(v, f, Dim::Tex2DMS, 0, 1, 0, 1); break;
	case D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY:
		good = r->type == D3D11_RESOURCE_DIMENSION_TEXTURE2D && t->samples > 1 && TextureView(v, f, Dim::Tex2DMSArray, 0, 1, d.Texture2DMSArray.FirstArraySlice, d.Texture2DMSArray.ArraySize);
		break;
	case D3D11_SRV_DIMENSION_TEXTURE3D: good = r->type == D3D11_RESOURCE_DIMENSION_TEXTURE3D && TextureView(v, f, Dim::Tex3D, d.Texture3D.MostDetailedMip, d.Texture3D.MipLevels, 0, 1); break;
	case D3D11_SRV_DIMENSION_TEXTURECUBE: good = r->misc & D3D11_RESOURCE_MISC_TEXTURECUBE && TextureView(v, f, Dim::Cube, d.TextureCube.MostDetailedMip, d.TextureCube.MipLevels, 0, 6); break;
	case D3D11_SRV_DIMENSION_TEXTURECUBEARRAY:
		good = r->misc & D3D11_RESOURCE_MISC_TEXTURECUBE &&
			TextureView(v, f, Dim::CubeArray, d.TextureCubeArray.MostDetailedMip, d.TextureCubeArray.MipLevels, d.TextureCubeArray.First2DArrayFace, d.TextureCubeArray.NumCubes == ~0u ? ~0u : d.TextureCubeArray.NumCubes * 6);
		break;
	default: break;
	}
	if (good && !buffer && (d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D || d.ViewDimension >= D3D11_SRV_DIMENSION_TEXTURE1D) && d.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2DMS && d.ViewDimension != D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY)
		v->desc.Texture2D.MipLevels = v->levels;	// not "all that are left" any more
	const HRESULT hr = Finish(this, v, good);
	if (hr == S_OK && out)
		*out = v;
	else
		v->Release();
	return hr == S_OK && !out ? S_FALSE : hr;
}

HRESULT Device11::CreateShaderResourceView(ID3D11Resource *r, const D3D11_SHADER_RESOURCE_VIEW_DESC *d, ID3D11ShaderResourceView **out)
{
	D3D11_SHADER_RESOURCE_VIEW_DESC1 e = {};
	if (d)
		memcpy(&e, d, sizeof *d);
	if (d && d->ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D)
		e.Texture2D.PlaneSlice = 0;
	ID3D11ShaderResourceView1 *v = nullptr;
	const HRESULT hr = CreateShaderResourceView1(r, d ? &e : nullptr, out ? &v : nullptr);
	if (out)
		*out = v;
	return hr;
}

HRESULT Device11::CreateRenderTargetView1(ID3D11Resource *front, const D3D11_RENDER_TARGET_VIEW_DESC1 *given, ID3D11RenderTargetView1 **out)
{
	if (out)
		*out = nullptr;
	Resource *r = CoreOf(front);
	if (!r || !(r->bind & D3D11_BIND_RENDER_TARGET) || r->type == D3D11_RESOURCE_DIMENSION_BUFFER)
		return E_INVALIDARG;
	Texture *t = static_cast<Texture *>(r);
	D3D11_RENDER_TARGET_VIEW_DESC1 d = {};
	if (given) {
		d = *given;
	} else if (r->type == D3D11_RESOURCE_DIMENSION_TEXTURE1D) {
		d.ViewDimension = t->layers > 1 ? D3D11_RTV_DIMENSION_TEXTURE1DARRAY : D3D11_RTV_DIMENSION_TEXTURE1D;
		d.Texture1DArray.ArraySize = t->layers > 1 ? t->layers : 0;
	} else if (r->type == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
		d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE3D;
		d.Texture3D.WSize = t->depth;
	} else if (t->samples > 1) {
		d.ViewDimension = t->layers > 1 ? D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY : D3D11_RTV_DIMENSION_TEXTURE2DMS;
		d.Texture2DMSArray.ArraySize = t->layers > 1 ? t->layers : 0;
	} else {
		d.ViewDimension = t->layers > 1 ? D3D11_RTV_DIMENSION_TEXTURE2DARRAY : D3D11_RTV_DIMENSION_TEXTURE2D;
		d.Texture2DArray.ArraySize = t->layers > 1 ? t->layers : 0;
	}
	if (d.Format == DXGI_FORMAT_UNKNOWN)
		d.Format = (DXGI_FORMAT)t->declared;
	const Format *f = FindFormat(d.Format);
	Rtv11 *v = new Rtv11(this, r, View::Target, front, d);
	bool good = f && f->support & D3D11_FORMAT_SUPPORT_RENDER_TARGET;
	const D3D11_RESOURCE_DIMENSION k = r->type;
	switch (d.ViewDimension) {
	case D3D11_RTV_DIMENSION_TEXTURE1D: good = good && k == D3D11_RESOURCE_DIMENSION_TEXTURE1D && TextureView(v, f, Dim::Tex1D, d.Texture1D.MipSlice, 1, 0, 1); break;
	case D3D11_RTV_DIMENSION_TEXTURE1DARRAY:
		good = good && k == D3D11_RESOURCE_DIMENSION_TEXTURE1D && TextureView(v, f, Dim::Tex1DArray, d.Texture1DArray.MipSlice, 1, d.Texture1DArray.FirstArraySlice, d.Texture1DArray.ArraySize);
		break;
	case D3D11_RTV_DIMENSION_TEXTURE2D: good = good && k == D3D11_RESOURCE_DIMENSION_TEXTURE2D && TextureView(v, f, t->samples > 1 ? Dim::Tex2DMS : Dim::Tex2D, d.Texture2D.MipSlice, 1, 0, 1); break;
	case D3D11_RTV_DIMENSION_TEXTURE2DARRAY:
		good = good && k == D3D11_RESOURCE_DIMENSION_TEXTURE2D && t->samples == 1 && TextureView(v, f, Dim::Tex2DArray, d.Texture2DArray.MipSlice, 1, d.Texture2DArray.FirstArraySlice, d.Texture2DArray.ArraySize);
		break;
	case D3D11_RTV_DIMENSION_TEXTURE2DMS: good = good && k == D3D11_RESOURCE_DIMENSION_TEXTURE2D && TextureView(v, f, t->samples > 1 ? Dim::Tex2DMS : Dim::Tex2D, 0, 1, 0, 1); break;
	case D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY:
		good = good && k == D3D11_RESOURCE_DIMENSION_TEXTURE2D && TextureView(v, f, t->samples > 1 ? Dim::Tex2DMSArray : Dim::Tex2DArray, 0, 1, d.Texture2DMSArray.FirstArraySlice, d.Texture2DMSArray.ArraySize);
		break;
	case D3D11_RTV_DIMENSION_TEXTURE3D: good = good && k == D3D11_RESOURCE_DIMENSION_TEXTURE3D && TextureView(v, f, Dim::Tex3D, d.Texture3D.MipSlice, 1, d.Texture3D.FirstWSlice, d.Texture3D.WSize); break;
	default: good = false; break;
	}
	const HRESULT hr = Finish(this, v, good);
	if (hr == S_OK && out)
		*out = v;
	else
		v->Release();
	return hr == S_OK && !out ? S_FALSE : hr;
}

HRESULT Device11::CreateRenderTargetView(ID3D11Resource *r, const D3D11_RENDER_TARGET_VIEW_DESC *d, ID3D11RenderTargetView **out)
{
	D3D11_RENDER_TARGET_VIEW_DESC1 e = {};
	if (d)
		memcpy(&e, d, sizeof *d);
	ID3D11RenderTargetView1 *v = nullptr;
	const HRESULT hr = CreateRenderTargetView1(r, d ? &e : nullptr, out ? &v : nullptr);
	if (out)
		*out = v;
	return hr;
}

HRESULT Device11::CreateDepthStencilView(ID3D11Resource *front, const D3D11_DEPTH_STENCIL_VIEW_DESC *given, ID3D11DepthStencilView **out)
{
	if (out)
		*out = nullptr;
	Resource *r = CoreOf(front);
	if (!r || !(r->bind & D3D11_BIND_DEPTH_STENCIL) || r->type == D3D11_RESOURCE_DIMENSION_BUFFER)
		return E_INVALIDARG;
	Texture *t = static_cast<Texture *>(r);
	const bool line = r->type == D3D11_RESOURCE_DIMENSION_TEXTURE1D, many = t->samples > 1;
	D3D11_DEPTH_STENCIL_VIEW_DESC d = {};
	if (given) {
		d = *given;
	} else if (line) {
		d.ViewDimension = t->layers > 1 ? D3D11_DSV_DIMENSION_TEXTURE1DARRAY : D3D11_DSV_DIMENSION_TEXTURE1D;
		d.Texture1DArray.ArraySize = t->layers > 1 ? t->layers : 0;
	} else if (many) {
		d.ViewDimension = t->layers > 1 ? D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY : D3D11_DSV_DIMENSION_TEXTURE2DMS;
		d.Texture2DMSArray.ArraySize = t->layers > 1 ? t->layers : 0;
	} else {
		d.ViewDimension = t->layers > 1 ? D3D11_DSV_DIMENSION_TEXTURE2DARRAY : D3D11_DSV_DIMENSION_TEXTURE2D;
		d.Texture2DArray.ArraySize = t->layers > 1 ? t->layers : 0;
	}
	if (d.Format == DXGI_FORMAT_UNKNOWN)
		d.Format = (DXGI_FORMAT)t->declared;
	const Format *f = FindFormat(d.Format);
	Dsv11 *v = new Dsv11(this, r, View::Target, front, d);
	v->flags = d.Flags;
	bool good = f && f->support & D3D11_FORMAT_SUPPORT_DEPTH_STENCIL;
	switch (d.ViewDimension) {
	case D3D11_DSV_DIMENSION_TEXTURE1D: good = good && line && TextureView(v, f, Dim::Tex1D, d.Texture1D.MipSlice, 1, 0, 1); break;
	case D3D11_DSV_DIMENSION_TEXTURE1DARRAY: good = good && line && TextureView(v, f, Dim::Tex1DArray, d.Texture1DArray.MipSlice, 1, d.Texture1DArray.FirstArraySlice, d.Texture1DArray.ArraySize); break;
	case D3D11_DSV_DIMENSION_TEXTURE2D: good = good && !line && TextureView(v, f, many ? Dim::Tex2DMS : Dim::Tex2D, d.Texture2D.MipSlice, 1, 0, 1); break;
	case D3D11_DSV_DIMENSION_TEXTURE2DARRAY: good = good && !line && !many && TextureView(v, f, Dim::Tex2DArray, d.Texture2DArray.MipSlice, 1, d.Texture2DArray.FirstArraySlice, d.Texture2DArray.ArraySize); break;
	case D3D11_DSV_DIMENSION_TEXTURE2DMS: good = good && !line && TextureView(v, f, many ? Dim::Tex2DMS : Dim::Tex2D, 0, 1, 0, 1); break;
	case D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY:
		good = good && !line && TextureView(v, f, many ? Dim::Tex2DMSArray : Dim::Tex2DArray, 0, 1, d.Texture2DMSArray.FirstArraySlice, d.Texture2DMSArray.ArraySize);
		break;
	default: good = false; break;
	}
	const HRESULT hr = Finish(this, v, good);
	if (hr == S_OK && out)
		*out = v;
	else
		v->Release();
	return hr == S_OK && !out ? S_FALSE : hr;
}

HRESULT Device11::CreateUnorderedAccessView1(ID3D11Resource *front, const D3D11_UNORDERED_ACCESS_VIEW_DESC1 *given, ID3D11UnorderedAccessView1 **out)
{
	if (out)
		*out = nullptr;
	Resource *r = CoreOf(front);
	if (!r || !(r->bind & D3D11_BIND_UNORDERED_ACCESS))
		return E_INVALIDARG;
	const bool buffer = r->type == D3D11_RESOURCE_DIMENSION_BUFFER;
	Buffer *b = buffer ? static_cast<Buffer *>(r) : nullptr;
	Texture *t = buffer ? nullptr : static_cast<Texture *>(r);
	D3D11_UNORDERED_ACCESS_VIEW_DESC1 d = {};
	if (given) {
		d = *given;
	} else if (buffer) {
		if (!b->stride)
			return E_INVALIDARG;
		d.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
		d.Buffer.NumElements = b->size / b->stride;
	} else if (r->type == D3D11_RESOURCE_DIMENSION_TEXTURE3D) {
		d.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
		d.Texture3D.WSize = t->depth;
	} else if (r->type == D3D11_RESOURCE_DIMENSION_TEXTURE1D) {
		d.ViewDimension = t->layers > 1 ? D3D11_UAV_DIMENSION_TEXTURE1DARRAY : D3D11_UAV_DIMENSION_TEXTURE1D;
		d.Texture1DArray.ArraySize = t->layers > 1 ? t->layers : 0;
	} else {
		d.ViewDimension = t->layers > 1 ? D3D11_UAV_DIMENSION_TEXTURE2DARRAY : D3D11_UAV_DIMENSION_TEXTURE2D;
		d.Texture2DArray.ArraySize = t->layers > 1 ? t->layers : 0;
	}
	if (d.Format == DXGI_FORMAT_UNKNOWN && !buffer)
		d.Format = (DXGI_FORMAT)t->declared;
	const Format *f = FindFormat(d.Format);
	Uav11 *v = new Uav11(this, r, View::Write, front, d);
	bool good = false;
	const bool typed = f && f->support & D3D11_FORMAT_SUPPORT_TYPED_UNORDERED_ACCESS_VIEW;
	switch (d.ViewDimension) {
	case D3D11_UAV_DIMENSION_BUFFER: {
		const bool raw = d.Buffer.Flags & D3D11_BUFFER_UAV_FLAG_RAW;
		good = buffer && (!raw || r->misc & D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS) && (raw || !f || typed) && BufferView(v, f, d.Buffer.FirstElement, d.Buffer.NumElements, raw, caps);
		v->counted = d.Buffer.Flags & (D3D11_BUFFER_UAV_FLAG_APPEND | D3D11_BUFFER_UAV_FLAG_COUNTER);
		if (v->counted && (f || !b->stride))
			good = false;
		break;
	}
	case D3D11_UAV_DIMENSION_TEXTURE1D: good = typed && r->type == D3D11_RESOURCE_DIMENSION_TEXTURE1D && TextureView(v, f, Dim::Tex1D, d.Texture1D.MipSlice, 1, 0, 1); break;
	case D3D11_UAV_DIMENSION_TEXTURE1DARRAY:
		good = typed && r->type == D3D11_RESOURCE_DIMENSION_TEXTURE1D && TextureView(v, f, Dim::Tex1DArray, d.Texture1DArray.MipSlice, 1, d.Texture1DArray.FirstArraySlice, d.Texture1DArray.ArraySize);
		break;
	case D3D11_UAV_DIMENSION_TEXTURE2D: good = typed && r->type == D3D11_RESOURCE_DIMENSION_TEXTURE2D && t->samples == 1 && TextureView(v, f, Dim::Tex2D, d.Texture2D.MipSlice, 1, 0, 1); break;
	case D3D11_UAV_DIMENSION_TEXTURE2DARRAY:
		good = typed && r->type == D3D11_RESOURCE_DIMENSION_TEXTURE2D && t->samples == 1 && TextureView(v, f, Dim::Tex2DArray, d.Texture2DArray.MipSlice, 1, d.Texture2DArray.FirstArraySlice, d.Texture2DArray.ArraySize);
		break;
	case D3D11_UAV_DIMENSION_TEXTURE3D: good = typed && r->type == D3D11_RESOURCE_DIMENSION_TEXTURE3D && TextureView(v, f, Dim::Tex3D, d.Texture3D.MipSlice, 1, d.Texture3D.FirstWSlice, d.Texture3D.WSize); break;
	default: break;
	}
	const HRESULT hr = Finish(this, v, good);
	if (hr == S_OK && out)
		*out = v;
	else
		v->Release();
	return hr == S_OK && !out ? S_FALSE : hr;
}

HRESULT Device11::CreateUnorderedAccessView(ID3D11Resource *r, const D3D11_UNORDERED_ACCESS_VIEW_DESC *d, ID3D11UnorderedAccessView **out)
{
	D3D11_UNORDERED_ACCESS_VIEW_DESC1 e = {};
	if (d)
		memcpy(&e, d, sizeof *d);
	ID3D11UnorderedAccessView1 *v = nullptr;
	const HRESULT hr = CreateUnorderedAccessView1(r, d ? &e : nullptr, out ? &v : nullptr);
	if (out)
		*out = v;
	return hr;
}

void Srv11::GetDesc(D3D11_SHADER_RESOURCE_VIEW_DESC *out) { memcpy(out, &desc, sizeof *out); }
void Rtv11::GetDesc(D3D11_RENDER_TARGET_VIEW_DESC *out) { memcpy(out, &desc, sizeof *out); }
void Uav11::GetDesc(D3D11_UNORDERED_ACCESS_VIEW_DESC *out) { memcpy(out, &desc, sizeof *out); }

// ---- states ---------------------------------------------------------------------------------------

// the object for a description: the one there is, or a new one without its OpenGL side
template<class T, class M, class D> T *Device11::State(M &all, const D &d, bool *made)
{
	std::lock_guard<std::mutex> hold(states);
	*made = false;
	auto i = all.find(d);
	if (i != all.end() && i->second->Alive()) {
		i->second->Ref();
		i->second->Drop();
		return i->second;
	}
	T *s = new T(this);
	s->desc = d;
	all[d] = s;
	*made = true;
	return s;
}
template<class T, class M> static void Forget(std::mutex &lock, M &all, T *s)
{
	std::lock_guard<std::mutex> hold(lock);
	auto i = all.find(s->desc);
	if (i != all.end() && i->second == s)
		all.erase(i);
}
void Sampler11::Gone()
{
	Forget(Front(device)->states, Front(device)->samplers, this);
	Child11::Gone();
}
void Blend11::Gone()
{
	Forget(Front(device)->states, Front(device)->blends, this);
	Child11::Gone();
}
void Depth11::Gone()
{
	Forget(Front(device)->states, Front(device)->depths, this);
	Child11::Gone();
}
void Raster11::Gone()
{
	Forget(Front(device)->states, Front(device)->rasters, this);
	Child11::Gone();
}

HRESULT Device11::CreateSamplerState(const D3D11_SAMPLER_DESC *d, ID3D11SamplerState **out)
{
	if (out)
		*out = nullptr;
	if (!d || (unsigned)d->AddressU - 1 > 4 || (unsigned)d->AddressV - 1 > 4 || (unsigned)d->AddressW - 1 > 4 || d->MinLOD != d->MinLOD || d->MaxLOD != d->MaxLOD || d->MinLOD > d->MaxLOD)
		return E_INVALIDARG;
	const bool compare = ((unsigned)d->Filter >> 7 & 3) == 1;
	if ((compare && (unsigned)d->ComparisonFunc - 1 > 7) || (((unsigned)d->Filter & 0x40) && (d->MaxAnisotropy < 1 || d->MaxAnisotropy > 16)))
		return E_INVALIDARG;
	if (!out)
		return S_FALSE;
	bool made;
	Sampler11 *s = State<Sampler11>(samplers, *d, &made);
	Sampler *core = s;
	if (made)
		Make([core](Gpu &g) { g.MakeSampler(core); });
	*out = s;
	return S_OK;
}

HRESULT Device11::CreateBlendState1(const D3D11_BLEND_DESC1 *d, ID3D11BlendState1 **out)
{
	if (out)
		*out = nullptr;
	if (!d)
		return E_INVALIDARG;
	D3D11_BLEND_DESC1 e;
	memset(&e, 0, sizeof e);
	e.AlphaToCoverageEnable = !!d->AlphaToCoverageEnable;
	e.IndependentBlendEnable = !!d->IndependentBlendEnable;
	bool dual = false;
	auto color = [](D3D11_BLEND b) { return (unsigned)b >= 1 && (unsigned)b <= 19 && b != 12 && b != 13; };
	auto alpha = [&](D3D11_BLEND b) { return color(b) && b != D3D11_BLEND_SRC_COLOR && b != D3D11_BLEND_INV_SRC_COLOR && b != D3D11_BLEND_DEST_COLOR && b != D3D11_BLEND_INV_DEST_COLOR && b != D3D11_BLEND_SRC1_COLOR && b != D3D11_BLEND_INV_SRC1_COLOR; };
	for (int i = 0; i < 8; i++) {
		const D3D11_RENDER_TARGET_BLEND_DESC1 &r = d->RenderTarget[e.IndependentBlendEnable ? i : 0];
		D3D11_RENDER_TARGET_BLEND_DESC1 &t = e.RenderTarget[i];
		t.BlendEnable = !!r.BlendEnable;
		t.LogicOpEnable = !!r.LogicOpEnable;
		t.SrcBlend = r.BlendEnable ? r.SrcBlend : D3D11_BLEND_ONE;
		t.DestBlend = r.BlendEnable ? r.DestBlend : D3D11_BLEND_ZERO;
		t.BlendOp = r.BlendEnable ? r.BlendOp : D3D11_BLEND_OP_ADD;
		t.SrcBlendAlpha = r.BlendEnable ? r.SrcBlendAlpha : D3D11_BLEND_ONE;
		t.DestBlendAlpha = r.BlendEnable ? r.DestBlendAlpha : D3D11_BLEND_ZERO;
		t.BlendOpAlpha = r.BlendEnable ? r.BlendOpAlpha : D3D11_BLEND_OP_ADD;
		t.LogicOp = r.LogicOpEnable ? r.LogicOp : D3D11_LOGIC_OP_NOOP;
		t.RenderTargetWriteMask = r.RenderTargetWriteMask;
		if (r.RenderTargetWriteMask > 15 || !color(t.SrcBlend) || !color(t.DestBlend) || !alpha(t.SrcBlendAlpha) || !alpha(t.DestBlendAlpha) || (unsigned)t.BlendOp - 1 > 4 || (unsigned)t.BlendOpAlpha - 1 > 4 ||
			(unsigned)t.LogicOp > 15 || (t.LogicOpEnable && (t.BlendEnable || e.IndependentBlendEnable)))
			return E_INVALIDARG;
	}
	for (const D3D11_BLEND b : { e.RenderTarget[0].SrcBlend, e.RenderTarget[0].DestBlend, e.RenderTarget[0].SrcBlendAlpha, e.RenderTarget[0].DestBlendAlpha })
		dual |= (unsigned)b >= D3D11_BLEND_SRC1_COLOR;
	if (!out)
		return S_FALSE;
	bool made;
	Blend11 *s = State<Blend11>(blends, e, &made);
	if (made)
		s->dual = dual;
	*out = s;
	return S_OK;
}

HRESULT Device11::CreateBlendState(const D3D11_BLEND_DESC *d, ID3D11BlendState **out)
{
	if (!d)
		return E_INVALIDARG;
	D3D11_BLEND_DESC1 e = {};
	e.AlphaToCoverageEnable = d->AlphaToCoverageEnable;
	e.IndependentBlendEnable = d->IndependentBlendEnable;
	for (int i = 0; i < 8; i++) {
		const D3D11_RENDER_TARGET_BLEND_DESC &r = d->RenderTarget[i];
		e.RenderTarget[i] = { r.BlendEnable, FALSE, r.SrcBlend, r.DestBlend, r.BlendOp, r.SrcBlendAlpha, r.DestBlendAlpha, r.BlendOpAlpha, D3D11_LOGIC_OP_NOOP, r.RenderTargetWriteMask };
	}
	ID3D11BlendState1 *s = nullptr;
	const HRESULT hr = CreateBlendState1(&e, out ? &s : nullptr);
	if (out)
		*out = s;
	return hr;
}

void Blend11::GetDesc(D3D11_BLEND_DESC *out)
{
	out->AlphaToCoverageEnable = desc.AlphaToCoverageEnable;
	out->IndependentBlendEnable = desc.IndependentBlendEnable;
	for (int i = 0; i < 8; i++) {
		const D3D11_RENDER_TARGET_BLEND_DESC1 &r = desc.RenderTarget[i];
		out->RenderTarget[i] = { r.BlendEnable, r.SrcBlend, r.DestBlend, r.BlendOp, r.SrcBlendAlpha, r.DestBlendAlpha, r.BlendOpAlpha, r.RenderTargetWriteMask };
	}
}

HRESULT Device11::CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC *d, ID3D11DepthStencilState **out)
{
	if (out)
		*out = nullptr;
	if (!d)
		return E_INVALIDARG;
	static const D3D11_DEPTH_STENCILOP_DESC keep = { D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_ALWAYS };
	D3D11_DEPTH_STENCIL_DESC e;
	memset(&e, 0, sizeof e);
	e.DepthEnable = !!d->DepthEnable;
	e.DepthWriteMask = d->DepthEnable ? d->DepthWriteMask : D3D11_DEPTH_WRITE_MASK_ALL;
	e.DepthFunc = d->DepthEnable ? d->DepthFunc : D3D11_COMPARISON_LESS;
	e.StencilEnable = !!d->StencilEnable;
	e.StencilReadMask = d->StencilEnable ? d->StencilReadMask : 255;
	e.StencilWriteMask = d->StencilEnable ? d->StencilWriteMask : 255;
	e.FrontFace = d->StencilEnable ? d->FrontFace : keep;
	e.BackFace = d->StencilEnable ? d->BackFace : keep;
	auto op = [](const D3D11_DEPTH_STENCILOP_DESC &o) { return (unsigned)o.StencilFailOp - 1 <= 7 && (unsigned)o.StencilDepthFailOp - 1 <= 7 && (unsigned)o.StencilPassOp - 1 <= 7 && (unsigned)o.StencilFunc - 1 <= 7; };
	if ((unsigned)e.DepthWriteMask > 1 || (unsigned)e.DepthFunc - 1 > 7 || !op(e.FrontFace) || !op(e.BackFace))
		return E_INVALIDARG;
	if (!out)
		return S_FALSE;
	bool made;
	*out = State<Depth11>(depths, e, &made);
	return S_OK;
}

HRESULT Device11::CreateRasterizerState2(const D3D11_RASTERIZER_DESC2 *d, ID3D11RasterizerState2 **out)
{
	if (out)
		*out = nullptr;
	if (!d || (d->FillMode != D3D11_FILL_SOLID && d->FillMode != D3D11_FILL_WIREFRAME) || (unsigned)d->CullMode - 1 > 2 || d->ForcedSampleCount || d->ConservativeRaster)
		return E_INVALIDARG;
	D3D11_RASTERIZER_DESC2 e = *d;
	e.FrontCounterClockwise = !!e.FrontCounterClockwise;
	e.DepthClipEnable = !!e.DepthClipEnable;
	e.ScissorEnable = !!e.ScissorEnable;
	e.MultisampleEnable = !!e.MultisampleEnable;
	e.AntialiasedLineEnable = !!e.AntialiasedLineEnable;
	if (!out)
		return S_FALSE;
	bool made;
	*out = State<Raster11>(rasters, e, &made);
	return S_OK;
}

HRESULT Device11::CreateRasterizerState1(const D3D11_RASTERIZER_DESC1 *d, ID3D11RasterizerState1 **out)
{
	if (!d)
		return E_INVALIDARG;
	D3D11_RASTERIZER_DESC2 e = {};
	memcpy(&e, d, sizeof *d);
	ID3D11RasterizerState2 *s = nullptr;
	const HRESULT hr = CreateRasterizerState2(&e, out ? &s : nullptr);
	if (out)
		*out = s;
	return hr;
}

HRESULT Device11::CreateRasterizerState(const D3D11_RASTERIZER_DESC *d, ID3D11RasterizerState **out)
{
	if (!d)
		return E_INVALIDARG;
	D3D11_RASTERIZER_DESC2 e = {};
	memcpy(&e, d, sizeof *d);
	ID3D11RasterizerState2 *s = nullptr;
	const HRESULT hr = CreateRasterizerState2(&e, out ? &s : nullptr);
	if (out)
		*out = s;
	return hr;
}

// ---- vertices ----------------------------------------------------------------------------------------

HRESULT Device11::CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC *d, UINT n, const void *code, SIZE_T size, ID3D11InputLayout **out)
{
	if (out)
		*out = nullptr;
	std::vector<SigElement> inputs;
	if ((n && !d) || n > 32 || !code || !ParseSignature(code, size, "ISGN", &inputs))
		return E_INVALIDARG;
	std::vector<Element> elements;
	uint32_t next[MAX_VBS] = {}, given = 0;
	for (UINT i = 0; i < n; i++) {
		const D3D11_INPUT_ELEMENT_DESC &e = d[i];
		const Format *f = FindFormat(e.Format);
		if (!e.SemanticName || !f || !(f->support & D3D11_FORMAT_SUPPORT_IA_VERTEX_BUFFER) || e.InputSlot >= MAX_VBS)
			return E_INVALIDARG;
		const uint32_t align = f->bytes < 4 ? f->bytes : 4;
		const uint32_t offset = e.AlignedByteOffset == D3D11_APPEND_ALIGNED_ELEMENT ? (next[e.InputSlot] + align - 1) & ~(align - 1) : e.AlignedByteOffset;
		if (offset % align)
			return E_INVALIDARG;
		next[e.InputSlot] = offset + f->bytes;
		for (const SigElement &s : inputs)
			if (s.reg < 32 && s.index == e.SemanticIndex && !strcasecmp(s.name.c_str(), e.SemanticName)) {
				elements.push_back({ (uint8_t)s.reg, (uint8_t)e.InputSlot, e.InputSlotClass == D3D11_INPUT_PER_INSTANCE_DATA, (uint16_t)offset, e.InstanceDataStepRate, f });
				given |= 1u << s.reg;
			}
	}
	for (const SigElement &s : inputs)	// everything the shader reads must come from somewhere; the card makes the system's values
		if (s.reg < 32 && !s.sysval && !(given >> s.reg & 1))
			return E_INVALIDARG;
	if (!out)
		return S_FALSE;
	Layout11 *l = new Layout11(this);
	uint32_t used = 0;
	for (const Element &e : elements) {
		l->registers |= 1u << e.reg;
		l->types[e.reg] = e.format->num == Num::Uint ? 'u' : e.format->num == Num::Sint ? 'i' : 'f';
		if (!(l->slots >> e.slot & 1)) {
			l->slots |= 1u << e.slot;
			l->binding[e.slot] = (uint8_t)used++;
		}
	}
	l->elements.swap(elements);
	Layout *core = l;
	Make([core](Gpu &g) { g.MakeLayout(core); });
	*out = l;
	return S_OK;
}

// ---- shaders --------------------------------------------------------------------------------------------

template<class T, class I> HRESULT Device11::MakeShader(Stage stage, const void *code, SIZE_T size, std::unique_ptr<StreamOut> so, uint32_t rasterized, I **out)
{
	if (out)
		*out = nullptr;
	if (!code)
		return E_INVALIDARG;
	std::string why;
	Code *c = compiler.Find(stage, code, size, std::move(so), rasterized, &why);
	if (!c) {
		if (verbose)
			Log("no shader made: %s", why.c_str());
		return E_INVALIDARG;
	}
	T *s = new T(this, c);
	if (!out) {
		s->Release();
		return S_FALSE;
	}
	*out = s;
	return S_OK;
}

HRESULT Device11::CreateVertexShader(const void *c, SIZE_T n, ID3D11ClassLinkage *, ID3D11VertexShader **out) { return MakeShader<VertexShader11>(Stage::Vertex, c, n, nullptr, 0, out); }
HRESULT Device11::CreateGeometryShader(const void *c, SIZE_T n, ID3D11ClassLinkage *, ID3D11GeometryShader **out) { return MakeShader<GeometryShader11>(Stage::Geometry, c, n, nullptr, 0, out); }
HRESULT Device11::CreatePixelShader(const void *c, SIZE_T n, ID3D11ClassLinkage *, ID3D11PixelShader **out) { return MakeShader<PixelShader11>(Stage::Pixel, c, n, nullptr, 0, out); }
HRESULT Device11::CreateHullShader(const void *c, SIZE_T n, ID3D11ClassLinkage *, ID3D11HullShader **out) { return MakeShader<HullShader11>(Stage::Hull, c, n, nullptr, 0, out); }
HRESULT Device11::CreateDomainShader(const void *c, SIZE_T n, ID3D11ClassLinkage *, ID3D11DomainShader **out) { return MakeShader<DomainShader11>(Stage::Domain, c, n, nullptr, 0, out); }
HRESULT Device11::CreateComputeShader(const void *c, SIZE_T n, ID3D11ClassLinkage *, ID3D11ComputeShader **out) { return MakeShader<ComputeShader11>(Stage::Compute, c, n, nullptr, 0, out); }

HRESULT Device11::CreateGeometryShaderWithStreamOutput(const void *code, SIZE_T size, const D3D11_SO_DECLARATION_ENTRY *d, UINT n, const UINT *strides, UINT nstrides, UINT rasterized, ID3D11ClassLinkage *, ID3D11GeometryShader **out)
{
	if (out)
		*out = nullptr;
	std::vector<SigElement> outputs;
	if (!code || (n && !d) || nstrides > MAX_SO || !ParseSignature(code, size, "OSGN", &outputs))
		return E_INVALIDARG;
	std::unique_ptr<StreamOut> so(new StreamOut);
	uint32_t at[MAX_SO] = {};
	for (UINT i = 0; i < n; i++) {
		const D3D11_SO_DECLARATION_ENTRY &e = d[i];
		if (e.OutputSlot >= MAX_SO || e.Stream > 3 || !e.ComponentCount || (e.SemanticName && (e.StartComponent > 3 || e.StartComponent + e.ComponentCount > 4)))
			return E_INVALIDARG;
		StreamOutElement s = { (uint8_t)e.Stream, 255, e.StartComponent, e.ComponentCount, e.OutputSlot, (uint16_t)at[e.OutputSlot] };
		at[e.OutputSlot] += e.ComponentCount * 4u;
		if (!e.SemanticName)
			continue;	// a gap
		for (const SigElement &o : outputs)
			if (o.stream == e.Stream && o.index == e.SemanticIndex && !strcasecmp(o.name.c_str(), e.SemanticName)) {
				s.reg = (uint8_t)o.reg;
				s.component = (uint8_t)(e.StartComponent + __builtin_ctz(o.mask ? o.mask : 1));	// counted from the element's own first component
			}
		if (s.reg == 255)
			return E_INVALIDARG;
		so->elements.push_back(s);
	}
	for (UINT i = 0; i < MAX_SO; i++) {
		so->stride[i] = (uint16_t)(i < nstrides && strides && strides[i] ? strides[i] : at[i]);
		if (so->stride[i] < at[i])
			return E_INVALIDARG;
	}
	if (!n)
		so.reset();
	return MakeShader<GeometryShader11>(Stage::Geometry, code, size, std::move(so), rasterized, out);
}

HRESULT Device11::CreateClassLinkage(ID3D11ClassLinkage **out)
{
	*out = new Linkage11(this);
	return S_OK;
}

// ---- queries ----------------------------------------------------------------------------------------------

bool Device11::Describe(Query *q, const D3D11_QUERY_DESC1 &d)
{
	q->desc = d;
	const int k = (int)d.Query;
	switch (d.Query) {
	case D3D11_QUERY_EVENT: q->size = sizeof(BOOL); break;
	case D3D11_QUERY_OCCLUSION: q->size = sizeof(UINT64); q->to = 1; break;
	case D3D11_QUERY_OCCLUSION_PREDICATE: q->size = sizeof(BOOL); q->to = 1; break;
	case D3D11_QUERY_TIMESTAMP: q->size = sizeof(UINT64); q->from = TIMESTAMPS; q->to = TIMESTAMPS + 1; break;
	case D3D11_QUERY_TIMESTAMP_DISJOINT: q->size = sizeof(D3D11_QUERY_DATA_TIMESTAMP_DISJOINT); break;
	case D3D11_QUERY_PIPELINE_STATISTICS: q->size = sizeof(D3D11_QUERY_DATA_PIPELINE_STATISTICS); q->from = 1; q->to = 12; break;
	default: {
		if (k < D3D11_QUERY_SO_STATISTICS || k > D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM3)
			return false;
		const uint32_t stream = k < D3D11_QUERY_SO_STATISTICS_STREAM0 ? 0 : (uint32_t)(k - D3D11_QUERY_SO_STATISTICS_STREAM0) / 2;
		q->size = k % 2 == 0 ? sizeof(D3D11_QUERY_DATA_SO_STATISTICS) : sizeof(BOOL);
		q->from = 12 + stream * 2;
		q->to = q->from + 2;
		break;
	}
	}
	return q->desc.Query != D3D11_QUERY_PIPELINE_STATISTICS || caps.statistics;
}

HRESULT Device11::CreateQuery1(const D3D11_QUERY_DESC1 *d, ID3D11Query1 **out)
{
	if (out)
		*out = nullptr;
	if (!d)
		return E_INVALIDARG;
	Query11 *q = new Query11(this);
	const bool good = Describe(q, *d);
	if (good && out) {
		*out = q;
		return S_OK;
	}
	q->Release();
	return good ? S_FALSE : E_INVALIDARG;
}

HRESULT Device11::CreateQuery(const D3D11_QUERY_DESC *d, ID3D11Query **out)
{
	if (!d)
		return E_INVALIDARG;
	const D3D11_QUERY_DESC1 e = { d->Query, d->MiscFlags, D3D11_CONTEXT_TYPE_ALL };
	ID3D11Query1 *q = nullptr;
	const HRESULT hr = CreateQuery1(&e, out ? &q : nullptr);
	if (out)
		*out = q;
	return hr;
}

HRESULT Device11::CreatePredicate(const D3D11_QUERY_DESC *d, ID3D11Predicate **out)
{
	if (out)
		*out = nullptr;
	if (!d || (d->Query != D3D11_QUERY_OCCLUSION_PREDICATE && d->Query != D3D11_QUERY_SO_OVERFLOW_PREDICATE && (d->Query < D3D11_QUERY_SO_OVERFLOW_PREDICATE_STREAM0 || d->Query % 2 == 0)))
		return E_INVALIDARG;
	if (!out)
		return S_FALSE;
	Predicate11 *q = new Predicate11(this);
	Describe(q, { d->Query, d->MiscFlags, D3D11_CONTEXT_TYPE_ALL });
	*out = q;
	return S_OK;
}

HRESULT Device11::CreateCounter(const D3D11_COUNTER_DESC *, ID3D11Counter **out)
{
	if (out)
		*out = nullptr;
	return DXGI_ERROR_UNSUPPORTED;
}

void Device11::CheckCounterInfo(D3D11_COUNTER_INFO *out)
{
	*out = { (D3D11_COUNTER)0, 0, 0 };
}

// ---- what the device can do ---------------------------------------------------------------------------------

HRESULT Device11::CheckFormatSupport(DXGI_FORMAT id, UINT *out)
{
	if (!out)
		return E_INVALIDARG;
	const Format *f = FindFormat(id);
	*out = f ? f->support : 0;
	return *out ? S_OK : E_FAIL;
}

HRESULT Device11::CheckMultisampleQualityLevels(DXGI_FORMAT id, UINT samples, UINT *out)
{
	if (!out)
		return E_INVALIDARG;
	*out = 0;
	if (!samples || samples > 32)
		return samples ? S_OK : E_FAIL;
	const Format *f = FindFormat(id);
	if (!f)
		return id == DXGI_FORMAT_UNKNOWN ? E_FAIL : S_OK;
	*out = Samples(f, samples, caps);
	return S_OK;
}

HRESULT Device11::CheckFeatureSupport(D3D11_FEATURE what, void *out, UINT size)
{
	auto answer = [&](const auto &a) -> HRESULT {
		if (size != sizeof a || !out)
			return E_INVALIDARG;
		memcpy(out, &a, sizeof a);
		return S_OK;
	};
	switch (what) {
	case D3D11_FEATURE_THREADING: return answer(D3D11_FEATURE_DATA_THREADING{ TRUE, TRUE });
	case D3D11_FEATURE_DOUBLES: return answer(D3D11_FEATURE_DATA_DOUBLES{ TRUE });
	case D3D11_FEATURE_FORMAT_SUPPORT: case D3D11_FEATURE_FORMAT_SUPPORT2: {
		D3D11_FEATURE_DATA_FORMAT_SUPPORT d;
		if (size != sizeof d || !out)
			return E_INVALIDARG;
		memcpy(&d, out, sizeof d);
		const Format *f = FindFormat(d.InFormat);
		d.OutFormatSupport = f ? what == D3D11_FEATURE_FORMAT_SUPPORT ? f->support : f->support2 : 0;
		memcpy(out, &d, sizeof d);
		return f ? S_OK : E_FAIL;
	}
	case D3D11_FEATURE_D3D10_X_HARDWARE_OPTIONS: return answer(D3D11_FEATURE_DATA_D3D10_X_HARDWARE_OPTIONS{ TRUE });
	case D3D11_FEATURE_D3D11_OPTIONS: {
		D3D11_FEATURE_DATA_D3D11_OPTIONS o = {};
		o.OutputMergerLogicOp = TRUE;
		o.DiscardAPIsSeenByDriver = TRUE;
		o.FlagsForUpdateAndCopySeenByDriver = TRUE;
		o.ClearView = TRUE;
		o.CopyWithOverlap = TRUE;
		o.ConstantBufferPartialUpdate = TRUE;
		o.ConstantBufferOffsetting = caps.uniformalign <= 256;
		o.MapNoOverwriteOnDynamicConstantBuffer = TRUE;
		o.MapNoOverwriteOnDynamicBufferSRV = TRUE;
		o.ExtendedDoublesShaderInstructions = TRUE;
		return answer(o);
	}
	case D3D11_FEATURE_ARCHITECTURE_INFO: return answer(D3D11_FEATURE_DATA_ARCHITECTURE_INFO{ FALSE });
	case D3D11_FEATURE_D3D9_OPTIONS: return answer(D3D11_FEATURE_DATA_D3D9_OPTIONS{ TRUE });
	case D3D11_FEATURE_SHADER_MIN_PRECISION_SUPPORT: return answer(D3D11_FEATURE_DATA_SHADER_MIN_PRECISION_SUPPORT{ 0, 0 });
	case D3D11_FEATURE_D3D9_SHADOW_SUPPORT: return answer(D3D11_FEATURE_DATA_D3D9_SHADOW_SUPPORT{ TRUE });
	case D3D11_FEATURE_D3D11_OPTIONS1: return answer(D3D11_FEATURE_DATA_D3D11_OPTIONS1{ D3D11_TILED_RESOURCES_NOT_SUPPORTED, FALSE, TRUE, FALSE });
	case D3D11_FEATURE_D3D9_SIMPLE_INSTANCING_SUPPORT: return answer(D3D11_FEATURE_DATA_D3D9_SIMPLE_INSTANCING_SUPPORT{ TRUE });
	case D3D11_FEATURE_MARKER_SUPPORT: return answer(D3D11_FEATURE_DATA_MARKER_SUPPORT{ FALSE });
	case D3D11_FEATURE_D3D9_OPTIONS1: return answer(D3D11_FEATURE_DATA_D3D9_OPTIONS1{ TRUE, TRUE, TRUE, TRUE });
	case D3D11_FEATURE_D3D11_OPTIONS2: {
		D3D11_FEATURE_DATA_D3D11_OPTIONS2 o = {};
		o.PSSpecifiedStencilRefSupported = caps.stencilexport;
		return answer(o);
	}
	case D3D11_FEATURE_D3D11_OPTIONS3: return answer(D3D11_FEATURE_DATA_D3D11_OPTIONS3{ caps.viewportlayer });
	case D3D11_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT: return answer(D3D11_FEATURE_DATA_GPU_VIRTUAL_ADDRESS_SUPPORT{ 32, 40 });
	case D3D11_FEATURE_SHADER_CACHE: return answer(D3D11_FEATURE_DATA_SHADER_CACHE{ 0 });
	default: return E_INVALIDARG;
	}
}

// ---- contexts ------------------------------------------------------------------------------------------------

void Device11::GetImmediateContext(ID3D11DeviceContext **out) { immediate->AddRef(); *out = immediate; }
void Device11::GetImmediateContext1(ID3D11DeviceContext1 **out) { immediate->AddRef(); *out = immediate; }
void Device11::GetImmediateContext2(ID3D11DeviceContext2 **out) { immediate->AddRef(); *out = immediate; }
void Device11::GetImmediateContext3(ID3D11DeviceContext3 **out) { immediate->AddRef(); *out = immediate; }

HRESULT Device11::CreateDeferredContext3(UINT f, ID3D11DeviceContext3 **out)
{
	if (flags & D3D11_CREATE_DEVICE_SINGLETHREADED)
		return DXGI_ERROR_INVALID_CALL;
	if (!out)
		return S_FALSE;
	*out = new Context11(this, true, f);
	return S_OK;
}
template<class I> static HRESULT Deferred(Device11 *d, UINT f, I **out)
{
	ID3D11DeviceContext3 *c = nullptr;
	const HRESULT hr = d->CreateDeferredContext3(f, out ? &c : nullptr);
	if (out)
		*out = c;
	return hr;
}
HRESULT Device11::CreateDeferredContext(UINT f, ID3D11DeviceContext **out) { return Deferred(this, f, out); }
HRESULT Device11::CreateDeferredContext1(UINT f, ID3D11DeviceContext1 **out) { return Deferred(this, f, out); }
HRESULT Device11::CreateDeferredContext2(UINT f, ID3D11DeviceContext2 **out) { return Deferred(this, f, out); }

HRESULT Device11::CreateDeviceContextState(UINT, const D3D_FEATURE_LEVEL *levels, UINT n, UINT, REFIID, D3D_FEATURE_LEVEL *chosen, ID3DDeviceContextState **out)
{
	if (out)
		*out = nullptr;
	for (UINT i = 0; i < n; i++)
		if (levels[i] <= level) {
			if (chosen)
				*chosen = levels[i];
			if (!out)
				return S_FALSE;
			ContextState11 *s = new ContextState11(this);
			s->bound.Reset();
			*out = s;
			return S_OK;
		}
	return E_INVALIDARG;
}

// ---- threads and frames ----------------------------------------------------------------------------------------

WINBOOL Device11::SetMultithreadProtected(WINBOOL on)
{
	const bool before = guarded;
	guarded = on;
	return before;
}

HRESULT Device11::SetMaximumFrameLatency(UINT n)
{
	if (n > 16)
		return DXGI_ERROR_INVALID_CALL;
	latency = n ? n : 3;
	return S_OK;
}

HRESULT Device11::GetAdapter(IDXGIAdapter **out)
{
	if (!out)
		return E_INVALIDARG;
	adapter->AddRef();
	*out = adapter;
	return S_OK;
}

HRESULT Device11::QueryResourceResidency(IUnknown *const *, DXGI_RESIDENCY *out, UINT n)
{
	for (UINT i = 0; i < n; i++)
		out[i] = DXGI_RESIDENCY_FULLY_RESIDENT;
	return S_OK;
}

HRESULT Device11::ReclaimResources(UINT n, IDXGIResource *const *, WINBOOL *discarded)
{
	for (UINT i = 0; discarded && i < n; i++)
		discarded[i] = FALSE;
	return S_OK;
}

HRESULT Device11::ReclaimResources1(UINT n, IDXGIResource *const *, DXGI_RECLAIM_RESOURCE_RESULTS *results)
{
	for (UINT i = 0; results && i < n; i++)
		results[i] = DXGI_RECLAIM_RESOURCE_RESULT_OK;
	return S_OK;
}

// ---- birth and death ---------------------------------------------------------------------------------------------

HRESULT Device11::QueryInterface(REFIID riid, void **out)
{
	if (!out)
		return E_POINTER;
	*out = nullptr;
	for (const IID *id : { &IID_IUnknown, &IID_ID3D11Device, &IID_ID3D11Device1, &IID_ID3D11Device2, &IID_ID3D11Device3, &IID_ID3D11Device4, &IID_ID3D11Device5 })
		if (riid == *id)
			return Give(static_cast<ID3D11Device5 *>(this), out);
	for (const IID *id : { &IID_IDXGIObject, &IID_IDXGIDevice, &IID_IDXGIDevice1, &IID_IDXGIDevice2, &IID_IDXGIDevice3, &IID_IDXGIDevice4 })
		if (riid == *id)
			return Give(static_cast<IDXGIDevice4 *>(this), out);
	if (riid == IID_ID3D11Multithread)
		return Give(static_cast<ID3D11Multithread *>(this), out);
	if (verbose)
		Log("the device has no interface {%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}", riid.Data1, riid.Data2, riid.Data3, riid.Data4[0], riid.Data4[1], riid.Data4[2], riid.Data4[3], riid.Data4[4],
			riid.Data4[5], riid.Data4[6], riid.Data4[7]);
	return E_NOINTERFACE;
}

Device11::Device11(IDXGIAdapter *a, D3D_FEATURE_LEVEL l, UINT f) : adapter(a), level(l), flags(f)
{
	adapter->AddRef();
}

HRESULT Device11::Start(const RXG_SURFACE &where)
{
	std::string why;
	if (!Open(where, &why)) {
		Log("no Direct3D device: %s", why.c_str());
		return DXGI_ERROR_UNSUPPORTED;
	}
	immediate = new Context11(this, false);
	immediate->Hold();	// by the device, which its references hold
	return S_OK;
}

uint32_t Device11::LeaveDevice()
{
	const uint32_t n = refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
	if (n)
		return n;
	refs = 1u << 30;	// what goes now takes and gives references once more
	if (immediate) {
		immediate->Shut();
		immediate = nullptr;
	}
	Close();
	hung.Clear();
	adapter->Release();
	delete this;
	return 0;
}

HRESULT CreateDevice11(IDXGIAdapter *adapter, const RXG_SURFACE &where, UINT flags, const D3D_FEATURE_LEVEL *levels, UINT n, ID3D11Device **out, D3D_FEATURE_LEVEL *chosen, ID3D11DeviceContext **context)
{
	static const D3D_FEATURE_LEVEL usual[] = { D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0, D3D_FEATURE_LEVEL_9_3, D3D_FEATURE_LEVEL_9_2, D3D_FEATURE_LEVEL_9_1 };
	if (!levels || !n) {
		levels = usual;
		n = 6;
	}
	D3D_FEATURE_LEVEL level = (D3D_FEATURE_LEVEL)0;
	for (UINT i = 0; i < n && !level; i++)
		if (levels[i] <= D3D_FEATURE_LEVEL_11_0)
			level = levels[i];
	if (!level)
		return DXGI_ERROR_UNSUPPORTED;
	if (chosen)
		*chosen = level;
	Device11 *d = new Device11(adapter, level, flags);
	const HRESULT hr = d->Start(where);
	if (hr != S_OK) {
		d->Release();
		return hr;
	}
	if (context)
		d->GetImmediateContext(context);
	d->immediate->Release();	// the program has its own reference if it wanted one
	if (out)
		*out = d;
	else
		d->Release();
	return out || context ? S_OK : S_FALSE;
}

}
