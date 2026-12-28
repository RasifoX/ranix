/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * transfer.cpp: the draw thread's side of making resources and views, and of
 * copying, clearing and reading back.
 */
#include "gpu.h"

#include <math.h>

namespace rxd3d {

// ---- waiting for the card -------------------------------------------------------------

void Gpu::Later(Slice *s)
{
	open.slices.push_back(s);
	open.bytes += s->size;
}

void Gpu::Land(std::atomic<uint64_t> *where, uint64_t number, Slice *fetch, const void *owner)
{
	open.landings.push_back({ where, number, fetch && fetch->shadow ? fetch : nullptr, owner });
}

void Gpu::Unland(const void *owner)
{
	auto purge = [&](Batch &b) {
		for (size_t i = b.landings.size(); i-- > 0;)
			if (b.landings[i].owner == owner)
				b.landings.erase(b.landings.begin() + (ptrdiff_t)i);
	};
	purge(open);
	for (Batch &b : batches)
		purge(b);
}

void Gpu::Fence()
{
	if (open.slices.empty() && open.landings.empty())
		return;
	open.sync = gl.FenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	open.queries = queries;
	batches.push_back(std::move(open));
	open = {};
}

void Gpu::Done(Batch &b)
{
	gl.DeleteSync(b.sync);
	while (!pending.empty() && pending.front().serial <= b.queries) {	// who sees that this is done may rely on all before it
		Answer(pending.front(), true);
		pending.pop_front();
	}
	for (const Landing &l : b.landings) {
		if (l.fetch)
			gl.GetNamedBufferSubData(l.fetch->name, l.fetch->offset, l.fetch->size, l.fetch->cpu);
		l.where->store(l.number);
	}
	if (!b.landings.empty())
		device.Tell();
	for (Slice *s : b.slices)
		if (s->uses)
			s->uses--;
		else
			device.pool.Put(s);
}

bool Gpu::Through(Batch &b, uint64_t timeout)
{
	const GLenum r = gl.ClientWaitSync(b.sync, GL_SYNC_FLUSH_COMMANDS_BIT, timeout);
	return r != GL_TIMEOUT_EXPIRED;		// an error is no reason to wait forever
}

void Gpu::Await(const std::atomic<uint64_t> *where, uint64_t number)
{
	if (where->load(std::memory_order_acquire) >= number)
		return;
	Fence();
	while (!batches.empty() && where->load(std::memory_order_acquire) < number) {
		while (!Through(batches.front(), 1000000000)) {}
		Done(batches.front());
		batches.pop_front();
	}
}

void Gpu::Flush()
{
	Fence();
	gl.Flush();
}

void Gpu::Idle(uint64_t patience)
{
	if (!open.landings.empty() || open.bytes > (size_t)8 << 20)
		Fence();
	while (!batches.empty() && Through(batches.front(), patience)) {
		patience = 0;
		Done(batches.front());
		batches.pop_front();
	}
	PollQueries();
}

// ---- buffers ------------------------------------------------------------------------------

void Gpu::Written(Slice *s, uint32_t offset, uint32_t size)
{
	if (s->shadow)
		gl.NamedBufferSubData(s->name, s->offset + offset, size, s->cpu + offset);
}

void Gpu::Rename(Buffer *b, Slice *s)
{
	if (b->store)
		Later(b->store);
	b->store = s;
	if (b->bind & D3D11_BIND_CONSTANT_BUFFER)
		constants = ~0u;
	if (b->bind & D3D11_BIND_SHADER_RESOURCE)
		views = ~0u;
}

void Gpu::MakeBuffer(Buffer *b, const void *data)
{
	Slice *s = new Slice{};
	gl.CreateBuffers(1, &s->name);
	s->serial = Pool::Serial();
	s->size = b->size;
	s->order = 254;
	if (caps.storage)
		gl.NamedBufferStorage(s->name, b->size, data, b->usage == D3D11_USAGE_IMMUTABLE ? 0 : GL_DYNAMIC_STORAGE_BIT);
	else
		gl.NamedBufferData(s->name, b->size, data, GL_STATIC_DRAW);
	if (!data)		// programs count on fresh memory being empty
		gl.ClearNamedBufferSubData(s->name, GL_R8, 0, b->size, GL_RED, GL_UNSIGNED_BYTE, nullptr);
	b->store = s;
}

void Buffer::Free(Gpu &g)
{
	g.Unland(this);
	g.Release(filled);
	if (!store)
		return;
	if (store->order == 254) {
		gl.DeleteBuffers(1, &store->name);
		delete store;
	} else {
		g.Later(store);
	}
}

void Gpu::UpdateBuffer(Buffer *b, uint32_t offset, uint32_t size, const void *data)
{
	if (barrier)
		Barrier();
	if (!Predicated())
		gl.NamedBufferSubData(b->store->name, b->store->offset + offset, size, data);
}

void Gpu::CopyBuffer(Buffer *to, uint32_t at, Buffer *from, uint32_t offset, uint32_t size)
{
	if (barrier)
		Barrier();
	if (Predicated())
		return;
	const Slice *t = to->store, *f = from->store;
	const bool same = t->serial == f->serial && t->offset + at < f->offset + offset + size && f->offset + offset < t->offset + at + size;
	if (!same) {
		gl.CopyNamedBufferSubData(f->name, t->name, f->offset + offset, t->offset + at, size);
		return;
	}
	Slice *mid = device.pool.Get(size);	// onto itself, overlapping
	if (!mid)
		return;
	gl.CopyNamedBufferSubData(f->name, mid->name, f->offset + offset, mid->offset, size);
	gl.CopyNamedBufferSubData(mid->name, t->name, mid->offset, t->offset + at, size);
	Later(mid);
}

void Gpu::CopyCount(Buffer *to, uint32_t offset, View *from)
{
	if (barrier)
		Barrier();
	if (from->counter && offset + 4 <= to->size && !Predicated())
		gl.CopyNamedBufferSubData(from->counter->name, to->store->name, from->counter->offset, to->store->offset + offset, 4);
}

// ---- textures --------------------------------------------------------------------------------

Place Texture::Where(uint32_t subresource, uint32_t *total) const
{
	Place p = {};
	uint32_t at = 0;
	for (uint32_t i = 0, n = total ? Count() : subresource + 1; i < n; i++) {
		const uint32_t level = i % levels, row = RowBytes(format, Width(level)), layer = row * Rows(format, Height(level)), all = layer * Depth(level);
		if (i == subresource)
			p = { at, row, layer, all };
		at += (all + 15) & ~15u;
	}
	if (total)
		*total = at;
	return p;
}

static void Turn(GLuint name, GLenum r, GLenum g, GLenum b, GLenum a)
{
	const GLint s[4] = { (GLint)r, (GLint)g, (GLint)b, (GLint)a };
	gl.TextureParameteriv(name, GL_TEXTURE_SWIZZLE_RGBA, s);
}

void Gpu::MakeTexture(Texture *t)
{
	const GLenum f = t->format->internal;
	const GLsizei n = (GLsizei)t->levels, w = (GLsizei)t->width, h = (GLsizei)t->height, d = (GLsizei)t->depth, l = (GLsizei)t->layers;
	gl.CreateTextures(t->target, 1, &t->name);
	switch (t->target) {
	case GL_TEXTURE_1D: gl.TextureStorage1D(t->name, n, f, w); break;
	case GL_TEXTURE_1D_ARRAY: gl.TextureStorage2D(t->name, n, f, w, l); break;
	case GL_TEXTURE_2D: case GL_TEXTURE_CUBE_MAP: gl.TextureStorage2D(t->name, n, f, w, h); break;
	case GL_TEXTURE_2D_ARRAY: case GL_TEXTURE_CUBE_MAP_ARRAY: gl.TextureStorage3D(t->name, n, f, w, h, l); break;
	case GL_TEXTURE_3D: gl.TextureStorage3D(t->name, n, f, w, h, d); break;
	case GL_TEXTURE_2D_MULTISAMPLE: gl.TextureStorage2DMultisample(t->name, (GLsizei)t->samples, f, w, h, GL_TRUE); break;
	case GL_TEXTURE_2D_MULTISAMPLE_ARRAY: gl.TextureStorage3DMultisample(t->name, (GLsizei)t->samples, f, w, h, l, GL_TRUE); break;
	}
	if (t->format->swapped)
		Turn(t->name, GL_ZERO, GL_ZERO, GL_ZERO, GL_RED);
}

// programs count on fresh memory being empty here too
void Gpu::Zero(Texture *t)
{
	const Format *f = t->format;
	if (t->samples > 1 || f->num == Num::Depth) {
		Scissoring(false);
		Masks();
		static const uint32_t none[4] = {};
		const bool stencil = f->comps == 2 && f->num == Num::Depth;
		const GLenum at = f->num != Num::Depth ? GL_COLOR_ATTACHMENT0 : stencil ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT;
		for (uint32_t level = 0; level < t->levels; level++) {
			gl.NamedFramebufferTexture(blitter[1], at, t->name, (GLint)level);
			if (f->num == Num::Depth) {
				if (stencil)
					gl.ClearNamedFramebufferfi(blitter[1], GL_DEPTH_STENCIL, 0, 0, 0);
				else
					gl.ClearNamedFramebufferfv(blitter[1], GL_DEPTH, 0, (const float *)none);
			} else if (IsInteger(f)) {
				gl.ClearNamedFramebufferuiv(blitter[1], GL_COLOR, 0, none);
			} else {
				gl.ClearNamedFramebufferfv(blitter[1], GL_COLOR, 0, (const float *)none);
			}
		}
		gl.NamedFramebufferTexture(blitter[1], at, 0, 0);
	} else if (f->block == 1 && gl.ClearTexImage) {
		for (uint32_t level = 0; level < t->levels; level++)
			gl.ClearTexImage(t->name, (GLint)level, f->layout, f->type, nullptr);
	}
}

void Texture::Free(Gpu &g)
{
	g.Unland(this);
	if (name)
		gl.DeleteTextures(1, &name);
	if (store)
		g.Later(store);
}

void Gpu::Unpack(const Format *f, uint32_t row, uint32_t slice)
{
	const uint32_t texels = row / f->bytes * f->block, lines = row ? slice / row * f->block : 0;
	if (unpack.row != texels)
		gl.PixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)(unpack.row = texels));
	if (unpack.slice != lines)
		gl.PixelStorei(GL_UNPACK_IMAGE_HEIGHT, (GLint)(unpack.slice = lines));
	const uint8_t block = f->block == 1 ? 0 : f->block, bytes = block ? f->bytes : 0;
	if (unpack.block != block || unpack.bytes != bytes) {
		unpack.block = block;
		unpack.bytes = bytes;
		gl.PixelStorei(GL_UNPACK_COMPRESSED_BLOCK_WIDTH, block);
		gl.PixelStorei(GL_UNPACK_COMPRESSED_BLOCK_HEIGHT, block);
		gl.PixelStorei(GL_UNPACK_COMPRESSED_BLOCK_DEPTH, block ? 1 : 0);
		gl.PixelStorei(GL_UNPACK_COMPRESSED_BLOCK_SIZE, bytes);
	}
}

