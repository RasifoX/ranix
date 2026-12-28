/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * core.h: what is behind Direct3D 8 to 12: buffers, textures, views, states,
 * shaders, queries, and the device that has them. The COM objects of each
 * version are front ends that inherit from these.
 *
 * Two sides share an object. The program's threads make and describe it. The
 * draw thread alone knows its OpenGL side; those members are marked "draw
 * thread" and nobody else may look at them.
 */
#ifndef RANIX_WIN_D3D_CORE_H
#define RANIX_WIN_D3D_CORE_H

#include <d3d11_4.h>

#include "format.h"
#include "gl/egl.h"
#include "glsl.h"
#include "stream.h"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

namespace rxd3d {

class Device;

extern std::atomic<uint32_t> built;	// shaders made so far, on any thread
void Log(const char *format, ...) __attribute__((format(printf, 1, 2)));	// a line on stderr
extern bool verbose;								// RXD3D_DEBUG is set

/*
 * Two counts: references of the program, and holds of our own (it is bound to a
 * context, a view shows it). Without a reference an object lives on while it
 * is held, and the program can get it back from the context. Without both it
 * dies, on the draw thread, after the last command that can name it.
 */
class Object {
public:
	explicit Object(Device *d);
	uint32_t Ref();
	uint32_t Unref();
	void Hold() { holds.fetch_add(1, std::memory_order_relaxed); }
	void Drop();
	bool Alive();				// takes a hold unless it is dying
	void Inner()				// ours alone, no reference of the program
	{
		Hold();
		Unref();
	}
	bool Used() const { return refs.load(std::memory_order_relaxed) != 0; }	// by the program
	virtual void Free(Gpu &) {}		// draw thread: gives back what OpenGL has of it
	virtual void Gone() {}			// the last count went; on the thread that gave it up

	Device *const device;
	const uint32_t id = NextId();		// never used again, unlike pointers and OpenGL's names
	std::atomic<uint32_t> named{ 0 };	// the command list that noted last that it needs this
	static uint32_t NextId();

protected:
	virtual ~Object() {}
	friend class Device;
	std::atomic<uint32_t> refs{ 1 }, holds{ 1 };
};
template<class T> inline void Assign(T *&to, T *from)	// a place that holds what it points to
{
	if (from)
		from->Hold();
	if (to)
		to->Drop();
	to = from;
}

// ---- memory that OpenGL and the processor see -----------------------------------

struct Slice {			// a piece of an OpenGL buffer, or a whole one
	GLuint name;
	uint32_t serial;	// of the OpenGL buffer: names come back, these do not
	uint32_t offset, size;
	uint8_t *cpu;		// where the processor sees it, or null
	bool shadow;		// cpu is a copy: whoever writes there says so (Gpu::Written)
	bool readable;		// made for reading by the processor
	uint8_t order;		// place in Pool; 255: a buffer of its own; 254: not from there
	uint32_t uses;		// draw thread: owners beyond the first one
	Slice *next;
};

class Pool {
public:
	explicit Pool(Device &d) : device(d) {}
	Slice *Get(size_t size, bool readable = false);		// any thread. null: no memory
	void Put(Slice *);					// any thread: no command uses it any more
	void Close();
	size_t Bytes() const { return bytes; }
	static uint32_t Serial();

private:
	static constexpr int FIRST = 8, ORDERS = 9;		// 256 bytes to 64 KB; larger ones are buffers of their own
	bool Grow(int order, bool readable);
	Slice *Whole(size_t size, bool readable);
	bool Make(size_t size, bool readable, Slice *);
	Device &device;
	std::mutex lock;
	Slice *free[ORDERS][2] = {};
	std::vector<Slice *> large, all;
	size_t bytes = 0, spare = 0;
};

// ---- resources --------------------------------------------------------------------

struct Resource : Object {
	Resource(Device *d, D3D11_RESOURCE_DIMENSION t) : Object(d), type(t) {}
	const D3D11_RESOURCE_DIMENSION type;
	D3D11_USAGE usage = D3D11_USAGE_DEFAULT;
	uint32_t bind = 0, cpuaccess = 0, misc = 0, priority = 0;
	float minlod = 0;

