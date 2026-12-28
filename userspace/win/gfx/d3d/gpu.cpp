/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * gpu.cpp: draws. Direct3D's state is kept as the program set it and compared
 * with what OpenGL has when something is drawn, so that only changes cost.
 *
 * The first row of a texture is the upper one in Direct3D and the lower one in
 * OpenGL. Here it stays the first one: the last shader before the rasterizer
 * turns y around (glsl.cpp), so pictures lie in memory as Direct3D has them and
 * only the window needs turning. That mirrors the winding too, hence the
 * exchanged front faces. glClipControl(GL_UPPER_LEFT) looks simpler, but it
 * also mirrors which edge of a triangle owns the pixel centres on it.
 */
#include "gpu.h"

namespace rxd3d {

static const GLenum shaderbit[STAGES] = { GL_FRAGMENT_SHADER_BIT, GL_VERTEX_SHADER_BIT, GL_GEOMETRY_SHADER_BIT, GL_TESS_CONTROL_SHADER_BIT, GL_TESS_EVALUATION_SHADER_BIT, GL_COMPUTE_SHADER_BIT };
constexpr int PS = (int)Stage::Pixel, VS = (int)Stage::Vertex, GS = (int)Stage::Geometry, HS = (int)Stage::Hull, DS = (int)Stage::Domain, CS = (int)Stage::Compute;

static void Toggle(GLenum what, bool on)
{
	if (on)
		gl.Enable(what);
	else
		gl.Disable(what);
}

static void APIENTRY Message(GLenum, GLenum type, GLuint, GLenum severity, GLsizei, const GLchar *text, const void *)
{
	if (severity != GL_DEBUG_SEVERITY_NOTIFICATION && type != GL_DEBUG_TYPE_PERFORMANCE)
		Log("OpenGL: %s", text);
}

void Gpu::Open()
{
	if (verbose && gl.DebugMessageCallback) {
		gl.DebugMessageCallback(Message, nullptr);
		gl.Enable(GL_DEBUG_OUTPUT);
		gl.Enable(GL_DEBUG_OUTPUT_SYNCHRONOUS);
	}
	now.Reset();
	gl.ClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
	gl.ProvokingVertex(GL_FIRST_VERTEX_CONVENTION);
	gl.Enable(GL_TEXTURE_CUBE_MAP_SEAMLESS);
	gl.Enable(GL_FRAMEBUFFER_SRGB);
	gl.Enable(GL_SAMPLE_MASK);
	gl.Disable(GL_DITHER);
	gl.PixelStorei(GL_UNPACK_ALIGNMENT, 1);
	gl.PixelStorei(GL_PACK_ALIGNMENT, 1);
	for (auto &b : has.blend)
		b = { false, 15, GL_ONE, GL_ZERO, GL_FUNC_ADD, GL_ONE, GL_ZERO, GL_FUNC_ADD };
	has.samplemask = ~0u;
	has.depthmask = true;
	has.depthfunc = GL_LESS;
	has.front = GL_CCW;
	has.face = GL_BACK;
	has.fill = GL_FILL;
	has.logicop = GL_COPY;
	has.stencilmask = ~0u;
	has.patch = 3;

	zero = device.pool.Get(65536);
	trash = device.pool.Get(65536);
	memset(zero->cpu, 0, zero->size);
	Written(zero, 0, zero->size);
	gl.CreateVertexArrays(1, &empty);
	gl.CreateFramebuffers(2, blitter);
	const char *source = "#version 430 core\nvoid main() {}\n";
	nothing = gl.CreateShaderProgramv(GL_FRAGMENT_SHADER, 1, &source);
	gl.CreateSamplers(1, &nearest);
	gl.SamplerParameteri(nearest, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
	gl.SamplerParameteri(nearest, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	gl.CreateSamplers(2, standard);
	for (GLuint s : standard)
		for (GLenum wrap : { GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T, GL_TEXTURE_WRAP_R })
			gl.SamplerParameteri(s, wrap, GL_CLAMP_TO_EDGE);
	gl.SamplerParameteri(standard[1], GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
	gl.SamplerParameteri(standard[1], GL_TEXTURE_COMPARE_FUNC, GL_NEVER);
}

void Gpu::Close()
{
	StopOutput();
	gl.Finish();
	Fence();
	for (Batch &b : batches)
		Done(b);
	batches.clear();
	for (Code *c : outputting)
		device.compiler.Forget(c);
	// what else there is goes with the context
}

// ---- state ----------------------------------------------------------------------------

void Gpu::SetUav(bool compute, uint32_t slot, View *v, uint32_t initial)
{
	now.uav[compute][slot] = v;
	if (v && v->counter && initial != ~0u)
		gl.ClearNamedBufferSubData(v->counter->name, GL_R32UI, v->counter->offset, 4, GL_RED_INTEGER, GL_UNSIGNED_INT, &initial);
	views |= compute ? 1u << CS : ~(1u << CS);
}

void Gpu::SetTargets(View *const *targets, View *depth)
{
	memcpy(now.target, targets, sizeof now.target);
	now.depth = depth;
	dirty |= TARGETS | BLEND | DEPTH;
}

void Gpu::SetBlend(Blend *b, const float *factor, uint32_t mask)
{
	now.blend = b;
	memcpy(now.factor, factor, sizeof now.factor);
	now.samplemask = mask;
	dirty |= BLEND;
	if ((b && b->dual) != dual)
		dirty |= SHADERS;
}

void Gpu::SetViewports(uint32_t n, const D3D11_VIEWPORT *v)
{
	now.viewports = n;
	memcpy(now.viewport, v, n * sizeof *v);
	dirty |= VIEWPORTS;
}

void Gpu::SetScissors(uint32_t n, const D3D11_RECT *r)
{
	now.scissors = n;
	memcpy(now.scissor, r, n * sizeof *r);
	dirty |= SCISSORS;
}

void Gpu::SetOutputs(Buffer *const *buffers, const uint32_t *offsets)
{
	StopOutput();
	memcpy(now.so, buffers, sizeof now.so);
	memcpy(now.sooffset, offsets, sizeof now.sooffset);
}

void Gpu::Restore(const Bound &b)
{
	StopOutput();
	now = b;
	Everything();
}

void Gpu::Reset()
{
	StopOutput();
	now.Reset();
	Everything();
}

void Gpu::Execute(Chunk *const *list, size_t n, bool restore)
{
	StopOutput();
	Bound *before = restore ? new Bound(now) : nullptr;
	Reset();
	for (size_t i = 0; i < n; i++)
		list[i]->Run(*this);
	if (before)
		Restore(*before);
	else
		Reset();
	delete before;
}

// ---- programs ----------------------------------------------------------------------------

GLuint Gpu::Pipeline(Compiled *const *want)
{
	Staged key = {};
	for (int i = 0; i < STAGES; i++)
		key.id[i] = want[i] ? want[i]->id : 0;
	GLuint &name = pipelines[key];
	if (!name) {
		gl.CreateProgramPipelines(1, &name);
		for (int i = 0; i < STAGES; i++)
			if (want[i])
				gl.UseProgramStages(name, shaderbit[i], want[i]->name);
		if (want[VS] && !want[PS])
			gl.UseProgramStages(name, GL_FRAGMENT_SHADER_BIT, nothing);
	}
	return name;
}

// does a view of a buffer that the shader looks at begin where OpenGL cannot let it begin?
bool Gpu::Skewed(int stage, const Code *c)
{
	if (!c->bufferviews)
		return false;
	for (const ResourceDecl &r : c->shader.srvs)
		if (r.dim == Dim::Buffer || r.dim == Dim::Raw || r.dim == Dim::Structured)
			if (r.slot < MAX_SRVS && now.stage[stage].srv[r.slot] && now.stage[stage].srv[r.slot]->skew)
				return true;
	for (const ResourceDecl &r : c->shader.uavs)
		if (r.dim == Dim::Buffer || r.dim == Dim::Raw || r.dim == Dim::Structured)
			if (r.slot < MAX_UAVS && now.uav[stage == CS][r.slot] && now.uav[stage == CS][r.slot]->skew)
				return true;
	return false;
}

// a program may give CreateGeometryShaderWithStreamOutput a vertex shader: then there is no geometry stage, only its output
Code *Gpu::Outputting(Code *base, const Code *with)
{
	if (base->key == with->key.substr(0, base->key.size()))
		return const_cast<Code *>(with);
	for (Code *c : outputting)
		if (c->key == base->key + with->key)
			return c;
	Code *c = device.compiler.With(base, with);
	outputting.push_back(c);
	return c;
}

bool Gpu::Programs()
{
	const Bound::PerStage *s = now.stage;
	if (!s[VS].shader)
		return false;
	Code *vs = s[VS].shader->code, *gs = s[GS].shader ? s[GS].shader->code : nullptr;
	Code *hs = s[HS].shader && s[DS].shader ? s[HS].shader->code : nullptr, *ds = hs ? s[DS].shader->code : nullptr;
	Code *ps = s[PS].shader ? s[PS].shader->code : nullptr;
	if (gs && gs->stage != Stage::Geometry) {
		(ds ? ds : vs) = Outputting(ds ? ds : vs, gs);
		gs = nullptr;
	}
	Compiled *want[STAGES] = {};
	Variant v = {};
	if (now.layout)
		for (uint32_t m = vs->attributes & now.layout->registers; m; m &= m - 1) {
			const int r = __builtin_ctz(m);
			if (now.layout->types[r] != vs->types[r])
				v.attribute[r] = now.layout->types[r];
		}
	v.chained = hs || gs;
	v.offsets = Skewed(VS, vs);
	if (!(want[VS] = device.compiler.Need(vs, v)))
		return false;
	if (hs) {
		v = {};
		v.offsets = Skewed(HS, hs);
		if (!(want[HS] = device.compiler.Need(hs, v)))
			return false;
		v = {};
		v.offsets = Skewed(DS, ds);
		v.chained = gs != nullptr;
		v.partitioning = hs->shader.partitioning;
		v.tessprim = hs->shader.tessprim;
		v.cpin = (uint8_t)want[HS]->program.patch;
		if (!(want[DS] = device.compiler.Need(ds, v)))
			return false;
	}
	if (gs) {
		v = {};
		v.offsets = Skewed(GS, gs);
		if (!(want[GS] = device.compiler.Need(gs, v)))
			return false;
	}
	dual = now.blend && now.blend->dual;
	drawn = 0;
	if (ps) {
		v = {};
		v.offsets = Skewed(PS, ps);
		v.dual = dual;
		v.swapped = (uint8_t)swapped;
		if (!(want[PS] = device.compiler.Need(ps, v)))
			return false;
		drawn = dual ? want[PS]->program.targets & 1 : want[PS]->program.targets;
	}
	for (int i = 0; i < STAGES; i++)
		if (i != CS && want[i] != program[i]) {
			constants |= 1u << i;
			views |= 1u << i;
			if (i == PS)
				dirty |= BLEND;
			program[i] = want[i];
		}
	pipeline = Pipeline(program);
	last = want[GS] ? want[GS] : want[DS] ? want[DS] : want[VS];
	const uint32_t clip = (1u << last->program.clip) - 1;
	for (int i = 0; i < 8; i++)
		if ((clip ^ has.clip) >> i & 1)
			Toggle(GL_CLIP_DISTANCE0 + (GLenum)i, clip >> i & 1);
	has.clip = (uint8_t)clip;
	return true;
}

void Gpu::First(int32_t first)
{
	Compiled *c = program[VS];
	if (c->program.firstvertex && c->first != first) {
		c->first = first;
		gl.ProgramUniform1i(c->name, UNIFORM_FIRST_VERTEX, first);
	}
}

// ---- what programs read ---------------------------------------------------------------------

void Gpu::Constants(int stage, const Compiled *c)
{
	for (uint32_t m = c->program.cbs; m; m &= m - 1) {
		const int slot = __builtin_ctz(m), at = stage * CBS_PER_STAGE + slot;
		const ConstantRange &r = now.stage[stage].cb[slot];
		const Slice *s = r.buffer && r.offset < r.buffer->size ? r.buffer->store : nullptr;
		uint32_t offset = 0, size = 65536;
		if (s) {
			offset = s->offset + r.offset;
			size = r.buffer->size - r.offset;
			if (r.size && r.size < size)
				size = r.size;
			size = size > 65536 ? 65536 : (size + 15) & ~15u;
		} else {
			s = zero;
			offset = zero->offset;
		}
		auto &h = has.uniform[at];
		if (h.serial != s->serial || h.offset != offset || h.size != size) {
			h = { s->serial, offset, size };
			gl.BindBufferRange(GL_UNIFORM_BUFFER, (GLuint)at, s->name, offset, size);
		}
	}
}

// 1x1 textures full of zeros
GLuint Gpu::Zeros(Dim dim, Ret ret, bool shadow)
{
	const int kind = ret == Ret::Sint ? 1 : ret == Ret::Uint ? 2 : 0;
	GLuint &name = zeros[(int)dim][kind][shadow];
	if (name)
		return name;
	static const GLenum formats[3] = { GL_RGBA8, GL_R32I, GL_R32UI };
	const GLenum f = shadow ? (GLenum)GL_DEPTH_COMPONENT16 : formats[kind], layout = shadow ? GL_DEPTH_COMPONENT : kind ? GL_RED_INTEGER : GL_RGBA, type = shadow ? GL_UNSIGNED_SHORT : kind ? GL_UNSIGNED_INT : GL_UNSIGNED_BYTE;
	static const uint32_t none[16] = {};
	switch (dim) {
	case Dim::Buffer:
		gl.CreateTextures(GL_TEXTURE_BUFFER, 1, &name);
		gl.TextureBufferRange(name, f, zero->name, zero->offset, 16);
		break;
	case Dim::Tex1D: case Dim::Tex1DArray:
		gl.CreateTextures(dim == Dim::Tex1D ? GL_TEXTURE_1D : GL_TEXTURE_1D_ARRAY, 1, &name);
		if (dim == Dim::Tex1D) {
			gl.TextureStorage1D(name, 1, f, 1);
			gl.TextureSubImage1D(name, 0, 0, 1, layout, type, none);
		} else {
			gl.TextureStorage2D(name, 1, f, 1, 1);
			gl.TextureSubImage2D(name, 0, 0, 0, 1, 1, layout, type, none);
		}
		break;
	case Dim::Tex2DMS: case Dim::Tex2DMSArray: {
		gl.CreateTextures(dim == Dim::Tex2DMS ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_2D_MULTISAMPLE_ARRAY, 1, &name);
		if (dim == Dim::Tex2DMS)
			gl.TextureStorage2DMultisample(name, 1, f, 1, 1, GL_TRUE);
		else
			gl.TextureStorage3DMultisample(name, 1, f, 1, 1, 1, GL_TRUE);
		Scissoring(false);
		Masks();
		gl.NamedFramebufferTexture(blitter[0], GL_COLOR_ATTACHMENT0, name, 0);
		if (kind)
			gl.ClearNamedFramebufferuiv(blitter[0], GL_COLOR, 0, none);
		else
			gl.ClearNamedFramebufferfv(blitter[0], GL_COLOR, 0, (const float *)none);
		gl.NamedFramebufferTexture(blitter[0], GL_COLOR_ATTACHMENT0, 0, 0);
		break;
	}
	case Dim::Cube:
		gl.CreateTextures(GL_TEXTURE_CUBE_MAP, 1, &name);
		gl.TextureStorage2D(name, 1, f, 1, 1);
		gl.TextureSubImage3D(name, 0, 0, 0, 0, 1, 1, 6, layout, type, none);
		break;
	case Dim::Tex3D: case Dim::Tex2DArray: case Dim::CubeArray:
		gl.CreateTextures(dim == Dim::Tex3D ? GL_TEXTURE_3D : dim == Dim::CubeArray ? GL_TEXTURE_CUBE_MAP_ARRAY : GL_TEXTURE_2D_ARRAY, 1, &name);
		gl.TextureStorage3D(name, 1, f, 1, 1, dim == Dim::CubeArray ? 6 : 1);
		gl.TextureSubImage3D(name, 0, 0, 0, 0, 1, 1, dim == Dim::CubeArray ? 6 : 1, layout, type, none);
		break;
	default:
		gl.CreateTextures(GL_TEXTURE_2D, 1, &name);
		gl.TextureStorage2D(name, 1, f, 1, 1);
		gl.TextureSubImage2D(name, 0, 0, 0, 1, 1, layout, type, none);
		break;
	}
	return name;
}

void Gpu::Texels(View *v)
{
	const Slice *s = v->buffer()->store;
	if (!s || (v->shown == s->serial && v->shownat == s->offset))
		return;
	v->shown = s->serial;
	v->shownat = s->offset;
	const uint32_t skew = v->skew * v->format->bytes;
	gl.TextureBufferRange(v->name, v->format->internal, s->name, s->offset + v->offset - skew, v->size + skew);
}

void Gpu::Resources(int stage, const Compiled *c)
{
	const Bound::PerStage &b = now.stage[stage];
	const int base = stage * TEXTURES_PER_STAGE;
	for (size_t i = 0; i < c->program.textures.size(); i++) {
		const TextureUse &u = c->program.textures[i];
		const size_t unit = (size_t)base + i;
		View *v = b.srv[u.texture];
		if (v && v->dim == Dim::Buffer)
			Texels(v);
		const uint32_t want = v && v->name ? v->id : 0x80000000u | (uint32_t)u.dim << 8 | (uint32_t)u.ret << 1 | u.shadow;
		if (has.texture[unit] != want) {
			has.texture[unit] = want;
			gl.BindTextureUnit((GLuint)unit, v && v->name ? v->name : Zeros(u.dim, u.ret, u.shadow));
		}
		const Sampler *s = u.sampler < 0 ? nullptr : b.sampler[u.sampler];
		const uint32_t how = u.sampler < 0 ? 0x80000000u : s ? s->id : 0x80000001u + u.shadow;
		if (has.sampler[unit] != how) {
			has.sampler[unit] = how;
			gl.BindSampler((GLuint)unit, u.sampler < 0 ? nearest : s ? s->name : standard[u.shadow]);
		}
	}
}

void Gpu::Storage(int stage, const Compiled *c)
{
	const Program &p = c->program;
	const bool compute = stage == CS;
	const int first = BufferBase((Stage)stage), firstimage = ImageBase((Stage)stage);
	for (size_t i = 0; i < p.buffers.size(); i++) {
		const BufferUse &u = p.buffers[i];
		const View *v = u.kind == BufferUse::Srv ? now.stage[stage].srv[u.slot] : now.uav[compute][u.slot];
		if (v && v->dim != Dim::Raw && v->dim != Dim::Structured)
			v = nullptr;
		const Slice *s = !v ? nullptr : u.kind == BufferUse::Counter ? v->counter : v->buffer()->store;
		uint32_t offset, size;
		if (!s) {
			s = u.written ? trash : zero;
			offset = s->offset;
			size = 16;
		} else if (u.kind == BufferUse::Counter) {
			offset = s->offset;
			size = 4;
		} else {
			offset = s->offset + v->offset - v->skew * 4;
			size = v->size + v->skew * 4;
		}
		auto &h = has.storage[(size_t)first + i];
		if (h.serial != s->serial || h.offset != offset || h.size != size) {
			h = { s->serial, offset, size };
			gl.BindBufferRange(GL_SHADER_STORAGE_BUFFER, (GLuint)first + (GLuint)i, s->name, offset, size);
		}
	}
	for (size_t i = 0; i < p.images.size(); i++) {
		const ImageUse &u = p.images[i];
		View *v = now.uav[compute][u.slot];
		if (v && v->dim == Dim::Buffer)
			Texels(v);
		const GLenum access = u.read && u.written ? GL_READ_WRITE : u.read ? GL_READ_ONLY : GL_WRITE_ONLY;
		auto &h = has.image[(size_t)firstimage + i];
		const uint32_t want = v ? v->id : 0;
		if (h.view != want || h.access != access) {
			h = { want, access };
			gl.BindImageTexture((GLuint)firstimage + (GLuint)i, v ? v->name : 0, v && !v->own && v->dim != Dim::Buffer ? (GLint)v->level : 0, GL_TRUE, 0, access, v ? v->format->internal : (GLenum)GL_R32UI);
		}
	}
}

// ---- vertices -----------------------------------------------------------------------------------

bool Gpu::Vertices(bool indexed)
{
	Layout *l = now.layout;
	const GLuint vao = l ? l->name : empty;
	if (has.vao != vao) {
		has.vao = vao;
		gl.BindVertexArray(vao);
	}
	if (l)
		for (uint32_t m = l->slots; m; m &= m - 1) {
			const int slot = __builtin_ctz(m), b = l->binding[slot];
			const VertexRange &r = now.vb[slot];
			const Slice *s = r.buffer ? r.buffer->store : nullptr;
			const uint32_t offset = s ? s->offset + r.offset : zero->offset, stride = s ? r.stride : 0;
			if (!s)
				s = zero;
			auto &h = l->bound[b];
			if (h.serial != s->serial || h.offset != offset || h.stride != stride) {
				h = { s->serial, offset, stride };
				gl.VertexArrayVertexBuffer(vao, (GLuint)b, s->name, offset, (GLsizei)stride);
			}
		}
	if (indexed) {
		const Slice *s = now.ib ? now.ib->store : nullptr;
		if (!s)
			return false;
		uint32_t &h = l ? l->index : emptyindex;
		if (h != s->serial) {
			h = s->serial;
			gl.VertexArrayElementBuffer(vao, s->name);
		}
	}
	return true;
}

void Gpu::Topology()
{
	const int t = (int)now.topology;
	bool strip = false;
	switch (t) {
	case D3D11_PRIMITIVE_TOPOLOGY_POINTLIST: mode = GL_POINTS; break;
	case D3D11_PRIMITIVE_TOPOLOGY_LINELIST: mode = GL_LINES; break;
	case D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP: mode = GL_LINE_STRIP; strip = true; break;
	case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP: mode = GL_TRIANGLE_STRIP; strip = true; break;
	case 6: mode = GL_TRIANGLE_FAN; break;		// Direct3D 9 has these
	case D3D11_PRIMITIVE_TOPOLOGY_LINELIST_ADJ: mode = GL_LINES_ADJACENCY; break;
	case D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ: mode = GL_LINE_STRIP_ADJACENCY; strip = true; break;
	case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ: mode = GL_TRIANGLES_ADJACENCY; break;
	case D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ: mode = GL_TRIANGLE_STRIP_ADJACENCY; strip = true; break;
	default:
		mode = GL_TRIANGLES;
		if (t >= D3D11_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST && t <= D3D11_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST) {
			mode = GL_PATCHES;
			const uint8_t n = (uint8_t)(t - D3D11_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST + 1);
			if (has.patch != n) {
				has.patch = n;
				gl.PatchParameteri(GL_PATCH_VERTICES, n);
			}
		}
		break;
	}
	if (has.restart != strip) {
		has.restart = strip;
		Toggle(GL_PRIMITIVE_RESTART_FIXED_INDEX, strip);
	}
}

// ---- where pixels go -------------------------------------------------------------------------------

GLuint Gpu::Framebuffer(View *const *targets, View *depth)
{
	Attached key = {};
	for (uint32_t i = 0; i < MAX_TARGETS; i++)
		key.id[i] = targets[i] ? targets[i]->id : 0;
	key.id[MAX_TARGETS] = depth ? depth->id : 0;
	GLuint &name = framebuffers[key];
	if (name)
		return name;
	gl.CreateFramebuffers(1, &name);
	GLenum buffers[MAX_TARGETS];
	auto attach = [&](GLenum at, const View *v) {
		const GLint level = v->own ? 0 : (GLint)v->level;
		if (v->layered || v->single)
			gl.NamedFramebufferTexture(name, at, v->name, level);
		else
			gl.NamedFramebufferTextureLayer(name, at, v->name, level, v->own ? 0 : (GLint)v->layer);
	};
	for (uint32_t i = 0; i < MAX_TARGETS; i++) {
		buffers[i] = targets[i] ? GL_COLOR_ATTACHMENT0 + i : GL_NONE;
		if (targets[i])
			attach(buffers[i], targets[i]);
	}
	gl.NamedFramebufferDrawBuffers(name, MAX_TARGETS, buffers);
	if (depth) {
		const GLenum f = depth->format->internal;
		attach(f == GL_DEPTH24_STENCIL8 || f == GL_DEPTH32F_STENCIL8 ? GL_DEPTH_STENCIL_ATTACHMENT : GL_DEPTH_ATTACHMENT, depth);
	}
	if (verbose) {
		const GLenum status = gl.CheckNamedFramebufferStatus(name, GL_DRAW_FRAMEBUFFER);
		if (status != GL_FRAMEBUFFER_COMPLETE && status != GL_FRAMEBUFFER_INCOMPLETE_MISSING_ATTACHMENT)
			Log("render targets do not go together (%#x)", status);
	}
	return name;
}

void Gpu::Targets()
{
	const GLuint name = Framebuffer(now.target, now.depth);
	uint32_t alpha = 0;
	bool any = now.depth != nullptr;
	targetsamples = now.depth ? now.depth->samples : 1;
	for (uint32_t i = 0; i < MAX_TARGETS; i++)
		if (now.target[i]) {
			any = true;
			alpha |= (uint32_t)now.target[i]->format->swapped << i;
			targetsamples = now.target[i]->samples;
		}
	bare = !any;
	if (bare)
		dirty |= VIEWPORTS;
	if (has.framebuffer != name) {
		has.framebuffer = name;
		gl.BindFramebuffer(GL_DRAW_FRAMEBUFFER, name);
	}
	if (alpha != swapped) {
		swapped = alpha;
		dirty |= SHADERS;
	}
}

static GLenum Factor(D3D11_BLEND b, bool alpha, bool swapped)
{
	switch (b) {
	case D3D11_BLEND_ZERO: return GL_ZERO;
	case D3D11_BLEND_ONE: return GL_ONE;
	case D3D11_BLEND_SRC_COLOR: return GL_SRC_COLOR;
	case D3D11_BLEND_INV_SRC_COLOR: return GL_ONE_MINUS_SRC_COLOR;
	case D3D11_BLEND_SRC_ALPHA: return swapped ? GL_SRC_COLOR : GL_SRC_ALPHA;
	case D3D11_BLEND_INV_SRC_ALPHA: return swapped ? GL_ONE_MINUS_SRC_COLOR : GL_ONE_MINUS_SRC_ALPHA;
	case D3D11_BLEND_DEST_ALPHA: return swapped ? GL_DST_COLOR : GL_DST_ALPHA;
	case D3D11_BLEND_INV_DEST_ALPHA: return swapped ? GL_ONE_MINUS_DST_COLOR : GL_ONE_MINUS_DST_ALPHA;
	case D3D11_BLEND_DEST_COLOR: return GL_DST_COLOR;
	case D3D11_BLEND_INV_DEST_COLOR: return GL_ONE_MINUS_DST_COLOR;
	case D3D11_BLEND_SRC_ALPHA_SAT: return alpha ? GL_ONE : GL_SRC_ALPHA_SATURATE;
	case D3D11_BLEND_BLEND_FACTOR: return alpha ? GL_CONSTANT_ALPHA : GL_CONSTANT_COLOR;
	case D3D11_BLEND_INV_BLEND_FACTOR: return alpha ? GL_ONE_MINUS_CONSTANT_ALPHA : GL_ONE_MINUS_CONSTANT_COLOR;
	case D3D11_BLEND_SRC1_COLOR: return GL_SRC1_COLOR;
	case D3D11_BLEND_INV_SRC1_COLOR: return GL_ONE_MINUS_SRC1_COLOR;
	case D3D11_BLEND_SRC1_ALPHA: return GL_SRC1_ALPHA;
	case D3D11_BLEND_INV_SRC1_ALPHA: return GL_ONE_MINUS_SRC1_ALPHA;
	default: return GL_ONE;
	}
}

static GLenum Equation(D3D11_BLEND_OP o)
{
	static const GLenum t[] = { GL_FUNC_ADD, GL_FUNC_ADD, GL_FUNC_SUBTRACT, GL_FUNC_REVERSE_SUBTRACT, GL_MIN, GL_MAX };
	return (unsigned)o < 6 ? t[o] : (GLenum)GL_FUNC_ADD;
}

void Gpu::ApplyBlend()
{
	static const D3D11_RENDER_TARGET_BLEND_DESC1 plain = { FALSE, FALSE, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, D3D11_LOGIC_OP_NOOP, 15 };
	const D3D11_BLEND_DESC1 *d = now.blend ? &now.blend->desc : nullptr;
	bool logic = false;
	GLenum logicop = has.logicop;
	bool constant = false;
	for (uint32_t i = 0; i < MAX_TARGETS; i++) {
		if (!now.target[i])
			continue;
		const D3D11_RENDER_TARGET_BLEND_DESC1 &r = d ? d->RenderTarget[d->IndependentBlendEnable ? i : 0] : plain;
		const bool turned = swapped >> i & 1;
		uint8_t mask = drawn >> i & 1 ? r.RenderTargetWriteMask & 15 : 0;
		if (turned)
			mask = mask >> 3 & 1;
		auto &h = has.blend[i];
		if (h.mask != mask) {
			h.mask = mask;
			gl.ColorMaski(i, mask & 1, mask >> 1 & 1, mask >> 2 & 1, mask >> 3 & 1);
		}
		const bool on = r.BlendEnable && mask;
		if (h.on != on) {
			h.on = on;
			(on ? gl.Enablei : gl.Disablei)(GL_BLEND, i);
		}
		if (r.LogicOpEnable) {
			static const GLenum ops[] = { GL_CLEAR, GL_SET, GL_COPY, GL_COPY_INVERTED, GL_NOOP, GL_INVERT, GL_AND, GL_NAND, GL_OR, GL_NOR, GL_XOR, GL_EQUIV, GL_AND_REVERSE, GL_AND_INVERTED,
				GL_OR_REVERSE, GL_OR_INVERTED };
			logic = true;
			logicop = ops[r.LogicOp & 15];
		}
		if (!on)
			continue;
		const GLenum asrc = Factor(r.SrcBlendAlpha, true, turned), adst = Factor(r.DestBlendAlpha, true, turned), aop = Equation(r.BlendOpAlpha);
		const GLenum src = turned ? asrc : Factor(r.SrcBlend, false, false), dst = turned ? adst : Factor(r.DestBlend, false, false), op = turned ? aop : Equation(r.BlendOp);
		if (h.src != src || h.dst != dst || h.asrc != asrc || h.adst != adst)
			gl.BlendFuncSeparatei(i, src, dst, asrc, adst);
		if (h.op != op || h.aop != aop)
			gl.BlendEquationSeparatei(i, op, aop);
		h.src = src;
		h.dst = dst;
		h.op = op;
		h.asrc = asrc;
		h.adst = adst;
		h.aop = aop;
		constant = true;
	}
	if (constant && memcmp(has.factor, now.factor, sizeof has.factor)) {
		memcpy(has.factor, now.factor, sizeof has.factor);
		gl.BlendColor(now.factor[0], now.factor[1], now.factor[2], now.factor[3]);
	}
	if (has.logic != logic) {
		has.logic = logic;
		Toggle(GL_COLOR_LOGIC_OP, logic);
	}
	if (has.logicop != logicop) {
		has.logicop = logicop;
		gl.LogicOp(logicop);
	}
	const bool coverage = d && d->AlphaToCoverageEnable;
	if (has.coverage != coverage) {
		has.coverage = coverage;
		Toggle(GL_SAMPLE_ALPHA_TO_COVERAGE, coverage);
	}
	if (has.samplemask != now.samplemask) {
		has.samplemask = now.samplemask;
		gl.SampleMaski(0, now.samplemask);
	}
}

static GLenum Comparison(D3D11_COMPARISON_FUNC f) { return (unsigned)f >= 1 && (unsigned)f <= 8 ? GL_NEVER + (unsigned)f - 1 : (GLenum)GL_ALWAYS; }

void Gpu::ApplyDepth()
{
	static const D3D11_DEPTH_STENCIL_DESC plain = { TRUE, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_LESS, FALSE, 255, 255,
		{ D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_ALWAYS }, { D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_COMPARISON_ALWAYS } };
	const D3D11_DEPTH_STENCIL_DESC &d = now.depthstate ? now.depthstate->desc : plain;
	const uint32_t readonly = now.depth ? now.depth->flags : 0;
	const bool test = d.DepthEnable && now.depth, write = test && d.DepthWriteMask && !(readonly & D3D11_DSV_READ_ONLY_DEPTH);
	if (has.depthtest != test) {
		has.depthtest = test;
		Toggle(GL_DEPTH_TEST, test);
	}
	if (test && has.depthmask != write) {
		has.depthmask = write;
		gl.DepthMask(write);
	}
	const GLenum func = Comparison(d.DepthFunc);
	if (test && has.depthfunc != func) {
		has.depthfunc = func;
		gl.DepthFunc(func);
	}
	const bool stencil = d.StencilEnable && now.depth && now.depth->format->comps == 2;
	if (has.stenciltest != stencil) {
		has.stenciltest = stencil;
		Toggle(GL_STENCIL_TEST, stencil);
	}
	if (!stencil)
		return;
	const uint32_t mask = readonly & D3D11_DSV_READ_ONLY_STENCIL ? 0 : d.StencilWriteMask;
	if (has.stencilmask != mask) {
		has.stencilmask = mask;
		gl.StencilMask(mask);
	}
	static const GLenum ops[] = { GL_KEEP, GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR, GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP };
	const D3D11_DEPTH_STENCILOP_DESC *want[2] = { &d.FrontFace, &d.BackFace };
	D3D11_DEPTH_STENCILOP_DESC *got[2] = { &has.stencil.FrontFace, &has.stencil.BackFace };
	const bool ref = has.stencilref != now.stencilref || has.stencil.StencilReadMask != d.StencilReadMask;
	for (int i = 0; i < 2; i++) {
		const GLenum face = i ? GL_BACK : GL_FRONT;
		if (ref || got[i]->StencilFunc != want[i]->StencilFunc)
			gl.StencilFuncSeparate(face, Comparison(want[i]->StencilFunc), (GLint)(now.stencilref & 255), d.StencilReadMask);
		if (got[i]->StencilFailOp != want[i]->StencilFailOp || got[i]->StencilDepthFailOp != want[i]->StencilDepthFailOp || got[i]->StencilPassOp != want[i]->StencilPassOp)
			gl.StencilOpSeparate(face, ops[want[i]->StencilFailOp % 9], ops[want[i]->StencilDepthFailOp % 9], ops[want[i]->StencilPassOp % 9]);
		*got[i] = *want[i];
	}
	has.stencilref = now.stencilref;
	has.stencil.StencilReadMask = d.StencilReadMask;
}

void Gpu::Scissoring(bool on)
{
	if (has.scissor != on) {
		has.scissor = on;
		Toggle(GL_SCISSOR_TEST, on);
	}
}

void Gpu::ApplyRaster()
{
	static const D3D11_RASTERIZER_DESC2 plain = { D3D11_FILL_SOLID, D3D11_CULL_BACK, FALSE, 0, 0, 0, TRUE, FALSE, FALSE, FALSE, 0, D3D11_CONSERVATIVE_RASTERIZATION_MODE_OFF };
	const D3D11_RASTERIZER_DESC2 &d = now.raster ? now.raster->desc : plain;
	const GLenum fill = d.FillMode == D3D11_FILL_WIREFRAME ? GL_LINE : GL_FILL, front = d.FrontCounterClockwise ? GL_CW : GL_CCW, face = d.CullMode == D3D11_CULL_FRONT ? GL_FRONT : GL_BACK;
	const bool cull = d.CullMode != D3D11_CULL_NONE, offset = d.DepthBias || d.SlopeScaledDepthBias != 0, clamp = !d.DepthClipEnable;
	if (has.fill != fill) {
		has.fill = fill;
		gl.PolygonMode(GL_FRONT_AND_BACK, fill);
	}
	if (has.front != front) {
		has.front = front;
		gl.FrontFace(front);
	}
	if (has.cull != cull) {
		has.cull = cull;
		Toggle(GL_CULL_FACE, cull);
	}
	if (cull && has.face != face) {
		has.face = face;
		gl.CullFace(face);
	}
	if (has.clamp != clamp) {
		has.clamp = clamp;
		Toggle(GL_DEPTH_CLAMP, clamp);
	}
	if (has.offset != offset) {
		has.offset = offset;
		Toggle(GL_POLYGON_OFFSET_FILL, offset);
		Toggle(GL_POLYGON_OFFSET_LINE, offset);
	}
	if (offset && (has.bias[0] != d.SlopeScaledDepthBias || has.bias[1] != (float)d.DepthBias || has.bias[2] != d.DepthBiasClamp)) {
		has.bias[0] = d.SlopeScaledDepthBias;
		has.bias[1] = (float)d.DepthBias;
		has.bias[2] = d.DepthBiasClamp;
		if (caps.clampedoffset)
			gl.PolygonOffsetClamp(has.bias[0], has.bias[1], has.bias[2]);
		else
			gl.PolygonOffset(has.bias[0], has.bias[1]);
	}
	Scissoring(d.ScissorEnable);
}

void Gpu::ApplyViewports()
{
	if (dirty & VIEWPORTS) {
		float v[MAX_VIEWPORTS][4] = {};
		double z[MAX_VIEWPORTS][2];
		const uint32_t n = now.viewports > has.viewports ? now.viewports : has.viewports;	// those that went are empty now
		for (uint32_t i = 0; i < MAX_VIEWPORTS; i++) {
			const D3D11_VIEWPORT &p = now.viewport[i];
			const bool there = i < now.viewports;
			v[i][0] = there ? p.TopLeftX : 0;
			v[i][1] = there ? p.TopLeftY : 0;
			v[i][2] = there ? p.Width : 0;
			v[i][3] = there ? p.Height : 0;
			z[i][0] = there ? (double)p.MinDepth : 0;
			z[i][1] = there ? (double)p.MaxDepth : 1;
		}
		gl.ViewportArrayv(0, (GLsizei)(n ? n : 1), v[0]);
		gl.DepthRangeArrayv(0, (GLsizei)(n ? n : 1), z[0]);
		has.viewports = now.viewports;
		if (bare) {	// a draw that only counts, or writes elsewhere
			gl.NamedFramebufferParameteri(has.framebuffer, GL_FRAMEBUFFER_DEFAULT_WIDTH, (GLint)(v[0][0] + v[0][2]));
			gl.NamedFramebufferParameteri(has.framebuffer, GL_FRAMEBUFFER_DEFAULT_HEIGHT, (GLint)(v[0][1] + v[0][3]));
		}
	}
	if (dirty & SCISSORS) {
		GLint r[MAX_VIEWPORTS][4] = {};
		for (uint32_t i = 0; i < now.scissors; i++) {
			const D3D11_RECT &p = now.scissor[i];
			r[i][0] = p.left;
			r[i][1] = p.top;
			r[i][2] = p.right > p.left ? p.right - p.left : 0;
			r[i][3] = p.bottom > p.top ? p.bottom - p.top : 0;
		}
		gl.ScissorArrayv(0, MAX_VIEWPORTS, r[0]);
	}
}

void Gpu::Masks()
{
	for (uint32_t i = 0; i < MAX_TARGETS; i++)
		if (has.blend[i].mask != 15) {
			has.blend[i].mask = 15;
			gl.ColorMaski(i, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
			dirty |= BLEND;
		}
	if (!has.depthmask) {
		has.depthmask = true;
		gl.DepthMask(GL_TRUE);
	}
	if ((has.stencilmask & 255) != 255) {
		has.stencilmask = 255;
		gl.StencilMask(255);
	}
	if (has.discard) {
		has.discard = false;
		gl.Disable(GL_RASTERIZER_DISCARD);
	}
	dirty |= DEPTH | RASTER;
}

// ---- stream output ------------------------------------------------------------------------------------

void Gpu::Release(Feedback *f)
{
	if (!f || --f->uses)
		return;
	gl.DeleteTransformFeedbacks(1, &f->name);
	for (Part *p : f->parts)
		Drop(p);
	delete f;
}

uint32_t Gpu::Vertices(Feedback *f)
{
	if (!f->counted) {
		f->written = (uint32_t)Sum(&f->parts) * f->vertices;
		f->counted = true;
	}
	return f->written;
}

void Gpu::StopOutput()
{
	if (!output)
		return;
	gl.EndTransformFeedback();
	Unlisten(WRITTEN, &output->parts);
	gl.BindTransformFeedback(GL_TRANSFORM_FEEDBACK, 0);
	output->ended = true;
	Release(output);
	output = nullptr;
	outputter = nullptr;
	barrier = true;
	// whoever sets them again without an offset goes on behind what was written
	for (uint32_t i = 0; i < MAX_SO; i++)
		now.sooffset[i] = ~0u;
}

void Gpu::StartOutput()
{
	Code *code = nullptr;
	if (now.stage[GS].shader && now.stage[GS].shader->code->out)
		code = now.stage[GS].shader->code;
	const bool any = code && (now.so[0] || now.so[1] || now.so[2] || now.so[3]);
	const bool discard = code && code->rasterized == D3D11_SO_NO_RASTERIZED_STREAM;
	if (has.discard != discard) {
		has.discard = discard;
		Toggle(GL_RASTERIZER_DISCARD, discard);
	}
	if (!any) {
		StopOutput();
		return;
	}
	// what comes out of the last stage
	GLenum m = GL_TRIANGLES;
	uint32_t vertices = 3;
	int kind = 3;
	if (code->stage == Stage::Geometry)
		kind = code->shader.gsoutput == 1 ? 1 : code->shader.gsoutput == 3 ? 2 : 3;
	else if (program[DS])
		kind = now.stage[HS].shader->code->shader.tessprim == 1 ? 1 : now.stage[HS].shader->code->shader.tessprim == 2 ? 2 : 3;
	else
		kind = mode == GL_POINTS ? 1 : mode == GL_LINES || mode == GL_LINE_STRIP ? 2 : 3;
	if (kind == 1)
		m = GL_POINTS, vertices = 1;
	else if (kind == 2)
		m = GL_LINES, vertices = 2;
	if (output && (outputter != last || outputmode != m))
		StopOutput();
	if (output) {
		gl.ResumeTransformFeedback();
		return;
	}
	output = new Feedback{};
	output->uses = 1;
	output->vertices = vertices;
	gl.CreateTransformFeedbacks(1, &output->name);
	for (uint32_t i = 0; i < MAX_SO; i++) {
		Buffer *b = now.so[i];
		output->stride[i] = code->out->stride[i];
		if (!b || !b->store)
			continue;
		uint32_t offset = now.sooffset[i];
		if (offset == ~0u)
			offset = b->filled ? b->append + Vertices(b->filled) * output->stride[i] : 0;
		output->start[i] = offset;
		b->append = offset;
		output->uses++;
		Release(b->filled);
		b->filled = output;
		if (offset < b->size)
			gl.TransformFeedbackBufferRange(output->name, i, b->store->name, b->store->offset + offset, (b->size - offset) & ~3u);
	}
	gl.BindTransformFeedback(GL_TRANSFORM_FEEDBACK, output->name);
	Listen(WRITTEN, &output->parts);
	gl.BeginTransformFeedback(m);
	outputter = last;
	outputmode = m;
}

// ---- draws -----------------------------------------------------------------------------------------------

bool Gpu::Prepare(bool indexed)
{
	speed.draws++;
	if (barrier)
		Barrier();
	if (dirty & TOPOLOGY)
		Topology();
	if (dirty & TARGETS)
		Targets();
	bool look = dirty & (SHADERS | LAYOUT);
	for (int i = 0; i < CS && !look; i++)	// where a buffer view begins can ask for another variant
		look = views >> i & 1 && now.stage[i].shader && now.stage[i].shader->code->bufferviews;
	if (look && !Programs()) {
		dirty |= SHADERS;
		return false;
	}
	if (!Vertices(indexed) || (targetsamples == 1 && !(now.samplemask & 1)))
		return false;
	if (has.pipeline != pipeline) {
		has.pipeline = pipeline;
		gl.BindProgramPipeline(pipeline);
	}
	for (int i = 0; i < CS; i++) {
		Compiled *c = program[i];
		if (!c)
			continue;
		if (constants >> i & 1)
			Constants(i, c);
		if (views >> i & 1) {
			Resources(i, c);
			Storage(i, c);
			if (c->variant.offsets)
				Skew(i, c);
		}
	}
	if (dirty & BLEND)
		ApplyBlend();
	if (dirty & DEPTH)
		ApplyDepth();
	if (dirty & RASTER)
		ApplyRaster();
	if (dirty & (VIEWPORTS | SCISSORS))
		ApplyViewports();
	constants &= 1u << CS;
	views &= 1u << CS;
	dirty = 0;
	if (now.stage[GS].shader || output || has.discard)
		StartOutput();
	return true;
}

// where the views of a program begin, in words or texels after the last offset OpenGL can take
void Gpu::Skew(int stage, Compiled *c)
{
	std::vector<uint32_t> at;
	const bool compute = stage == CS;
	for (const BufferUse &u : c->program.buffers) {
		const View *v = u.kind == BufferUse::Srv ? now.stage[stage].srv[u.slot] : u.kind == BufferUse::Uav ? now.uav[compute][u.slot] : nullptr;
		at.push_back(v ? v->skew : 0);
	}
	for (const TextureUse &u : c->program.textures) {
		const View *v = now.stage[stage].srv[u.texture];
		at.push_back(v && v->dim == Dim::Buffer ? v->skew : 0);
	}
	for (const ImageUse &u : c->program.images) {
		const View *v = now.uav[compute][u.slot];
		at.push_back(v && v->dim == Dim::Buffer ? v->skew : 0);
	}
	if (at != c->offsets) {
		gl.ProgramUniform1uiv(c->name, UNIFORM_VIEW_OFFSET, (GLsizei)at.size(), at.data());
		c->offsets.swap(at);
	}
}

void Gpu::AfterDraw()
{
	for (int i = 0; i < STAGES; i++)
		if (i != CS && program[i] && program[i]->program.uavwrites)
			barrier = true;
	if (output)
		gl.PauseTransformFeedback();
}

void Gpu::Barrier()
{
	barrier = false;
	gl.MemoryBarrier(GL_ALL_BARRIER_BITS);
}

void Gpu::Draw(uint32_t vertices, uint32_t instances, uint32_t first, uint32_t firstinstance)
{
	if (!vertices || !instances || Predicated() || !Prepare(false))
		return;
	First((int32_t)first);
	if (instances == 1 && !firstinstance)
		gl.DrawArrays(mode, (GLint)first, (GLsizei)vertices);
	else
		gl.DrawArraysInstancedBaseInstance(mode, (GLint)first, (GLsizei)vertices, (GLsizei)instances, firstinstance);
	AfterDraw();
}

void Gpu::DrawIndexed(uint32_t indices, uint32_t instances, uint32_t first, int32_t base, uint32_t firstinstance)
{
	if (!indices || !instances || Predicated() || !Prepare(true))
		return;
	First(base);
	const bool wide = now.ibformat != DXGI_FORMAT_R16_UINT;
	const GLenum type = wide ? GL_UNSIGNED_INT : GL_UNSIGNED_SHORT;
	const void *at = (const void *)((uintptr_t)now.ib->store->offset + now.iboffset + (uintptr_t)first * (wide ? 4 : 2));
	if (instances == 1 && !firstinstance)
		gl.DrawElementsBaseVertex(mode, (GLsizei)indices, type, at, base);
	else
		gl.DrawElementsInstancedBaseVertexBaseInstance(mode, (GLsizei)indices, type, at, (GLsizei)instances, base, firstinstance);
	AfterDraw();
}

void Gpu::DrawIndirect(Buffer *args, uint32_t offset, bool indexed)
{
	if (!args || !args->store || Predicated() || !Prepare(indexed))
		return;
	const uint32_t isize = now.ibformat == DXGI_FORMAT_R16_UINT ? 2 : 4, start = indexed ? now.ib->store->offset + now.iboffset : 0;
	const uint32_t at = args->store->offset + offset;
	if (program[VS]->program.firstvertex || start || !args->store->name) {
		// OpenGL has no place for these numbers in an indirect draw, so the processor must see the arguments
		uint32_t a[5] = {};
		gl.GetNamedBufferSubData(args->store->name, at, indexed ? 20 : 16, a);
		AfterDraw();
		if (indexed)
			DrawIndexed(a[0], a[1], a[2], (int32_t)a[3], a[4]);
		else
			Draw(a[0], a[1], a[2], a[3]);
		return;
	}
	gl.BindBuffer(GL_DRAW_INDIRECT_BUFFER, args->store->name);
	if (indexed)
		gl.DrawElementsIndirect(mode, isize == 2 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT, (const void *)(uintptr_t)at);
	else
		gl.DrawArraysIndirect(mode, (const void *)(uintptr_t)at);
	AfterDraw();
}

void Gpu::DrawAuto()
{
	const VertexRange r = now.vb[0];
	if (!r.buffer || !r.buffer->filled || !r.stride || !r.buffer->filled->ended)
		return;
	Feedback *f = r.buffer->filled;
	if (!r.offset && !r.buffer->append && f->stride[0] == r.stride && !(program[VS] && program[VS]->program.firstvertex)) {
		if (Predicated() || !Prepare(false))
			return;
		gl.DrawTransformFeedback(mode, f->name);
		AfterDraw();
		return;
	}
	const uint32_t bytes = r.buffer->append + Vertices(f) * r.stride;
	if (bytes > r.offset)
		Draw((bytes - r.offset) / r.stride, 1, 0, 0);
}

void Gpu::Dispatch(uint32_t x, uint32_t y, uint32_t z)
{
	if (Predicated() || !Compute())
		return;
	gl.DispatchCompute(x, y, z);
	barrier |= program[CS]->program.uavwrites;
}

void Gpu::DispatchIndirect(Buffer *args, uint32_t offset)
{
	if (!args || !args->store || Predicated() || !Compute())
		return;
	gl.BindBuffer(GL_DISPATCH_INDIRECT_BUFFER, args->store->name);
	gl.DispatchComputeIndirect((GLintptr)args->store->offset + offset);
	barrier |= program[CS]->program.uavwrites;
}

bool Gpu::Compute()
{
	if (!now.stage[CS].shader)
		return false;
	if (barrier)
		Barrier();
	Code *code = now.stage[CS].shader->code;
	Variant v = {};
	v.offsets = Skewed(CS, code);
	Compiled *c = device.compiler.Need(code, v);
	if (!c)
		return false;
	if (program[CS] != c) {
		program[CS] = c;
		constants |= 1u << CS;
	}
	Compiled *want[STAGES] = {};
	want[CS] = c;
	const GLuint name = Pipeline(want);
	if (has.pipeline != name) {
		has.pipeline = name;
		gl.BindProgramPipeline(name);
	}
	Constants(CS, c);
	Resources(CS, c);
	Storage(CS, c);
	if (c->variant.offsets)
		Skew(CS, c);
	constants &= ~(1u << CS);
	views &= ~(1u << CS);
	if (!c->program.buffers.empty() || !c->program.images.empty())
		views |= 1u << PS;	// the pixel shader has the same binding points
	return true;
}

// ---- the end of things --------------------------------------------------------------------------------------

void Gpu::ForgetFramebuffers(uint32_t view)
{
	for (auto i = framebuffers.begin(); i != framebuffers.end();) {
		bool mine = false;
		for (uint32_t id : i->first.id)
			mine |= id == view;
		if (!mine) {
			++i;
			continue;
		}
		if (has.framebuffer == i->second) {
			has.framebuffer = 0;
			dirty |= TARGETS;
		}
		gl.DeleteFramebuffers(1, &i->second);
		i = framebuffers.erase(i);
	}
}

void Gpu::ForgetPrograms(uint32_t id)
{
	for (auto i = pipelines.begin(); i != pipelines.end();) {
		bool mine = false;
		for (uint32_t x : i->first.id)
			mine |= x == id;
		if (!mine) {
			++i;
			continue;
		}
		if (has.pipeline == i->second)
			has.pipeline = 0;
		gl.DeleteProgramPipelines(1, &i->second);
		i = pipelines.erase(i);
	}
}

}