void Gpu::Pack(const Format *f, uint32_t row, uint32_t slice)
{
	const uint32_t texels = row / f->bytes * f->block, lines = row ? slice / row * f->block : 0;
	if (pack.row != texels)
		gl.PixelStorei(GL_PACK_ROW_LENGTH, (GLint)(pack.row = texels));
	if (pack.slice != lines)
		gl.PixelStorei(GL_PACK_IMAGE_HEIGHT, (GLint)(pack.slice = lines));
	const uint8_t block = f->block == 1 ? 0 : f->block, bytes = block ? f->bytes : 0;
	if (pack.block != block || pack.bytes != bytes) {
		pack.block = block;
		pack.bytes = bytes;
		gl.PixelStorei(GL_PACK_COMPRESSED_BLOCK_WIDTH, block);
		gl.PixelStorei(GL_PACK_COMPRESSED_BLOCK_HEIGHT, block);
		gl.PixelStorei(GL_PACK_COMPRESSED_BLOCK_DEPTH, block ? 1 : 0);
		gl.PixelStorei(GL_PACK_COMPRESSED_BLOCK_SIZE, bytes);
	}
}

void Gpu::UpdateTexture(Texture *t, uint32_t level, uint32_t layer, const Box &b, const void *data, Slice *s, uint32_t row, uint32_t slice)
{
	const Format *f = t->format;
	const GLint l = (GLint)level, x = (GLint)b.x, y = (GLint)b.y;
	const GLsizei w = (GLsizei)b.w, h = (GLsizei)b.h;
	Unpack(f, row, slice);
	gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, s ? s->name : 0);
	const void *p = s ? (const void *)((uintptr_t)data + s->offset) : data;
	const bool volume = t->target == GL_TEXTURE_3D;
	const GLint z = (GLint)(volume ? b.z : layer);
	const GLsizei d = volume ? (GLsizei)b.d : 1;
	if (f->block > 1) {
		const GLsizei bytes = (GLsizei)(((b.w + 3) / 4) * ((b.h + 3) / 4) * f->bytes) * d;
		if (t->target == GL_TEXTURE_2D)
			gl.CompressedTextureSubImage2D(t->name, l, x, y, w, h, f->internal, bytes, p);
		else
			gl.CompressedTextureSubImage3D(t->name, l, x, y, z, w, h, d, f->internal, bytes, p);
	} else if (t->target == GL_TEXTURE_1D) {
		gl.TextureSubImage1D(t->name, l, x, w, f->layout, f->type, p);
	} else if (t->target == GL_TEXTURE_1D_ARRAY) {
		gl.TextureSubImage2D(t->name, l, x, (GLint)layer, w, 1, f->layout, f->type, p);
	} else if (t->target == GL_TEXTURE_2D) {
		gl.TextureSubImage2D(t->name, l, x, y, w, h, f->layout, f->type, p);
	} else {
		gl.TextureSubImage3D(t->name, l, x, y, z, w, h, d, f->layout, f->type, p);
	}
	if (s)
		gl.BindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
}

