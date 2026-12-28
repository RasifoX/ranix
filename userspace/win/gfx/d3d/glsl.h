/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * glsl.h: a Direct3D shader as an OpenGL program.
 *
 * Direct3D keeps some things as state that OpenGL compiles in; those are the
 * Variant. What the program expects to find where is in Program: Direct3D's
 * separate textures and samplers become the pairs that the shader really uses.
 */
#ifndef RANIX_WIN_GLSL_H
#define RANIX_WIN_GLSL_H

#include "dxbc.h"

namespace rxd3d {

// a range of an output register that goes to a stream output buffer
struct StreamOutElement {
	uint8_t stream, reg, component, count;	// reg 255: a gap of count components
	uint8_t slot;
	uint16_t offset;			// bytes
};
struct StreamOut {
	std::vector<StreamOutElement> elements;
	uint16_t stride[4];
};

struct Variant {
	uint8_t attribute[32];	// vertex shader: type of each input as the vertex format has it: 'f', 'i', 'u'; 0: as the shader declares it
	uint8_t chained;	// the outputs go to another geometry stage, not to the rasterizer
	uint8_t dual;		// pixel shader: o1 is the second source of the blending of o0
	uint8_t swapped;	// pixel shader: render targets that keep alpha in red, a bit each
	uint8_t offsets;	// some buffer view starts between two aligned offsets: add uniform viewoffset
	uint8_t partitioning, tessprim;	// domain shader: from the hull shader before it
	uint8_t cpin;		// domain shader: control points of a patch, likewise
	uint8_t pad;
};

struct Dialect {		// of the driver
	int version;		// 430, 450
	bool shadowlod;		// GL_EXT_texture_shadow_lod
	bool demote;		// GL_EXT_demote_to_helper_invocation
	bool viewportlayer;	// GL_ARB_shader_viewport_layer_array
	bool stencilexport;	// GL_ARB_shader_stencil_export
	bool formatless;	// GL_EXT_shader_image_load_formatted
};

// binding points: each stage has its own; compute never runs together with the others and takes those of the pixel shader where they are scarce
constexpr int CBS_PER_STAGE = 15, TEXTURES_PER_STAGE = 32, BUFFERS_PER_STAGE = 16, IMAGES_PER_STAGE = 8;
constexpr int CbBase(Stage s) { return (int)s * CBS_PER_STAGE; }
constexpr int TextureBase(Stage s) { return (int)s * TEXTURES_PER_STAGE; }
constexpr int BufferBase(Stage s) { return s == Stage::Compute ? 0 : (int)s * BUFFERS_PER_STAGE; }
constexpr int ImageBase(Stage s) { return s == Stage::Compute ? 0 : (int)s * IMAGES_PER_STAGE; }

struct TextureUse {		// texture unit = base + place in the list
	uint8_t texture;	// t#
	int8_t sampler;		// s#, -1: read without a sampler
	bool shadow;
	Dim dim;
	Ret ret;
};
struct BufferUse {		// shader storage binding = base + place in the list
	enum Kind : uint8_t { Srv, Uav, Counter } kind;
	uint8_t slot;
	uint16_t stride;
	bool written;
};
struct ImageUse { uint8_t slot; Dim dim; Ret ret; bool read, written, atomic; };

struct Program {
	std::string text;
	std::vector<TextureUse> textures;
	std::vector<BufferUse> buffers;
	std::vector<ImageUse> images;
	uint32_t cbs;			// constant buffers read, a bit each
	uint16_t cbsize[14];		// vectors declared
	uint32_t attributes;		// vertex shader: registers that come from vertex buffers
	uint8_t atype[32];		// their types
	uint8_t clip, cull;		// distances written
	bool firstvertex;		// uniform 0: vertex number that SV_VertexID counts from
	bool samplerate;		// runs per sample
	bool uavwrites;
	uint8_t targets;		// pixel shader: outputs written
	uint8_t ttype[8];
	bool depth;
	uint32_t patch;			// hull and domain: vertices of an output patch
};

constexpr int UNIFORM_FIRST_VERTEX = 0, UNIFORM_VIEW_OFFSET = 1;	// locations; the second is an array with an entry per BufferUse, then per TextureUse

// false: the shader needs something that is not there; *why says what
bool Translate(const Shader &s, const Variant &v, const StreamOut *so, const Dialect &d, Program *out, std::string *why);

}

#endif
