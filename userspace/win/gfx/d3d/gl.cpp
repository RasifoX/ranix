/* SPDX-License-Identifier: EUPL-1.2 */
/* gl.cpp: loading OpenGL, see gl.h */
#include "gl/egl.h"
#include "gl.h"

#include <stdio.h>
#include <string>
#include <unordered_set>

namespace rxd3d {

Functions gl;

bool LoadGl(const char **why)
{
	static bool done;
	if (done)
		return true;
#define F(type, name) \
	gl.name = (PFNGL##type##PROC)rxegl::resolve("gl" #name); \
	if (!gl.name) { \
		*why = "gl" #name; \
		return false; \
	}
	GL_FUNCTIONS(F)
#undef F
#define F(type, name) gl.name = (PFNGL##type##PROC)rxegl::resolve("gl" #name);
	GL_OPTIONAL(F)
#undef F
	GLint major = 0, minor = 0;
	gl.GetIntegerv(GL_MAJOR_VERSION, &major);
	gl.GetIntegerv(GL_MINOR_VERSION, &minor);
	if (major * 10 + minor < 43) {
		*why = "OpenGL 4.3";
		return false;
	}
	done = true;
	return true;
}

static int Get(GLenum what)
{
	GLint v = 0;
	gl.GetIntegerv(what, &v);
	return v;
}

void ReadCaps(Caps *c)
{
	*c = {};
	c->version = Get(GL_MAJOR_VERSION) * 10 + Get(GL_MINOR_VERSION);
	std::unordered_set<std::string> have;
	for (int i = 0, n = Get(GL_NUM_EXTENSIONS); i < n; i++)
		have.insert((const char *)gl.GetStringi(GL_EXTENSIONS, (GLuint)i));
	auto has = [&](const char *name, int core = 99) { return c->version >= core || have.count(name) != 0; };
	c->storage = gl.NamedBufferStorage && has("GL_ARB_buffer_storage", 44);
	c->clampedoffset = gl.PolygonOffsetClamp && has("GL_ARB_polygon_offset_clamp", 46);
	c->shadowlod = has("GL_EXT_texture_shadow_lod");
	c->demote = has("GL_EXT_demote_to_helper_invocation");
	c->viewportlayer = has("GL_ARB_shader_viewport_layer_array");
	c->stencilexport = has("GL_ARB_shader_stencil_export");
	c->formatless = has("GL_EXT_shader_image_load_formatted");
	c->s3tc = has("GL_EXT_texture_compression_s3tc");
	c->bptc = has("GL_ARB_texture_compression_bptc", 42);
	c->anisotropic = has("GL_EXT_texture_filter_anisotropic", 46) || has("GL_ARB_texture_filter_anisotropic");
	c->minmax = has("GL_ARB_texture_filter_minmax") || has("GL_EXT_texture_filter_minmax");
	c->parallel = has("GL_KHR_parallel_shader_compile") || has("GL_ARB_parallel_shader_compile");
	c->statistics = has("GL_ARB_pipeline_statistics_query", 46);
	c->overflow = has("GL_ARB_transform_feedback_overflow_query", 46);
	c->inverted = has("GL_ARB_conditional_render_inverted", 45);
	c->samples = Get(GL_MAX_COLOR_TEXTURE_SAMPLES);
	c->uniformalign = Get(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT);
	c->storagealign = Get(GL_SHADER_STORAGE_BUFFER_OFFSET_ALIGNMENT);
	c->texelalign = Get(GL_TEXTURE_BUFFER_OFFSET_ALIGNMENT);
	c->attributes = Get(GL_MAX_VERTEX_ATTRIBS);
	c->texturesize = Get(GL_MAX_TEXTURE_SIZE);
	c->volumesize = Get(GL_MAX_3D_TEXTURE_SIZE);
	c->layers = Get(GL_MAX_ARRAY_TEXTURE_LAYERS);
	snprintf(c->renderer, sizeof c->renderer, "%s", (const char *)gl.GetString(GL_RENDERER));
	snprintf(c->vendor, sizeof c->vendor, "%s", (const char *)gl.GetString(GL_VENDOR));
	snprintf(c->driver, sizeof c->driver, "%s", (const char *)gl.GetString(GL_VERSION));
	c->software = strstr(c->renderer, "llvmpipe") || strstr(c->renderer, "softpipe") || strstr(c->renderer, "SWR");
	if (has("GL_NVX_gpu_memory_info"))
		c->memory = (uint64_t)Get(0x9047) * 1024;	// GPU_MEMORY_INFO_DEDICATED_VIDMEM_NVX
	else if (has("GL_ATI_meminfo")) {
		GLint free[4] = {};
		gl.GetIntegerv(0x87FC, free);			// TEXTURE_FREE_MEMORY_ATI
		c->memory = (uint64_t)free[0] * 1024;
	}
	while (gl.GetError()) {}	// of questions this driver does not know
}

}