	// staging: copies to and from it are counted when they are asked for and when the card has done them
	uint64_t in = 0, out = 0;
	std::atomic<uint64_t> landed{ 0 }, left{ 0 };
	uint64_t came = 0, went = 0;	// draw thread
	uint8_t *cpu = nullptr;		// dynamic, constant, staging: where the program finds it
	bool Staging() const { return usage == D3D11_USAGE_STAGING; }
};

struct Buffer : Resource {
	explicit Buffer(Device *d) : Resource(d, D3D11_RESOURCE_DIMENSION_BUFFER) {}
	uint32_t size = 0, stride = 0;
	bool lent = false;			// what cpu points to belongs to a command list, which may run again
	Slice *store = nullptr;			// draw thread
	struct Feedback *filled = nullptr;	// draw thread: what stream output wrote
	uint32_t append = 0;			// draw thread: where it goes on
	void Free(Gpu &) override;
};

struct Place { uint32_t offset, row, layer, bytes; };	// of a subresource in memory that programs see

struct Texture : Resource {
	Texture(Device *d, D3D11_RESOURCE_DIMENSION t) : Resource(d, t) {}
	uint32_t width = 1, height = 1, depth = 1, layers = 1, levels = 1, samples = 1;
	uint32_t declared = 0;			// format the program gave
	bool castable = false;			// views may have another format of the family though it is not typeless
	const Format *format = nullptr;		// as it is stored
	GLenum target = 0;
	GLuint name = 0;			// draw thread; staging textures have none
	Slice *store = nullptr;			// staging
	uint32_t Width(uint32_t level) const { return width >> level ? width >> level : 1; }
	uint32_t Height(uint32_t level) const { return height >> level ? height >> level : 1; }
	uint32_t Depth(uint32_t level) const { return depth >> level ? depth >> level : 1; }
	uint32_t Count() const { return levels * layers; }
	Place Where(uint32_t subresource, uint32_t *total = nullptr) const;
	void Free(Gpu &) override;
};

// ---- views ----------------------------------------------------------------------------

struct View : Object {
	enum Use : uint8_t { Read, Target, Write };
	View(Device *d, Resource *r, Use u) : Object(d), resource(r), use(u) { r->Hold(); }
	Resource *const resource;
	const Use use;
	const Format *format = nullptr;
	Dim dim = Dim::None;			// Raw and Structured: a storage buffer
	uint32_t level = 0, levels = 1, layer = 0, layers = 1;	// of a texture; volumes: depth slices when drawn to
	uint32_t offset = 0, size = 0, stride = 0;		// of a buffer, bytes
	uint32_t skew = 0;			// offset beyond the last aligned one: words or texels
	uint32_t flags = 0;			// of the description
	bool counted = false;
	uint8_t planes = 1;			// 1 color or depth, 2 stencil
	uint32_t width = 0, height = 0;		// render targets
	uint8_t samples = 1;

