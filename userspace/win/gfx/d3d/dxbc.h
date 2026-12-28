/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * dxbc.h: a compiled Direct3D shader, taken apart.
 *
 * Parse() reads the container (signatures, code) that programs hand to
 * CreateVertexShader and its like, and leaves instructions and declarations in
 * a form that does not know how they were packed. The Direct3D 9 reader fills
 * the same structure, so there is one translator behind both.
 */
#ifndef RANIX_WIN_DXBC_H
#define RANIX_WIN_DXBC_H

#include "ops.h"

#include <stdint.h>
#include <string>
#include <vector>

namespace rxd3d {

enum class Stage : uint8_t { Pixel, Vertex, Geometry, Hull, Domain, Compute };
constexpr int STAGES = 6;

enum Op : uint16_t {
#define OP(n, id, text, sig, glsl) OP_##id = n,
	D3D_OPS(OP)
#undef OP
	OP_COUNT = 235
};
struct OpInfo {
	const char *text, *sig, *glsl;
	uint8_t results, sources;	// operands of an instruction, none for declarations
};
const OpInfo &Info(unsigned op);	// text = null: no such instruction

// where an operand lives
enum class File : uint8_t {
	Temp, Input, Output, IndexableTemp, Imm32, Imm64, Sampler, Resource, ConstantBuffer, ImmConstantBuffer, Label, InputPrimitiveId,
	OutputDepth, Null, Rasterizer, OutputCoverage, Stream, FunctionBody, FunctionTable, Interface, FunctionInput, FunctionOutput,
	OutputControlPointId, ForkInstanceId, JoinInstanceId, InputControlPoint, OutputControlPoint, InputPatchConstant, DomainPoint, ThisPointer,
	Uav, Shared, ThreadId, ThreadGroupId, ThreadIdInGroup, InputCoverage, ThreadIdInGroupFlat, GsInstanceId, OutputDepthGe, OutputDepthLe,
	CycleCounter, OutputStencilRef, InnerCoverage
};

struct Index {
	uint32_t imm;
	int32_t rel;	// operand (in Shader::operands) to add, or -1
};

struct Operand {
	File file;
	uint8_t comps;		// 0, 1 or 4
	uint8_t mode;		// of 4: 0 mask, 1 swizzle, 2 one component
	uint8_t mask;		// results: components written
	uint8_t swz[4];		// sources
	bool neg, abs, nonuniform;
	uint8_t minprec, dims;
	Index idx[3];
	uint32_t imm[4];	// Imm64: low and high word of each value
};

// how a resource is declared; numbers of D3D10_SB_RESOURCE_DIMENSION
enum class Dim : uint8_t { None, Buffer, Tex1D, Tex2D, Tex2DMS, Tex3D, Cube, Tex1DArray, Tex2DArray, Tex2DMSArray, CubeArray, Raw, Structured };
enum class Ret : uint8_t { None, Unorm, Snorm, Sint, Uint, Float, Mixed, Double, Continued, Unused };

// system values; numbers of D3D10_SB_NAME
enum class Sys : uint8_t {
	None, Position, ClipDistance, CullDistance, RenderTargetArrayIndex, ViewportArrayIndex, VertexId, PrimitiveId, InstanceId, IsFrontFace,
	SampleIndex, QuadU0, QuadV0, QuadU1, QuadV1, QuadInsideU, QuadInsideV, TriU0, TriV0, TriW0, TriInside, LineDetail, LineDensity,
	Barycentrics, ShadingRate, CullPrimitive
};
enum class Interp : uint8_t { Undefined, Constant, Linear, Centroid, NoPersp, NoPerspCentroid, Sample, NoPerspSample };

struct Instr {
	uint16_t op;
	uint8_t count;		// operands
	bool sat, nz;		// _sat; the condition holds if the value is not zero
	uint8_t precise;	// components
	uint32_t first;		// first operand
	uint32_t ctl;		// first word of the encoding
	int8_t offset[3];	// texel offsets
	bool hasoffset, hasdim, hasret;
	Dim dim;		// hasdim: the resource, as sm 5 repeats it
	uint16_t stride;
	Ret ret[4];
	uint32_t arg, args;	// declarations: words that are no operands, in Shader::words
};

struct SigElement {
	std::string name;	// semantic
	uint32_t index, reg;	// reg ~0: none (oDepth and its like)
	uint32_t sysval, type;	// D3D_NAME, D3D_REGISTER_COMPONENT_TYPE
	uint32_t stream, minprec;
	uint8_t mask, rwmask;
};

struct ResourceDecl {		// a t# or u# as declared
	uint32_t slot, space, count;
	Dim dim;
	Ret ret[4];
	uint32_t samples, stride, flags;
};
constexpr uint32_t UAV_COHERENT = 0x10000, UAV_ROV = 0x20000, UAV_COUNTER = 0x800000;	// ResourceDecl::flags

struct ConstantBuffer { uint32_t slot, space, count, size; bool dynamic; };	// size in vectors, 0: unknown
struct SamplerDecl { uint32_t slot, space, count; uint8_t mode; };		// mode 1: comparison
struct IndexableTemp { uint32_t reg, size, comps; };
struct SharedMemory { uint32_t reg, bytes, stride, count; };

struct IoDecl {			// a declared input or output register
	File file;
	uint32_t reg;		// ~0: none
	uint32_t vertices;	// first axis of a geometry or hull shader's input
	uint8_t mask;
	Sys sys;
	Interp interp;
	uint8_t stream;
};
struct IndexRange { File file; uint32_t reg, count; uint8_t mask; };

struct Phase {			// of a hull shader
	Op kind;
	uint32_t begin, end;	// instructions
	uint32_t instances, temps;
	std::vector<IoDecl> io;
	std::vector<IndexRange> ranges;
	std::vector<IndexableTemp> xtemps;
};

struct Shader {
	Stage stage;
	uint8_t major, minor;
	std::vector<SigElement> isgn, osgn, pcsg;
	std::vector<Instr> code;	// declarations too
	std::vector<Operand> operands;
	std::vector<uint32_t> words;