void Gpu::ReadTexture(Texture *t, uint32_t level, uint32_t layer, const Box &b, Slice *s, uint32_t offset, uint32_t row, uint32_t slice)
{
	const Format *f = t->format;
	Pack(f, row, slice);
	gl.BindBuffer(GL_PIXEL_PACK_BUFFER, s->name);
	void *p = (void *)((uintptr_t)s->offset + offset);
	const bool volume = t->target == GL_TEXTURE_3D, line = t->target == GL_TEXTURE_1D_ARRAY;
	const GLint y = (GLint)(line ? layer : b.y), z = (GLint)(volume ? b.z : line ? 0 : t->layers > 1 ? layer : 0);
	const GLsizei d = volume ? (GLsizei)b.d : 1, room = (GLsizei)(s->size - offset);
	if (f->block > 1)
		gl.GetCompressedTextureSubImage(t->name, (GLint)level, (GLint)b.x, y, z, (GLsizei)b.w, (GLsizei)b.h, d, room, p);
	else
		gl.GetTextureSubImage(t->name, (GLint)level, (GLint)b.x, y, z, (GLsizei)b.w, (GLsizei)b.h, d, f->layout, f->type, room, p);
	gl.BindBuffer(GL_PIXEL_PACK_BUFFER, 0);
}

