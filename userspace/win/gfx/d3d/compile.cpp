/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * compile.cpp: byte code to OpenGL programs, on threads of their own. A shader
 * is compiled when it is created, in the form it will most likely be used in;
 * the draw thread waits only for one it needs now, and does it itself when
 * nobody has started.
 */
#include "gpu.h"

#include <stdio.h>

namespace rxd3d {

static const GLenum kinds[STAGES] = { GL_FRAGMENT_SHADER, GL_VERTEX_SHADER, GL_GEOMETRY_SHADER, GL_TESS_CONTROL_SHADER, GL_TESS_EVALUATION_SHADER, GL_COMPUTE_SHADER };

std::atomic<uint32_t> built{ 0 };

static uint32_t NextProgram()
{
	static std::atomic<uint32_t> last{ 0 };
	return ++last;
}

bool Compiler::Open(int n)
{
	for (int i = 0; i < n; i++) {
		EGLContext c = device.NewContext();
		if (!c)
			return false;
		contexts.push_back(c);
	}
	for (int i = 0; i < n; i++)
		threads.emplace_back([this, i] {
			pthread_setname_np(pthread_self(), "win_d3d shaders");
			Work(i);
		});
	return true;
}

void Compiler::Close()
{
	{
		std::lock_guard<std::mutex> hold(lock);
		closing = true;
		wake.notify_all();
	}
	for (std::thread &t : threads)
		t.join();
	threads.clear();
	for (EGLContext c : contexts)
		eglDestroyContext(device.display->egl, c);
	contexts.clear();
}

void Compiler::Work(int n)
{
	eglBindAPI(EGL_OPENGL_API);
	eglMakeCurrent(device.display->egl, EGL_NO_SURFACE, EGL_NO_SURFACE, contexts[(size_t)n]);
	std::unique_lock<std::mutex> hold(lock);
	for (;;) {
		wake.wait(hold, [&] { return closing || !jobs.empty(); });
		if (closing)
			break;
		const Job j = jobs.front();
		jobs.pop_front();
		int waiting = 0;
		if (!j.what->state.compare_exchange_strong(waiting, 1))
			continue;	// the draw thread was faster
		hold.unlock();
		Build(j.code, j.what);
		hold.lock();
	}
	hold.unlock();
	eglMakeCurrent(device.display->egl, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglReleaseThread();
}

void Compiler::Build(Code *c, Compiled *k)
{
	std::string why;
	Shader again;
	const bool first = k == &c->first;
	bool good = first || Parse(c->bytes.data(), c->bytes.size(), &again, &why);
	Shader &shader = first ? c->shader : again;
	if (good)
		good = Translate(shader, k->variant, c->out.get(), device.dialect, &k->program, &why);
	if (good) {
		const char *text = k->program.text.c_str();
		k->name = gl.CreateShaderProgramv(kinds[(int)c->stage], 1, &text);
		GLint linked = 0;
		if (k->name)
			gl.GetProgramiv(k->name, GL_LINK_STATUS, &linked);
		if (!linked) {
			char message[2048] = "";
			if (k->name)
				gl.GetProgramInfoLog(k->name, sizeof message, nullptr, message);
			why = std::string("the driver refuses it: ") + message;
			good = false;
			if (verbose)
				fputs(text, stderr);
		}
	}
	if (!good)
		Log("a shader cannot be used: %s", why.c_str());
	if (first) {	// 50 KB a shader, and most have only this variant
		shader.code = {};
		shader.operands = {};
		shader.words = {};
		shader.icb = {};
	}
	k->program.text = {};
	built.fetch_add(1, std::memory_order_relaxed);
	k->state.store(good ? 2 : 3, std::memory_order_release);
	std::lock_guard<std::mutex> hold(lock);
	ready.notify_all();
}

static void Describe(Code *c)
{
	const Shader &s = c->shader;
	for (const std::vector<ResourceDecl> *list : { &s.srvs, &s.uavs })
		for (const ResourceDecl &r : *list)
			c->bufferviews |= r.dim == Dim::Buffer || r.dim == Dim::Raw || r.dim == Dim::Structured;
	if (s.stage != Stage::Vertex)
		return;
	for (const IoDecl &x : s.io)
		if (x.file == File::Input && x.reg < 32 && x.sys != Sys::VertexId && x.sys != Sys::InstanceId)
			c->attributes |= 1u << x.reg;
	for (size_t i = s.isgn.size(); i-- > 0;)
		if (s.isgn[i].reg < 32)
			c->types[s.isgn[i].reg] = s.isgn[i].type == 1 ? 'u' : s.isgn[i].type == 2 ? 'i' : 'f';
}

Code *Compiler::Find(Stage stage, const void *data, size_t size, std::unique_ptr<StreamOut> out, uint32_t rasterized, std::string *why)
{
	const size_t whole = ContainerSize(data, size);
	if (!whole) {
		*why = "no shader";
		return nullptr;
	}
	uint8_t hash[16];
	ContainerHash((const uint8_t *)data, whole, hash);
	if (memcmp(hash, (const uint8_t *)data + 4, 16)) {
		*why = "the hash is wrong";
		return nullptr;
	}
	std::string key((const char *)hash, 16);
	key.append((const char *)&whole, 4);
	if (out) {
		key.append((const char *)&rasterized, 4);
		key.append((const char *)out->stride, sizeof out->stride);
		for (const StreamOutElement &e : out->elements)
			key.append((const char *)&e, sizeof e);
	}
	// stream output may be asked for with the shader of the stage before
	const bool streams = out != nullptr;
	auto fits = [&](Stage s) {
		if (s == stage || (stage == Stage::Geometry && streams && (s == Stage::Vertex || s == Stage::Domain)))
			return true;
		*why = "a shader of another stage";
		return false;
	};
	{
		std::lock_guard<std::mutex> hold(lock);
		auto i = codes.find(key);
		if (i != codes.end()) {
			if (!fits(i->second->stage))
				return nullptr;
			i->second->uses++;
			return i->second;
		}
	}
	Code *c = new Code;
	if (!Parse(data, whole, &c->shader, why)) {
		delete c;
		return nullptr;
	}
	c->stage = c->shader.stage;
	if (!fits(c->stage)) {
		delete c;
		return nullptr;
	}
	c->bytes.assign((const uint8_t *)data, (const uint8_t *)data + whole);
	c->out = std::move(out);
	c->rasterized = rasterized;
	c->key = key;
	c->first.id = NextProgram();
	Describe(c);
	std::lock_guard<std::mutex> hold(lock);
	auto i = codes.find(key);
	if (i != codes.end()) {		// another thread came first
		delete c;
		i->second->uses++;
		return i->second;
	}
	codes[key] = c;
	jobs.push_back({ c, &c->first });
	wake.notify_one();
	return c;
}

Code *Compiler::With(Code *base, const Code *with)
{
	Code *c = new Code;
	std::string why;
	if (!Parse(base->bytes.data(), base->bytes.size(), &c->shader, &why)) {
		delete c;
		return base;
	}
	c->stage = base->stage;
	c->bytes = base->bytes;
	c->out.reset(new StreamOut(*with->out));
	c->rasterized = with->rasterized;
	c->key = base->key + with->key;
	c->first.id = NextProgram();
	Describe(c);
	return c;
}

void Compiler::Forget(Code *c)
{
	{
		std::unique_lock<std::mutex> hold(lock);
		if (--c->uses)
			return;
		auto i = codes.find(c->key);
		if (i != codes.end() && i->second == c)
			codes.erase(i);
		for (size_t k = jobs.size(); k-- > 0;)
			if (jobs[k].code == c)
				jobs.erase(jobs.begin() + (ptrdiff_t)k);
		ready.wait(hold, [&] { return c->first.state != 1; });
	}
	for (Compiled *k = &c->first; k;) {
		Compiled *next = k->next;
		if (k->name)
			gl.DeleteProgram(k->name);
		if (k != &c->first)
			delete k;
		k = next;
	}
	delete c;
}

Compiled *Compiler::Need(Code *c, const Variant &v)
{
	Compiled *k = &c->first;
	while (k && memcmp(&k->variant, &v, sizeof v))
		k = k->next;
	if (!k) {
		k = new Compiled;
		k->variant = v;
		k->id = NextProgram();
		k->next = c->first.next;
		c->first.next = k;
	}
	int state = k->state.load(std::memory_order_acquire);
	if (state < 2) {
		int waiting = 0;
		if (k->state.compare_exchange_strong(waiting, 1)) {
			Build(c, k);
		} else {
			std::unique_lock<std::mutex> hold(lock);
			ready.wait(hold, [&] { return k->state >= 2; });
		}
		state = k->state;
	}
	return state == 2 ? k : nullptr;
}

void ShaderObject::Free(Gpu &g)
{
	for (Compiled *k = &code->first; k && code->uses == 1; k = k->next) {
		g.Forget(k);
		g.ForgetPrograms(k->id);
	}
	device->compiler.Forget(code);
}

}
