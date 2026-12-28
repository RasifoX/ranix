// SPDX-License-Identifier: EUPL-1.2
/*
 * glslcheck.cpp: translate shaders and let the driver compile them.
 *
 *   glslcheck [-v] FILE.DXBC           prints the program, and the driver's complaints
 *   glslcheck -d DIR...                every x.dxbc of the directories; prints what fails
 */
#include "d3d/glsl.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/glcorearb.h>

#include <atomic>
#include <dirent.h>
#include <mutex>
#include <stdio.h>
#include <string.h>
#include <thread>

using namespace rxd3d;

static bool Slurp(const std::string &name, std::string *out)
{
	FILE *f = fopen(name.c_str(), "rb");
	if (!f)
		return false;
	char b[65536];
	out->clear();
	for (size_t n; (n = fread(b, 1, sizeof b, f)) > 0;)
		out->append(b, n);
	fclose(f);
	return true;
}

static const GLenum kinds[] = { GL_FRAGMENT_SHADER, GL_VERTEX_SHADER, GL_GEOMETRY_SHADER, GL_TESS_CONTROL_SHADER, GL_TESS_EVALUATION_SHADER, GL_COMPUTE_SHADER };
static EGLDisplay display;
static std::mutex lock;

struct Compiler {
	EGLContext context;
	PFNGLCREATESHADERPROGRAMVPROC create;
	PFNGLGETPROGRAMIVPROC getiv;
	PFNGLGETPROGRAMINFOLOGPROC log;
	PFNGLDELETEPROGRAMPROC destroy;
	PFNGLGETERRORPROC error;

	Compiler()
	{
		static const EGLint a[] = { EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 3, EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE };
		std::lock_guard<std::mutex> g(lock);
		eglBindAPI(EGL_OPENGL_API);
		context = eglCreateContext(display, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, a);
		eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, context);
		create = (PFNGLCREATESHADERPROGRAMVPROC)eglGetProcAddress("glCreateShaderProgramv");
		getiv = (PFNGLGETPROGRAMIVPROC)eglGetProcAddress("glGetProgramiv");
		log = (PFNGLGETPROGRAMINFOLOGPROC)eglGetProcAddress("glGetProgramInfoLog");
		destroy = (PFNGLDELETEPROGRAMPROC)eglGetProcAddress("glDeleteProgram");
		error = (PFNGLGETERRORPROC)eglGetProcAddress("glGetError");
	}
	bool Try(const Program &p, Stage stage, std::string *why)
	{
		const char *t = p.text.c_str();
		GLuint id = create(kinds[(int)stage], 1, &t);
		GLint ok = 0;
		char b[4096] = "";
		if (id) {
			getiv(id, GL_LINK_STATUS, &ok);
			log(id, sizeof b, nullptr, b);
			destroy(id);
		}
		*why = b;
		return ok && error() == GL_NO_ERROR;
	}
};

static bool Do(Compiler &c, const std::string &name, std::string *text, std::string *why)
{
	std::string code;
	Shader s;
	Program p;
	Variant v = {};
	Dialect d = { 450, true, false, true, true, false };
	if (!Slurp(name, &code)) {
		*why = "cannot read";
		return false;
	}
	if (!Parse(code.data(), code.size(), &s, why))
		return false;
	if (s.stage == Stage::Domain) {	// what the hull shader would say
		v.partitioning = 3;
		v.tessprim = s.domain == 1 ? 2 : 3;
	}
	if (!Translate(s, v, nullptr, d, &p, why)) {
		*why = "translator: " + *why;
		return false;
	}
	*text = p.text;
	return c.Try(p, s.stage, why);
}

int main(int argc, char **argv)
{
	display = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, nullptr);
	if (!eglInitialize(display, nullptr, nullptr))
		return 2;
	if (argc > 2 && !strcmp(argv[1], "-d")) {
		std::vector<std::string> files;
		for (int i = 2; i < argc; i++) {
			DIR *d = opendir(argv[i]);
			for (dirent *e; d && (e = readdir(d));) {
				std::string n = e->d_name;
				if (n.size() > 5 && !n.compare(n.size() - 5, 5, ".dxbc"))
					files.push_back(argv[i] + ("/" + n));
			}
		}
		std::atomic<size_t> next{ 0 };
		std::atomic<int> bad{ 0 }, open{ 0 };
		std::vector<std::thread> pool;
		for (int t = 0; t < 12; t++)
			pool.emplace_back([&] {
				Compiler c;
				for (size_t i; (i = next++) < files.size();) {
					std::string text, why;
					if (Do(c, files[i], &text, &why))
						continue;
					if (why == "translator: interfaces (dynamic linkage)") {	// known to be missing
						open++;
					} else if (bad++ < 10) {
						std::lock_guard<std::mutex> g(lock);
						printf("%s: %.300s\n", files[i].c_str(), why.c_str());
					}
				}
				eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
			});
		for (std::thread &t : pool)
			t.join();
		printf("%zu shaders, %d failed, %d with interfaces\n", files.size(), (int)bad, (int)open);
		return bad != 0;
	}
	std::string text, why;
	Compiler c;
	bool ok = Do(c, argc > 1 ? argv[argc - 1] : "", &text, &why);
	int n = 1;
	for (size_t at = 0; at < text.size();) {
		size_t e = text.find('\n', at);
		printf("%4d  %s\n", n++, text.substr(at, e - at).c_str());
		at = e == std::string::npos ? text.size() : e + 1;
	}
	printf("%s\n%s", ok ? "compiles" : "FAILS", why.c_str());
	return !ok;
}