	uint32_t flags;			// dcl_globalFlags, as encoded
	uint32_t temps;
	std::vector<IndexableTemp> xtemps;
	std::vector<ConstantBuffer> cbs;
	std::vector<SamplerDecl> samplers;
	std::vector<ResourceDecl> srvs, uavs;
	std::vector<SharedMemory> shared;
	std::vector<IoDecl> io;
	std::vector<IndexRange> ranges;
	std::vector<uint32_t> icb;	// four words a vector
	bool subroutines;

	uint8_t gsinput, gsoutput;	// D3D10_SB_PRIMITIVE, D3D10_SB_PRIMITIVE_TOPOLOGY
	uint32_t gsvertices, gsinstances;
	uint8_t streams;		// mask of the streams declared
	uint8_t cpin, cpout, domain, partitioning, tessprim;
	float maxtess;
	uint32_t group[3];
	std::vector<Phase> phases;

	const Operand &operand(const Instr &i, unsigned n) const { return operands[i.first + n]; }
};

constexpr uint32_t FLAG_REFACTORING = 1 << 11, FLAG_DOUBLE = 1 << 12, FLAG_EARLY_Z = 1 << 13, FLAG_RAW = 1 << 14, FLAG_SKIP_OPT = 1 << 15,
	FLAG_MINPREC = 1 << 16, FLAG_DOUBLE_EXT = 1 << 17, FLAG_EXT = 1 << 18;

// a part of a container by its four letters; null if it is not there
const uint8_t *FindPart(const void *data, size_t size, const char *name, size_t *partsize);
// size of the container at data, 0 if it is none
size_t ContainerSize(const void *data, size_t max);
// the hash a container carries over its bytes 20...
void ContainerHash(const uint8_t *data, size_t size, uint8_t hash[16]);

// false: broken or unknown code; *why says what
bool Parse(const void *data, size_t size, Shader *out, std::string *why);
bool ParseSignature(const void *data, size_t size, const char *part, std::vector<SigElement> *out);	// input signature of a container alone

// the listing D3DDisassemble gives (without the comments before it)
std::string Disassemble(const Shader &s);

}

#endif