	GLuint name = 0;			// draw thread
	GLenum target = 0;
	uint32_t shown = 0, shownat = 0;	// draw thread: where a texel buffer points
	bool own = false;			// the name is this view's, not its texture's
	bool layered = false, single = false;	// attached with all its layers; there are none
	Slice *counter = nullptr;		// draw thread
	Buffer *buffer() const { return static_cast<Buffer *>(resource); }
	Texture *texture() const { return static_cast<Texture *>(resource); }
	bool Overlaps(const View &other) const;
	void Free(Gpu &) override;
	void Gone() override { resource->Drop(); }
};

// ---- states -----------------------------------------------------------------------------

struct Sampler : Object {
	explicit Sampler(Device *d) : Object(d) {}
	D3D11_SAMPLER_DESC desc = {};
	GLuint name = 0;			// draw thread
	void Free(Gpu &) override;
};
struct Blend : Object {
	explicit Blend(Device *d) : Object(d) {}
	D3D11_BLEND_DESC1 desc = {};
	bool dual = false;			// uses the second source color
};
struct DepthState : Object {
	explicit DepthState(Device *d) : Object(d) {}
	D3D11_DEPTH_STENCIL_DESC desc = {};
};
struct Raster : Object {
	explicit Raster(Device *d) : Object(d) {}
	D3D11_RASTERIZER_DESC2 desc = {};
};

struct Element { uint8_t reg, slot; bool instanced; uint16_t offset; uint32_t step; const Format *format; };
struct Layout : Object {
	explicit Layout(Device *d) : Object(d) {}
	std::vector<Element> elements;
	uint32_t registers = 0;			// that get data
	uint8_t types[32] = {};			// 'f', 'i', 'u'
	uint32_t slots = 0;
	GLuint name = 0;			// draw thread: a vertex array object with what it has bound
	struct { uint32_t serial, offset, stride; } bound[32] = {};
	uint8_t binding[32] = {};
	uint32_t index = 0;
	void Free(Gpu &) override;
};

// ---- shaders ------------------------------------------------------------------------------

struct Compiled {		// one variant of a shader
	Variant variant = {};
	Program program = {};
	GLuint name = 0;
	std::atomic<int> state{ 0 };	// 0 waiting, 1 in the works, 2 there, 3 impossible
	int32_t first = 0;		// draw thread: values of its uniforms
	std::vector<uint32_t> offsets;
	uint32_t id = 0;
	Compiled *next = nullptr;
};
struct Code {			// byte code; programs that create a shader twice share it
	Stage stage;
	Shader shader;			// once the first variant is built only its declarations are left
	std::vector<uint8_t> bytes;	// for later variants
	std::unique_ptr<StreamOut> out;
	uint32_t rasterized = 0;	// stream
	uint32_t attributes = 0;	// vertex shader: input registers, and their types if the vertices have the same
	uint8_t types[32] = {};
	Compiled first;			// the variant without anything special
	std::string key;
	uint32_t uses = 1;
	bool bufferviews = false;	// looks at storage or texel buffers
};
struct ShaderObject : Object {
	ShaderObject(Device *d, Code *c) : Object(d), code(c) {}
	Code *const code;
	void Free(Gpu &) override;
};

class Compiler {
public:
	explicit Compiler(Device &d) : device(d) {}
	bool Open(int threads);
	void Close();
	// any thread. null: not a shader of that stage, *why says what is wrong
	Code *Find(Stage, const void *data, size_t size, std::unique_ptr<StreamOut> out, uint32_t rasterized, std::string *why);
	void Forget(Code *);				// draw thread
	Code *With(Code *base, const Code *out);	// draw thread: a vertex shader with the stream output of a geometry shader that is none
	Compiled *Need(Code *, const Variant &);	// draw thread: waits if it must; null if there can be none

private:
	void Work(int n);
	void Build(Code *, Compiled *);
	Device &device;
	std::mutex lock;
	std::condition_variable wake, ready;
	struct Job { Code *code; Compiled *what; };
	std::deque<Job> jobs;
	std::unordered_map<std::string, Code *> codes;
	std::vector<std::thread> threads;
	std::vector<EGLContext> contexts;
	bool closing = false;
};

// ---- queries --------------------------------------------------------------------------------

struct Part { GLuint name; uint32_t series, uses; };	// OpenGL counts one thing at a time, so overlapping queries share pieces
constexpr uint32_t SERIES = 21, TIMESTAMPS = 20;	// samples; 11 numbers of the pipeline; two for each stream; time

struct Query : Object {
	explicit Query(Device *d) : Object(d) {}
	D3D11_QUERY_DESC1 desc = {};
	uint32_t size = 0;			// of the answer
	// the program's side: how often it was ended, and the last end that has an answer
	uint64_t asked = 0;
	bool begun = false;
	std::atomic<uint64_t> answered{ 0 };
	uint64_t result[12] = {};		// written before answered

	uint32_t from = 0, to = 0;		// which series it needs