void Gpu::CopyTexture(Texture *to, uint32_t tosub, uint32_t x, uint32_t y, uint32_t z, Texture *from, uint32_t fromsub, const Box &b)
{
	if (barrier)
		Barrier();
	if (Predicated())
		return;
	const uint32_t tolevel = tosub % to->levels, tolayer = tosub / to->levels, fromlevel = fromsub % from->levels, fromlayer = fromsub / from->levels;
	const Format *f = from->format, *g = to->format;
	auto inside = [](const Format *q, const Place &p, uint32_t px, uint32_t py, uint32_t pz) { return p.offset + pz * p.layer + py / q->block * p.row + px / q->block * q->bytes; };
	if (from->store && to->store) {
		const Place s = from->Where(fromsub), d = to->Where(tosub);
		const uint32_t bytes = (b.w + f->block - 1) / f->block * f->bytes;
		for (uint32_t k = 0; k < b.d; k++)
			for (uint32_t row = 0; row < Rows(f, b.h); row++)
				gl.CopyNamedBufferSubData(from->store->name, to->store->name, from->store->offset + inside(f, s, b.x, b.y, b.z + k) + row * s.row,
					to->store->offset + inside(g, d, x, y, z + k) + row * d.row, bytes);
	} else if (from->store) {
		const Place s = from->Where(fromsub);
		UpdateTexture(to, tolevel, tolayer, { x, y, z, b.w, b.h, b.d }, (const void *)(uintptr_t)inside(f, s, b.x, b.y, b.z), from->store, s.row, s.layer);
	} else if (to->store) {
		const Place d = to->Where(tosub);
		ReadTexture(from, fromlevel, fromlayer, b, to->store, inside(g, d, x, y, z), d.row, d.layer);
	} else if ((f->num == Num::Depth) == (g->num == Num::Depth)) {
		// layers of an array are OpenGL's z, or y for lines
		const bool tovolume = to->target == GL_TEXTURE_3D, fromvolume = from->target == GL_TEXTURE_3D;
		const GLint fz = (GLint)(fromvolume ? b.z : fromlayer), tz = (GLint)(tovolume ? z : tolayer);
		GLsizei w = (GLsizei)b.w, h = (GLsizei)b.h;
		if (f->block > g->block) {	// blocks are counted as texels of the other side; the size is the source's
			w = (GLsizei)((b.w + 3) & ~3u);
			h = (GLsizei)((b.h + 3) & ~3u);
		}
		gl.CopyImageSubData(from->name, from->target, (GLint)fromlevel, (GLint)b.x, (GLint)b.y, fz, to->name, to->target, (GLint)tolevel, (GLint)x, (GLint)y, tz, w, h, (GLsizei)b.d);
	} else {
		// a depth buffer and a color texture of one family: OpenGL copies these only by way of memory
		const uint32_t row = RowBytes(f, b.w), bytes = row * b.h;
		Slice *mid = device.pool.Get(bytes);
		if (!mid)
			return;
		ReadTexture(from, fromlevel, fromlayer, b, mid, 0, row, bytes);
		UpdateTexture(to, tolevel, tolayer, { x, y, z, b.w, b.h, 1 }, nullptr, mid, row, bytes);
		Later(mid);
	}
}

