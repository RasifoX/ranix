/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * gpu.h: the draw thread's machine: Direct3D's pipeline state, and OpenGL
 * brought in line with it before each draw. Everything here runs on the draw
 * thread; commands call it.
 */
#ifndef RANIX_WIN_D3D_GPU_H
#define RANIX_WIN_D3D_GPU_H

#include "core.h"

#include <deque>

namespace rxd3d {

constexpr uint32_t WRITTEN = 13;	// series of the primitives that stream output wrote
constexpr uint32_t MAX_SRVS = 128, MAX_SAMPLERS = 16, MAX_CBS = 14, MAX_UAVS = 64, MAX_VBS = 32, MAX_TARGETS = 8, MAX_VIEWPORTS = 16, MAX_SO = 4;

struct ConstantRange { Buffer *buffer; uint32_t offset, size; };	// bytes; size 0: to the end
struct VertexRange { Buffer *buffer; uint32_t offset, stride; };

// what a context has bound. A context keeps one to answer the program's questions, the draw thread one to draw with.
struct Bound {
	struct PerStage {
		ShaderObject *shader;
		ConstantRange cb[MAX_CBS];
		View *srv[MAX_SRVS];
		Sampler *sampler[MAX_SAMPLERS];
	} stage[STAGES];
	View *uav[2][MAX_UAVS];		// of the pixel shader and its like, of the compute shader
	Layout *layout;
	VertexRange vb[MAX_VBS];
	Buffer *ib;
	DXGI_FORMAT ibformat;
	uint32_t iboffset;
	D3D11_PRIMITIVE_TOPOLOGY topology;
	View *target[MAX_TARGETS], *depth;
	Blend *blend;
	float factor[4];
	uint32_t samplemask;
	DepthState *depthstate;
	uint32_t stencilref;
	Raster *raster;
	uint32_t viewports, scissors;
	D3D11_VIEWPORT viewport[MAX_VIEWPORTS];
	D3D11_RECT scissor[MAX_VIEWPORTS];
	Buffer *so[MAX_SO];
	uint32_t sooffset[MAX_SO];
	Query *predicate;
	bool predicatevalue;

	void Reset()
	{
		*this = {};
		factor[0] = factor[1] = factor[2] = factor[3] = 1;
		samplemask = ~0u;
	}
};

struct Feedback {		// a run of stream output: a transform feedback object, and how much it wrote
	GLuint name;
	std::vector<Part *> parts;
	uint32_t start[MAX_SO], stride[MAX_SO];	// bytes
	uint32_t vertices;	// of a primitive
	uint32_t written;	// vertices, once it was asked for
	bool counted, ended;
	uint32_t uses;
};

template<int N> struct Key {	// ids of the parts of something put together
	uint32_t id[N];
	bool operator==(const Key &o) const { return !memcmp(id, o.id, sizeof id); }
	struct Hash {
		size_t operator()(const Key &k) const
		{
			uint64_t h = 0x9e3779b97f4a7c15;
			for (uint32_t x : k.id)
				h = (h ^ x) * 0xff51afd7ed558ccd, h ^= h >> 32;
			return h;
		}
	};
};

class Gpu {
public:
	explicit Gpu(Device &d) : device(d), caps(d.caps) {}
	void Open();
	void Close();
	void Idle(uint64_t patience = 0);	// between chunks; nanoseconds to wait for the card
	bool Busy() const { return !batches.empty() || !pending.empty(); }

	Device &device;
	const Caps &caps;
	Bound now;