	std::vector<Part *> parts[SERIES];	// draw thread
	uint64_t ended = 0;
	bool counting = false;
	void Free(Gpu &) override;
};

// ---- windows ----------------------------------------------------------------------------------

struct Window : Object {	// the draw thread's side of a swap chain
	explicit Window(Device *d) : Object(d) {}
	rxegl::Surface *surface = nullptr;
	uint32_t serial = 0;
	int interval = -1;
	double next = 0;		// when the picture after this one is due
	GLuint single = 0;		// what a multisampled back buffer is resolved to
	uint32_t width = 0, height = 0;
	std::atomic<uint64_t> shown{ 0 };	// pictures the card is through with
	uint64_t presented = 0;			// draw thread
	void Free(Gpu &) override;
};

// ---- the device ---------------------------------------------------------------------------------

class Device {
public:
	Device();
	virtual ~Device();
	// false: no usable OpenGL, *why says what is missing
	bool Open(const RXG_SURFACE &where, std::string *why);
	// after the program's last reference: waits for the draw thread, frees everything
	void Close();

	// a program's reference to a child is one to the device
	virtual uint32_t KeepDevice() = 0;
	virtual uint32_t LeaveDevice() = 0;

	// any thread: a command that makes something. It runs before everything that is sent afterwards.
	template<class F> void Make(const F &f)
	{
		std::lock_guard<std::mutex> hold(making);
		made.Emit(f);
	}
	template<class F> void Make(const void *data, size_t size, const F &f)	// f gets a copy of the data: f(gpu, pointer)
	{
		std::lock_guard<std::mutex> hold(making);
		void *p = made.Data(size);
		__builtin_memcpy(p, data, size);
		made.Emit([p, f](Gpu &g) { f(g, p); });
	}
	void Retire(Object *);

	// the immediate context: one thread at a time
	class Main : public Stream {
	public:
		explicit Main(Device &d) : device(d) {}
		void Full() override { device.Send(); }
		friend class Device;
		Device &device;
	};
	Main main{ *this };
	uint64_t Send();			// number of the chunk that was sent last
	uint64_t SendAndWait();
	void Wait(uint64_t number);		// until the draw thread is through with it
	void WaitFor(const std::atomic<uint64_t> &what, uint64_t number);	// until the card is; what: something that lands
	void Tell();				// draw thread: something landed
	bool Passed(uint64_t number) const { return finished.load(std::memory_order_acquire) >= number; }
	bool Hungry() const { return hungry.load(std::memory_order_relaxed); }	// the draw thread has nothing to do
	Chunk *NewChunk();
	void OldChunk(Chunk *);			// draw thread, or a command list that goes

	rxegl::Display *display = nullptr;
	EGLContext context = EGL_NO_CONTEXT;
	Caps caps = {};
	Dialect dialect = {};
	Pool pool{ *this };
	Compiler compiler{ *this };
	EGLContext NewContext();
	std::atomic<bool> lost{ false };	// the card was reset

	// for whom OpenGL is needed on the program's threads: a small context of our own
	class Borrowed {
	public:
		explicit Borrowed(Device &);
		~Borrowed();
	private:
		Device &device;
		EGLDisplay display;
		EGLSurface draw, read;
		EGLContext context;
		bool same;
	};

private:
	void Run();
	Chunk *Next(Gpu &);
	class Made : public Stream {
	public:
		explicit Made(Device &d) : device(d) {}
		void Full() override { device.SendMade(); }
		friend class Device;
		Device &device;
	};
	void SendMade();
	void Push(Chunk *);		// with lock held
	Chunk *Fresh();			// likewise
	Made made{ *this };
	std::mutex making;		// for made
	std::mutex lock;		// for the queue
	std::condition_variable work, done;
	Chunk *first = nullptr, *last = nullptr, *spare = nullptr;
	uint32_t spares = 0;
	uint64_t sent = 0;
	std::atomic<uint64_t> finished{ 0 };
	std::atomic<bool> hungry{ false };
	std::atomic<uint32_t> waiting{ 0 }, queued{ 0 };
	std::atomic<size_t> queuedbytes{ 0 };
	bool closing = false;
	std::vector<Object *> dead;	// under lock
	std::thread thread;
	std::mutex borrowing;
	EGLContext lent = EGL_NO_CONTEXT;
	friend class Gpu;
};

}

#endif