void Gpu::Resolve(Texture *to, uint32_t tosub, Texture *from, uint32_t fromsub, const Format *)
{
	if (barrier)
		Barrier();
	if (Predicated())
		return;
	Scissoring(false);
	Masks();
	auto attach = [](GLuint fb, const Texture *t, uint32_t level, uint32_t layer) {
		if (t->layers > 1 || t->target == GL_TEXTURE_3D)
			gl.NamedFramebufferTextureLayer(fb, GL_COLOR_ATTACHMENT0, t->name, (GLint)level, (GLint)layer);
		else
			gl.NamedFramebufferTexture(fb, GL_COLOR_ATTACHMENT0, t->name, (GLint)level);
	};
	const uint32_t level = tosub % to->levels;
	attach(blitter[0], from, fromsub % from->levels, fromsub / from->levels);
	attach(blitter[1], to, level, tosub / to->levels);
	const GLint w = (GLint)to->Width(level), h = (GLint)to->Height(level);
	gl.BlitNamedFramebuffer(blitter[0], blitter[1], 0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
	gl.NamedFramebufferTexture(blitter[0], GL_COLOR_ATTACHMENT0, 0, 0);
	gl.NamedFramebufferTexture(blitter[1], GL_COLOR_ATTACHMENT0, 0, 0);
}

void Gpu::Mipmaps(View *v)
{
	if (barrier)
		Barrier();
	if (!Predicated())
		gl.GenerateTextureMipmap(v->name);
}

// ---- views ----------------------------------------------------------------------------------------

static GLenum Target(Dim d)
{
	switch (d) {
	case Dim::Tex1D: return GL_TEXTURE_1D;
	case Dim::Tex1DArray: return GL_TEXTURE_1D_ARRAY;
	case Dim::Tex2DArray: return GL_TEXTURE_2D_ARRAY;
	case Dim::Tex2DMS: return GL_TEXTURE_2D_MULTISAMPLE;
	case Dim::Tex2DMSArray: return GL_TEXTURE_2D_MULTISAMPLE_ARRAY;
	case Dim::Tex3D: return GL_TEXTURE_3D;
	case Dim::Cube: return GL_TEXTURE_CUBE_MAP;
	case Dim::CubeArray: return GL_TEXTURE_CUBE_MAP_ARRAY;
	case Dim::Buffer: return GL_TEXTURE_BUFFER;
	default: return GL_TEXTURE_2D;
	}
}

void Gpu::MakeView(View *v)
{
	if (v->resource->type == D3D11_RESOURCE_DIMENSION_BUFFER) {
		if (v->dim == Dim::Buffer) {	// pointed to its buffer when it is used
			v->target = GL_TEXTURE_BUFFER;
			v->own = true;
			gl.CreateTextures(GL_TEXTURE_BUFFER, 1, &v->name);
		}
		if (v->counted && (v->counter = device.pool.Get(16))) {
			memset(v->counter->cpu, 0, 16);
			Written(v->counter, 0, 16);
		}
		return;
	}
	const Texture *t = v->texture();
	const bool depth = t->format->num == Num::Depth, stencil = v->planes == 2 && v->use == View::Read, volume = t->target == GL_TEXTURE_3D;
	const uint32_t all = volume ? t->Depth(v->level) : t->layers;
	const GLenum internal = depth ? t->format->internal : v->format->internal;
	const bool same = internal == t->format->internal && v->format->swapped == t->format->swapped, layers = !v->layer && v->layers == all;
	GLenum target = Target(v->dim);
	bool base = false;
	if (v->use == View::Read)
		base = same && !stencil && target == t->target && layers && !v->level && v->levels == t->levels;
	else if (v->use == View::Target)
		base = same && (v->layers == 1 || layers);
	else
		base = same && layers;
	v->layered = v->use == View::Target && all > 1 && layers;
	if (base) {
		v->name = t->name;
		v->target = t->target;
	} else {
		if (v->use != View::Read)	// one array layer: a plain texture
			target = volume ? (GLenum)GL_TEXTURE_3D : v->layers > 1 ? target : target == GL_TEXTURE_1D_ARRAY ? (GLenum)GL_TEXTURE_1D : target == GL_TEXTURE_2D_ARRAY ? (GLenum)GL_TEXTURE_2D :
				target == GL_TEXTURE_2D_MULTISAMPLE_ARRAY ? (GLenum)GL_TEXTURE_2D_MULTISAMPLE : target;
		v->own = true;
		v->target = target;
		v->layered = v->use == View::Target && v->layers > 1;
		gl.GenTextures(1, &v->name);
		gl.TextureView(v->name, target, t->name, internal, v->level, v->levels, volume ? 0 : v->layer, volume ? 1 : v->layers);
		if (v->format->swapped)
			Turn(v->name, GL_ZERO, GL_ZERO, GL_ZERO, GL_RED);
		if (stencil) {
			gl.TextureParameteri(v->name, GL_DEPTH_STENCIL_TEXTURE_MODE, GL_STENCIL_INDEX);
			Turn(v->name, GL_ZERO, GL_RED, GL_ZERO, GL_ONE);
		}
	}
	v->single = v->target == GL_TEXTURE_1D || v->target == GL_TEXTURE_2D || v->target == GL_TEXTURE_2D_MULTISAMPLE;
}

void View::Free(Gpu &g)
{
	if (use == Target)
		g.ForgetFramebuffers(id);
	if (own)
		gl.DeleteTextures(1, &name);
	if (counter)
		g.Later(counter);
}

// can both be reached through one another?
bool View::Overlaps(const View &o) const
{
	if (resource != o.resource)
		return false;
	if (resource->type == D3D11_RESOURCE_DIMENSION_BUFFER)
		return true;		// Direct3D looks at whole buffers
	const bool volume = resource->type == D3D11_RESOURCE_DIMENSION_TEXTURE3D;
	return planes & o.planes && level < o.level + o.levels && o.level < level + levels && (volume || (layer < o.layer + o.layers && o.layer < layer + layers));
}

void Gpu::MakeSampler(Sampler *s)
{
	const D3D11_SAMPLER_DESC &d = s->desc;
	const uint32_t f = (uint32_t)d.Filter;
	const bool mip = f & 1, mag = f >> 2 & 1, min = f >> 4 & 1, aniso = f >> 6 & 1, compare = (f >> 7 & 3) == 1;
	gl.CreateSamplers(1, &s->name);
	gl.SamplerParameteri(s->name, GL_TEXTURE_MIN_FILTER, min ? (mip ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR_MIPMAP_NEAREST) : (mip ? GL_NEAREST_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_NEAREST));
	gl.SamplerParameteri(s->name, GL_TEXTURE_MAG_FILTER, mag ? GL_LINEAR : GL_NEAREST);
	static const GLenum wraps[] = { GL_REPEAT, GL_REPEAT, GL_MIRRORED_REPEAT, GL_CLAMP_TO_EDGE, GL_CLAMP_TO_BORDER, GL_MIRROR_CLAMP_TO_EDGE };
	auto wrap = [&](GLenum what, D3D11_TEXTURE_ADDRESS_MODE m) { gl.SamplerParameteri(s->name, what, (GLint)wraps[(unsigned)m < 6 ? (unsigned)m : 0]); };
	wrap(GL_TEXTURE_WRAP_S, d.AddressU);
	wrap(GL_TEXTURE_WRAP_T, d.AddressV);
	wrap(GL_TEXTURE_WRAP_R, d.AddressW);
	gl.SamplerParameterf(s->name, GL_TEXTURE_MIN_LOD, d.MinLOD);
	gl.SamplerParameterf(s->name, GL_TEXTURE_MAX_LOD, d.MaxLOD);
	gl.SamplerParameterf(s->name, GL_TEXTURE_LOD_BIAS, d.MipLODBias);
	gl.SamplerParameterfv(s->name, GL_TEXTURE_BORDER_COLOR, d.BorderColor);
	// Mesa's software renderer reads every texel under the pixel, however many there are: without mips one frame takes seconds.
	if (aniso && caps.anisotropic && !caps.software)
		gl.SamplerParameterf(s->name, GL_TEXTURE_MAX_ANISOTROPY, d.MaxAnisotropy ? (float)d.MaxAnisotropy : 1.0f);
	if (compare) {
		gl.SamplerParameteri(s->name, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
		gl.SamplerParameteri(s->name, GL_TEXTURE_COMPARE_FUNC, (GLint)(GL_NEVER + (unsigned)d.ComparisonFunc - 1));
	}
}

void Sampler::Free(Gpu &)
{
	gl.DeleteSamplers(1, &name);
}

void Gpu::MakeLayout(Layout *l)
{
	gl.CreateVertexArrays(1, &l->name);
	for (const Element &e : l->elements) {
		const Format *f = e.format;
		const GLuint at = e.reg, from = l->binding[e.slot];
		gl.EnableVertexArrayAttrib(l->name, at);
		if (IsInteger(f))
			gl.VertexArrayAttribIFormat(l->name, at, f->comps, f->vertex, e.offset);
		else
			gl.VertexArrayAttribFormat(l->name, at, f->layout == GL_BGRA ? (GLint)GL_BGRA : f->comps, f->vertex, f->num == Num::Unorm || f->num == Num::Snorm, e.offset);
		gl.VertexArrayAttribBinding(l->name, at, from);
		gl.VertexArrayBindingDivisor(l->name, from, !e.instanced ? 0 : e.step ? e.step : 0x7fffffff);	// step 0: all instances see the first
	}
}

void Layout::Free(Gpu &g)
{
	g.Forget(this);
	gl.DeleteVertexArrays(1, &name);
}

// ---- clears --------------------------------------------------------------------------------------------

void Gpu::ClearTarget(View *v, const float *color, const D3D11_RECT *rects, uint32_t n)
{
	if (Predicated())
		return;
	if (barrier)
		Barrier();
	View *targets[MAX_TARGETS] = { v };
	const GLuint fb = Framebuffer(targets, nullptr);
	Masks();
	for (uint32_t i = 0; i < (rects ? n : 1); i++) {
		Scissoring(rects != nullptr);
		if (rects) {
			const GLint r[4] = { rects[i].left, rects[i].top, rects[i].right > rects[i].left ? rects[i].right - rects[i].left : 0, rects[i].bottom > rects[i].top ? rects[i].bottom - rects[i].top : 0 };
			gl.ScissorArrayv(0, 1, r);
			dirty |= SCISSORS;
		}
		if (v->format->num == Num::Uint) {
			GLuint c[4];
			for (int k = 0; k < 4; k++)
				c[k] = !(color[k] > 0) ? 0 : color[k] >= 4294967296.0f ? ~0u : (GLuint)color[k];
			gl.ClearNamedFramebufferuiv(fb, GL_COLOR, 0, c);
		} else if (v->format->num == Num::Sint) {
			GLint c[4];
			for (int k = 0; k < 4; k++)
				c[k] = color[k] != color[k] ? 0 : color[k] >= 2147483648.0f ? 2147483647 : color[k] <= -2147483648.0f ? (GLint)0x80000000 : (GLint)color[k];
			gl.ClearNamedFramebufferiv(fb, GL_COLOR, 0, c);
		} else {
			const float a[4] = { color[3], 0, 0, 0 };
			gl.ClearNamedFramebufferfv(fb, GL_COLOR, 0, v->format->swapped ? a : color);
		}
	}
	dirty |= RASTER;
}

void Gpu::ClearDepth(View *v, uint32_t what, float depth, uint8_t stencil, const D3D11_RECT *rects, uint32_t n)
{
	if (Predicated())
		return;
	View *none[MAX_TARGETS] = {};
	const GLuint fb = Framebuffer(none, v);
	const GLint s = stencil;
	if (v->format->comps < 2)
		what &= ~(uint32_t)D3D11_CLEAR_STENCIL;
	Masks();
	for (uint32_t i = 0; i < (rects ? n : 1); i++) {
		Scissoring(rects != nullptr);
		if (rects) {
			const GLint r[4] = { rects[i].left, rects[i].top, rects[i].right > rects[i].left ? rects[i].right - rects[i].left : 0, rects[i].bottom > rects[i].top ? rects[i].bottom - rects[i].top : 0 };
			gl.ScissorArrayv(0, 1, r);
			dirty |= SCISSORS;
		}
		if ((what & 3) == 3)
			gl.ClearNamedFramebufferfi(fb, GL_DEPTH_STENCIL, 0, depth, s);
		else if (what & D3D11_CLEAR_DEPTH)
			gl.ClearNamedFramebufferfv(fb, GL_DEPTH, 0, &depth);
		else if (what & D3D11_CLEAR_STENCIL)
			gl.ClearNamedFramebufferiv(fb, GL_STENCIL, 0, &s);
	}
	dirty |= RASTER;
}

static float Half(uint32_t h)
{
	const uint32_t e = h >> 10 & 31, m = h & 1023;
	const float v = e == 31 ? (m ? NAN : INFINITY) : e ? ldexpf((float)(m | 1024), (int)e - 25) : ldexpf((float)m, -24);
	return h >> 15 & 1 ? -v : v;
}

// the values a view of the format shows when each channel holds the low bits of the number
static void Bits(const Format *f, const uint32_t *in, float *out)
{
	const int bits = f->id == DXGI_FORMAT_R10G10B10A2_UNORM ? 10 : f->comps ? f->bytes * 8 / f->comps : 32;
	for (int i = 0; i < 4; i++) {
		const int n = bits == 10 && i == 3 ? 2 : bits;
		const uint32_t mask = n == 32 ? ~0u : (1u << n) - 1, x = in[i] & mask;
		if (f->id == DXGI_FORMAT_R11G11B10_FLOAT)
			out[i] = Half(i == 2 ? (in[i] & 1023) << 5 : (in[i] & 2047) << 4);
		else if (f->num == Num::Float && n == 32)
			memcpy(&out[i], &x, 4);
		else if (f->num == Num::Float)
			out[i] = Half(x);
		else if (f->num == Num::Snorm)
			out[i] = fmaxf((float)((int32_t)(x << (32 - n)) >> (32 - n)) / (float)(mask >> 1), -1.0f);
		else
			out[i] = (float)x / (float)mask;
	}
}

void Gpu::ClearUav(View *v, const uint32_t *values, bool isfloat)
{
	if (Predicated())
		return;
	if (barrier)
		Barrier();
	const Format *f = v->format;
	if (v->dim == Dim::Raw || v->dim == Dim::Structured) {
		const Slice *s = v->buffer()->store;
		gl.ClearNamedBufferSubData(s->name, GL_R32UI, s->offset + v->offset, v->size, GL_RED_INTEGER, GL_UNSIGNED_INT, values);
		return;
	}
	float shown[4];
	const void *data = values;
	GLenum layout = GL_RGBA_INTEGER, type = GL_UNSIGNED_INT;
	if (!IsInteger(f)) {
		if (!isfloat)
			Bits(f, values, shown);
		data = isfloat ? (const void *)values : shown;
		layout = GL_RGBA;
		type = GL_FLOAT;
	} else if (f->num == Num::Sint) {
		type = GL_INT;
	}
	if (v->dim == Dim::Buffer) {
		const Slice *s = v->buffer()->store;
		gl.ClearNamedBufferSubData(s->name, f->internal, s->offset + v->offset, v->size, layout, type, data);
		return;
	}
	if (!gl.ClearTexSubImage)
		return;
	const Texture *t = v->texture();
	const bool volume = t->target == GL_TEXTURE_3D, line = v->target == GL_TEXTURE_1D_ARRAY;
	const GLint level = v->own ? 0 : (GLint)v->level;
	const GLsizei layers = (GLsizei)(volume ? t->Depth(v->level) : v->layers);
	gl.ClearTexSubImage(v->name, level, 0, 0, 0, (GLsizei)t->Width(v->level), line ? layers : (GLsizei)t->Height(v->level), line ? 1 : layers, layout, type, data);
}

}