	// ---- state: gpu.cpp
	void SetShader(Stage s, ShaderObject *o)
	{
		now.stage[(int)s].shader = o;
		dirty |= SHADERS;
	}
	void SetConstants(Stage s, uint32_t slot, Buffer *b, uint32_t offset, uint32_t size)
	{
		now.stage[(int)s].cb[slot] = { b, offset, size };
		constants |= 1u << (int)s;
	}
	void SetSrv(Stage s, uint32_t slot, View *v)
	{
		now.stage[(int)s].srv[slot] = v;
		views |= 1u << (int)s;
	}
	void SetSampler(Stage s, uint32_t slot, Sampler *p)
	{
		now.stage[(int)s].sampler[slot] = p;
		views |= 1u << (int)s;
	}
	void SetUav(bool compute, uint32_t slot, View *v, uint32_t initial);	// initial ~0: the counter goes on
	void SetTargets(View *const *targets, View *depth);
	void SetLayout(Layout *l)
	{
		now.layout = l;
		dirty |= LAYOUT;
	}
	void SetVertices(uint32_t slot, Buffer *b, uint32_t offset, uint32_t stride)
	{
		now.vb[slot] = { b, offset, stride };
		dirty |= VERTICES;
	}
	void SetIndices(Buffer *b, DXGI_FORMAT f, uint32_t offset)
	{
		now.ib = b;
		now.ibformat = f;
		now.iboffset = offset;
		dirty |= VERTICES;
	}
	void SetTopology(D3D11_PRIMITIVE_TOPOLOGY t)
	{
		now.topology = t;
		dirty |= TOPOLOGY;
	}
	void SetBlend(Blend *b, const float *factor, uint32_t mask);
	void SetDepthState(DepthState *d, uint32_t ref)
	{
		now.depthstate = d;
		now.stencilref = ref;
		dirty |= DEPTH;
	}
	void SetRaster(Raster *r)
	{
		now.raster = r;
		dirty |= RASTER;
	}
	void SetViewports(uint32_t n, const D3D11_VIEWPORT *v);
	void SetScissors(uint32_t n, const D3D11_RECT *r);
	void SetOutputs(Buffer *const *buffers, const uint32_t *offsets);
	void SetPredicate(Query *q, bool value)
	{
		now.predicate = q;
		now.predicatevalue = value;
	}
	void Restore(const Bound &b);		// all of it
	void Reset();				// as in the beginning
	void Execute(Chunk *const *list, size_t n, bool restore);	// a command list
	void Everything() { dirty = ~0u; constants = views = ~0u; }

	// ---- draws: gpu.cpp
	void Draw(uint32_t vertices, uint32_t instances, uint32_t first, uint32_t firstinstance);
	void DrawIndexed(uint32_t indices, uint32_t instances, uint32_t first, int32_t base, uint32_t firstinstance);
	void DrawIndirect(Buffer *args, uint32_t offset, bool indexed);
	void DrawAuto();
	void Dispatch(uint32_t x, uint32_t y, uint32_t z);
	void DispatchIndirect(Buffer *args, uint32_t offset);

	// ---- memory: transfer.cpp
	void Rename(Buffer *, Slice *);			// the buffer lives in another place now
	void Written(Slice *s, uint32_t offset, uint32_t size);	// the processor wrote there
	void MakeBuffer(Buffer *, const void *data);
	void MakeTexture(Texture *);
	void Zero(Texture *);
	void MakeView(View *);
	void MakeSampler(Sampler *);
	void MakeLayout(Layout *);
	void Later(Slice *s);				// give it back when the card is through with all until now
	void UpdateBuffer(Buffer *, uint32_t offset, uint32_t size, const void *data);
	struct Box { uint32_t x, y, z, w, h, d; };
	// data: memory, or with a slice an offset in it. row: as RowBytes() has it
	void UpdateTexture(Texture *, uint32_t level, uint32_t layer, const Box &, const void *data, Slice *, uint32_t row, uint32_t slice);
	void CopyBuffer(Buffer *to, uint32_t at, Buffer *from, uint32_t offset, uint32_t size);
	void CopyTexture(Texture *to, uint32_t tosub, uint32_t x, uint32_t y, uint32_t z, Texture *from, uint32_t fromsub, const Box &);
	void Resolve(Texture *to, uint32_t tosub, Texture *from, uint32_t fromsub, const Format *);
	void ClearTarget(View *, const float *color, const D3D11_RECT *rects, uint32_t n);
	void ClearDepth(View *, uint32_t what, float depth, uint8_t stencil, const D3D11_RECT *rects, uint32_t n);
	void ClearUav(View *, const uint32_t *values, bool isfloat);
	void Mipmaps(View *);
	void CopyCount(Buffer *to, uint32_t offset, View *from);
	void Land(std::atomic<uint64_t> *where, uint64_t number, Slice *fetch, const void *owner);	// *where = number when the card is through with all until now
	void Await(const std::atomic<uint64_t> *where, uint64_t number);
	void Unland(const void *owner);			// the owner goes, tell nobody
	void Came(Resource *r) { Land(&r->landed, ++r->came, r->type == D3D11_RESOURCE_DIMENSION_BUFFER ? static_cast<Buffer *>(r)->store : static_cast<Texture *>(r)->store, r); }
	void Went(Resource *r) { Land(&r->left, ++r->went, nullptr, r); }
	void Flush();
	void Fence();					// what is to happen later can be waited for
	void Barrier();					// shader writes are over

