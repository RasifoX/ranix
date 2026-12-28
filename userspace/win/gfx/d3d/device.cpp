/* SPDX-License-Identifier: EUPL-1.2 */
/* device.cpp: objects, buffer memory, the queue and the draw thread, see core.h */
#include "gpu.h"

#include <chrono>
#include <stdarg.h>
#include <stdio.h>
#include <x86intrin.h>

namespace rxd3d {

bool verbose = getenv("RXD3D_DEBUG") != nullptr;

void Log(const char *format, ...)
{
	char line[1024];
	va_list args;
	va_start(args, format);
	vsnprintf(line, sizeof line, format, args);
	va_end(args);
	fprintf(stderr, "win_d3d: %s\n", line);
}

// ---- objects ---------------------------------------------------------------------

uint32_t Object::NextId()
{
	static std::atomic<uint32_t> last{ 0 };
	return last.fetch_add(1, std::memory_order_relaxed) + 1;
}

Object::Object(Device *d) : device(d)
{
	d->KeepDevice();
}

bool Object::Alive()
{
	uint32_t n = holds.load(std::memory_order_relaxed);
	while (n && !holds.compare_exchange_weak(n, n + 1, std::memory_order_acq_rel)) {}
	return n != 0;
}

uint32_t Object::Ref()
{
	const uint32_t n = refs.fetch_add(1, std::memory_order_relaxed) + 1;
	if (n == 1) {		// taken back from a context that held it
		Hold();
		device->KeepDevice();
	}
	return n;
}

uint32_t Object::Unref()
{
	const uint32_t n = refs.fetch_sub(1, std::memory_order_acq_rel) - 1;
	if (!n) {
		Device *d = device;
		Drop();
		d->LeaveDevice();
	}
	return n;
}

void Object::Drop()
{
	if (holds.fetch_sub(1, std::memory_order_acq_rel) == 1) {
		Gone();
		device->Retire(this);
	}
}

// ---- buffer memory -----------------------------------------------------------------

uint32_t Pool::Serial()
{
	static std::atomic<uint32_t> last{ 0 };
	return ++last;
}

// a whole OpenGL buffer that stays mapped. The caller has a context.
bool Pool::Make(size_t size, bool readable, Slice *s)
{
	*s = {};
	gl.CreateBuffers(1, &s->name);
	s->serial = Serial();
	s->size = (uint32_t)size;
	s->readable = readable;
	s->order = 255;
	if (device.caps.storage) {
		const GLbitfield access = GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT | GL_MAP_COHERENT_BIT | (readable ? GL_MAP_READ_BIT : 0);
		gl.NamedBufferStorage(s->name, (GLsizeiptr)size, nullptr, access | GL_DYNAMIC_STORAGE_BIT | (readable ? GL_CLIENT_STORAGE_BIT : 0));
		s->cpu = (uint8_t *)gl.MapNamedBufferRange(s->name, 0, (GLsizeiptr)size, access);
	} else {
		gl.NamedBufferData(s->name, (GLsizeiptr)size, nullptr, readable ? GL_DYNAMIC_READ : GL_DYNAMIC_DRAW);
		s->cpu = (uint8_t *)malloc(size);
		s->shadow = true;
	}
	if (s->cpu)
		return true;
	gl.DeleteBuffers(1, &s->name);
	return false;
}

bool Pool::Grow(int order, bool readable)
{
	const size_t size = (size_t)1 << (FIRST + order), total = size * 256 > 1 << 20 ? 1 << 20 : size * 256;
	Slice whole;
	{
		Device::Borrowed context(device);
		if (!Make(total, readable, &whole))
			return false;
	}
	bytes += total;
	Slice *run = new Slice[total / size];
	all.push_back(run);	// the first one knows the whole buffer
	for (size_t i = total / size; i-- > 0;) {
		run[i] = whole;
		run[i].offset = (uint32_t)(i * size);
		run[i].size = (uint32_t)size;
		run[i].cpu = whole.cpu + i * size;
		run[i].order = (uint8_t)order;
		run[i].next = free[order][readable];
		free[order][readable] = &run[i];
	}
	return true;
}

Slice *Pool::Whole(size_t size, bool readable)
{
	size = (size + 65535) & ~(size_t)65535;
	size_t best = large.size();
	for (size_t i = 0; i < large.size(); i++)
		if (large[i]->readable == readable && large[i]->size >= size && large[i]->size <= size + size / 4 + 65536 && (best == large.size() || large[i]->size < large[best]->size))
			best = i;
	if (best < large.size()) {
		Slice *s = large[best];
		large.erase(large.begin() + (ptrdiff_t)best);
		spare -= s->size;
		return s;
	}
	if (size > 0xffff0000u)
		return nullptr;
	Slice *s = new Slice;
	Device::Borrowed context(device);
	if (!Make(size, readable, s)) {
		delete s;
		return nullptr;
	}
	bytes += size;
	return s;
}

Slice *Pool::Get(size_t size, bool readable)
{
	std::lock_guard<std::mutex> hold(lock);
	if (size > (size_t)1 << (FIRST + ORDERS - 1))
		return Whole(size, readable);
	int order = 0;
	while ((size_t)1 << (FIRST + order) < size)
		order++;
	if (!free[order][readable] && !Grow(order, readable))
		return nullptr;
	Slice *s = free[order][readable];
	free[order][readable] = s->next;
	return s;
}

void Pool::Put(Slice *s)
{
	if (!s)
		return;
	std::lock_guard<std::mutex> hold(lock);
	if (s->order != 255) {
		s->next = free[s->order][s->readable];
		free[s->order][s->readable] = s;
		return;
	}
	large.push_back(s);
	spare += s->size;
	if (spare <= 64 << 20)
		return;
	Device::Borrowed context(device);
	while (spare > 32 << 20 && !large.empty()) {
		Slice *old = large.front();
		large.erase(large.begin());
		spare -= old->size;
		bytes -= old->size;
		gl.DeleteBuffers(1, &old->name);
		if (old->shadow)
			::free(old->cpu);
		delete old;
	}
}

void Pool::Close()
{
	Device::Borrowed context(device);
	for (Slice *s : large) {
		gl.DeleteBuffers(1, &s->name);
		if (s->shadow)
			::free(s->cpu);
		delete s;
	}
	for (Slice *run : all) {
		gl.DeleteBuffers(1, &run->name);
		if (run->shadow)
			::free(run->cpu);
		delete[] run;
	}
	large.clear();
	all.clear();
}

// ---- contexts ------------------------------------------------------------------------

EGLContext Device::NewContext()
{
	eglBindAPI(EGL_OPENGL_API);
	EGLint a[12] = { EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 3, EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT };
	int n = 6;
	if (verbose) {
		a[n++] = EGL_CONTEXT_OPENGL_DEBUG;
		a[n++] = EGL_TRUE;
	} else if (display->noerror) {
		a[n++] = EGL_CONTEXT_OPENGL_NO_ERROR_KHR;
		a[n++] = EGL_TRUE;
	}
	a[n] = EGL_NONE;
	return eglCreateContext(display->egl, EGL_NO_CONFIG_KHR, context, a);
}

Device::Borrowed::Borrowed(Device &d) : device(d)
{
	device.borrowing.lock();
	eglBindAPI(EGL_OPENGL_API);
	display = eglGetCurrentDisplay();
	context = eglGetCurrentContext();
	draw = eglGetCurrentSurface(EGL_DRAW);
	read = eglGetCurrentSurface(EGL_READ);
	eglMakeCurrent(device.display->egl, EGL_NO_SURFACE, EGL_NO_SURFACE, device.lent);
}

Device::Borrowed::~Borrowed()
{
	if (context != EGL_NO_CONTEXT)
		eglMakeCurrent(display, draw, read, context);
	else
		eglMakeCurrent(device.display->egl, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	device.borrowing.unlock();
}

// ---- the queue --------------------------------------------------------------------------

Chunk *Device::Fresh()
{
	if (Chunk *c = spare) {
		spare = c->next;
		spares--;
		c->next = nullptr;
		return c;
	}
	return new Chunk;
}

Chunk *Device::NewChunk()
{
	std::lock_guard<std::mutex> hold(lock);
	return Fresh();
}

void Device::OldChunk(Chunk *c)
{
	c->Clear();
	std::lock_guard<std::mutex> hold(lock);
	if (spares >= 64) {
		delete c;
		return;
	}
	c->next = spare;
	spare = c;
	spares++;
}

void Device::Push(Chunk *c)
{
	c->number = ++sent;
	c->next = nullptr;
	if (last)
		last->next = c;
	else
		first = c;
	last = c;
	queuedbytes += c->bytes;
	queued.store(queued.load(std::memory_order_relaxed) + 1, std::memory_order_release);
	work.notify_one();
}

void Device::SendMade()		// making is held
{
	std::unique_lock<std::mutex> hold(lock);
	Push(made.chunk);
	made.chunk = Fresh();
	if (queuedbytes > (size_t)256 << 20) {		// a program that loads faster than the card takes it
		waiting++;
		done.wait(hold, [&] { return queuedbytes < (size_t)128 << 20; });
		waiting--;
	}
}

uint64_t Device::Send()
{
	std::lock_guard<std::mutex> make(making);
	std::unique_lock<std::mutex> hold(lock);
	if (!made.Empty()) {
		Push(made.chunk);
		made.chunk = Fresh();
	}
	if (!main.Empty() || !dead.empty()) {
		main.chunk->dead.swap(dead);
		Push(main.chunk);
		main.chunk = Fresh();
	}
	if (queued > 512 || queuedbytes > (size_t)256 << 20) {
		waiting++;
		done.wait(hold, [&] { return queued < 256 && queuedbytes < (size_t)128 << 20; });
		waiting--;
	}
	return sent;
}

uint64_t Device::SendAndWait()
{
	const uint64_t n = Send();
	Wait(n);
	return n;
}

void Device::Wait(uint64_t number)
{
	for (int i = 0; i < 1000; i++) {
		if (Passed(number))
			return;
		_mm_pause();
	}
	std::unique_lock<std::mutex> hold(lock);
	waiting++;
	done.wait(hold, [&] { return finished.load() >= number; });
	waiting--;
}

void Device::WaitFor(const std::atomic<uint64_t> &what, uint64_t number)
{
	for (int i = 0; i < 1000; i++) {
		if (what.load(std::memory_order_acquire) >= number)
			return;
		_mm_pause();
	}
	std::unique_lock<std::mutex> hold(lock);
	waiting++;
	done.wait(hold, [&] { return what.load() >= number; });
	waiting--;
}

void Device::Tell()
{
	if (!waiting.load())
		return;
	std::lock_guard<std::mutex> hold(lock);
	done.notify_all();
}

void Device::Retire(Object *o)
{
	std::lock_guard<std::mutex> hold(lock);
	dead.push_back(o);
}

// ---- the draw thread ------------------------------------------------------------------------

Chunk *Device::Next(Gpu &gpu)
{
	if (!queued.load(std::memory_order_acquire)) {
		hungry.store(true, std::memory_order_relaxed);
		for (int i = 0; i < 1000 && !queued.load(std::memory_order_acquire); i++)
			_mm_pause();
	}
	std::unique_lock<std::mutex> hold(lock);
	while (!first) {
		if (closing)
			return nullptr;
		if (gpu.Busy()) {	// somebody may be waiting for the card
			if (!waiting)
				work.wait_for(hold, std::chrono::microseconds(200));
			if (first)
				break;
			hold.unlock();
			gpu.Idle(waiting ? 200000 : 0);
			hold.lock();
		} else {
			work.wait(hold);
		}
	}
	hungry.store(false, std::memory_order_relaxed);
	Chunk *c = first;
	first = c->next;
	if (!first)
		last = nullptr;
	queued.store(queued.load(std::memory_order_relaxed) - 1, std::memory_order_release);
	return c;
}

void Device::Run()
{
	pthread_setname_np(pthread_self(), "win_d3d");
	eglBindAPI(EGL_OPENGL_API);
	eglMakeCurrent(display->egl, EGL_NO_SURFACE, EGL_NO_SURFACE, context);
	Gpu *gpu = new Gpu(*this);
	gpu->Open();
	while (Chunk *c = Next(*gpu)) {
		c->Run(*gpu);
		for (Object *o : c->dead) {
			o->Free(*gpu);
			delete o;
		}
		c->dead.clear();
		const uint64_t number = c->number;
		queuedbytes -= c->bytes;
		OldChunk(c);
		finished.store(number);
		Tell();
		gpu->Idle();
	}
	gpu->Close();
	delete gpu;
	eglMakeCurrent(display->egl, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglReleaseThread();
}

// ---- opening and closing ----------------------------------------------------------------------

Device::Device() {}
Device::~Device() {}

bool Device::Open(const RXG_SURFACE &where, std::string *why)
{
	display = rxegl::display(where);
	if (!display || !display->noconfig) {
		*why = "no OpenGL";
		return false;
	}
	context = NewContext();
	lent = context ? NewContext() : EGL_NO_CONTEXT;
	if (!lent) {
		*why = "no OpenGL 4.3 context";
		return false;
	}
	{
		Borrowed loan(*this);
		const char *missing = nullptr;
		if (!LoadGl(&missing)) {
			*why = missing;
			return false;
		}
		ReadCaps(&caps);
		ReadFormats(caps);
	}
	if (!gl.ClipControl) {
		*why = "glClipControl";
		return false;
	}
	dialect = { caps.version >= 45 ? 450 : 430, caps.shadowlod, caps.demote, caps.viewportlayer, caps.stencilexport, caps.formatless };
	made.chunk = NewChunk();
	main.chunk = NewChunk();
	const int cores = (int)std::thread::hardware_concurrency();
	if (!compiler.Open(cores >= 8 ? 4 : cores >= 4 ? 2 : 1)) {
		*why = "no context to compile in";
		return false;
	}
	thread = std::thread([this] { Run(); });
	return true;
}

void Device::Close()
{
	if (thread.joinable()) {
		Send();
		compiler.Close();
		{
			std::lock_guard<std::mutex> hold(lock);
			closing = true;
			work.notify_one();
		}
		thread.join();
		for (Object *o : dead)		// nothing of OpenGL is left to give back
			delete o;
		dead.clear();
		pool.Close();
	}
	delete made.chunk;
	delete main.chunk;
	made.chunk = main.chunk = nullptr;
	while (Chunk *c = spare) {
		spare = c->next;
		delete c;
	}
	if (lent)
		eglDestroyContext(display->egl, lent);
	if (context)
		eglDestroyContext(display->egl, context);
	lent = context = EGL_NO_CONTEXT;
}

}