	// ---- queries: query.cpp
	void Begin(Query *);
	void End(Query *);
	void Listen(uint32_t series, std::vector<Part *> *);	// parts that are counted from now on go there
	void Unlisten(uint32_t series, std::vector<Part *> *);
	uint64_t Sum(std::vector<Part *> *);			// waits; the parts are used up
	bool Predicated();				// true: the program wants this skipped
	void PollQueries();
	void Forget(Query *);

	// ---- windows: present.cpp
	void Present(Window *, const RXG_SURFACE &, Texture *, uint32_t interval, float refresh);
	void Unwindow(Window *);

	// for destruction
	void Release(Feedback *);
	void ForgetFramebuffers(uint32_t view);
	void ForgetPrograms(uint32_t id);
	void Forget(Layout *l)
	{
		if (has.vao == l->name)
			has.vao = 0;
	}
	void Forget(Compiled *c)
	{
		for (Compiled *&p : program)
			if (p == c) {
				p = nullptr;
				dirty |= SHADERS;
			}
		if (last == c)
			last = nullptr;
	}

private:
	enum : uint32_t {
		SHADERS = 1, LAYOUT = 2, VERTICES = 4, TOPOLOGY = 8, TARGETS = 16, BLEND = 32, DEPTH = 64, RASTER = 128, VIEWPORTS = 256, SCISSORS = 512, OUTPUTS = 1024,
	};
	bool Prepare(bool indexed);
	bool Programs();
	bool Vertices(bool indexed);
	void Targets();
	void ApplyBlend();
	void ApplyDepth();
	void ApplyRaster();
	void ApplyViewports();
	void Constants(int stage, const Compiled *);
	void Resources(int stage, const Compiled *);
	void Storage(int stage, const Compiled *);
	bool Skewed(int stage, const Code *);
	void Skew(int stage, Compiled *);
	bool Compute();
	void AfterDraw();
	void StartOutput();
	void StopOutput();
	uint32_t Vertices(Feedback *);		// written; waits
	void First(int32_t);			// the vertex number that SV_VertexID counts from
	void Topology();
	Code *Outputting(Code *base, const Code *with);
	void Texels(View *);			// points a texel buffer to where its buffer is now
	GLuint Framebuffer(View *const *targets, View *depth);
	GLuint Pipeline(Compiled *const *programs);
	GLuint Zeros(Dim, Ret, bool shadow);	// for unbound resources
	void Scissoring(bool);
	void Masks();				// opened: clears must not be stopped by them

	uint32_t dirty = ~0u, constants = ~0u, views = ~0u;
	bool barrier = false;
	Compiled *program[STAGES] = {};
	Compiled *last = nullptr;		// of the stages before the rasterizer
	GLuint nothing = 0;			// a pixel shader that does nothing
	GLuint pipeline = 0;			// for draws
	bool bare = false;			// there is no render target at all
	GLenum mode = GL_TRIANGLES;

	// what OpenGL has, to leave out what would change nothing
	struct {
		GLuint pipeline, vao, framebuffer;
		uint32_t texture[STAGES * TEXTURES_PER_STAGE], sampler[STAGES * TEXTURES_PER_STAGE];
		struct Range { uint32_t serial, offset, size; } uniform[STAGES * CBS_PER_STAGE], storage[(STAGES - 1) * BUFFERS_PER_STAGE];
		struct { uint32_t view; GLenum access; } image[(STAGES - 1) * IMAGES_PER_STAGE];
		struct { bool on; uint8_t mask; GLenum src, dst, op, asrc, adst, aop; } blend[MAX_TARGETS];
		float factor[4];
		uint32_t samplemask;
		bool sampling, coverage, depthtest, depthmask, stenciltest, cull, clamp, offset, scissor, discard, restart, logic;
		GLenum depthfunc, front, face, fill, logicop;
		uint32_t stencilmask, stencilref;
		D3D11_DEPTH_STENCIL_DESC stencil;
		float bias[3];
		uint8_t clip, patch;
		uint32_t viewports;
	} has = {};
	bool dual = false;			// the pixel shader blends with two colors
	uint32_t drawn = 0;			// targets it writes
	uint32_t swapped = 0;			// targets that keep alpha in red
	uint32_t targetsamples = 1;

	using Attached = Key<MAX_TARGETS + 1>;
	using Staged = Key<STAGES>;
	std::unordered_map<Attached, GLuint, Attached::Hash> framebuffers;
	std::unordered_map<Staged, GLuint, Staged::Hash> pipelines;
	std::vector<Code *> outputting;		// vertex shaders with somebody else's stream output
	GLuint zeros[14][3][2] = {};
	GLuint blitter[2] = {}, empty = 0;	// an empty vertex array
	uint32_t emptyindex = 0;
	Slice *zero = nullptr, *trash = nullptr;	// what unbound buffers read, and where they write
	GLuint nearest = 0, standard[2] = {};

	// stream output
	Feedback *output = nullptr;
	Compiled *outputter = nullptr;
	GLenum outputmode = 0;

	// what waits for the card
	struct Landing { std::atomic<uint64_t> *where; uint64_t number; Slice *fetch; const void *owner; };
	struct Batch { GLsync sync; size_t bytes; uint64_t queries; std::vector<Slice *> slices; std::vector<Landing> landings; };	// queries: so many had ended
	Batch open = {};			// no fence yet
	std::deque<Batch> batches;
	void Done(Batch &);
	bool Through(Batch &, uint64_t timeout);
	void Unpack(const Format *, uint32_t row, uint32_t slice);
	void Pack(const Format *, uint32_t row, uint32_t slice);
	void ReadTexture(Texture *, uint32_t level, uint32_t layer, const Box &, Slice *, uint32_t offset, uint32_t row, uint32_t slice);
	struct { uint32_t row, slice; uint8_t bytes, block; } unpack = {}, pack = {};

	// queries
	struct Series { std::vector<std::vector<Part *> *> listeners; Part *part; };
	Series series[SERIES] = {};
	std::vector<GLuint> unused[SERIES];
	struct Pending { Query *query; uint64_t number, serial; std::vector<Part *> parts[SERIES]; };
	uint64_t queries = 0;			// that have ended, the serial of the last one
	std::deque<Pending> pending;
	void Split(uint32_t series, bool on);
	void Drop(Part *);
	bool Answer(Pending &, bool wait);
	EGLSurface surface = EGL_NO_SURFACE;	// that is current

	// RXD3D_FPS: a line a second on stderr
	struct { double since, last; uint32_t frames, draws, built; } speed = {};
	void Speed(double time);
};

}

#endif
